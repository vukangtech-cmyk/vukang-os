/* B-tree index (RAM only) for VukangDB.
 *
 * The tree stores row SLOT numbers, not keys. A comparison callback reads the
 * key of a stored slot straight from the table, so the index can never hold a
 * stale copy of a key. The index is derived data: it is rebuilt from the rows
 * whenever a table is loaded, so it needs no disk format and no recovery. */
#ifndef VK_BTREE_H
#define VK_BTREE_H
#include <stdint.h>
#include <stdbool.h>

#define BT_T    4                    /* minimum degree: 3..7 keys per node */
#define BT_MAXK (2 * BT_T - 1)

/* sign of (key stored at `slot`) - (key) */
typedef int (*bt_cmp_fn)(void *ctx, uint32_t slot, const void *key);

typedef struct btnode {
    uint16_t n;
    uint8_t  leaf;
    uint32_t k[BT_MAXK];
    struct btnode *c[2 * BT_T];
} btnode_t;

typedef struct { btnode_t *root; uint32_t count; bt_cmp_fn cmp; void *ctx; } btree_t;

btree_t *bt_new(bt_cmp_fn cmp, void *ctx);
void     bt_free(btree_t *b);
bool     bt_find(btree_t *b, const void *key, uint32_t *slot);
/* 1 = inserted, 0 = key already present, -1 = out of memory (tree unchanged in content) */
int      bt_insert(btree_t *b, const void *key, uint32_t slot);
/* 1 = removed, 0 = not found. Never allocates, so it cannot fail half way. */
int      bt_remove(btree_t *b, const void *key);
/* in-order walk; stops early if fn returns false */
void     bt_walk(btree_t *b, bool (*fn)(uint32_t slot, void *arg), void *arg);
/* structural self-check (node sizes, child counts, equal leaf depth): true if sound */
bool     bt_check(btree_t *b);

#endif
