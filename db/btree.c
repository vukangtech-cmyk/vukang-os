/* B-tree index for VukangDB (see btree.h).
 * Classic B-tree of minimum degree BT_T (insert splits on the way down,
 * delete borrows/merges on the way down), so every operation is one
 * top-to-bottom pass: O(log n) comparisons, no parent pointers.
 *
 * Failure behaviour: bt_insert can run out of memory (it returns -1 and the
 * tree is still valid, just without the new key). bt_remove never allocates,
 * so it cannot fail half way. */
#include "btree.h"
#ifdef BT_HOST                                    /* host-side unit test (scripts/btree_test.c) */
#include <stdlib.h>
int bt_fail_after = -1;                           /* test hook: make the Nth allocation fail */
static void *bt_alloc(unsigned long n) {
    if (bt_fail_after == 0) return 0;
    if (bt_fail_after > 0) bt_fail_after--;
    return calloc(1, n);
}
#define BT_ALLOC(n) bt_alloc(n)
#define BT_FREE(p)  free(p)
#else
#include "mm.h"
#define BT_ALLOC(n) kzalloc(n)
#define BT_FREE(p)  kfree(p)
#endif

static btnode_t *node_new(bool leaf) {
    btnode_t *x = BT_ALLOC(sizeof(btnode_t));
    if (x) x->leaf = leaf;
    return x;
}
static void node_free(btnode_t *x) {
    if (!x) return;
    if (!x->leaf) for (int i = 0; i <= x->n; i++) node_free(x->c[i]);
    BT_FREE(x);
}

btree_t *bt_new(bt_cmp_fn cmp, void *ctx) {
    btree_t *b = BT_ALLOC(sizeof(btree_t));
    if (!b) return 0;
    b->root = node_new(true);
    if (!b->root) { BT_FREE(b); return 0; }
    b->cmp = cmp; b->ctx = ctx;
    return b;
}
void bt_free(btree_t *b) {
    if (!b) return;
    node_free(b->root);
    BT_FREE(b);
}

bool bt_find(btree_t *b, const void *key, uint32_t *slot) {
    btnode_t *x = b->root;
    for (;;) {
        int i = 0;
        while (i < x->n) {
            int c = b->cmp(b->ctx, x->k[i], key);
            if (c < 0) i++;
            else if (c == 0) { if (slot) *slot = x->k[i]; return true; }
            else break;
        }
        if (x->leaf) return false;
        x = x->c[i];
    }
}

/* ---------- insert ---------- */
/* x is not full; its i-th child is full. Splits that child in two. */
static bool split_child(btnode_t *x, int i) {
    btnode_t *y = x->c[i];
    btnode_t *z = node_new(y->leaf);
    if (!z) return false;                         /* nothing has been changed yet */
    z->n = BT_T - 1;
    for (int j = 0; j < BT_T - 1; j++) z->k[j] = y->k[j + BT_T];
    if (!y->leaf) for (int j = 0; j < BT_T; j++) z->c[j] = y->c[j + BT_T];
    y->n = BT_T - 1;
    for (int j = x->n; j >= i + 1; j--) x->c[j + 1] = x->c[j];
    x->c[i + 1] = z;
    for (int j = x->n - 1; j >= i; j--) x->k[j + 1] = x->k[j];
    x->k[i] = y->k[BT_T - 1];
    x->n++;
    return true;
}

int bt_insert(btree_t *b, const void *key, uint32_t slot) {
    if (bt_find(b, key, 0)) return 0;
    btnode_t *x = b->root;
    if (x->n == BT_MAXK) {                        /* grow the tree by one level */
        btnode_t *s = node_new(false);
        if (!s) return -1;
        s->c[0] = x;
        if (!split_child(s, 0)) { BT_FREE(s); return -1; }
        b->root = x = s;
    }
    for (;;) {
        if (x->leaf) {
            int i = x->n;
            while (i > 0 && b->cmp(b->ctx, x->k[i - 1], key) > 0) { x->k[i] = x->k[i - 1]; i--; }
            x->k[i] = slot; x->n++; b->count++;
            return 1;
        }
        int i = 0;
        while (i < x->n && b->cmp(b->ctx, x->k[i], key) < 0) i++;
        if (x->c[i]->n == BT_MAXK) {
            if (!split_child(x, i)) return -1;
            if (b->cmp(b->ctx, x->k[i], key) < 0) i++;
        }
        x = x->c[i];
    }
}

/* ---------- remove ---------- */
enum { M_KEY, M_MAX, M_MIN };

static void borrow_left(btnode_t *x, int i) {     /* child i takes one from child i-1 */
    btnode_t *c = x->c[i], *l = x->c[i - 1];
    for (int j = c->n - 1; j >= 0; j--) c->k[j + 1] = c->k[j];
    if (!c->leaf) for (int j = c->n; j >= 0; j--) c->c[j + 1] = c->c[j];
    c->k[0] = x->k[i - 1];
    if (!c->leaf) c->c[0] = l->c[l->n];
    x->k[i - 1] = l->k[l->n - 1];
    c->n++; l->n--;
}
static void borrow_right(btnode_t *x, int i) {    /* child i takes one from child i+1 */
    btnode_t *c = x->c[i], *r = x->c[i + 1];
    c->k[c->n] = x->k[i];
    if (!c->leaf) c->c[c->n + 1] = r->c[0];
    x->k[i] = r->k[0];
    for (int j = 1; j < r->n; j++) r->k[j - 1] = r->k[j];
    if (!r->leaf) for (int j = 1; j <= r->n; j++) r->c[j - 1] = r->c[j];
    c->n++; r->n--;
}
static void merge(btnode_t *x, int i) {           /* child i + key i + child i+1 -> child i */
    btnode_t *c = x->c[i], *r = x->c[i + 1];
    c->k[BT_T - 1] = x->k[i];
    for (int j = 0; j < r->n; j++) c->k[BT_T + j] = r->k[j];
    if (!c->leaf) for (int j = 0; j <= r->n; j++) c->c[BT_T + j] = r->c[j];
    c->n = (uint16_t)(c->n + r->n + 1);
    for (int j = i + 1; j < x->n; j++) x->k[j - 1] = x->k[j];
    for (int j = i + 2; j <= x->n; j++) x->c[j - 1] = x->c[j];
    x->n--;
    BT_FREE(r);
}
/* make child i hold at least BT_T keys before we go down into it; returns the
 * index of the child to descend into (a merge with the left sibling shifts it) */
static int ensure(btnode_t *x, int i) {
    if (x->c[i]->n >= BT_T) return i;
    if (i > 0 && x->c[i - 1]->n >= BT_T) { borrow_left(x, i); return i; }
    if (i < x->n && x->c[i + 1]->n >= BT_T) { borrow_right(x, i); return i; }
    if (i < x->n) { merge(x, i); return i; }
    merge(x, i - 1);
    return i - 1;
}

static int del(btree_t *b, btnode_t *x, int mode, const void *key, uint32_t *out) {
    int i = 0, found = 0;
    if (mode == M_KEY) {
        while (i < x->n) {
            int c = b->cmp(b->ctx, x->k[i], key);
            if (c < 0) i++;
            else { found = (c == 0); break; }
        }
    } else if (mode == M_MAX) { i = x->leaf ? x->n - 1 : x->n; found = x->leaf; }
    else { i = 0; found = x->leaf; }

    if (x->leaf) {
        if (!found) return 0;
        if (out) *out = x->k[i];
        for (int j = i + 1; j < x->n; j++) x->k[j - 1] = x->k[j];
        x->n--;
        return 1;
    }
    if (mode == M_KEY && found) {                 /* key sits in an inner node */
        uint32_t repl;
        if (x->c[i]->n >= BT_T) {                 /* replace by predecessor */
            del(b, x->c[i], M_MAX, 0, &repl); x->k[i] = repl; return 1;
        }
        if (x->c[i + 1]->n >= BT_T) {             /* replace by successor */
            del(b, x->c[i + 1], M_MIN, 0, &repl); x->k[i] = repl; return 1;
        }
        merge(x, i);                              /* both small: merge, key goes down */
        return del(b, x->c[i], M_KEY, key, out);
    }
    i = ensure(x, i);
    return del(b, x->c[i], mode, key, out);
}

int bt_remove(btree_t *b, const void *key) {
    int r = del(b, b->root, M_KEY, key, 0);
    if (r) b->count--;
    btnode_t *rt = b->root;
    if (rt->n == 0 && !rt->leaf) { b->root = rt->c[0]; BT_FREE(rt); }
    return r;
}

/* ---------- walk / self-check ---------- */
static bool walk(btnode_t *x, bool (*fn)(uint32_t, void *), void *arg) {
    for (int i = 0; i < x->n; i++) {
        if (!x->leaf && !walk(x->c[i], fn, arg)) return false;
        if (!fn(x->k[i], arg)) return false;
    }
    return x->leaf ? true : walk(x->c[x->n], fn, arg);
}
void bt_walk(btree_t *b, bool (*fn)(uint32_t, void *), void *arg) { walk(b->root, fn, arg); }

static bool check(btnode_t *x, bool root, int depth, int *leafdepth) {
    if (x->n > BT_MAXK) return false;
    if (!root && x->n < BT_T - 1) return false;
    if (root && !x->leaf && x->n < 1) return false;
    if (x->leaf) {
        if (*leafdepth < 0) *leafdepth = depth;
        return *leafdepth == depth;
    }
    for (int i = 0; i <= x->n; i++)
        if (!x->c[i] || !check(x->c[i], false, depth + 1, leafdepth)) return false;
    return true;
}
static bool count_cb(uint32_t s, void *arg) { (void)s; (*(uint32_t *)arg)++; return true; }
bool bt_check(btree_t *b) {
    int ld = -1;
    if (!check(b->root, true, 0, &ld)) return false;
    uint32_t n = 0;
    bt_walk(b, count_cb, &n);
    return n == b->count;
}
