// duckdb_shim.c: the narrow C layer between Blood's `duckdb` package and the DuckDB C API.
//
// Blood never dereferences a DuckDB pointer. Handles cross as opaque uint64_t values, text and bytes
// cross as (pointer, length) slices that Blood owns, and result chunks are packed into a buffer Blood
// supplies, as tagged cells (see PACKED FORMAT). Entry points return 0 on success; on failure they fill
// (err, err_len, err_kind) where `err_kind` is one of the BDK_E_* values mirrored in `convert.blood`.
//
// SPDX-License-Identifier: MIT

#include <duckdb.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    BDK_E_CONNECTION = 1, BDK_E_BUSY = 2, BDK_E_TIMEOUT = 3, BDK_E_UNIQUE = 4, BDK_E_FOREIGN_KEY = 5,
    BDK_E_CONSTRAINT = 6, BDK_E_SYNTAX = 7, BDK_E_DECODE = 9, BDK_E_TRANSACTION = 10, BDK_E_USAGE = 11,
    BDK_E_INTERNAL = 12,
};

enum { BDK_READ_ONLY = 1 };

// PACKED FORMAT: cells in row-major order, each a tag byte then a little-endian payload.
enum {
    TAG_NULL = 0,        // no payload
    TAG_BOOL = 1,        // u8 0/1
    TAG_INT = 2,         // i64
    TAG_REAL = 3,        // f64 bits
    TAG_TEXT = 4,        // u32 length, UTF-8 bytes
    TAG_BYTES = 5,       // u32 length, bytes
    TAG_UNSUPPORTED = 6, // u32 length, DuckDB type name (Blood fails Decode)
};

static char *dup_slice(const char *p, size_t n) {
    char *s = malloc(n + 1);
    if (!s) return NULL;
    if (n) memcpy(s, p, n);
    s[n] = 0;
    return s;
}

static void put_err(const char *msg, char *err, size_t err_cap, uint64_t *err_len) {
    if (!msg) msg = "unknown DuckDB error";
    size_t n = strlen(msg);
    if (n > err_cap) n = err_cap;
    if (n) memcpy(err, msg, n);
    *err_len = n;
}

static int starts_with(const char *s, const char *prefix) { return s && strncmp(s, prefix, strlen(prefix)) == 0; }

static int contains_ci(const char *s, const char *needle) {
    if (!s) return 0;
    size_t n = strlen(needle);
    for (; *s; s++) {
        size_t i = 0;
        while (i < n && s[i] && ((s[i] | 32) == (needle[i] | 32))) i++;
        if (i == n) return 1;
    }
    return 0;
}

// Classify an error by DuckDB's type when known, else by the prefix DuckDB writes ("Parser Error: ...").
static int32_t classify(duckdb_error_type t, const char *msg) {
    if (t == DUCKDB_ERROR_INVALID) {
        if (starts_with(msg, "Parser Error") || starts_with(msg, "Syntax Error")) t = DUCKDB_ERROR_PARSER;
        else if (starts_with(msg, "Catalog Error")) t = DUCKDB_ERROR_CATALOG;
        else if (starts_with(msg, "Binder Error")) t = DUCKDB_ERROR_BINDER;
        else if (starts_with(msg, "Constraint Error")) t = DUCKDB_ERROR_CONSTRAINT;
        else if (starts_with(msg, "TransactionContext Error") || starts_with(msg, "Transaction Error")) t = DUCKDB_ERROR_TRANSACTION;
        else if (starts_with(msg, "Conversion Error")) t = DUCKDB_ERROR_CONVERSION;
        else if (starts_with(msg, "Invalid Input Error")) t = DUCKDB_ERROR_INVALID_INPUT;
        else if (starts_with(msg, "Permission Error")) t = DUCKDB_ERROR_PERMISSION;
        else if (starts_with(msg, "IO Error")) t = DUCKDB_ERROR_IO;
        else if (starts_with(msg, "INTERRUPT Error") || starts_with(msg, "Interrupt")) t = DUCKDB_ERROR_INTERRUPT;
        else if (starts_with(msg, "Out of Range Error")) t = DUCKDB_ERROR_OUT_OF_RANGE;
        else if (starts_with(msg, "Not implemented Error")) t = DUCKDB_ERROR_NOT_IMPLEMENTED;
    }
    switch (t) {
    case DUCKDB_ERROR_CONSTRAINT:
        if (contains_ci(msg, "foreign key")) return BDK_E_FOREIGN_KEY;
        if (contains_ci(msg, "duplicate key") || contains_ci(msg, "unique")) return BDK_E_UNIQUE;
        return BDK_E_CONSTRAINT;
    case DUCKDB_ERROR_PARSER: case DUCKDB_ERROR_SYNTAX:
        return BDK_E_SYNTAX;
    case DUCKDB_ERROR_TRANSACTION:
        return contains_ci(msg, "conflict") ? BDK_E_BUSY : BDK_E_TRANSACTION;
    case DUCKDB_ERROR_INTERRUPT:
        return BDK_E_TIMEOUT;
    case DUCKDB_ERROR_IO: case DUCKDB_ERROR_CONNECTION: case DUCKDB_ERROR_NETWORK: case DUCKDB_ERROR_HTTP:
        return BDK_E_CONNECTION;
    case DUCKDB_ERROR_FATAL: case DUCKDB_ERROR_INTERNAL: case DUCKDB_ERROR_OUT_OF_MEMORY:
    case DUCKDB_ERROR_DATA_CORRUPTION: case DUCKDB_ERROR_NULL_POINTER:
        return BDK_E_INTERNAL;
    case DUCKDB_ERROR_INVALID:
        return BDK_E_INTERNAL;
    default:
        // Catalog, binder, permission, conversion, out-of-range, invalid input and the like: the
        // caller asked for something the database refuses.
        return BDK_E_USAGE;
    }
}

#define ERR_ARGS char *err, size_t err_cap, uint64_t *err_len, int32_t *err_kind
#define ERR_RESET() do { *err_len = 0; *err_kind = 0; } while (0)
#define FAIL(kind, msg) do { put_err((msg), err, err_cap, err_len); *err_kind = (kind); } while (0)

// ---------------------------------------------------------------- database and connections

// Open a database. `allowed` is a DuckDB list literal of directories (`['/a/', '/b/']`) that SQL may
// read and write even though external access stays disabled; empty means none.
int32_t bdk_open(const char *path, size_t path_len, uint32_t flags, uint64_t threads, const char *allowed,
                 size_t allowed_len, uint64_t *out_db, ERR_ARGS) {
    *out_db = 0;
    ERR_RESET();
    duckdb_config cfg = NULL;
    if (duckdb_create_config(&cfg) == DuckDBError) { FAIL(BDK_E_INTERNAL, "cannot create DuckDB config"); return 1; }
    char threads_s[32];
    snprintf(threads_s, sizeof threads_s, "%" PRIu64, threads);
    int ok = 1;
    if (flags & BDK_READ_ONLY) ok &= duckdb_set_config(cfg, "access_mode", "READ_ONLY") == DuckDBSuccess;
    ok &= duckdb_set_config(cfg, "autoinstall_known_extensions", "false") == DuckDBSuccess;
    ok &= duckdb_set_config(cfg, "autoload_known_extensions", "false") == DuckDBSuccess;
    ok &= duckdb_set_config(cfg, "allow_community_extensions", "false") == DuckDBSuccess;
    if (threads) ok &= duckdb_set_config(cfg, "threads", threads_s) == DuckDBSuccess;
    if (!ok) { duckdb_destroy_config(&cfg); FAIL(BDK_E_INTERNAL, "DuckDB refused a configuration option"); return 1; }
    char *p = path_len ? dup_slice(path, path_len) : NULL;
    duckdb_database db = NULL;
    char *open_err = NULL;
    duckdb_state st = duckdb_open_ext(p, &db, cfg, &open_err);
    free(p);
    duckdb_destroy_config(&cfg);
    if (st == DuckDBError) {
        FAIL(BDK_E_CONNECTION, open_err ? open_err : "cannot open database");
        if (open_err) duckdb_free(open_err);
        return 1;
    }
    // `allowed_directories` is not accepted through duckdb_set_config, so the lock-down runs as SQL on a
    // private connection before any caller can connect: allowed folders first, then external access
    // off, then the configuration locked so SQL cannot undo either.
    duckdb_connection c = NULL;
    if (duckdb_connect(db, &c) == DuckDBError) { duckdb_close(&db); FAIL(BDK_E_CONNECTION, "cannot connect"); return 1; }
    size_t cap = allowed_len + 160;
    char *lock = malloc(cap);
    if (!lock) { duckdb_disconnect(&c); duckdb_close(&db); FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
    snprintf(lock, cap, "%s%.*s%sSET enable_external_access = false; SET lock_configuration = true;",
             allowed_len ? "SET allowed_directories = " : "", (int)allowed_len, allowed_len ? allowed : "",
             allowed_len ? "; " : "");
    duckdb_result res;
    memset(&res, 0, sizeof res);
    st = duckdb_query(c, lock, &res);
    free(lock);
    if (st == DuckDBError) {
        FAIL(BDK_E_USAGE, duckdb_result_error(&res));
        duckdb_destroy_result(&res);
        duckdb_disconnect(&c);
        duckdb_close(&db);
        return 1;
    }
    duckdb_destroy_result(&res);
    duckdb_disconnect(&c);
    *out_db = (uint64_t)(uintptr_t)db;
    return 0;
}

void bdk_close(uint64_t db) {
    duckdb_database d = (duckdb_database)(uintptr_t)db;
    if (d) duckdb_close(&d);
}

int32_t bdk_connect(uint64_t db, uint64_t *out_conn) {
    duckdb_connection c = NULL;
    *out_conn = 0;
    if (duckdb_connect((duckdb_database)(uintptr_t)db, &c) == DuckDBError) return 1;
    *out_conn = (uint64_t)(uintptr_t)c;
    return 0;
}

void bdk_disconnect(uint64_t conn) {
    duckdb_connection c = (duckdb_connection)(uintptr_t)conn;
    if (c) duckdb_disconnect(&c);
}

void bdk_interrupt(uint64_t conn) { duckdb_interrupt((duckdb_connection)(uintptr_t)conn); }

int32_t bdk_version(char *out, size_t cap, uint64_t *out_len) {
    const char *v = duckdb_library_version();
    size_t n = strlen(v);
    *out_len = n;
    if (n > cap) return 1;
    memcpy(out, v, n);
    return 0;
}

// ---------------------------------------------------------------- scripts

int32_t bdk_script(uint64_t conn, const char *sql, size_t sql_len, ERR_ARGS) {
    ERR_RESET();
    char *s = dup_slice(sql, sql_len);
    if (!s) { FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
    duckdb_result res;
    memset(&res, 0, sizeof res);
    duckdb_state st = duckdb_query((duckdb_connection)(uintptr_t)conn, s, &res);
    free(s);
    if (st == DuckDBError) {
        const char *m = duckdb_result_error(&res);
        FAIL(classify(duckdb_result_error_type(&res), m), m);
        duckdb_destroy_result(&res);
        return 1;
    }
    duckdb_destroy_result(&res);
    return 0;
}

// ---------------------------------------------------------------- prepared statements

int32_t bdk_prepare(uint64_t conn, const char *sql, size_t sql_len, uint64_t *out_stmt, uint64_t *out_nparams, ERR_ARGS) {
    *out_stmt = 0;
    *out_nparams = 0;
    ERR_RESET();
    char *s = dup_slice(sql, sql_len);
    if (!s) { FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
    duckdb_prepared_statement stmt = NULL;
    duckdb_state st = duckdb_prepare((duckdb_connection)(uintptr_t)conn, s, &stmt);
    free(s);
    if (st == DuckDBError) {
        const char *m = stmt ? duckdb_prepare_error(stmt) : "cannot prepare statement";
        FAIL(classify(DUCKDB_ERROR_INVALID, m), m);
        if (stmt) duckdb_destroy_prepare(&stmt);
        return 1;
    }
    *out_stmt = (uint64_t)(uintptr_t)stmt;
    *out_nparams = duckdb_nparams(stmt);
    return 0;
}

void bdk_finalize(uint64_t stmt) {
    duckdb_prepared_statement s = (duckdb_prepared_statement)(uintptr_t)stmt;
    if (s) duckdb_destroy_prepare(&s);
}

#define STMT(x) ((duckdb_prepared_statement)(uintptr_t)(x))
#define OK(x) ((x) == DuckDBSuccess ? 0 : 1)

int32_t bdk_clear_bindings(uint64_t stmt) { return OK(duckdb_clear_bindings(STMT(stmt))); }
int32_t bdk_bind_null(uint64_t stmt, uint64_t i) { return OK(duckdb_bind_null(STMT(stmt), i)); }
int32_t bdk_bind_bool(uint64_t stmt, uint64_t i, uint8_t v) { return OK(duckdb_bind_boolean(STMT(stmt), i, v != 0)); }
int32_t bdk_bind_i64(uint64_t stmt, uint64_t i, int64_t v) { return OK(duckdb_bind_int64(STMT(stmt), i, v)); }
int32_t bdk_bind_f64(uint64_t stmt, uint64_t i, double v) { return OK(duckdb_bind_double(STMT(stmt), i, v)); }
int32_t bdk_bind_text(uint64_t stmt, uint64_t i, const char *p, size_t n) {
    return OK(duckdb_bind_varchar_length(STMT(stmt), i, n ? p : "", n));
}
int32_t bdk_bind_blob(uint64_t stmt, uint64_t i, const uint8_t *p, size_t n) {
    return OK(duckdb_bind_blob(STMT(stmt), i, n ? (const void *)p : (const void *)"", n));
}

// ---------------------------------------------------------------- results

typedef struct {
    duckdb_result res;
    duckdb_data_chunk pending;
    idx_t ncols;
    duckdb_logical_type *types;
} bdk_result;

int32_t bdk_execute(uint64_t stmt, uint64_t *out_res, int64_t *out_changes, uint64_t *out_ncols, ERR_ARGS) {
    *out_res = 0;
    *out_changes = 0;
    *out_ncols = 0;
    ERR_RESET();
    bdk_result *r = calloc(1, sizeof *r);
    if (!r) { FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
    if (duckdb_execute_prepared(STMT(stmt), &r->res) == DuckDBError) {
        const char *m = duckdb_result_error(&r->res);
        FAIL(classify(duckdb_result_error_type(&r->res), m), m);
        duckdb_destroy_result(&r->res);
        free(r);
        return 1;
    }
    r->ncols = duckdb_column_count(&r->res);
    if (duckdb_result_return_type(r->res) == DUCKDB_RESULT_TYPE_CHANGED_ROWS)
        *out_changes = (int64_t)duckdb_rows_changed(&r->res);
    if (r->ncols) {
        r->types = calloc(r->ncols, sizeof *r->types);
        if (!r->types) { duckdb_destroy_result(&r->res); free(r); FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
        for (idx_t c = 0; c < r->ncols; c++) r->types[c] = duckdb_column_logical_type(&r->res, c);
    }
    *out_res = (uint64_t)(uintptr_t)r;
    *out_ncols = r->ncols;
    return 0;
}

void bdk_result_free(uint64_t res) {
    bdk_result *r = (bdk_result *)(uintptr_t)res;
    if (!r) return;
    if (r->pending) duckdb_destroy_data_chunk(&r->pending);
    for (idx_t c = 0; c < r->ncols; c++) duckdb_destroy_logical_type(&r->types[c]);
    free(r->types);
    duckdb_destroy_result(&r->res);
    free(r);
}

int32_t bdk_column_name(uint64_t res, uint64_t col, char *out, size_t cap, uint64_t *out_len) {
    bdk_result *r = (bdk_result *)(uintptr_t)res;
    const char *n = duckdb_column_name(&r->res, col);
    if (!n) n = "";
    size_t len = strlen(n);
    *out_len = len;
    if (len > cap) return 1;
    memcpy(out, n, len);
    return 0;
}

// ---- text for types with no plain `sql.Val`, in DuckDB's own display form

typedef struct { char *b; size_t cap; size_t n; } sbuf;

static void sb_printf(sbuf *s, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void sb_printf(sbuf *s, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int k = vsnprintf(s->b + s->n, s->n < s->cap ? s->cap - s->n : 0, fmt, ap);
    va_end(ap);
    if (k > 0) s->n += (size_t)k;
    if (s->n >= s->cap) s->n = s->cap - 1;
}

static void sb_date(sbuf *s, int32_t days) {
    if (days == INT32_MAX) { sb_printf(s, "infinity"); return; }
    if (days == -INT32_MAX) { sb_printf(s, "-infinity"); return; }
    duckdb_date d = {days};
    duckdb_date_struct t = duckdb_from_date(d);
    if (t.year <= 0) sb_printf(s, "%04d-%02d-%02d (BC)", 1 - t.year, t.month, t.day);
    else sb_printf(s, "%04d-%02d-%02d", t.year, t.month, t.day);
}

static void sb_frac(sbuf *s, int32_t micros) {
    if (!micros) return;
    char frac[8];
    snprintf(frac, sizeof frac, "%06d", micros);
    int len = 6;
    while (len > 0 && frac[len - 1] == '0') len--;
    frac[len] = 0;
    sb_printf(s, ".%s", frac);
}

static void sb_time(sbuf *s, int64_t micros) {
    duckdb_time t = {micros};
    duckdb_time_struct x = duckdb_from_time(t);
    sb_printf(s, "%02d:%02d:%02d", x.hour, x.min, x.sec);
    sb_frac(s, x.micros);
}

static void sb_timestamp(sbuf *s, int64_t micros, int tz) {
    if (micros == INT64_MAX) { sb_printf(s, "infinity"); return; }
    if (micros == -INT64_MAX) { sb_printf(s, "-infinity"); return; }
    int64_t day = micros / 86400000000LL, rem = micros % 86400000000LL;
    if (rem < 0) { rem += 86400000000LL; day -= 1; }
    sb_date(s, (int32_t)day);
    sb_printf(s, " ");
    sb_time(s, rem);
    if (tz) sb_printf(s, "+00");
}

static void sb_i128(sbuf *s, __int128 v, int scale) {
    char digits[64];
    int nd = 0, neg = v < 0;
    unsigned __int128 u = neg ? (unsigned __int128)0 - (unsigned __int128)v : (unsigned __int128)v;
    do { digits[nd++] = (char)('0' + (int)(u % 10)); u /= 10; } while (u);
    while (nd <= scale) digits[nd++] = '0';
    if (neg) sb_printf(s, "-");
    for (int i = nd - 1; i >= 0; i--) {
        sb_printf(s, "%c", digits[i]);
        if (i == scale && scale > 0) sb_printf(s, ".");
    }
}

static void sb_u128(sbuf *s, unsigned __int128 u) {
    char digits[64];
    int nd = 0;
    do { digits[nd++] = (char)('0' + (int)(u % 10)); u /= 10; } while (u);
    for (int i = nd - 1; i >= 0; i--) sb_printf(s, "%c", digits[i]);
}

static void sb_uuid(sbuf *s, duckdb_hugeint h) {
    uint64_t hi = (uint64_t)h.upper ^ (1ULL << 63), lo = h.lower;
    sb_printf(s, "%08" PRIx64 "-%04" PRIx64 "-%04" PRIx64 "-%04" PRIx64 "-%012" PRIx64,
              hi >> 32, (hi >> 16) & 0xffff, hi & 0xffff, lo >> 48, lo & 0xffffffffffffULL);
}

static void sb_interval(sbuf *s, duckdb_interval iv) {
    int32_t years = iv.months / 12, months = iv.months % 12;
    int any = 0;
    if (years) { sb_printf(s, "%d year%s", years, years == 1 || years == -1 ? "" : "s"); any = 1; }
    if (months) { sb_printf(s, "%s%d month%s", any ? " " : "", months, months == 1 || months == -1 ? "" : "s"); any = 1; }
    if (iv.days) { sb_printf(s, "%s%d day%s", any ? " " : "", iv.days, iv.days == 1 || iv.days == -1 ? "" : "s"); any = 1; }
    if (iv.micros || !any) {
        int64_t m = iv.micros;
        if (any) sb_printf(s, " ");
        if (m < 0) { sb_printf(s, "-"); m = -m; }
        int64_t h = m / 3600000000LL;
        m -= h * 3600000000LL;
        int64_t mi = m / 60000000LL;
        m -= mi * 60000000LL;
        sb_printf(s, "%02" PRId64 ":%02" PRId64 ":%02" PRId64, h, mi, m / 1000000LL);
        sb_frac(s, (int32_t)(m % 1000000LL));
    }
}

typedef struct { uint8_t *out; size_t cap; size_t at; } packer;

static void put_u8(packer *p, uint8_t v) { if (p->out && p->at < p->cap) p->out[p->at] = v; p->at += 1; }
static void put_u32(packer *p, uint32_t v) { for (int i = 0; i < 4; i++) put_u8(p, (uint8_t)(v >> (8 * i))); }
static void put_u64(packer *p, uint64_t v) { for (int i = 0; i < 8; i++) put_u8(p, (uint8_t)(v >> (8 * i))); }
static void put_bytes(packer *p, const void *src, size_t n) {
    if (p->out && p->at + n <= p->cap && n) memcpy(p->out + p->at, src, n);
    p->at += n;
}
static void put_int(packer *p, int64_t v) { put_u8(p, TAG_INT); put_u64(p, (uint64_t)v); }
static void put_real(packer *p, double v) { uint64_t bits; memcpy(&bits, &v, 8); put_u8(p, TAG_REAL); put_u64(p, bits); }
static void put_text(packer *p, uint8_t tag, const char *s, size_t n) { put_u8(p, tag); put_u32(p, (uint32_t)n); put_bytes(p, s, n); }
static void put_sb(packer *p, sbuf *s) { put_text(p, TAG_TEXT, s->b, s->n); }

static const char *type_name(duckdb_type t) {
    switch (t) {
    case DUCKDB_TYPE_LIST: return "LIST";
    case DUCKDB_TYPE_STRUCT: return "STRUCT";
    case DUCKDB_TYPE_MAP: return "MAP";
    case DUCKDB_TYPE_ARRAY: return "ARRAY";
    case DUCKDB_TYPE_UNION: return "UNION";
    case DUCKDB_TYPE_BIT: return "BIT";
    case DUCKDB_TYPE_BIGNUM: return "BIGNUM";
    case DUCKDB_TYPE_TIME_TZ: return "TIMETZ";
    case DUCKDB_TYPE_GEOMETRY: return "GEOMETRY";
    case DUCKDB_TYPE_VARIANT: return "VARIANT";
    default: return "UNKNOWN";
    }
}

static void pack_cell(packer *p, duckdb_logical_type lt, duckdb_vector vec, idx_t row) {
    uint64_t *valid = duckdb_vector_get_validity(vec);
    if (valid && !duckdb_validity_row_is_valid(valid, row)) { put_u8(p, TAG_NULL); return; }
    void *data = duckdb_vector_get_data(vec);
    char text[160];
    sbuf s = {text, sizeof text, 0};
    text[0] = 0;
    switch (duckdb_get_type_id(lt)) {
    case DUCKDB_TYPE_BOOLEAN: put_u8(p, TAG_BOOL); put_u8(p, ((bool *)data)[row] ? 1 : 0); return;
    case DUCKDB_TYPE_TINYINT: put_int(p, ((int8_t *)data)[row]); return;
    case DUCKDB_TYPE_SMALLINT: put_int(p, ((int16_t *)data)[row]); return;
    case DUCKDB_TYPE_INTEGER: put_int(p, ((int32_t *)data)[row]); return;
    case DUCKDB_TYPE_BIGINT: put_int(p, ((int64_t *)data)[row]); return;
    case DUCKDB_TYPE_UTINYINT: put_int(p, ((uint8_t *)data)[row]); return;
    case DUCKDB_TYPE_USMALLINT: put_int(p, ((uint16_t *)data)[row]); return;
    case DUCKDB_TYPE_UINTEGER: put_int(p, ((uint32_t *)data)[row]); return;
    case DUCKDB_TYPE_UBIGINT: {
        uint64_t v = ((uint64_t *)data)[row];
        if (v <= (uint64_t)INT64_MAX) { put_int(p, (int64_t)v); return; }
        sb_printf(&s, "%" PRIu64, v);
        put_sb(p, &s);
        return;
    }
    case DUCKDB_TYPE_FLOAT: put_real(p, ((float *)data)[row]); return;
    case DUCKDB_TYPE_DOUBLE: put_real(p, ((double *)data)[row]); return;
    case DUCKDB_TYPE_VARCHAR:
    case DUCKDB_TYPE_BLOB: {
        duckdb_string_t *str = &((duckdb_string_t *)data)[row];
        uint8_t tag = duckdb_get_type_id(lt) == DUCKDB_TYPE_VARCHAR ? TAG_TEXT : TAG_BYTES;
        put_text(p, tag, duckdb_string_t_data(str), duckdb_string_t_length(*str));
        return;
    }
    case DUCKDB_TYPE_DATE: sb_date(&s, ((duckdb_date *)data)[row].days); break;
    case DUCKDB_TYPE_TIME: sb_time(&s, ((duckdb_time *)data)[row].micros); break;
    case DUCKDB_TYPE_TIMESTAMP: sb_timestamp(&s, ((duckdb_timestamp *)data)[row].micros, 0); break;
    case DUCKDB_TYPE_TIMESTAMP_TZ: sb_timestamp(&s, ((duckdb_timestamp *)data)[row].micros, 1); break;
    case DUCKDB_TYPE_TIMESTAMP_S:
    case DUCKDB_TYPE_TIMESTAMP_MS:
    case DUCKDB_TYPE_TIMESTAMP_NS: {
        int64_t v = ((int64_t *)data)[row];
        duckdb_type t = duckdb_get_type_id(lt);
        if (v != INT64_MAX && v != -INT64_MAX)
            v = t == DUCKDB_TYPE_TIMESTAMP_S ? v * 1000000 : t == DUCKDB_TYPE_TIMESTAMP_MS ? v * 1000 : v / 1000;
        sb_timestamp(&s, v, 0);
        break;
    }
    case DUCKDB_TYPE_INTERVAL: sb_interval(&s, ((duckdb_interval *)data)[row]); break;
    // 128-bit integers (what `sum` and `count`-like aggregates of integers return) arrive as `Int` when
    // the value fits in i64 and as exact decimal text when it does not, like UBIGINT above.
    case DUCKDB_TYPE_HUGEINT: {
        duckdb_hugeint h = ((duckdb_hugeint *)data)[row];
        __int128 v = (__int128)(((unsigned __int128)(uint64_t)h.upper << 64) | h.lower);
        if (v >= INT64_MIN && v <= INT64_MAX) { put_int(p, (int64_t)v); return; }
        sb_i128(&s, v, 0);
        break;
    }
    case DUCKDB_TYPE_UHUGEINT: {
        duckdb_uhugeint h = ((duckdb_uhugeint *)data)[row];
        unsigned __int128 v = ((unsigned __int128)h.upper << 64) | h.lower;
        if (v <= (unsigned __int128)INT64_MAX) { put_int(p, (int64_t)v); return; }
        sb_u128(&s, v);
        break;
    }
    case DUCKDB_TYPE_UUID: sb_uuid(&s, ((duckdb_hugeint *)data)[row]); break;
    case DUCKDB_TYPE_DECIMAL: {
        __int128 v;
        switch (duckdb_decimal_internal_type(lt)) {
        case DUCKDB_TYPE_SMALLINT: v = ((int16_t *)data)[row]; break;
        case DUCKDB_TYPE_INTEGER: v = ((int32_t *)data)[row]; break;
        case DUCKDB_TYPE_BIGINT: v = ((int64_t *)data)[row]; break;
        default: {
            duckdb_hugeint h = ((duckdb_hugeint *)data)[row];
            v = (__int128)(((unsigned __int128)(uint64_t)h.upper << 64) | h.lower);
        }
        }
        sb_i128(&s, v, duckdb_decimal_scale(lt));
        break;
    }
    case DUCKDB_TYPE_ENUM: {
        idx_t i;
        switch (duckdb_enum_internal_type(lt)) {
        case DUCKDB_TYPE_UTINYINT: i = ((uint8_t *)data)[row]; break;
        case DUCKDB_TYPE_USMALLINT: i = ((uint16_t *)data)[row]; break;
        default: i = ((uint32_t *)data)[row];
        }
        char *v = duckdb_enum_dictionary_value(lt, i);
        put_text(p, TAG_TEXT, v ? v : "", v ? strlen(v) : 0);
        if (v) duckdb_free(v);
        return;
    }
    default: {
        const char *n = type_name(duckdb_get_type_id(lt));
        put_text(p, TAG_UNSUPPORTED, n, strlen(n));
        return;
    }
    }
    put_sb(p, &s);
}

static size_t pack_chunk(bdk_result *r, duckdb_data_chunk chunk, uint8_t *out, size_t cap) {
    packer p = {out, cap, 0};
    idx_t rows = duckdb_data_chunk_get_size(chunk);
    for (idx_t row = 0; row < rows; row++)
        for (idx_t c = 0; c < r->ncols; c++)
            pack_cell(&p, r->types[c], duckdb_data_chunk_get_vector(chunk, c), row);
    return p.at;
}

// Pack the next chunk of `res` into `out`. Returns 0 at the end of the result; 2 with `*out_len`
// bytes and `*out_rows` rows packed; 1 when `out` is too small, with `*out_len` the size needed and
// the chunk kept for the next call.
int32_t bdk_fetch(uint64_t res, uint8_t *out, size_t cap, uint64_t *out_len, uint64_t *out_rows) {
    bdk_result *r = (bdk_result *)(uintptr_t)res;
    *out_len = 0;
    *out_rows = 0;
    duckdb_data_chunk chunk = r->pending;
    r->pending = NULL;
    if (!chunk) chunk = duckdb_fetch_chunk(r->res);
    if (!chunk) return 0;
    size_t need = pack_chunk(r, chunk, NULL, 0);
    if (need > cap) { r->pending = chunk; *out_len = need; return 1; }
    pack_chunk(r, chunk, out, cap);
    *out_len = need;
    *out_rows = duckdb_data_chunk_get_size(chunk);
    duckdb_destroy_data_chunk(&chunk);
    return 2;
}

// ---------------------------------------------------------------- appender

int32_t bdk_appender_open(uint64_t conn, const char *table, size_t table_len, uint64_t *out_app, ERR_ARGS) {
    *out_app = 0;
    ERR_RESET();
    char *t = dup_slice(table, table_len);
    if (!t) { FAIL(BDK_E_INTERNAL, "out of memory"); return 1; }
    duckdb_appender app = NULL;
    duckdb_state st = duckdb_appender_create((duckdb_connection)(uintptr_t)conn, NULL, t, &app);
    free(t);
    if (st == DuckDBError) {
        const char *m = app ? duckdb_appender_error(app) : "cannot create appender";
        FAIL(classify(DUCKDB_ERROR_INVALID, m), m);
        if (app) duckdb_appender_destroy(&app);
        return 1;
    }
    *out_app = (uint64_t)(uintptr_t)app;
    return 0;
}

static uint64_t rd_u64(const uint8_t *p) { uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static uint32_t rd_u32(const uint8_t *p) { uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }

// Append one row of packed cells (the result tags; TAG_UNSUPPORTED is refused).
int32_t bdk_appender_row(uint64_t app, const uint8_t *row, size_t len, ERR_ARGS) {
    duckdb_appender a = (duckdb_appender)(uintptr_t)app;
    ERR_RESET();
    size_t at = 0;
    while (at < len) {
        uint8_t tag = row[at++];
        duckdb_state st;
        if (tag == TAG_NULL) st = duckdb_append_null(a);
        else if (tag == TAG_BOOL && at + 1 <= len) { st = duckdb_append_bool(a, row[at] != 0); at += 1; }
        else if (tag == TAG_INT && at + 8 <= len) { st = duckdb_append_int64(a, (int64_t)rd_u64(row + at)); at += 8; }
        else if (tag == TAG_REAL && at + 8 <= len) {
            uint64_t bits = rd_u64(row + at);
            double d;
            memcpy(&d, &bits, 8);
            st = duckdb_append_double(a, d);
            at += 8;
        } else if ((tag == TAG_TEXT || tag == TAG_BYTES) && at + 4 <= len && at + 4 + rd_u32(row + at) <= len) {
            uint32_t n = rd_u32(row + at);
            at += 4;
            st = tag == TAG_TEXT ? duckdb_append_varchar_length(a, (const char *)(row + at), n)
                                 : duckdb_append_blob(a, row + at, n);
            at += n;
        } else {
            FAIL(BDK_E_INTERNAL, "malformed packed row");
            return 1;
        }
        if (st == DuckDBError) { const char *m = duckdb_appender_error(a); FAIL(classify(DUCKDB_ERROR_INVALID, m), m); return 1; }
    }
    if (duckdb_appender_end_row(a) == DuckDBError) {
        const char *m = duckdb_appender_error(a);
        FAIL(classify(DUCKDB_ERROR_INVALID, m), m);
        return 1;
    }
    return 0;
}

// Flush and destroy the appender. With `commit == 0`, drop its buffered rows instead.
int32_t bdk_appender_close(uint64_t app, uint8_t commit, ERR_ARGS) {
    duckdb_appender a = (duckdb_appender)(uintptr_t)app;
    ERR_RESET();
    int32_t rc = 0;
    if (commit) {
        if (duckdb_appender_close(a) == DuckDBError) {
            const char *m = duckdb_appender_error(a);
            FAIL(classify(DUCKDB_ERROR_INVALID, m), m);
            rc = 1;
        }
    } else {
        duckdb_appender_clear(a);
    }
    duckdb_appender_destroy(&a);
    return rc;
}
