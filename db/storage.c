/* VukangDB - storage engine
 * Each table is one VKFS file "<name>.tbl": a 512-byte header (schema)
 * followed by fixed-size row slots. Tables are cached in memory (a small
 * buffer pool); changes are written back on COMMIT (or immediately in
 * auto-commit mode). ROLLBACK simply throws away dirty cached tables. */
#include "db_internal.h"
#include "fs.h"
#include "mm.h"
#include "string.h"
#include "console.h"

static table_t cache[DB_MAX_TABLES];
bool db_in_txn;

static void fname(char *out, const char *name) { ksnprintf(out, 40, "%s.tbl", name); }
static void lower(char *d, const char *s) { int i = 0; for (; s[i] && i < DB_NAME_LEN - 1; i++) d[i] = tolower(s[i]); d[i] = 0; }

int col_type(table_t *t, int c) { return t->hdr.cols[c].type & COL_TYPE_MASK; }
uint32_t col_offset(table_t *t, int c) {
    uint32_t off = 1;
    for (int i = 0; i < c; i++) off += col_type(t, i) == COL_INT ? 4 : DB_TEXT_LEN;
    return off;
}
int col_index(table_t *t, const char *name) {
    for (uint32_t i = 0; i < t->hdr.ncols; i++) if (strcasecmp(t->hdr.cols[i].name, name) == 0) return i;
    return -1;
}
uint8_t *tbl_row(table_t *t, uint32_t slot) { return t->rows + slot * t->hdr.row_size; }

static bool grow(table_t *t, uint32_t need) {
    if (need <= t->capacity) return true;
    uint32_t cap = t->capacity ? t->capacity * 2 : 16;
    while (cap < need) cap *= 2;
    uint8_t *r = kzalloc(cap * t->hdr.row_size);
    if (!r) return false;
    if (t->rows) { memcpy(r, t->rows, t->hdr.nslots * t->hdr.row_size); kfree(t->rows); }
    t->rows = r; t->capacity = cap;
    return true;
}
uint8_t *tbl_new_row(table_t *t) {
    for (uint32_t s = 0; s < t->hdr.nslots; s++)          /* reuse deleted slot */
        if (!tbl_row(t, s)[0]) { t->hdr.nlive++; return tbl_row(t, s); }
    if (!grow(t, t->hdr.nslots + 1)) return 0;
    uint8_t *r = tbl_row(t, t->hdr.nslots++);
    memset(r, 0, t->hdr.row_size);
    t->hdr.nlive++;
    return r;
}

/* ---------- primary-key index ----------
 * The B-tree maps key -> slot. It is only a cache of what the rows say, so
 * any doubt (out of memory, duplicate keys found in loaded data, slots
 * renumbered by a commit) simply drops it; the engine then scans the rows
 * as before and the index is rebuilt on the next lookup. */
int tbl_pk_col(table_t *t) {
    for (uint32_t c = 0; c < t->hdr.ncols; c++) if (t->hdr.cols[c].type & COL_PK) return (int)c;
    return -1;
}
static int pk_cmp(void *ctx, uint32_t slot, const void *key) {
    table_t *t = ctx;
    int c = tbl_pk_col(t);
    const uint8_t *p = tbl_row(t, slot) + col_offset(t, c);
    if (col_type(t, c) == COL_INT) { int a = *(const int *)p, b = *(const int *)key; return a < b ? -1 : a > b; }
    return memcmp(p, key, DB_TEXT_LEN);
}
void idx_drop(table_t *t) {
    if (t->pk_idx) bt_free(t->pk_idx);
    t->pk_idx = 0; t->pk_state = IDX_UNBUILT;
}
static void idx_off(table_t *t) { idx_drop(t); t->pk_state = IDX_OFF; }
static btree_t *idx_get(table_t *t) {
    if (t->pk_state == IDX_READY) return t->pk_idx;
    if (t->pk_state == IDX_OFF) return 0;
    int c = tbl_pk_col(t);
    if (c < 0) { t->pk_state = IDX_OFF; return 0; }
    btree_t *b = bt_new(pk_cmp, t);
    if (!b) { t->pk_state = IDX_OFF; return 0; }
    uint32_t off = col_offset(t, c);
    for (uint32_t s = 0; s < t->hdr.nslots; s++) {
        uint8_t *r = tbl_row(t, s);
        if (!r[0]) continue;
        if (bt_insert(b, r + off, s) != 1) { bt_free(b); t->pk_state = IDX_OFF; return 0; }   /* duplicate key on disk, or no memory */
    }
    t->pk_idx = b; t->pk_state = IDX_READY;
    return b;
}
int idx_lookup(table_t *t, const void *key, uint32_t *slot) {
    btree_t *b = idx_get(t);
    if (!b) return -1;
    return bt_find(b, key, slot) ? 1 : 0;
}
void idx_add(table_t *t, uint32_t slot) {
    if (t->pk_state != IDX_READY) return;
    if (bt_insert(t->pk_idx, tbl_row(t, slot) + col_offset(t, tbl_pk_col(t)), slot) != 1) idx_off(t);
}
void idx_del(table_t *t, uint32_t slot) {
    if (t->pk_state != IDX_READY) return;
    if (!bt_remove(t->pk_idx, tbl_row(t, slot) + col_offset(t, tbl_pk_col(t)))) idx_off(t);
}

static table_t *slot_for(const char *name) {
    for (int i = 0; i < DB_MAX_TABLES; i++) if (cache[i].used && strcmp(cache[i].name, name) == 0) return &cache[i];
    for (int i = 0; i < DB_MAX_TABLES; i++) if (!cache[i].used) return &cache[i];
    for (int i = 0; i < DB_MAX_TABLES; i++)                /* evict a clean table */
        if (!cache[i].dirty && !cache[i].pin) { idx_drop(&cache[i]); kfree(cache[i].rows); memset(&cache[i], 0, sizeof cache[i]); return &cache[i]; }
    return 0;
}

table_t *tbl_open(const char *raw) {
    char name[DB_NAME_LEN], fn[40]; lower(name, raw);
    table_t *t = slot_for(name);
    if (!t) return 0;
    if (t->used) return t;
    fname(fn, name);
    int sz = vkfs_size(fn);
    if (sz < (int)sizeof(table_hdr_t)) return 0;
    uint8_t *buf = kmalloc(sz);
    if (!buf) return 0;
    vkfs_read(fn, buf, sz);
    memset(t, 0, sizeof *t);
    memcpy(&t->hdr, buf, sizeof t->hdr);
    /* validate the schema read from disk before using any of it */
    bool ok = t->hdr.magic == DB_MAGIC && t->hdr.ncols >= 1 && t->hdr.ncols <= DB_MAX_COLS;
    for (uint32_t c = 0; ok && c < t->hdr.ncols; c++) {
        t->hdr.cols[c].name[DB_NAME_LEN - 1] = 0;
        int ty = t->hdr.cols[c].type & COL_TYPE_MASK;
        ok = t->hdr.cols[c].name[0] && (ty == COL_INT || ty == COL_TEXT);
    }
    if (ok && t->hdr.nfk > DB_MAX_FKS) ok = false;
    for (uint32_t f = 0; ok && f < t->hdr.nfk; f++) {
        fk_t *k = &t->hdr.fks[f];
        k->ref_table[DB_NAME_LEN - 1] = 0; k->ref_col[DB_NAME_LEN - 1] = 0;
        ok = k->col < t->hdr.ncols && k->ref_table[0] && k->ref_col[0];
    }
    if (!ok || t->hdr.row_size != col_offset(t, t->hdr.ncols)) {
        kfree(buf); memset(t, 0, sizeof *t);
        kprintf("[vukangdb] table '%s' is corrupted - refusing to load\n", name);
        return 0;
    }
    strcpy(t->name, name);
    uint32_t fit = (sz - sizeof(table_hdr_t)) / t->hdr.row_size;
    if (t->hdr.nslots > fit) t->hdr.nslots = fit;
    if (!grow(t, t->hdr.nslots ? t->hdr.nslots : 1)) { kfree(buf); return 0; }
    memcpy(t->rows, buf + sizeof(table_hdr_t), t->hdr.nslots * t->hdr.row_size);
    kfree(buf);
    t->hdr.nlive = 0;                                   /* recount + terminate every TEXT field */
    for (uint32_t s = 0; s < t->hdr.nslots; s++) {
        uint8_t *r = tbl_row(t, s);
        if (r[0] != 1) { r[0] = 0; continue; }
        t->hdr.nlive++;
        for (uint32_t c = 0; c < t->hdr.ncols; c++)
            if (col_type(t, c) == COL_TEXT) {            /* NUL-terminate and zero the tail, so equal text is equal bytes */
                char *tx = (char *)r + col_offset(t, c);
                tx[DB_TEXT_LEN - 1] = 0;
                for (uint32_t k = strlen(tx) + 1; k < DB_TEXT_LEN; k++) tx[k] = 0;
            }
    }
    t->used = true; t->on_disk = true;
    return t;
}

table_t *tbl_create(const char *raw, column_t *cols, int ncols) {
    char name[DB_NAME_LEN]; lower(name, raw);
    table_t *t = slot_for(name);
    if (!t || t->used) return 0;
    memset(t, 0, sizeof *t);
    strcpy(t->name, name);
    t->hdr.magic = DB_MAGIC; t->hdr.version = 1; t->hdr.ncols = ncols;
    memcpy(t->hdr.cols, cols, ncols * sizeof(column_t));
    t->hdr.row_size = col_offset(t, ncols);
    if (!grow(t, 16)) { memset(t, 0, sizeof *t); return 0; }
    t->used = true; t->dirty = true;
    return t;
}

/* Build the on-disk image of a table (live rows only) in a separate buffer.
 * RAM is NOT touched: it may adopt the compacted layout only after the
 * commit succeeded (tbl_adopt), so a failure never leaves RAM describing a
 * layout that is not on disk. Caller frees *img. */
static bool tbl_image(table_t *t, uint8_t **img, uint32_t *sz, uint32_t *live_out) {
    uint32_t live = 0;
    for (uint32_t s = 0; s < t->hdr.nslots; s++) if (tbl_row(t, s)[0]) live++;
    uint32_t size = sizeof(table_hdr_t) + live * t->hdr.row_size;
    uint8_t *buf = kmalloc(size);
    if (!buf) return false;
    uint32_t w = 0;
    for (uint32_t s = 0; s < t->hdr.nslots; s++)
        if (tbl_row(t, s)[0]) { memcpy(buf + sizeof(table_hdr_t) + w * t->hdr.row_size, tbl_row(t, s), t->hdr.row_size); w++; }
    table_hdr_t h = t->hdr;
    h.nslots = live; h.nlive = live;
    memcpy(buf, &h, sizeof h);
    *img = buf; *sz = size; *live_out = live;
    return true;
}

/* RAM takes over the compacted layout that is now (or will be) on disk. */
static void tbl_adopt(table_t *t, const uint8_t *img, uint32_t live, bool applied) {
    bool renumbered = t->hdr.nslots != live;     /* dead slots squeezed out: row numbers change */
    memcpy(t->rows, img + sizeof(table_hdr_t), live * t->hdr.row_size);
    t->hdr.nslots = live; t->hdr.nlive = live;
    if (renumbered) idx_drop(t);    /* the index is rebuilt on its next use */
    t->on_disk = true;
    t->dirty = !applied;            /* WAL_PENDING: still has to reach the table file */
}

/* Write one table through the write-ahead log (crash-safe). */
bool tbl_flush(table_t *t) {
    uint8_t *img; uint32_t sz, live;
    if (!tbl_image(t, &img, &sz, &live)) return false;
    wal_item_t it; memset(&it, 0, sizeof it);
    fname(it.name, t->name); it.data = img; it.len = sz;
    wal_result_t r = wal_commit(&it, 1);
    if (r != WAL_FAILED) tbl_adopt(t, img, live, r == WAL_OK);
    kfree(img);
    return r != WAL_FAILED;
}

/* Throw away the cached copy of a table; the next tbl_open() reloads it from
 * disk, so memory can never disagree with what is actually stored. */
void tbl_discard(table_t *t) {
    if (!t || !t->used) return;
    idx_drop(t);
    kfree(t->rows);
    memset(t, 0, sizeof *t);
}

bool tbl_drop(const char *raw) {
    char name[DB_NAME_LEN], fn[40]; lower(name, raw);
    for (int i = 0; i < DB_MAX_TABLES; i++)
        if (cache[i].used && strcmp(cache[i].name, name) == 0) { idx_drop(&cache[i]); kfree(cache[i].rows); memset(&cache[i], 0, sizeof cache[i]); }
    fname(fn, name);
    return vkfs_delete(fn);
}

/* COMMIT: every dirty table goes into ONE log record, so either all the
 * tables change or none does - even if the power fails in the middle. */
bool tbl_commit(void) {
    wal_item_t items[DB_MAX_TABLES]; uint8_t *imgs[DB_MAX_TABLES];
    uint32_t lives[DB_MAX_TABLES]; table_t *ts[DB_MAX_TABLES];
    int n = 0; bool ok = true;
    memset(items, 0, sizeof items);
    for (int i = 0; i < DB_MAX_TABLES && ok; i++) {
        if (!cache[i].used || !cache[i].dirty) continue;
        uint32_t sz;
        if (!tbl_image(&cache[i], &imgs[n], &sz, &lives[n])) { ok = false; break; }
        fname(items[n].name, cache[i].name); items[n].data = imgs[n]; items[n].len = sz;
        ts[n++] = &cache[i];
    }
    wal_result_t r = ok ? wal_commit(items, n) : WAL_FAILED;
    for (int k = 0; k < n; k++) {
        if (r != WAL_FAILED) tbl_adopt(ts[k], imgs[k], lives[k], r == WAL_OK);
        kfree(imgs[k]);
    }
    if (r == WAL_FAILED) { tbl_rollback(); return false; }    /* nothing was committed: back to the disk state */
    return true;
}

void tbl_rollback(void) {
    for (int i = 0; i < DB_MAX_TABLES; i++)
        if (cache[i].used && cache[i].dirty) tbl_discard(&cache[i]);
}

/* ---------- statement-scoped pinning and table listing (v0.3.2) ---------- */
void tbl_pin(table_t *t) { if (t) t->pin = true; }
void tbl_unpin_all(void) { for (int i = 0; i < DB_MAX_TABLES; i++) cache[i].pin = false; }

/* Names of all tables: the .tbl files on disk plus tables that exist only in
 * the cache (CREATE TABLE inside an open transaction). */
int tbl_names(char (*out)[DB_NAME_LEN], int max) {
    int n = 0;
    vkfs_entry_t *e = kmalloc(sizeof(vkfs_entry_t) * VKFS_MAX_FILES);
    if (e) {
        int cnt = vkfs_list(e, VKFS_MAX_FILES);
        for (int i = 0; i < cnt && n < max; i++)
            if (str_endswith(e[i].name, ".tbl")) {
                int l = strlen(e[i].name) - 4;
                if (l <= 0 || l >= DB_NAME_LEN) continue;
                memcpy(out[n], e[i].name, l); out[n][l] = 0; n++;
            }
        kfree(e);
    }
    for (int i = 0; i < DB_MAX_TABLES && n < max; i++) {
        if (!cache[i].used) continue;
        bool seen = false;
        for (int k = 0; k < n; k++) if (!strcmp(out[k], cache[i].name)) seen = true;
        if (!seen) { strcpy(out[n], cache[i].name); n++; }
    }
    return n;
}
