/* VukangDB - SQL parser + executor
 *
 * Supported SQL:
 *   CREATE TABLE t (id INT PRIMARY KEY, name TEXT UNIQUE, ref INT, FOREIGN KEY (ref) REFERENCES p(id))
 *   DROP TABLE t
 *   INSERT INTO t VALUES (1, 'Asha', ...)  [, (...)]
 *   SELECT * | col,... | COUNT(*) | SUM(c) | AVG(c) | MIN(c) | MAX(c)
 *          FROM t [WHERE c op v [AND ...]] [ORDER BY c [ASC|DESC]] [LIMIT n]
 *   SELECT ... FROM a [INNER] JOIN b ON a.x = b.y [WHERE ...] [ORDER BY ...] [LIMIT n]
 *   UPDATE t SET c = v [, ...] [WHERE ...]
 *   DELETE FROM t [WHERE ...]
 *   SHOW TABLES | DESCRIBE t | BEGIN | COMMIT | ROLLBACK
 */
#include "db.h"
#include "db_internal.h"
#include "fs.h"
#include "mm.h"
#include "string.h"
#include "console.h"
#include "vga.h"

static token_t tk[MAX_TOKENS];
static int pos;
static char err[96];

#define ERR(...) do { ksnprintf(err, sizeof err, __VA_ARGS__); return -1; } while (0)
static token_t *peek(void) { return &tk[pos]; }
static token_t *next(void) { token_t *t = &tk[pos]; if (t->type != TK_END) pos++; return t; }
static bool is_kw(const char *kw) { return tk[pos].type == TK_IDENT && strcasecmp(tk[pos].text, kw) == 0; }
static bool accept_kw(const char *kw) { if (is_kw(kw)) { pos++; return true; } return false; }
static bool accept_sym(char c) { if (tk[pos].type == TK_SYMBOL && tk[pos].text[0] == c && !tk[pos].text[1]) { pos++; return true; } return false; }
static int expect_kw(const char *kw) { if (!accept_kw(kw)) ERR("expected %s near '%s'", kw, peek()->text); return 0; }
static int expect_sym(char c) { if (!accept_sym(c)) ERR("expected '%c' near '%s'", c, peek()->text); return 0; }
static int ident(char *out) {
    if (peek()->type != TK_IDENT) ERR("expected a name near '%s'", peek()->text);
    strncpy(out, next()->text, DB_NAME_LEN - 1); out[DB_NAME_LEN - 1] = 0; return 0;
}

/* ---------- WHERE clause ---------- */
typedef struct { int side, col; char op[3]; int num; char str[DB_TEXT_LEN]; } cond_t;   /* side: 0 = first table, 1 = JOINed table */
static cond_t conds[4];
static int nconds;

/* A column reference as written: [table.]column */
typedef struct { char qual[DB_NAME_LEN], col[DB_NAME_LEN]; } ref_t;
static int parse_ref(ref_t *r) {
    memset(r, 0, sizeof *r);
    if (ident(r->col)) return -1;
    if (accept_sym('.')) { strcpy(r->qual, r->col); if (ident(r->col)) return -1; }
    return 0;
}
/* Find the column a reference means: in t, or (when t2 is set, for JOIN) in t or t2.
 * Returns the column index and sets *side (0 = t, 1 = t2); -1 with err set otherwise. */
static int resolve(table_t *t, table_t *t2, const ref_t *r, int *side) {
    if (r->qual[0]) {
        table_t *w = !strcasecmp(r->qual, t->name) ? t : (t2 && !strcasecmp(r->qual, t2->name)) ? t2 : 0;
        if (!w) ERR("unknown table '%s' in '%s.%s'", r->qual, r->qual, r->col);
        int c = col_index(w, r->col);
        if (c < 0) ERR("no column '%s.%s'", r->qual, r->col);
        *side = w == t ? 0 : 1;
        return c;
    }
    int c0 = col_index(t, r->col), c1 = t2 ? col_index(t2, r->col) : -1;
    if (c0 >= 0 && c1 >= 0) ERR("column '%s' is in both tables - write table.column", r->col);
    if (c0 >= 0) { *side = 0; return c0; }
    if (c1 >= 0) { *side = 1; return c1; }
    ERR("no column '%s'", r->col);
}

static int parse_where(table_t *t, table_t *t2) {
    nconds = 0;
    if (!accept_kw("WHERE")) return 0;
    do {
        if (nconds >= 4) ERR("too many WHERE conditions (max 4)");
        cond_t *c = &conds[nconds];
        ref_t rf; int side = 0;
        if (parse_ref(&rf)) return -1;
        if ((c->col = resolve(t, t2, &rf, &side)) < 0) return -1;
        c->side = side;
        table_t *ct = side ? t2 : t;
        token_t *op = next();
        if (op->type != TK_SYMBOL || !strchr("=<>!", op->text[0])) ERR("expected comparison operator");
        strcpy(c->op, op->text);
        token_t *v = next();
        if (col_type(ct, c->col) == COL_INT) { if (v->type != TK_NUMBER) ERR("column '%s' needs a number", rf.col); c->num = v->num; }
        else { if (v->type != TK_STRING) ERR("column '%s' needs 'text'", rf.col); strncpy(c->str, v->text, DB_TEXT_LEN - 1); }
        nconds++;
    } while (accept_kw("AND"));
    return 0;
}
static bool test(int cmp, const char *op) {
    if (!strcmp(op, "=")) return cmp == 0;
    if (!strcmp(op, "!=")) return cmp != 0;
    if (!strcmp(op, "<")) return cmp < 0;
    if (!strcmp(op, ">")) return cmp > 0;
    if (!strcmp(op, "<=")) return cmp <= 0;
    if (!strcmp(op, ">=")) return cmp >= 0;
    return false;
}
static int cmp_val(table_t *t, uint8_t *row, int col, int num, const char *str) {
    uint8_t *p = row + col_offset(t, col);
    if (col_type(t, col) == COL_INT) { int v = *(int *)p; return v < num ? -1 : v > num; }
    return strcmp((char *)p, str);
}
/* All WHERE conditions against one row of t0 and (JOIN only) one row of t1. */
static bool conds_match(table_t *t0, uint8_t *r0, table_t *t1, uint8_t *r1) {
    for (int i = 0; i < nconds; i++) {
        table_t *t = conds[i].side ? t1 : t0; uint8_t *r = conds[i].side ? r1 : r0;
        if (!test(cmp_val(t, r, conds[i].col, conds[i].num, conds[i].str), conds[i].op)) return false;
    }
    return true;
}
static bool row_matches(table_t *t, uint8_t *row) {
    if (!row[0]) return false;
    return conds_match(t, row, 0, 0);
}

/* Which slots can possibly match? Normally all of them. A condition
 * "<primary key> = value" lets the B-tree answer in O(log n): the range then
 * holds just that one slot (or nothing). The other conditions are still
 * checked by row_matches(), so the result is identical to a full scan. */
static int idx_used;
static void scan_range(table_t *t, uint32_t *lo, uint32_t *hi) {
    *lo = 0; *hi = t->hdr.nslots; idx_used = 0;
    int pc = tbl_pk_col(t);
    if (pc < 0) return;
    for (int i = 0; i < nconds; i++) {
        if (conds[i].col != pc || strcmp(conds[i].op, "=")) continue;
        uint8_t key[DB_TEXT_LEN]; uint32_t s;
        memset(key, 0, sizeof key);
        if (col_type(t, pc) == COL_INT) *(int *)key = conds[i].num;
        else strncpy((char *)key, conds[i].str, DB_TEXT_LEN - 1);
        int r = idx_lookup(t, key, &s);
        if (r < 0) return;                       /* no index available: scan */
        idx_used = 1;
        if (r) { *lo = s; *hi = s + 1; } else { *lo = *hi = 0; }
        return;
    }
}

/* ---------- auto-commit helper ---------- */
/* In auto-commit mode a failed write discards the cached table so it is
 * reloaded from disk: memory never holds changes the disk does not have. */
static int done_write(table_t *t) {
    t->dirty = true;
    if (!db_in_txn && !tbl_flush(t)) {
        tbl_discard(t);
        ERR("disk write failed (disk full?) - statement not saved, table unchanged");
    }
    return 0;
}

/* ---------- UNIQUE / FOREIGN KEY (v0.3.2) ---------- */
static uint32_t col_size(table_t *t, int c) { return col_type(t, c) == COL_INT ? 4 : DB_TEXT_LEN; }
static void val_text(table_t *t, int c, const uint8_t *p, char *out) {
    if (col_type(t, c) == COL_INT) ksnprintf(out, 40, "%d", *(const int *)p); else ksnprintf(out, 40, "%s", (const char *)p);
}

/* Does table p hold a live row whose column pcol equals val? */
static int find_in(table_t *p, int pcol, const uint8_t *val) {
    if (pcol == tbl_pk_col(p)) { uint32_t s; int r = idx_lookup(p, val, &s); if (r >= 0) return r; }
    uint32_t off = col_offset(p, pcol), sz = col_size(p, pcol);
    for (uint32_t s = 0; s < p->hdr.nslots; s++) {
        uint8_t *r = tbl_row(p, s);
        if (r[0] && memcmp(r + off, val, sz) == 0) return 1;
    }
    return 0;
}

/* Child side: the value v of foreign key k must exist in the parent table. */
static int fk_check_val(table_t *c, const fk_t *k, const uint8_t *v) {
    table_t *p = tbl_open(k->ref_table);
    if (!p) ERR("FOREIGN KEY: table '%s' is missing or unreadable", k->ref_table);
    tbl_pin(p);
    int pc = col_index(p, k->ref_col);
    if (pc < 0) ERR("FOREIGN KEY: column '%s.%s' is missing", k->ref_table, k->ref_col);
    if (!find_in(p, pc, v)) {
        char tx[40]; val_text(c, k->col, v, tx);
        ERR("FOREIGN KEY: %s = %s does not exist in %s(%s)", c->hdr.cols[k->col].name, tx, k->ref_table, k->ref_col);
    }
    return 0;
}
static int fk_check_row(table_t *c, const uint8_t *row) {
    for (uint32_t f = 0; f < c->hdr.nfk; f++)
        if (fk_check_val(c, &c->hdr.fks[f], row + col_offset(c, c->hdr.fks[f].col))) return -1;
    return 0;
}

/* Parent side (RESTRICT): is the value val of column col of t referenced by a row of another table?
 * col < 0: is t referenced by any foreign key at all (val unused)?
 * 1 = yes, 0 = no, -1 = cannot tell (a table could not be opened). */
static int is_referenced(table_t *t, int col, const uint8_t *val) {
    char (*names)[DB_NAME_LEN] = kmalloc(DB_NAME_LEN * 64);
    if (!names) return -1;
    int n = tbl_names(names, 64), res = 0;
    for (int i = 0; i < n && res == 0; i++) {
        if (!strcmp(names[i], t->name)) continue;
        table_t *c = tbl_open(names[i]);
        if (!c) { res = -1; break; }
        for (uint32_t f = 0; f < c->hdr.nfk && res == 0; f++) {
            fk_t *k = &c->hdr.fks[f];
            if (strcmp(k->ref_table, t->name)) continue;
            if (col < 0) { res = 1; break; }
            if (strcasecmp(k->ref_col, t->hdr.cols[col].name)) continue;
            uint32_t off = col_offset(c, k->col), sz = col_size(c, k->col);
            for (uint32_t s = 0; s < c->hdr.nslots; s++) {
                uint8_t *r = tbl_row(c, s);
                if (r[0] && memcmp(r + off, val, sz) == 0) { res = 1; break; }
            }
        }
    }
    kfree(names);
    return res;
}

/* ---------- statements ---------- */
static int st_create(void) {
    char name[DB_NAME_LEN];
    if (expect_kw("TABLE") || ident(name)) return -1;
    if (tbl_open(name)) ERR("table '%s' already exists", name);
    if (expect_sym('(')) return -1;
    column_t cols[DB_MAX_COLS]; int n = 0;
    fk_t fks[DB_MAX_FKS]; int nfk = 0;
    memset(cols, 0, sizeof cols); memset(fks, 0, sizeof fks);
    do {
        if (accept_kw("FOREIGN")) {                      /* FOREIGN KEY (col) REFERENCES parent(col) */
            char lc[DB_NAME_LEN], rt[DB_NAME_LEN], rc[DB_NAME_LEN];
            if (expect_kw("KEY") || expect_sym('(') || ident(lc) || expect_sym(')')) return -1;
            if (expect_kw("REFERENCES") || ident(rt) || expect_sym('(') || ident(rc) || expect_sym(')')) return -1;
            int li = -1;
            for (int i = 0; i < n; i++) if (!strcasecmp(cols[i].name, lc)) li = i;
            if (li < 0) ERR("FOREIGN KEY: no column '%s' in this table", lc);
            if (!strcasecmp(rt, name)) ERR("FOREIGN KEY: a table cannot reference itself");
            if (nfk >= DB_MAX_FKS) ERR("too many FOREIGN KEYs (max %d)", DB_MAX_FKS);
            for (int i = 0; i < nfk; i++) if (fks[i].col == li) ERR("column '%s' already has a FOREIGN KEY", lc);
            table_t *p = tbl_open(rt);
            if (!p) ERR("FOREIGN KEY: table '%s' does not exist (create it first)", rt);
            int pc = col_index(p, rc);
            if (pc < 0) ERR("FOREIGN KEY: no column '%s' in '%s'", rc, rt);
            if (!(p->hdr.cols[pc].type & (COL_PK | COL_UQ))) ERR("FOREIGN KEY: '%s.%s' must be PRIMARY KEY or UNIQUE", rt, rc);
            if ((cols[li].type & COL_TYPE_MASK) != col_type(p, pc)) ERR("FOREIGN KEY: '%s' and '%s.%s' have different types", lc, rt, rc);
            fks[nfk].col = (uint8_t)li;
            strncpy(fks[nfk].ref_table, p->name, DB_NAME_LEN - 1);
            strncpy(fks[nfk].ref_col, p->hdr.cols[pc].name, DB_NAME_LEN - 1);
            nfk++;
            continue;
        }
        if (nfk) ERR("columns must be written before FOREIGN KEY clauses");
        if (n >= DB_MAX_COLS) ERR("too many columns (max %d)", DB_MAX_COLS);
        if (ident(cols[n].name)) return -1;
        if (accept_kw("INT") || accept_kw("INTEGER")) cols[n].type = COL_INT;
        else if (accept_kw("TEXT") || accept_kw("VARCHAR")) cols[n].type = COL_TEXT;
        else ERR("unknown type for '%s' (use INT or TEXT)", cols[n].name);
        for (;;) {
            if (accept_kw("PRIMARY")) { if (expect_kw("KEY")) return -1; cols[n].type |= COL_PK; }
            else if (accept_kw("UNIQUE")) cols[n].type |= COL_UQ;
            else break;
        }
        for (int i = 0; i < n; i++) if (!strcasecmp(cols[i].name, cols[n].name)) ERR("duplicate column '%s'", cols[n].name);
        n++;
    } while (accept_sym(','));
    if (expect_sym(')')) return -1;
    if (n == 0) ERR("a table needs at least one column");
    table_t *t = tbl_create(name, cols, n);
    if (!t) ERR("cannot create table (cache full?)");
    t->hdr.nfk = (uint8_t)nfk; memcpy(t->hdr.fks, fks, sizeof fks);
    if (done_write(t)) return -1;
    kprintf("Table '%s' created (%d columns%s).\n", name, n, nfk ? ", with FOREIGN KEY" : "");
    return 0;
}

static int st_drop(void) {
    char name[DB_NAME_LEN];
    if (expect_kw("TABLE") || ident(name)) return -1;
    if (db_in_txn) ERR("DROP is not allowed inside a transaction");
    table_t *dt = tbl_open(name);
    if (!dt) ERR("no such table '%s'", name);
    tbl_pin(dt);
    int rf = is_referenced(dt, -1, 0);
    if (rf < 0) ERR("cannot check whether '%s' is referenced (a table is unreadable)", name);
    if (rf) ERR("cannot drop '%s': another table has a FOREIGN KEY to it (RESTRICT)", name);
    if (!tbl_drop(name)) ERR("drop failed");
    kprintf("Table '%s' dropped.\n", name);
    return 0;
}

static int pk_conflict(table_t *t, uint8_t *self, int col, uint8_t *val) {
    uint32_t off = col_offset(t, col), sz = col_type(t, col) == COL_INT ? 4 : DB_TEXT_LEN;
    if (col == tbl_pk_col(t)) {                  /* indexed: O(log n) */
        uint32_t found;
        int r = idx_lookup(t, val, &found);
        if (r >= 0) return r == 1 && tbl_row(t, found) != self;
    }
    for (uint32_t s = 0; s < t->hdr.nslots; s++) {
        uint8_t *r = tbl_row(t, s);
        if (r[0] && r != self && memcmp(r + off, val, sz) == 0) return 1;
    }
    return 0;
}

/* INSERT is all-or-nothing: every slot added by this statement is recorded
 * in added[]; if any tuple fails (syntax, type, duplicate key, memory) all of
 * them are removed again before the error is reported. */
#define MAX_STMT_ROWS 64

static void undo_rows(table_t *t, const uint32_t *added, int n) {
    for (int k = 0; k < n; k++) {
        uint8_t *r = tbl_row(t, added[k]);
        if (r[0]) { idx_del(t, added[k]); r[0] = 0; t->hdr.nlive--; }
    }
}

static int insert_tuples(table_t *t, uint32_t *added, int *count) {
    do {
        if (*count >= MAX_STMT_ROWS) ERR("too many rows in one INSERT (max %d)", MAX_STMT_ROWS);
        if (expect_sym('(')) return -1;
        uint8_t tmp[1 + DB_MAX_COLS * DB_TEXT_LEN];
        memset(tmp, 0, sizeof tmp); tmp[0] = 1;
        for (uint32_t c = 0; c < t->hdr.ncols; c++) {
            if (c && expect_sym(',')) return -1;
            token_t *v = next();
            uint8_t *p = tmp + col_offset(t, c);
            if (col_type(t, c) == COL_INT) { if (v->type != TK_NUMBER) ERR("column '%s' expects INT", t->hdr.cols[c].name); *(int *)p = v->num; }
            else { if (v->type != TK_STRING) ERR("column '%s' expects TEXT in quotes", t->hdr.cols[c].name); strncpy((char *)p, v->text, DB_TEXT_LEN - 1); }
            if ((t->hdr.cols[c].type & (COL_PK | COL_UQ)) && pk_conflict(t, 0, c, p))
                ERR("duplicate %s for '%s'", (t->hdr.cols[c].type & COL_PK) ? "PRIMARY KEY" : "UNIQUE value", t->hdr.cols[c].name);
        }
        if (expect_sym(')')) return -1;
        if (fk_check_row(t, tmp)) return -1;
        uint8_t *row = tbl_new_row(t);
        if (!row) ERR("out of memory");
        memcpy(row, tmp, t->hdr.row_size);
        added[*count] = (uint32_t)(row - t->rows) / t->hdr.row_size;
        idx_add(t, added[(*count)++]);
    } while (accept_sym(','));
    return 0;
}

static int st_insert(void) {
    char name[DB_NAME_LEN];
    if (expect_kw("INTO") || ident(name)) return -1;
    table_t *t = tbl_open(name);
    if (!t) ERR("no such table '%s'", name);
    tbl_pin(t);
    if (expect_kw("VALUES")) return -1;
    uint32_t added[MAX_STMT_ROWS];
    int count = 0;
    if (insert_tuples(t, added, &count)) {
        undo_rows(t, added, count);
        if (count) kprintf("(%d row(s) of this statement undone)\n", count);
        return -1;
    }
    if (done_write(t)) return -1;
    kprintf("%d row(s) inserted.\n", count);
    return 0;
}

static void print_line(int *w, int n) {
    console_putc('+');
    for (int i = 0; i < n; i++) { for (int k = 0; k < w[i] + 2; k++) console_putc('-'); console_putc('+'); }
    console_putc('\n');
}
static void cell_text(table_t *t, uint8_t *row, int c, char *out) {
    uint8_t *p = row + col_offset(t, c);
    if (col_type(t, c) == COL_INT) ksnprintf(out, 40, "%d", *(int *)p);
    else ksnprintf(out, 40, "%s", (char *)p);
}

/* ---------- SELECT ... JOIN (two tables, INNER) ---------- */
#define JOIN_MAX_ROWS 4096
#define JOIN_MAX_OUT  (2 * DB_MAX_COLS)
typedef struct { uint32_t a, b; } pair_t;       /* slot in the first table, slot in the second */

static int cmp_cells(table_t *t, uint8_t *x, uint8_t *y, int c) {
    uint8_t *p = x + col_offset(t, c), *q = y + col_offset(t, c);
    if (col_type(t, c) == COL_INT) { int a = *(int *)p, b = *(int *)q; return a < b ? -1 : a > b; }
    return strcmp((char *)p, (char *)q);
}

/* The statement is parsed up to FROM <a>; the rest starts at [INNER] JOIN. */
static int select_join(table_t *A, const ref_t *refs, int nrefs, int star, int agg, const char *aggname, const ref_t *aggref, int has_aggcol) {
    accept_kw("INNER");
    char bn[DB_NAME_LEN];
    if (expect_kw("JOIN") || ident(bn)) return -1;
    table_t *B = tbl_open(bn);
    if (!B) ERR("no such table '%s'", bn);
    if (B == A) ERR("joining a table with itself is not supported");
    tbl_pin(B);
    ref_t l, r; int ls, rs;
    if (expect_kw("ON") || parse_ref(&l) || expect_sym('=') || parse_ref(&r)) return -1;
    int lc = resolve(A, B, &l, &ls); if (lc < 0) return -1;
    int rc = resolve(A, B, &r, &rs); if (rc < 0) return -1;
    if (ls == rs) ERR("ON must compare a column of one table with a column of the other");
    int ac = ls == 0 ? lc : rc, bc = ls == 0 ? rc : lc;
    if (col_type(A, ac) != col_type(B, bc)) ERR("ON compares an INT column with a TEXT column");

    int oside[JOIN_MAX_OUT], ocol[JOIN_MAX_OUT], nout = 0;
    int aside = 0, acol = -1;
    if (star) {
        for (uint32_t i = 0; i < A->hdr.ncols; i++) { oside[nout] = 0; ocol[nout++] = i; }
        for (uint32_t i = 0; i < B->hdr.ncols; i++) { oside[nout] = 1; ocol[nout++] = i; }
    } else if (!agg) {
        for (int i = 0; i < nrefs; i++) if ((ocol[nout] = resolve(A, B, &refs[i], &oside[nout])) < 0) return -1; else nout++;
    } else if (has_aggcol) {
        if ((acol = resolve(A, B, aggref, &aside)) < 0) return -1;
        if (col_type(aside ? B : A, acol) != COL_INT && strcmp(aggname, "COUNT")) ERR("%s needs an INT column", aggname);
    }
    if (parse_where(A, B)) return -1;
    int oby = -1, obs = 0, desc = 0, limit = -1;
    if (accept_kw("ORDER")) {
        ref_t o;
        if (expect_kw("BY") || parse_ref(&o)) return -1;
        if ((oby = resolve(A, B, &o, &obs)) < 0) return -1;
        if (accept_kw("DESC")) desc = 1; else accept_kw("ASC");
    }
    if (accept_kw("LIMIT")) { token_t *v = next(); if (v->type != TK_NUMBER) ERR("LIMIT needs a number"); limit = v->num; }

    /* collect the matching pairs: every row of A, matched with the rows of B that have the same key */
    pair_t *pr = kmalloc(JOIN_MAX_ROWS * sizeof(pair_t));
    if (!pr) ERR("out of memory");
    uint32_t m = 0, offb = col_offset(B, bc), sz = col_size(A, ac);
    int via_index = bc == tbl_pk_col(B), used_index = 0;
    for (uint32_t sa = 0; sa < A->hdr.nslots; sa++) {
        uint8_t *ra = tbl_row(A, sa);
        if (!ra[0]) continue;
        const uint8_t *key = ra + col_offset(A, ac);
        uint32_t sb = 0, from = 0, to = B->hdr.nslots;
        if (via_index) {
            int q = idx_lookup(B, key, &sb);
            if (q >= 0) { used_index = 1; if (q) { from = sb; to = sb + 1; } else { from = to = 0; } }
        }
        for (uint32_t s = from; s < to; s++) {
            uint8_t *rb = tbl_row(B, s);
            if (!rb[0] || memcmp(rb + offb, key, sz)) continue;
            if (!conds_match(A, ra, B, rb)) continue;
            if (m >= JOIN_MAX_ROWS) { kfree(pr); ERR("JOIN result is too large (max %d rows) - narrow it with WHERE", JOIN_MAX_ROWS); }
            pr[m].a = sa; pr[m].b = s; m++;
        }
    }

    if (agg) {
        int count = 0, sum = 0, mn = 0, mx = 0;
        for (uint32_t i = 0; i < m; i++) {
            count++;
            if (acol >= 0 && col_type(aside ? B : A, acol) == COL_INT) {
                uint8_t *rw = aside ? tbl_row(B, pr[i].b) : tbl_row(A, pr[i].a);
                int v = *(int *)(rw + col_offset(aside ? B : A, acol));
                sum += v; if (i == 0 || v < mn) mn = v; if (i == 0 || v > mx) mx = v;
            }
        }
        int res = !strcmp(aggname, "COUNT") ? count : !strcmp(aggname, "SUM") ? sum :
                  !strcmp(aggname, "AVG") ? (count ? sum / count : 0) : !strcmp(aggname, "MIN") ? mn : mx;
        kprintf("%s = %d\n", aggname, res);
        kfree(pr);
        return 0;
    }
    if (oby >= 0) {                                      /* stable insertion sort */
        table_t *ot = obs ? B : A;
        for (uint32_t i = 1; i < m; i++) {
            pair_t k = pr[i]; int j = (int)i - 1;
            uint8_t *kr = obs ? tbl_row(B, k.b) : tbl_row(A, k.a);
            while (j >= 0) {
                uint8_t *jr = obs ? tbl_row(B, pr[j].b) : tbl_row(A, pr[j].a);
                int c = cmp_cells(ot, jr, kr, oby);
                if (desc ? c >= 0 : c <= 0) break;
                pr[j + 1] = pr[j]; j--;
            }
            pr[j + 1] = k;
        }
    }
    if (limit >= 0 && (uint32_t)limit < m) m = limit;

    char hdr[JOIN_MAX_OUT][2 * DB_NAME_LEN + 2], cell[40]; int w[JOIN_MAX_OUT];
    for (int i = 0; i < nout; i++) {
        table_t *ct = oside[i] ? B : A, *ot = oside[i] ? A : B;
        const char *cn = ct->hdr.cols[ocol[i]].name;
        if (col_index(ot, cn) >= 0) ksnprintf(hdr[i], sizeof hdr[i], "%s.%s", ct->name, cn); else ksnprintf(hdr[i], sizeof hdr[i], "%s", cn);
        w[i] = strlen(hdr[i]);
    }
    for (uint32_t k = 0; k < m; k++)
        for (int i = 0; i < nout; i++) {
            table_t *ct = oside[i] ? B : A;
            cell_text(ct, oside[i] ? tbl_row(B, pr[k].b) : tbl_row(A, pr[k].a), ocol[i], cell);
            int len = strlen(cell); if (len > w[i]) w[i] = len;
        }
    print_line(w, nout);
    console_putc('|');
    uint8_t old = vga_get_color(); vga_set_color(VGA_YELLOW, old >> 4);
    for (int i = 0; i < nout; i++) kprintf(" %-*s |", w[i], hdr[i]);
    vga_set_color(old & 0x0F, old >> 4);
    console_putc('\n');
    print_line(w, nout);
    for (uint32_t k = 0; k < m; k++) {
        console_putc('|');
        for (int i = 0; i < nout; i++) {
            table_t *ct = oside[i] ? B : A;
            cell_text(ct, oside[i] ? tbl_row(B, pr[k].b) : tbl_row(A, pr[k].a), ocol[i], cell);
            if (col_type(ct, ocol[i]) == COL_INT) kprintf(" %*s |", w[i], cell); else kprintf(" %-*s |", w[i], cell);
        }
        console_putc('\n');
    }
    print_line(w, nout);
    kprintf("%u row(s)  [join]%s%s\n", m, used_index ? "  [index]" : "", db_in_txn ? "  [in transaction]" : "");
    kfree(pr);
    return 0;
}

static int st_select(void) {
    int sel[DB_MAX_COLS], nsel = 0, star = 0, agg = 0, aggcol = -1;
    char aggname[8] = {0};
    ref_t refs[JOIN_MAX_OUT]; int nrefs = 0; ref_t aggref; memset(&aggref, 0, sizeof aggref);
    if (accept_sym('*')) star = 1;
    else if (is_kw("COUNT") || is_kw("SUM") || is_kw("AVG") || is_kw("MIN") || is_kw("MAX")) {
        strncpy(aggname, next()->text, 7); for (int i = 0; aggname[i]; i++) aggname[i] = toupper(aggname[i]);
        agg = 1;
        if (expect_sym('(')) return -1;
        if (accept_sym('*')) { if (strcmp(aggname, "COUNT")) ERR("%s(*) is not valid", aggname); }
        else if (parse_ref(&aggref)) return -1; else aggcol = 0;
        if (expect_sym(')')) return -1;
    } else {
        do { if (nrefs >= JOIN_MAX_OUT || parse_ref(&refs[nrefs])) return -1; nrefs++; } while (accept_sym(','));
    }
    char name[DB_NAME_LEN];
    if (expect_kw("FROM") || ident(name)) return -1;
    table_t *t = tbl_open(name);
    if (!t) ERR("no such table '%s'", name);
    tbl_pin(t);
    if (is_kw("JOIN") || is_kw("INNER")) return select_join(t, refs, nrefs, star, agg, aggname, &aggref, aggcol == 0);
    nsel = nrefs;
    if (nsel > DB_MAX_COLS) ERR("too many columns (max %d)", DB_MAX_COLS);
    if (star) { nsel = t->hdr.ncols; for (int i = 0; i < nsel; i++) sel[i] = i; }
    else if (!agg) for (int i = 0; i < nsel; i++) { int sd; if ((sel[i] = resolve(t, 0, &refs[i], &sd)) < 0) return -1; }
    if (agg && aggcol == 0) {
        int sd;
        if ((aggcol = resolve(t, 0, &aggref, &sd)) < 0) return -1;
        if (col_type(t, aggcol) != COL_INT && strcmp(aggname, "COUNT")) ERR("%s needs an INT column", aggname);
    }
    if (parse_where(t, 0)) return -1;
    int order = -1, desc = 0, limit = -1;
    if (accept_kw("ORDER")) {
        ref_t o; int sd;
        if (expect_kw("BY") || parse_ref(&o)) return -1;
        if ((order = resolve(t, 0, &o, &sd)) < 0) return -1;
        if (accept_kw("DESC")) desc = 1; else accept_kw("ASC");
    }
    if (accept_kw("LIMIT")) { token_t *v = next(); if (v->type != TK_NUMBER) ERR("LIMIT needs a number"); limit = v->num; }

    /* collect matching rows */
    uint32_t *idx = kmalloc((t->hdr.nslots + 1) * sizeof(uint32_t));
    if (!idx) ERR("out of memory");
    uint32_t m = 0, lo, hi;
    scan_range(t, &lo, &hi);
    int used_index = idx_used;
    for (uint32_t s = lo; s < hi; s++) if (row_matches(t, tbl_row(t, s))) idx[m++] = s;

    if (agg) {
        int count = 0, sum = 0, mn = 0, mx = 0;
        for (uint32_t i = 0; i < m; i++) {
            count++;
            if (aggcol >= 0 && col_type(t, aggcol) == COL_INT) {
                int v = *(int *)(tbl_row(t, idx[i]) + col_offset(t, aggcol));
                sum += v; if (i == 0 || v < mn) mn = v; if (i == 0 || v > mx) mx = v;
            }
        }
        int r = !strcmp(aggname, "COUNT") ? count : !strcmp(aggname, "SUM") ? sum :
                !strcmp(aggname, "AVG") ? (count ? sum / count : 0) : !strcmp(aggname, "MIN") ? mn : mx;
        kprintf("%s = %d\n", aggname, r);
        kfree(idx);
        return 0;
    }
    if (order >= 0) {                                   /* insertion sort */
        for (uint32_t i = 1; i < m; i++) {
            uint32_t k = idx[i]; int j = i - 1;
            while (j >= 0) {
                uint8_t *a = tbl_row(t, idx[j]), *b = tbl_row(t, k);
                uint8_t *pb = b + col_offset(t, order);
                int c = cmp_val(t, a, order, *(int *)pb, (char *)pb);
                if (desc ? c >= 0 : c <= 0) break;
                idx[j + 1] = idx[j]; j--;
            }
            idx[j + 1] = k;
        }
    }
    if (limit >= 0 && (uint32_t)limit < m) m = limit;

    int w[DB_MAX_COLS]; char cell[40];
    for (int i = 0; i < nsel; i++) w[i] = strlen(t->hdr.cols[sel[i]].name);
    for (uint32_t r = 0; r < m; r++)
        for (int i = 0; i < nsel; i++) { cell_text(t, tbl_row(t, idx[r]), sel[i], cell); int l = strlen(cell); if (l > w[i]) w[i] = l; }
    print_line(w, nsel);
    console_putc('|');
    uint8_t old = vga_get_color(); vga_set_color(VGA_YELLOW, old >> 4);
    for (int i = 0; i < nsel; i++) kprintf(" %-*s |", w[i], t->hdr.cols[sel[i]].name);
    vga_set_color(old & 0x0F, old >> 4);
    console_putc('\n');
    print_line(w, nsel);
    for (uint32_t r = 0; r < m; r++) {
        console_putc('|');
        for (int i = 0; i < nsel; i++) {
            cell_text(t, tbl_row(t, idx[r]), sel[i], cell);
            if (col_type(t, sel[i]) == COL_INT) kprintf(" %*s |", w[i], cell); else kprintf(" %-*s |", w[i], cell);
        }
        console_putc('\n');
    }
    print_line(w, nsel);
    kprintf("%u row(s)%s%s\n", m, used_index ? "  [index]" : "", db_in_txn ? "  [in transaction]" : "");
    kfree(idx);
    return 0;
}

static int st_update(void) {
    char name[DB_NAME_LEN];
    if (ident(name)) return -1;
    table_t *t = tbl_open(name);
    if (!t) ERR("no such table '%s'", name);
    tbl_pin(t);
    if (expect_kw("SET")) return -1;
    int scol[DB_MAX_COLS], ns = 0; token_t sval[DB_MAX_COLS];
    do {
        char cn[DB_NAME_LEN];
        if (ns >= DB_MAX_COLS || ident(cn)) return -1;
        if ((scol[ns] = col_index(t, cn)) < 0) ERR("no column '%s'", cn);
        if (expect_sym('=')) return -1;
        sval[ns] = *next();
        if (col_type(t, scol[ns]) == COL_INT ? sval[ns].type != TK_NUMBER : sval[ns].type != TK_STRING) ERR("wrong value type for '%s'", cn);
        ns++;
    } while (accept_sym(','));
    if (parse_where(t, 0)) return -1;

    /* Pass 1 - check: nothing is modified until every rule holds. */
    uint32_t matches = 0, lo, hi; uint8_t *only = 0;
    scan_range(t, &lo, &hi);
    for (uint32_t s = lo; s < hi; s++)
        if (row_matches(t, tbl_row(t, s))) { matches++; only = tbl_row(t, s); }
    uint8_t nv[DB_MAX_COLS][DB_TEXT_LEN];            /* the new values, in column storage form */
    for (int i = 0; i < ns; i++) {
        memset(nv[i], 0, DB_TEXT_LEN);
        if (col_type(t, scol[i]) == COL_INT) *(int *)nv[i] = sval[i].num;
        else strncpy((char *)nv[i], sval[i].text, DB_TEXT_LEN - 1);
    }
    for (int i = 0; i < ns && matches; i++) {
        int ty = t->hdr.cols[scol[i]].type;
        if (ty & (COL_PK | COL_UQ)) {
            if (matches > 1)
                ERR("UPDATE would give %u rows the same %s '%s'", matches, (ty & COL_PK) ? "PRIMARY KEY" : "UNIQUE value", t->hdr.cols[scol[i]].name);
            if (pk_conflict(t, only, scol[i], nv[i]))
                ERR("duplicate %s for '%s'", (ty & COL_PK) ? "PRIMARY KEY" : "UNIQUE value", t->hdr.cols[scol[i]].name);
        }
        for (uint32_t f = 0; f < t->hdr.nfk; f++)             /* child side: the new value must exist in the parent */
            if (t->hdr.fks[f].col == scol[i] && fk_check_val(t, &t->hdr.fks[f], nv[i])) return -1;
    }
    if (matches) {                                       /* parent side (RESTRICT): a referenced value may not change */
        int refd = -2;
        for (int i = 0; i < ns; i++) {
            if (!(t->hdr.cols[scol[i]].type & (COL_PK | COL_UQ))) continue;
            if (refd == -2) refd = is_referenced(t, -1, 0);
            if (refd < 0) ERR("cannot check references to '%s' (a table is unreadable)", t->name);
            if (!refd) break;
            uint32_t off = col_offset(t, scol[i]), sz = col_size(t, scol[i]);
            for (uint32_t s = lo; s < hi; s++) {
                uint8_t *r = tbl_row(t, s);
                if (!row_matches(t, r) || memcmp(r + off, nv[i], sz) == 0) continue;
                int rr = is_referenced(t, scol[i], r + off);
                if (rr < 0) ERR("cannot check references to '%s' (a table is unreadable)", t->name);
                if (rr) ERR("cannot change '%s': this value is referenced by another table (RESTRICT)", t->hdr.cols[scol[i]].name);
            }
        }
    }

    /* Pass 2 - apply. */
    int n = 0, pkcol = tbl_pk_col(t), pkset = 0;
    for (int i = 0; i < ns; i++) if (scol[i] == pkcol) pkset = 1;
    for (uint32_t s = lo; s < hi; s++) {
        uint8_t *r = tbl_row(t, s);
        if (!row_matches(t, r)) continue;
        if (pkset) idx_del(t, s);                /* old key leaves the index before the row changes */
        for (int i = 0; i < ns; i++) {
            uint8_t *p = r + col_offset(t, scol[i]);
            if (col_type(t, scol[i]) == COL_INT) *(int *)p = sval[i].num;
            else { memset(p, 0, DB_TEXT_LEN); strncpy((char *)p, sval[i].text, DB_TEXT_LEN - 1); }
        }
        if (pkset) idx_add(t, s);
        n++;
    }
    if (n && done_write(t)) return -1;
    kprintf("%d row(s) updated.\n", n);
    return 0;
}

static int st_delete(void) {
    char name[DB_NAME_LEN];
    if (expect_kw("FROM") || ident(name)) return -1;
    table_t *t = tbl_open(name);
    if (!t) ERR("no such table '%s'", name);
    tbl_pin(t);
    if (parse_where(t, 0)) return -1;
    int n = 0;
    uint32_t lo, hi;
    scan_range(t, &lo, &hi);
    int refd = is_referenced(t, -1, 0);                  /* parent side (RESTRICT): check before deleting anything */
    if (refd < 0) ERR("cannot check references to '%s' (a table is unreadable)", t->name);
    for (uint32_t s = lo; s < hi && refd; s++) {
        uint8_t *r = tbl_row(t, s);
        if (!row_matches(t, r)) continue;
        for (uint32_t c = 0; c < t->hdr.ncols; c++) {
            if (!(t->hdr.cols[c].type & (COL_PK | COL_UQ))) continue;
            int rr = is_referenced(t, (int)c, r + col_offset(t, c));
            if (rr < 0) ERR("cannot check references to '%s' (a table is unreadable)", t->name);
            if (rr) ERR("cannot delete: a row is referenced by another table through '%s' (RESTRICT) - nothing deleted", t->hdr.cols[c].name);
        }
    }
    for (uint32_t s = lo; s < hi; s++) {
        uint8_t *r = tbl_row(t, s);
        if (row_matches(t, r)) { idx_del(t, s); r[0] = 0; t->hdr.nlive--; n++; }
    }
    if (n && done_write(t)) return -1;
    kprintf("%d row(s) deleted.\n", n);
    return 0;
}

static int st_show(void) {
    if (expect_kw("TABLES")) return -1;
    vkfs_entry_t *e = kmalloc(sizeof(vkfs_entry_t) * VKFS_MAX_FILES);
    if (!e) ERR("out of memory");
    int n = vkfs_list(e, VKFS_MAX_FILES), c = 0;
    kprintf("Tables:\n");
    for (int i = 0; i < n; i++)
        if (str_endswith(e[i].name, ".tbl")) {
            char nm[DB_NAME_LEN]; strncpy(nm, e[i].name, DB_NAME_LEN - 1); nm[strlen(e[i].name) - 4] = 0;
            table_t *t = tbl_open(nm);
            kprintf("  %-20s %u rows\n", nm, t ? t->hdr.nlive : 0); c++;
        }
    if (!c) kprintf("  (none) - try: CREATE TABLE students (id INT PRIMARY KEY, name TEXT)\n");
    kfree(e);
    return 0;
}

static int st_describe(void) {
    char name[DB_NAME_LEN];
    if (ident(name)) return -1;
    table_t *t = tbl_open(name);
    if (!t) ERR("no such table '%s'", name);
    kprintf("Table %s  (row size %u bytes, %u rows)\n", t->name, t->hdr.row_size, t->hdr.nlive);
    for (uint32_t i = 0; i < t->hdr.ncols; i++)
        kprintf("  %-20s %-5s %s\n", t->hdr.cols[i].name, col_type(t, i) == COL_INT ? "INT" : "TEXT",
                (t->hdr.cols[i].type & COL_PK) ? "PRIMARY KEY" : (t->hdr.cols[i].type & COL_UQ) ? "UNIQUE" : "");
    for (uint32_t f = 0; f < t->hdr.nfk; f++)
        kprintf("  FOREIGN KEY (%s) REFERENCES %s(%s)\n", t->hdr.cols[t->hdr.fks[f].col].name, t->hdr.fks[f].ref_table, t->hdr.fks[f].ref_col);
    return 0;
}

static int exec_one(void) {
    if (accept_kw("CREATE")) return st_create();
    if (accept_kw("DROP")) return st_drop();
    if (accept_kw("INSERT")) return st_insert();
    if (accept_kw("SELECT")) return st_select();
    if (accept_kw("UPDATE")) return st_update();
    if (accept_kw("DELETE")) return st_delete();
    if (accept_kw("SHOW")) return st_show();
    if (accept_kw("DESCRIBE") || accept_kw("DESC")) return st_describe();
    if (accept_kw("BEGIN")) { if (db_in_txn) ERR("already in a transaction"); db_in_txn = true; kprintf("Transaction started.\n"); return 0; }
    if (accept_kw("COMMIT")) { if (!db_in_txn) ERR("no active transaction"); db_in_txn = false; if (!tbl_commit()) ERR("commit failed"); kprintf("Committed to disk.\n"); return 0; }
    if (accept_kw("ROLLBACK")) { if (!db_in_txn) ERR("no active transaction"); db_in_txn = false; tbl_rollback(); kprintf("Rolled back. Changes discarded.\n"); return 0; }
    ERR("unknown statement '%s'", peek()->text);
}

void db_init(void) {
    db_in_txn = false;
    int n = wal_recover();                        /* finish (or discard) a COMMIT that was cut short */
    if (n > 0) kprintf("[vukangdb] recovery: replayed %d table(s) from an interrupted COMMIT\n", n);
}

int db_exec(const char *sql) {
    if (!vkfs_mounted()) { kprintf("VukangDB: no filesystem mounted (run 'format')\n"); return -1; }
    err[0] = 0;
    int n = lex(sql, tk, MAX_TOKENS, err);
    if (n < 0) goto fail;
    pos = 0;
    while (peek()->type != TK_END) {
        if (accept_sym(';')) continue;
        int rc = exec_one();
        tbl_unpin_all();                           /* pins last for one statement only */
        if (rc < 0) goto fail;
        if (peek()->type != TK_END && !accept_sym(';')) { ksnprintf(err, sizeof err, "unexpected '%s'", peek()->text); goto fail; }
    }
    return 0;
fail: {
        uint8_t old = vga_get_color(); vga_set_color(VGA_LRED, old >> 4);
        kprintf("SQL error: %s\n", err);
        vga_set_color(old & 0x0F, old >> 4);
        return -1;
    }
}

void db_repl(void) {
    char line[256];
    kprintf("VukangDB 0.1 - SQL engine inside VUKANG OS. Type HELP or EXIT.\n");
    for (;;) {
        uint8_t old = vga_get_color(); vga_set_color(VGA_LMAGENTA, old >> 4);
        kprintf(db_in_txn ? "vukangdb*> " : "vukangdb> ");
        vga_set_color(old & 0x0F, old >> 4);
        console_readline(line, sizeof line);
        if (!line[0]) continue;
        if (!strcasecmp(line, "exit") || !strcasecmp(line, "quit") || !strcasecmp(line, ".exit")) break;
        if (!strcasecmp(line, "help")) {
            kprintf("  CREATE TABLE t (id INT PRIMARY KEY, name TEXT)\n"
                    "  INSERT INTO t VALUES (1, 'Asha'), (2, 'Juma')\n"
                    "  SELECT * FROM t WHERE id > 1 ORDER BY name DESC LIMIT 10\n"
                    "  SELECT COUNT(*) FROM t   |  SUM/AVG/MIN/MAX(col)\n"
                    "  UPDATE t SET name = 'Neema' WHERE id = 2\n"
                    "  DELETE FROM t WHERE id = 1     DROP TABLE t\n"
                    "  SHOW TABLES   DESCRIBE t   BEGIN / COMMIT / ROLLBACK\n"
                    "  CREATE TABLE c (id INT PRIMARY KEY, code TEXT UNIQUE, t_id INT, FOREIGN KEY (t_id) REFERENCES t(id))\n"
                    "  SELECT c.id, t.name FROM c INNER JOIN t ON c.t_id = t.id WHERE t.id > 0\n");
            continue;
        }
        db_exec(line);
    }
}
