/* Host-side test of the VukangDB B-tree (db/btree.c), no kernel needed:
 *   make test-btree     (gcc -fsanitize=address,undefined)
 * Random inserts / removes / lookups are checked against a plain array
 * model; the tree's structure is verified after every batch; memory
 * failures are injected to prove that a failed insert leaves a valid tree. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../db/btree.h"

extern int bt_fail_after;
static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

static int *keyof;                     /* slot -> key, like a table column */
static int cmp(void *ctx, uint32_t slot, const void *key) {
    (void)ctx; int a = keyof[slot], b = *(const int *)key; return a < b ? -1 : a > b;
}
static int expect_next, walk_ok;
static const int *model;               /* key -> 1 if present */
static int domain;
static bool walk_cb(uint32_t slot, void *arg) {
    (void)arg; int k = keyof[slot];
    while (expect_next < domain && !model[expect_next]) expect_next++;
    if (expect_next != k) walk_ok = 0;
    expect_next++;
    return true;
}

/* one randomized run: D distinct keys, `ops` operations */
static void run(int D, int ops, unsigned seed, int pct_insert) {
    srand(seed);
    int *m = calloc(D, sizeof(int)), *slot_of = malloc(D * sizeof(int));
    int S = D + 8; keyof = calloc(S, sizeof(int));
    int *freel = malloc(S * sizeof(int)), nfree = 0;
    for (int s = S - 1; s >= 0; s--) freel[nfree++] = s;
    for (int i = 0; i < D; i++) slot_of[i] = -1;
    model = m; domain = D;
    btree_t *b = bt_new(cmp, 0);
    CHECK(b != 0, "bt_new");
    int live = 0;
    for (int i = 0; i < ops; i++) {
        int k = rand() % D, r = rand() % 100;
        if (r < pct_insert) {
            int rc;
            if (m[k]) { rc = bt_insert(b, &k, 0); CHECK(rc == 0, "dup insert %d returned %d", k, rc); }
            else {
                int s = freel[--nfree]; keyof[s] = k;
                rc = bt_insert(b, &k, s); CHECK(rc == 1, "insert %d returned %d", k, rc);
                m[k] = 1; slot_of[k] = s; live++;
            }
        } else if (r < pct_insert + (100 - pct_insert) / 2) {
            int rc = bt_remove(b, &k);
            CHECK(rc == (m[k] ? 1 : 0), "remove %d returned %d (present=%d)", k, rc, m[k]);
            if (m[k]) { freel[nfree++] = slot_of[k]; m[k] = 0; live--; }
        } else {
            uint32_t s = 999999; bool f = bt_find(b, &k, &s);
            CHECK(f == (m[k] != 0), "find %d: got %d expected %d", k, f, m[k]);
            if (f) CHECK((int)s == slot_of[k], "find %d slot %u expected %d", k, s, slot_of[k]);
        }
        if (i % 997 == 0 || i == ops - 1) {
            CHECK(bt_check(b), "structure broken after op %d", i);
            CHECK(b->count == (uint32_t)live, "count %u expected %d", b->count, live);
            expect_next = 0; walk_ok = 1; bt_walk(b, walk_cb, 0);
            while (expect_next < D && !m[expect_next]) expect_next++;
            CHECK(walk_ok && expect_next == D, "in-order walk differs from model after op %d", i);
        }
    }
    /* drain what is left: the tree must shrink back to empty and stay valid */
    for (int k = 0; k < D; k++) if (m[k]) { CHECK(bt_remove(b, &k) == 1, "drain %d", k); m[k] = 0; live--; }
    CHECK(b->count == 0 && bt_check(b), "tree not empty/valid after draining");
    bt_free(b); free(m); free(slot_of); free(keyof); free(freel);
}

/* ascending / descending / interleaved bulk loads and deletes */
static void bulk(int N, int mode) {
    keyof = malloc(N * sizeof(int));
    btree_t *b = bt_new(cmp, 0);
    for (int i = 0; i < N; i++) {
        int k = mode == 0 ? i : mode == 1 ? N - 1 - i : (i % 2 ? N - 1 - i / 2 : i / 2);
        keyof[i] = k;
        CHECK(bt_insert(b, &k, i) == 1, "bulk insert %d", k);
    }
    CHECK(bt_check(b) && b->count == (uint32_t)N, "bulk structure");
    for (int i = 0; i < N; i++) { int k = keyof[i]; uint32_t s; CHECK(bt_find(b, &k, &s) && (int)s == i, "bulk find %d", k); }
    for (int i = 0; i < N; i++) {
        int k = keyof[(i * 7919) % N]; (void)k;
    }
    for (int i = 0; i < N; i += 2) { int k = keyof[i]; CHECK(bt_remove(b, &k) == 1, "bulk remove %d", k); }
    CHECK(bt_check(b) && b->count == (uint32_t)(N / 2), "bulk half structure");
    for (int i = 1; i < N; i += 2) { int k = keyof[i]; CHECK(bt_remove(b, &k) == 1, "bulk remove2 %d", k); }
    CHECK(b->count == 0 && bt_check(b), "bulk empty");
    bt_free(b); free(keyof);
}

/* a failed allocation must leave a valid tree that simply lacks the new key */
static void oom(void) {
    int N = 3000; keyof = malloc(N * sizeof(int));
    btree_t *b = bt_new(cmp, 0);
    int ok = 0, refused = 0;
    for (int i = 0; i < N; i++) {
        keyof[i] = i * 3;
        bt_fail_after = (i % 5 == 0) ? (i % 3) : -1;     /* fail the 1st..3rd allocation of some inserts */
        int rc = bt_insert(b, &keyof[i], i);
        bt_fail_after = -1;
        uint32_t s; bool f = bt_find(b, &keyof[i], &s);
        if (rc == 1) { ok++; CHECK(f, "inserted key %d not found", keyof[i]); }
        else if (rc == -1) { refused++; CHECK(!f, "refused key %d is present", keyof[i]); }
        else CHECK(0, "unexpected return %d", rc);
        if (i % 50 == 0) CHECK(bt_check(b) && b->count == (uint32_t)ok, "structure after OOM at %d", i);
    }
    CHECK(bt_check(b) && b->count == (uint32_t)ok, "structure at end of OOM test");
    CHECK(refused > 0, "no allocation failure was actually injected");
    bt_free(b); free(keyof);
    printf("   (oom test: %d inserts ok, %d refused)\n", ok, refused);
}

int main(void) {
    printf("B-tree host tests (T=%d, %d keys per node)\n", BT_T, BT_MAXK);
    run(40, 60000, 1, 50);          /* tiny domain: constant merging and splitting */
    run(40, 60000, 2, 30);
    run(500, 100000, 3, 45);
    run(5000, 200000, 4, 55);
    run(100000, 300000, 5, 60);
    run(300, 100000, 6, 90);        /* mostly inserts: deep tree */
    run(300, 100000, 7, 10);        /* mostly deletes: shrinking tree */
    for (int m = 0; m < 3; m++) bulk(20000, m);
    bulk(1, 0); bulk(7, 0); bulk(8, 1); bulk(15, 2);
    oom();
    printf("%d checks, %d failed\n", checks, fails);
    printf(fails ? "B-TREE TESTS FAILED\n" : "all B-tree checks passed\n");
    return fails != 0;
}
