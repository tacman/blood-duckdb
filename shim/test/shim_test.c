// Plain-C test of duckdb_shim.c: run queries through the shim and check the packed cells.
// Build and run: shim/test/run.sh
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int32_t bdk_open(const char *, size_t, uint32_t, uint64_t, const char *, size_t, uint64_t *, char *, size_t, uint64_t *, int32_t *);
void bdk_close(uint64_t);
int32_t bdk_connect(uint64_t, uint64_t *);
void bdk_disconnect(uint64_t);
int32_t bdk_script(uint64_t, const char *, size_t, char *, size_t, uint64_t *, int32_t *);
int32_t bdk_prepare(uint64_t, const char *, size_t, uint64_t *, uint64_t *, char *, size_t, uint64_t *, int32_t *);
void bdk_finalize(uint64_t);
int32_t bdk_bind_i64(uint64_t, uint64_t, int64_t);
int32_t bdk_bind_text(uint64_t, uint64_t, const char *, size_t);
int32_t bdk_execute(uint64_t, uint64_t *, int64_t *, uint64_t *, char *, size_t, uint64_t *, int32_t *);
int32_t bdk_fetch(uint64_t, uint8_t *, size_t, uint64_t *, uint64_t *);
void bdk_result_free(uint64_t);
int32_t bdk_appender_open(uint64_t, const char *, size_t, uint64_t *, char *, size_t, uint64_t *, int32_t *);
int32_t bdk_appender_row(uint64_t, const uint8_t *, size_t, char *, size_t, uint64_t *, int32_t *);
int32_t bdk_appender_close(uint64_t, uint8_t, char *, size_t, uint64_t *, int32_t *);

static int failures = 0;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

static char err[512];
static uint64_t err_len;
static int32_t err_kind;

// Decode packed cells as "|"-joined text: NULL, true/false, ints, reals, text, x<hex> for bytes, !TYPE.
static void render(const uint8_t *p, size_t n, char *out) {
    size_t at = 0;
    out[0] = 0;
    while (at < n) {
        if (out[0]) strcat(out, "|");
        uint8_t tag = p[at++];
        char cell[256];
        if (tag == 0) strcpy(cell, "NULL");
        else if (tag == 1) { strcpy(cell, p[at] ? "true" : "false"); at += 1; }
        else if (tag == 2 || tag == 3) {
            uint64_t v = 0;
            for (int i = 7; i >= 0; i--) v = (v << 8) | p[at + i];
            at += 8;
            if (tag == 2) snprintf(cell, sizeof cell, "%lld", (long long)(int64_t)v);
            else { double d; memcpy(&d, &v, 8); snprintf(cell, sizeof cell, "%g", d); }
        } else {
            uint32_t len = p[at] | p[at + 1] << 8 | p[at + 2] << 16 | (uint32_t)p[at + 3] << 24;
            at += 4;
            if (tag == 5) { strcpy(cell, "x"); for (uint32_t i = 0; i < len; i++) sprintf(cell + 1 + 2 * i, "%02x", p[at + i]); }
            else { cell[0] = tag == 6 ? '!' : 0; memcpy(cell + (tag == 6), p + at, len); cell[len + (tag == 6)] = 0; }
            at += len;
        }
        strcat(out, cell);
    }
}

static void query_is(uint64_t conn, const char *sql, const char *want) {
    uint64_t stmt, np, res, ncols;
    int64_t changes;
    if (bdk_prepare(conn, sql, strlen(sql), &stmt, &np, err, sizeof err, &err_len, &err_kind)) {
        fprintf(stderr, "FAIL prepare %s: %.*s\n", sql, (int)err_len, err);
        failures++;
        return;
    }
    if (bdk_execute(stmt, &res, &changes, &ncols, err, sizeof err, &err_len, &err_kind)) {
        fprintf(stderr, "FAIL execute %s: %.*s\n", sql, (int)err_len, err);
        failures++;
        bdk_finalize(stmt);
        return;
    }
    uint8_t buf[4096];
    uint64_t len, rows;
    char got[4096];
    int rc = bdk_fetch(res, buf, sizeof buf, &len, &rows);
    if (rc == 2) render(buf, len, got); else strcpy(got, "<none>");
    if (strcmp(got, want) != 0) { fprintf(stderr, "FAIL %s\n  got  %s\n  want %s\n", sql, got, want); failures++; }
    bdk_result_free(res);
    bdk_finalize(stmt);
}

static int32_t kind_of(uint64_t conn, const char *sql) {
    return bdk_script(conn, sql, strlen(sql), err, sizeof err, &err_len, &err_kind) ? err_kind : 0;
}

int main(void) {
    uint64_t db, conn;
    CHECK(bdk_open(NULL, 0, 0, 1, NULL, 0, &db, err, sizeof err, &err_len, &err_kind) == 0);
    CHECK(bdk_connect(db, &conn) == 0);

    query_is(conn, "SELECT 1::TINYINT, -2::BIGINT, 3::UINTEGER, 18446744073709551615::UBIGINT",
             "1|-2|3|18446744073709551615");
    query_is(conn, "SELECT true, 1.5::DOUBLE, 'héllo', NULL, '\\x01\\xff'::BLOB", "true|1.5|héllo|NULL|x01ff");
    query_is(conn, "SELECT 12.50::DECIMAL(12,2), -0.05::DECIMAL(4,2), 170141183460469231731687303715884105727::HUGEINT",
             "12.50|-0.05|170141183460469231731687303715884105727");
    query_is(conn, "SELECT DATE '2026-09-01', TIME '12:34:56.5', TIMESTAMP '2026-12-30 16:20:01.25'",
             "2026-09-01|12:34:56.5|2026-12-30 16:20:01.25");
    query_is(conn, "SELECT '6ba7b810-9dad-11d1-80b4-00c04fd430c8'::UUID, INTERVAL 1 YEAR + INTERVAL 2 DAY + INTERVAL 3 HOUR",
             "6ba7b810-9dad-11d1-80b4-00c04fd430c8|1 year 2 days 03:00:00");
    query_is(conn, "SELECT 'b'::ENUM('a','b'), [1,2]", "b|!LIST");

    CHECK(kind_of(conn, "CREATE TABLE t(id INTEGER PRIMARY KEY, name VARCHAR NOT NULL)") == 0);
    CHECK(kind_of(conn, "INSERT INTO t VALUES (1, 'a')") == 0);
    CHECK(kind_of(conn, "INSERT INTO t VALUES (1, 'b')") == 4);    // unique
    CHECK(kind_of(conn, "INSERT INTO t VALUES (2, NULL)") == 6);   // constraint
    CHECK(kind_of(conn, "SELEC 1") == 7);                          // syntax
    CHECK(kind_of(conn, "SELECT * FROM nope") == 11);              // usage (catalog)
    CHECK(kind_of(conn, "SELECT * FROM read_csv('/etc/hosts')") == 11); // permission refused
    CHECK(kind_of(conn, "SET enable_external_access = true") != 0);     // configuration locked
    CHECK(kind_of(conn, "BEGIN; SAVEPOINT sp_1") == 7);            // no savepoints in DuckDB
    CHECK(kind_of(conn, "ROLLBACK") == 0);

    // Bound parameters and changed-row counts.
    uint64_t stmt, np, res, ncols;
    int64_t changes;
    const char *ins = "INSERT INTO t VALUES ($1, ?2)";
    CHECK(bdk_prepare(conn, ins, strlen(ins), &stmt, &np, err, sizeof err, &err_len, &err_kind) == 0);
    CHECK(np == 2);
    CHECK(bdk_bind_i64(stmt, 1, 7) == 0);
    CHECK(bdk_bind_text(stmt, 2, "seven", 5) == 0);
    CHECK(bdk_execute(stmt, &res, &changes, &ncols, err, sizeof err, &err_len, &err_kind) == 0);
    CHECK(changes == 1);
    bdk_result_free(res);
    bdk_finalize(stmt);

    // Appender, then a result bigger than one buffer.
    uint64_t app;
    CHECK(bdk_appender_open(conn, "t", 1, &app, err, sizeof err, &err_len, &err_kind) == 0);
    for (int i = 100; i < 5100; i++) {
        uint8_t row[32];
        size_t n = 0;
        row[n++] = 2;
        for (int b = 0; b < 8; b++) row[n++] = (uint8_t)((uint64_t)i >> (8 * b));
        row[n++] = 4; row[n++] = 1; row[n++] = 0; row[n++] = 0; row[n++] = 0; row[n++] = 'x';
        CHECK(bdk_appender_row(app, row, n, err, sizeof err, &err_len, &err_kind) == 0);
    }
    CHECK(bdk_appender_close(app, 1, err, sizeof err, &err_len, &err_kind) == 0);
    query_is(conn, "SELECT count(*), sum(id) FROM t", "5002|12997508");

    const char *all = "SELECT id, name FROM t ORDER BY id";
    CHECK(bdk_prepare(conn, all, strlen(all), &stmt, &np, err, sizeof err, &err_len, &err_kind) == 0);
    CHECK(bdk_execute(stmt, &res, &changes, &ncols, err, sizeof err, &err_len, &err_kind) == 0);
    uint8_t small[64];
    uint64_t len, rows, total = 0;
    int rc;
    while ((rc = bdk_fetch(res, small, sizeof small, &len, &rows)) != 0) {
        if (rc == 1) {
            uint8_t *big = malloc(len);
            CHECK(bdk_fetch(res, big, len, &len, &rows) == 2);
            free(big);
        }
        total += rows;
    }
    CHECK(total == 5002);
    bdk_result_free(res);
    bdk_finalize(stmt);

    bdk_disconnect(conn);
    bdk_close(db);

    // An allowed directory is readable and writable; everything else stays refused.
    const char *dir = getenv("BDK_TEST_DIR");
    if (dir) {
        char list[1024], sql[2048];
        snprintf(list, sizeof list, "['%s/']", dir);
        if (bdk_open(NULL, 0, 0, 1, list, strlen(list), &db, err, sizeof err, &err_len, &err_kind)) { fprintf(stderr, "open: %.*s\n", (int)err_len, err); return 1; }
        CHECK(bdk_connect(db, &conn) == 0);
        snprintf(sql, sizeof sql, "COPY (SELECT 42 AS n) TO '%s/n.parquet'", dir);
        CHECK(kind_of(conn, sql) == 0);
        snprintf(sql, sizeof sql, "SELECT n FROM '%s/n.parquet'", dir);
        query_is(conn, sql, "42");
        CHECK(kind_of(conn, "SELECT * FROM read_csv('/etc/hosts')") == 11);
        CHECK(kind_of(conn, "INSTALL httpfs") == 11);
        bdk_disconnect(conn);
        bdk_close(db);
    }
    if (failures) { fprintf(stderr, "%d failure(s)\n", failures); return 1; }
    printf("shim_test: ok\n");
    return 0;
}
