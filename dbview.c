/*
 * dbview.c - SQLite .db file viewer (no external libraries)
 *
 * Parses the SQLite3 binary file format directly.
 * Supports: INTEGER, TEXT, REAL, BLOB, NULL column types.
 *
 * Usage: ./dbview <file.db> [table_name]
 *
 * Build: gcc -o dbview dbview.c
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

/* ─── ANSI colours ─────────────────────────────────────────────── */
#define COL_RESET   "\033[0m"
#define COL_BOLD    "\033[1m"
#define COL_CYAN    "\033[36m"
#define COL_YELLOW  "\033[33m"
#define COL_GREEN   "\033[32m"
#define COL_RED     "\033[31m"
#define COL_DIM     "\033[2m"

/* ─── SQLite constants ──────────────────────────────────────────── */
#define SQLITE_MAGIC      "SQLite format 3\000"
#define SQLITE_MAGIC_LEN  16
#define MAX_COLS          64
#define MAX_NAME          256
#define MAX_TABLES        128
#define MAX_ROWS_DISPLAY  1000

/* ─── Big-endian readers ────────────────────────────────────────── */
static uint8_t  r8 (const uint8_t *p)              { return p[0]; }
static uint16_t r16(const uint8_t *p)              { return ((uint16_t)p[0]<<8)|p[1]; }
static uint32_t r32(const uint8_t *p)              { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }

static uint64_t r64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = (v << 8) | p[i];
    return v;
}

/* SQLite variable-length integer (1-9 bytes) */
static int read_varint(const uint8_t *p, uint64_t *out, int max_bytes) {
    uint64_t result = 0;
    int i;
    for (i = 0; i < 9 && i < max_bytes; i++) {
        uint8_t b = p[i];
        if (i < 8) {
            result = (result << 7) | (b & 0x7F);
            if (!(b & 0x80)) { i++; break; }
        } else {
            result = (result << 8) | b;
            i++;
            break;
        }
    }
    *out = result;
    return i;
}

/* ─── DB structure ──────────────────────────────────────────────── */
typedef struct {
    char name[MAX_NAME];
    char type[MAX_NAME];   /* "table", "index", etc. */
    int  root_page;
    char sql[4096];
} TableEntry;

typedef struct {
    FILE    *fp;
    uint32_t page_size;
    uint32_t page_count;
    uint8_t *page_cache;   /* single page buffer */

    TableEntry tables[MAX_TABLES];
    int        table_count;
} DB;

/* ─── Column info parsed from CREATE TABLE ─────────────────────── */
typedef struct {
    char name[MAX_NAME];
    char type[64];
} ColDef;

/* ─── Schema parsing ────────────────────────────────────────────── */

/* Read all entries from the sqlite_master (page 1) B-tree. */
static void read_master(DB *db);
static void traverse_btree_master(DB *db, uint32_t page_no, int page1_offset);

/* Parse column names from a CREATE TABLE SQL statement */
static int parse_columns(const char *sql, ColDef *cols, int max_cols) {
    int n = 0;
    const char *p = strchr(sql, '(');
    if (!p) return 0;
    p++;

    /* Skip leading whitespace / newlines */
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;

    while (*p && *p != ')' && n < max_cols) {
        /* Skip constraints that start with keywords */
        if (strncasecmp(p, "PRIMARY", 7) == 0 ||
            strncasecmp(p, "UNIQUE",  6) == 0 ||
            strncasecmp(p, "CHECK",   5) == 0 ||
            strncasecmp(p, "FOREIGN", 7) == 0) {
            /* skip to next comma at depth 0 */
            int depth = 0;
            while (*p) {
                if (*p == '(') depth++;
                else if (*p == ')') { if (depth == 0) break; depth--; }
                else if (*p == ',' && depth == 0) { p++; break; }
                p++;
            }
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            continue;
        }

        /* Read column name (possibly quoted) */
        char *dst = cols[n].name;
        int quoted = 0;
        char qchar = 0;
        if (*p == '"' || *p == '`' || *p == '[') {
            quoted = 1;
            qchar = (*p == '[') ? ']' : *p;
            p++;
            while (*p && *p != qchar) *dst++ = *p++;
            if (*p) p++;  /* skip closing quote */
        } else {
            while (*p && *p != ' ' && *p != '\t' && *p != ',' && *p != ')' && *p != '\n') *dst++ = *p++;
        }
        *dst = '\0';
        (void)quoted; (void)qchar;

        if (strlen(cols[n].name) == 0) { /* empty – skip */
            while (*p && *p != ',' && *p != ')') p++;
            if (*p == ',') p++;
            while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
            continue;
        }

        /* Read optional type */
        while (*p == ' ' || *p == '\t') p++;
        char *tdst = cols[n].type;
        int depth2 = 0;
        while (*p && !((*p == ',' || *p == ')') && depth2 == 0) && *p != '\n') {
            if (*p == '(') depth2++;
            else if (*p == ')') depth2--;
            if (depth2 >= 0) *tdst++ = *p;
            p++;
        }
        *tdst = '\0';
        /* trim trailing spaces */
        while (tdst > cols[n].type && *(tdst-1) == ' ') { *(tdst-1) = '\0'; tdst--; }

        n++;

        /* skip comma and whitespace */
        if (*p == ',') p++;
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    }
    return n;
}

/* ─── Cell / record reading ─────────────────────────────────────── */

typedef struct {
    int      type;       /* 0=null,1-4=int n bytes,5=6b int,6=8b int,7=float, 8/9=0/1 int, >=12 text/blob */
    uint64_t serial;     /* original serial type */
    union {
        int64_t  ival;
        double   dval;
        struct { const uint8_t *ptr; uint32_t len; int is_text; } blob;
    } v;
} Cell;

static int decode_cell(const uint8_t *payload, uint32_t payload_len,
                       uint64_t *serial_types, int ncols,
                       Cell *cells) {
    /* payload starts after header-length varint and serial types */
    uint32_t off = 0;
    uint64_t hdr_len_val;
    int hb = read_varint(payload, &hdr_len_val, (int)payload_len);
    uint32_t hdr_len = (uint32_t)hdr_len_val;
    off = hdr_len; /* data starts after header */

    for (int i = 0; i < ncols; i++) {
        uint64_t s = serial_types[i];
        cells[i].serial = s;
        if (s == 0) {
            cells[i].type = 0; /* NULL */
        } else if (s == 1) {
            if (off + 1 > payload_len) return -1;
            cells[i].type = 1;
            cells[i].v.ival = (int8_t)payload[off]; off += 1;
        } else if (s == 2) {
            if (off + 2 > payload_len) return -1;
            cells[i].type = 2;
            cells[i].v.ival = (int16_t)r16(payload + off); off += 2;
        } else if (s == 3) {
            if (off + 3 > payload_len) return -1;
            cells[i].type = 3;
            int32_t v3 = ((int32_t)(int8_t)payload[off] << 16) | ((uint32_t)payload[off+1] << 8) | payload[off+2];
            cells[i].v.ival = v3; off += 3;
        } else if (s == 4) {
            if (off + 4 > payload_len) return -1;
            cells[i].type = 4;
            cells[i].v.ival = (int32_t)r32(payload + off); off += 4;
        } else if (s == 5) {
            if (off + 6 > payload_len) return -1;
            cells[i].type = 5;
            uint64_t raw = 0;
            for (int b = 0; b < 6; b++) raw = (raw << 8) | payload[off + b];
            if (raw & ((uint64_t)1 << 47)) raw |= ~(((uint64_t)1 << 48) - 1);
            cells[i].v.ival = (int64_t)raw; off += 6;
        } else if (s == 6) {
            if (off + 8 > payload_len) return -1;
            cells[i].type = 6;
            cells[i].v.ival = (int64_t)r64(payload + off); off += 8;
        } else if (s == 7) {
            if (off + 8 > payload_len) return -1;
            cells[i].type = 7;
            uint64_t raw = r64(payload + off);
            memcpy(&cells[i].v.dval, &raw, 8); off += 8;
        } else if (s == 8) {
            cells[i].type = 8; cells[i].v.ival = 0;
        } else if (s == 9) {
            cells[i].type = 9; cells[i].v.ival = 1;
        } else if (s >= 12) {
            uint32_t byte_len = (s >= 13) ? (uint32_t)((s - 13) / 2 + 1) : (uint32_t)((s - 12) / 2);
            if (s % 2 == 0) {
                /* blob */
                byte_len = (uint32_t)((s - 12) / 2);
                cells[i].v.blob.is_text = 0;
            } else {
                byte_len = (uint32_t)((s - 13) / 2 + 1);
                /* Recalculate: for odd serial: len = (s-13)/2 */
                byte_len = (uint32_t)((s - 13) / 2);
                cells[i].v.blob.is_text = 1;
            }
            /* Correct formula */
            if (s % 2 == 0) { byte_len = (uint32_t)((s - 12) / 2); cells[i].v.blob.is_text = 0; }
            else             { byte_len = (uint32_t)((s - 13) / 2); cells[i].v.blob.is_text = 1; }

            if (off + byte_len > payload_len) byte_len = payload_len - off;
            cells[i].type = 10;
            cells[i].v.blob.ptr = payload + off;
            cells[i].v.blob.len = byte_len;
            off += byte_len;
        }
    }
    return (int)off;
    (void)hb;
}

/* Format a single cell into a string buffer */
static void cell_to_str(const Cell *c, char *buf, int bufsz) {
    switch (c->type) {
        case 0: snprintf(buf, bufsz, "NULL"); break;
        case 1: case 2: case 3: case 4: case 5: case 6:
            snprintf(buf, bufsz, "%lld", (long long)c->v.ival); break;
        case 7:  snprintf(buf, bufsz, "%g", c->v.dval); break;
        case 8:  snprintf(buf, bufsz, "0"); break;
        case 9:  snprintf(buf, bufsz, "1"); break;
        case 10: {
            if (c->v.blob.is_text) {
                uint32_t len = c->v.blob.len < (uint32_t)(bufsz - 1) ? c->v.blob.len : (uint32_t)(bufsz - 1);
                memcpy(buf, c->v.blob.ptr, len);
                buf[len] = '\0';
            } else {
                int pos = 0;
                for (uint32_t j = 0; j < c->v.blob.len && pos < bufsz - 4; j++)
                    pos += snprintf(buf + pos, bufsz - pos, "%02X", c->v.blob.ptr[j]);
            }
            break;
        }
        default: snprintf(buf, bufsz, "?");
    }
}

/* ─── B-tree traversal ──────────────────────────────────────────── */

/* Collect all leaf-page row payloads for a given table root page.
   Calls user callback for each record. */

typedef struct {
    DB       *db;
    ColDef   *cols;
    int       ncols;
    int       ipk_col;  /* index of INTEGER PRIMARY KEY column (-1 if none) */
    /* For table display – we accumulate rows then print */
    char    **rows;     /* ncols strings per row */
    int       nrows;
    int       max_rows;
} TraverseCtx;

/* forward decl */
static void traverse_table_btree(TraverseCtx *ctx, uint32_t page_no, int is_root);

/* Parse one leaf cell's payload and store the row */
static void handle_leaf_cell(TraverseCtx *ctx, const uint8_t *cell_ptr, int cell_sz) {
    if (ctx->nrows >= ctx->max_rows) return;

    /* Table leaf cell format:
       varint: payload_length
       varint: rowid
       payload (possibly overflowing to overflow pages – we ignore overflow for now) */
    int off = 0;
    uint64_t payload_len_v;
    off += read_varint(cell_ptr + off, &payload_len_v, cell_sz - off);
    uint64_t rowid;
    off += read_varint(cell_ptr + off, &rowid, cell_sz - off);

    uint32_t payload_len = (uint32_t)payload_len_v;
    const uint8_t *payload = cell_ptr + off;

    /* Read header: header_size varint followed by serial-type varints */
    int h = 0;
    uint64_t hdr_len_v;
    int hb = read_varint(payload, &hdr_len_v, (int)payload_len);
    h += hb;
    uint32_t hdr_len = (uint32_t)hdr_len_v;

    uint64_t serials[MAX_COLS];
    int ncols_found = 0;
    while (h < (int)hdr_len && ncols_found < MAX_COLS) {
        uint64_t st;
        int vb = read_varint(payload + h, &st, (int)hdr_len - h);
        h += vb;
        serials[ncols_found++] = st;
    }

    /* Use the smaller of found-cols and defined-cols */
    int use_cols = ncols_found < ctx->ncols ? ncols_found : ctx->ncols;

    Cell cells[MAX_COLS];
    decode_cell(payload, payload_len, serials, use_cols, cells);

    /* Allocate row storage */
    char **row = calloc(ctx->ncols, sizeof(char *));
    if (!row) return;
    for (int i = 0; i < ctx->ncols; i++) {
        char tmp[1024] = "";
        if (i == ctx->ipk_col) {
            /* INTEGER PRIMARY KEY is a rowid alias */
            snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)rowid);
        } else if (i < use_cols) {
            cell_to_str(&cells[i], tmp, sizeof(tmp));
        } else {
            snprintf(tmp, sizeof(tmp), "NULL");
        }
        row[i] = strdup(tmp);
    }
    ctx->rows[ctx->nrows++] = (char *)row;
}

static void traverse_table_btree(TraverseCtx *ctx, uint32_t page_no, int is_root) {
    DB *db = ctx->db;
    /* Allocate a local page buffer to avoid clobbering the shared one */
    uint8_t *page = malloc(db->page_size);
    if (!page) return;

    long off_file = (long)(page_no - 1) * db->page_size;
    if (fseek(db->fp, off_file, SEEK_SET) != 0) { free(page); return; }
    if (fread(page, 1, db->page_size, db->fp) != db->page_size) { free(page); return; }

    /* Page 1 has a 100-byte file header before the page header */
    int page_hdr_off = (is_root && page_no == 1) ? 100 : 0;

    uint8_t page_type = r8(page + page_hdr_off);
    /* 0x0D = table b-tree leaf, 0x05 = table b-tree interior */
    if (page_type != 0x0D && page_type != 0x05) { free(page); return; }

    uint16_t first_freeblock  = r16(page + page_hdr_off + 1);
    uint16_t cell_count       = r16(page + page_hdr_off + 3);
    uint16_t cell_content_off = r16(page + page_hdr_off + 5);
    (void)first_freeblock; (void)cell_content_off;

    int hdr_size = (page_type == 0x05) ? 12 : 8;
    uint32_t right_ptr = 0;
    if (page_type == 0x05) right_ptr = r32(page + page_hdr_off + 8);

    /* Cell pointer array starts right after the header */
    uint16_t *cell_ptrs_off = malloc(cell_count * sizeof(uint16_t));
    if (!cell_ptrs_off) { free(page); return; }
    for (int i = 0; i < cell_count; i++)
        cell_ptrs_off[i] = r16(page + page_hdr_off + hdr_size + i * 2);

    if (page_type == 0x05) {
        /* Interior page: recurse left children, then right */
        for (int i = 0; i < cell_count; i++) {
            uint16_t cp = cell_ptrs_off[i];
            if (cp + 4 > db->page_size) continue;
            uint32_t left_child = r32(page + cp);
            traverse_table_btree(ctx, left_child, 0);
        }
        traverse_table_btree(ctx, right_ptr, 0);
    } else {
        /* Leaf page: read cells */
        for (int i = 0; i < cell_count; i++) {
            uint16_t cp = cell_ptrs_off[i];
            if (cp >= db->page_size) continue;
            int cell_max = (int)(db->page_size - cp);
            handle_leaf_cell(ctx, page + cp, cell_max);
        }
    }

    free(cell_ptrs_off);
    free(page);
}

/* ─── Schema / sqlite_master traversal ────────────────────────────
   Similar to above but reads the 5-column schema rows from master */

typedef struct {
    DB  *db;
    int  collecting;  /* 1 after we're in the leaf */
} MasterCtx;

static void read_master_leaf_cell(DB *db, const uint8_t *cell, int cell_sz) {
    /* Schema row: type, name, tbl_name, rootpage, sql */
    int off = 0;
    uint64_t payload_len_v;
    off += read_varint(cell + off, &payload_len_v, cell_sz - off);
    uint64_t rowid;
    off += read_varint(cell + off, &rowid, cell_sz - off);

    uint32_t payload_len = (uint32_t)payload_len_v;
    if ((uint32_t)(cell_sz - off) < payload_len) payload_len = (uint32_t)(cell_sz - off);
    const uint8_t *payload = cell + off;

    int h = 0;
    uint64_t hdr_len_v;
    h += read_varint(payload, &hdr_len_v, (int)payload_len);
    uint32_t hdr_len = (uint32_t)hdr_len_v;

    uint64_t serials[8];
    int ncols = 0;
    while (h < (int)hdr_len && ncols < 8) {
        uint64_t st;
        h += read_varint(payload + h, &st, (int)hdr_len - h);
        serials[ncols++] = st;
    }
    if (ncols < 5) return;

    Cell cells[8];
    decode_cell(payload, payload_len, serials, ncols, cells);

    if (db->table_count >= MAX_TABLES) return;
    TableEntry *te = &db->tables[db->table_count];

    char tmp[4096];

    /* type */
    cell_to_str(&cells[0], tmp, sizeof(tmp));
    strncpy(te->type, tmp, MAX_NAME - 1);

    /* name */
    cell_to_str(&cells[1], tmp, sizeof(tmp));
    strncpy(te->name, tmp, MAX_NAME - 1);

    /* tbl_name – skip */

    /* rootpage */
    cell_to_str(&cells[3], tmp, sizeof(tmp));
    te->root_page = atoi(tmp);

    /* sql */
    cell_to_str(&cells[4], tmp, sizeof(tmp));
    strncpy(te->sql, tmp, sizeof(te->sql) - 1);

    db->table_count++;
}

static void traverse_btree_master(DB *db, uint32_t page_no, int page1_header_off) {
    uint8_t *page = malloc(db->page_size);
    if (!page) return;

    long file_off = (long)(page_no - 1) * db->page_size;
    if (fseek(db->fp, file_off, SEEK_SET) != 0) { free(page); return; }
    if (fread(page, 1, db->page_size, db->fp) != db->page_size) { free(page); return; }

    int hdr_off = page1_header_off;
    uint8_t page_type = r8(page + hdr_off);
    if (page_type != 0x0D && page_type != 0x05) { free(page); return; }

    uint16_t cell_count = r16(page + hdr_off + 3);
    int hdr_size = (page_type == 0x05) ? 12 : 8;
    uint32_t right_ptr = 0;
    if (page_type == 0x05) right_ptr = r32(page + hdr_off + 8);

    uint16_t *cptrs = malloc(cell_count * sizeof(uint16_t));
    if (!cptrs) { free(page); return; }
    for (int i = 0; i < cell_count; i++)
        cptrs[i] = r16(page + hdr_off + hdr_size + i * 2);

    if (page_type == 0x05) {
        for (int i = 0; i < cell_count; i++) {
            uint16_t cp = cptrs[i];
            if (cp + 4 > db->page_size) continue;
            uint32_t left_child = r32(page + cp);
            traverse_btree_master(db, left_child, 0);
        }
        traverse_btree_master(db, right_ptr, 0);
    } else {
        for (int i = 0; i < cell_count; i++) {
            uint16_t cp = cptrs[i];
            if (cp >= db->page_size) continue;
            read_master_leaf_cell(db, page + cp, (int)(db->page_size - cp));
        }
    }

    free(cptrs);
    free(page);
}

static void read_master(DB *db) {
    traverse_btree_master(db, 1, 100);
}

/* ─── Display table ─────────────────────────────────────────────── */
static void display_table(DB *db, int table_idx) {
    TableEntry *te = &db->tables[table_idx];

    ColDef cols[MAX_COLS];
    int ncols = parse_columns(te->sql, cols, MAX_COLS);
    if (ncols == 0) {
        printf(COL_RED "  Could not parse columns from SQL.\n" COL_RESET);
        printf("  SQL: %s\n", te->sql);
        return;
    }

    printf(COL_BOLD COL_CYAN "\n  Table: %s  (root page %d)\n" COL_RESET,
           te->name, te->root_page);

    /* Traverse the table b-tree and collect rows */
    TraverseCtx ctx;
    ctx.db       = db;
    ctx.cols     = cols;
    ctx.ncols    = ncols;
    ctx.nrows    = 0;
    ctx.max_rows = MAX_ROWS_DISPLAY;
    ctx.rows     = calloc(MAX_ROWS_DISPLAY, sizeof(char *));
    if (!ctx.rows) { printf("  Out of memory.\n"); return; }

    /* Detect INTEGER PRIMARY KEY column (rowid alias) */
    ctx.ipk_col = -1;
    for (int c = 0; c < ncols; c++) {
        char upper[64] = "";
        int k = 0;
        for (const char *p = cols[c].type; *p && k < 63; p++, k++)
            upper[k] = (*p >= 'a' && *p <= 'z') ? *p - 32 : *p;
        if (strstr(upper, "INTEGER") && strstr(upper, "PRIMARY")) {
            ctx.ipk_col = c;
            break;
        }
    }

    traverse_table_btree(&ctx, (uint32_t)te->root_page, 1);

    /* Compute column widths */
    int widths[MAX_COLS];
    for (int c = 0; c < ncols; c++) widths[c] = (int)strlen(cols[c].name);
    for (int r = 0; r < ctx.nrows; r++) {
        char **row = (char **)ctx.rows[r];
        for (int c = 0; c < ncols; c++) {
            int len = (int)strlen(row[c]);
            if (len > widths[c]) widths[c] = len;
        }
    }
    /* Cap column width at 50 */
    for (int c = 0; c < ncols; c++) if (widths[c] > 50) widths[c] = 50;

    /* Print table */

    /* Top border */
    printf("  +");
    for (int c = 0; c < ncols; c++) {
        for (int j = 0; j < widths[c] + 2; j++) printf("-");
        printf("+");
    }
    printf("\n");

    /* Header */
    printf("  |");
    for (int c = 0; c < ncols; c++) {
        printf(COL_BOLD COL_YELLOW " %-*s " COL_RESET "|", widths[c], cols[c].name);
    }
    printf("\n");

    /* Header / data divider */
    printf("  +");
    for (int c = 0; c < ncols; c++) {
        for (int j = 0; j < widths[c] + 2; j++) printf("=");
        printf("+");
    }
    printf("\n");

    /* Rows */
    if (ctx.nrows == 0) {
        printf("  |");
        int total_w = 1;
        for (int c = 0; c < ncols; c++) total_w += widths[c] + 3;
        printf(COL_DIM " (no rows)" COL_RESET);
        for (int j = 10; j < total_w - 1; j++) printf(" ");
        printf("|\n");
    }

    for (int r = 0; r < ctx.nrows; r++) {
        char **row = (char **)ctx.rows[r];
        printf("  |");
        for (int c = 0; c < ncols; c++) {
            /* Truncate long values */
            char disp[54];
            int len = (int)strlen(row[c]);
            if (len > widths[c]) {
                strncpy(disp, row[c], widths[c] - 3);
                disp[widths[c] - 3] = '.'; disp[widths[c] - 2] = '.'; disp[widths[c] - 1] = '.';
                disp[widths[c]] = '\0';
                printf(" %-*s |", widths[c], disp);
            } else {
                printf(" %-*s |", widths[c], row[c]);
            }
        }
        printf("\n");
    }

    /* Bottom border */
    printf("  +");
    for (int c = 0; c < ncols; c++) {
        for (int j = 0; j < widths[c] + 2; j++) printf("-");
        printf("+");
    }
    printf("\n");

    printf(COL_DIM "  %d row(s)\n" COL_RESET, ctx.nrows);

    /* Free rows */
    for (int r = 0; r < ctx.nrows; r++) {
        char **row = (char **)ctx.rows[r];
        for (int c = 0; c < ncols; c++) free(row[c]);
        free(row);
    }
    free(ctx.rows);
}

/* ─── Main ──────────────────────────────────────────────────────── */
int main(int argc, char *argv[]) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file.db> [table_name]\n", argv[0]);
        return 1;
    }

    const char *filename   = argv[1];
    const char *filter_tbl = (argc >= 3) ? argv[2] : NULL;

    FILE *fp = fopen(filename, "rb");
    if (!fp) {
        fprintf(stderr, COL_RED "Error opening '%s': %s\n" COL_RESET, filename, strerror(errno));
        return 1;
    }

    /* Read and validate header */
    uint8_t header[100];
    if (fread(header, 1, 100, fp) != 100) {
        fprintf(stderr, COL_RED "File too small to be a SQLite database.\n" COL_RESET);
        fclose(fp); return 1;
    }
    if (memcmp(header, SQLITE_MAGIC, SQLITE_MAGIC_LEN) != 0) {
        fprintf(stderr, COL_RED "'%s' is not a valid SQLite3 database.\n" COL_RESET, filename);
        fclose(fp); return 1;
    }

    DB db;
    memset(&db, 0, sizeof(db));
    db.fp         = fp;
    db.page_size  = r16(header + 16);
    if (db.page_size == 1) db.page_size = 65536; /* SQLite encodes 65536 as 1 */
    db.page_count = r32(header + 28);
    db.page_cache = malloc(db.page_size);
    if (!db.page_cache) { fprintf(stderr, "Out of memory.\n"); fclose(fp); return 1; }

    printf(COL_BOLD "\n  SQLite DB Viewer\n" COL_RESET);
    printf(COL_DIM "  File      : %s\n", filename);
    printf("  Page size : %u bytes\n", db.page_size);
    printf("  Pages     : %u\n" COL_RESET, db.page_count);

    /* Load schema from sqlite_master */
    read_master(&db);

    /* Count user tables */
    int tbl_count = 0;
    for (int i = 0; i < db.table_count; i++)
        if (strcasecmp(db.tables[i].type, "table") == 0) tbl_count++;

    printf(COL_DIM "  Tables    : %d\n\n" COL_RESET, tbl_count);

    if (tbl_count == 0) {
        printf("  No user tables found.\n\n");
        free(db.page_cache); fclose(fp); return 0;
    }

    /* List tables */
    if (!filter_tbl) {
        printf(COL_BOLD "  Available tables:\n" COL_RESET);
        for (int i = 0; i < db.table_count; i++) {
            if (strcasecmp(db.tables[i].type, "table") == 0)
                printf("    " COL_GREEN "• %s\n" COL_RESET, db.tables[i].name);
        }
        printf("\n");
    }

    /* Display tables */
    int found = 0;
    for (int i = 0; i < db.table_count; i++) {
        if (strcasecmp(db.tables[i].type, "table") != 0) continue;
        if (filter_tbl && strcasecmp(db.tables[i].name, filter_tbl) != 0) continue;
        display_table(&db, i);
        found = 1;
    }

    if (filter_tbl && !found)
        printf(COL_RED "\n  Table '%s' not found.\n" COL_RESET, filter_tbl);

    printf("\n");
    free(db.page_cache);
    fclose(fp);
    return 0;
}
