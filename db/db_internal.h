/* VukangDB internal definitions */
#ifndef VK_DB_INTERNAL_H
#define VK_DB_INTERNAL_H
#include <stdint.h>
#include <stdbool.h>
#include "btree.h"

/* ---------- lexer ---------- */
typedef enum { TK_END, TK_IDENT, TK_NUMBER, TK_STRING, TK_SYMBOL } tok_type_t;
typedef struct { tok_type_t type; char text[64]; int num; } token_t;
#define MAX_TOKENS 160
int lex(const char *sql, token_t *out, int max, char *err);

/* ---------- storage ---------- */
#define DB_MAGIC     0x42444B56   /* "VKDB" */
#define DB_MAX_COLS  8
#define DB_NAME_LEN  24
#define DB_TEXT_LEN  32
#define DB_MAX_TABLES 16
enum { COL_INT = 1, COL_TEXT = 2 };
#define COL_PK 0x80
#define COL_UQ 0x40                 /* UNIQUE (v0.3.2); the type itself is (type & COL_TYPE_MASK) */
#define COL_TYPE_MASK 0x3F
#define DB_MAX_FKS 4

typedef struct {
    char    name[DB_NAME_LEN];
    uint8_t type;      /* COL_INT / COL_TEXT, | COL_PK for primary key */
    uint8_t pad[3];
} __attribute__((packed)) column_t;

/* FOREIGN KEY (v0.3.2), stored in what used to be zeroed padding of the header:
 * a table written by v0.3.1 reads as "no foreign keys". */
typedef struct {
    uint8_t col;                       /* local column holding the reference */
    uint8_t pad[3];
    char    ref_table[DB_NAME_LEN];    /* lower case */
    char    ref_col[DB_NAME_LEN];
} __attribute__((packed)) fk_t;

typedef struct {
    uint32_t magic, version, ncols, nslots, nlive, row_size, reserved[2];
    column_t cols[DB_MAX_COLS];
    uint8_t  nfk, fkpad[3];
    fk_t     fks[DB_MAX_FKS];
    uint8_t  pad[512 - 32 - DB_MAX_COLS * 28 - 4 - DB_MAX_FKS * 52];
} __attribute__((packed)) table_hdr_t;
_Static_assert(sizeof(fk_t) == 52, "fk_t size");
_Static_assert(sizeof(table_hdr_t) == 512, "table header must stay 512 bytes");

typedef struct {
    bool        used, dirty, on_disk, pin;   /* pin: not evicted from the cache during this statement */
    char        name[DB_NAME_LEN];
    table_hdr_t hdr;
    uint8_t    *rows;      /* nslots * row_size bytes; byte 0 of each row = valid flag */
    uint32_t    capacity;  /* slots allocated in memory */
    btree_t    *pk_idx;    /* in-RAM B-tree on the first PRIMARY KEY column (db/storage.c) */
    uint8_t     pk_state;  /* IDX_UNBUILT / IDX_READY / IDX_OFF */
} table_t;
enum { IDX_UNBUILT = 0, IDX_READY = 1, IDX_OFF = 2 };

table_t *tbl_open(const char *name);                /* cached load */
table_t *tbl_create(const char *name, column_t *cols, int ncols);
bool     tbl_flush(table_t *t);
void     tbl_discard(table_t *t);              /* drop cached copy, reload from disk */
bool     tbl_drop(const char *name);
void     tbl_pin(table_t *t);                  /* keep t in the cache until tbl_unpin_all() */
void     tbl_unpin_all(void);
int      tbl_names(char (*out)[DB_NAME_LEN], int max);   /* every table: on disk or only in the cache */
void     tbl_rollback(void);
bool     tbl_commit(void);
uint8_t *tbl_row(table_t *t, uint32_t slot);
uint8_t *tbl_new_row(table_t *t);
int      col_index(table_t *t, const char *name);
uint32_t col_offset(table_t *t, int c);
int      col_type(table_t *t, int c);
extern bool db_in_txn;

/* ---------- primary-key index (derived data, rebuilt from the rows on demand) ---------- */
int  tbl_pk_col(table_t *t);                                   /* first PRIMARY KEY column, or -1 */
int  idx_lookup(table_t *t, const void *key, uint32_t *slot);  /* 1 found, 0 absent, -1 no index: scan instead */
void idx_add(table_t *t, uint32_t slot);                       /* call after the row at slot holds its key */
void idx_del(table_t *t, uint32_t slot);                       /* call BEFORE the row at slot is changed or removed */
void idx_drop(table_t *t);                                     /* forget the index (slots moved, table discarded) */

/* ---------- write-ahead log (db/wal.c) ---------- */
#define WAL_FILE   ".wal"
#define WAL_MAX    (512 * 1024)       /* biggest transaction the log accepts */
#define WAL_DELETE 0xFFFFFFFFu        /* item length meaning "delete this file" */
typedef struct { char name[40]; const void *data; uint32_t len; } wal_item_t;
typedef enum { WAL_FAILED = 0,        /* nothing was committed */
               WAL_OK = 1,            /* committed and applied */
               WAL_PENDING = 2        /* committed (safe in the log) but not applied yet */
} wal_result_t;
wal_result_t wal_commit(const wal_item_t *items, int n);
int          wal_recover(void);       /* boot: replay a committed log; returns items replayed, -1 on error */

#endif
