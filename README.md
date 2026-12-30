# duckdb for Blood

A [DuckDB](https://duckdb.org) adapter for [Blood](https://github.com/anomalyco/blood)'s `sql` package. It
provides `sql.Db`, so `sql.query_as`, `sql.query_one`, `sql.exec`, `sql.returning_*`, `sql.tx` and
`sql.migrate` work on DuckDB just as they do on `sql.sqlite` and `sql.pg`.

DuckDB is an in-process analytical database: like SQLite it runs inside your program, in memory or in one
file, but it is built for scans, aggregates and joins over many rows, and it reads JSON, CSV and Parquet
files directly with SQL.

Status: early (0.1). Tested with Blood 0.0.28 and DuckDB 2.0.1 on macOS (Apple silicon).

## Read JSON files with SQL

```blood
@derive(Eq, Show, sql.Row)
priv struct Log {
    priv level: str,
    priv log: str,
}

pub fn main() fails { std.sys.IoError, sql.Error } {
    provide { std.sys.Host, duckdb.Sys } {
        let dir = "/srv/logs"
        provide { duckdb.Open(":memory:", allow_dirs: [dir]) } {
            let logs = sql.query_as<Log>("SELECT level, log FROM read_json(?)", [sql.text("/srv/logs/logs.json")])?
            sql.exec_script("COPY (SELECT * FROM '/srv/logs/logs.json') TO '/srv/logs/logs.parquet' (COMPRESSION zstd)")?
        }
    }
}
```

The full program is [`examples/json_to_parquet.blood`](examples/json_to_parquet.blood):

```sh
blood run duckdb_examples.main            # uses $TMPDIR/blood-duckdb-demo
blood run duckdb_examples.main -- /abs/dir
```

```
DuckDB v2.0.1, reading /tmp/blood-duckdb-demo/logs.json
  info: log text
  warn: log text 2
  info: log text 3
  2 × info
  1 × warn
wrote 3 rows to /tmp/blood-duckdb-demo/logs.parquet
reading /etc/hosts: refused
```

## Install

You need libduckdb. On macOS: `brew install duckdb`. On Linux, unpack `libduckdb-linux-*.zip` from
[DuckDB's releases](https://github.com/duckdb/duckdb/releases) into `/usr/local/lib`.

```sh
blood pkg add github:tacman/blood-duckdb@v0.1.0 --name duckdb --caps Clock,Fs --allow-ffi
blood pkg add sql --caps Clock
```

That gives `package.blood`:

```blood
deps: [
    Dep { name: "duckdb", source: .Git { url: "https://github.com/tacman/blood-duckdb.git", tag: "v0.1.0" }, caps: [.Clock, .Fs], allow_ffi: true }
    Dep { name: "sql", source: .Blood, caps: [.Clock] }
]
```

Add `sql` too, since your code calls `sql.query_as` and the rest directly. The package's only unsafe code
is the C shim in `shim/duckdb_shim.c`, which is why it needs `allow_ffi`. Blood code holds no raw
pointers.

## Layers

Every layer provides `sql.Db` and `duckdb.Engine`, and needs `duckdb.Sys` (the C binding) beside it.
Blood lets only `main` or a test provide a C service, so provide both there. Helper functions then ask for
`needs { sql.Db }` (and `duckdb.Engine` if they use it).

| Layer | What it opens |
|---|---|
| `duckdb.Memory` | A private in-memory database (DuckDB's `:memory:`). No files, no network. |
| `duckdb.MemoryWith(threads:, stmt_cache:, migrations:)` | The same, with options and `sql.migrate` migrations applied first. |
| `duckdb.Open(path, read_only:, threads:, allow_dirs:, stmt_cache:, migrations:)` | A database file (created if missing), or `":memory:"`. Needs `std.sys.Fs`. |

```blood
provide { duckdb.Sys, duckdb.Memory } {
    sql.exec_script("CREATE TABLE t(n INTEGER)")?
    let _ = sql.exec("INSERT INTO t VALUES (?), (?)", [sql.int(1), sql.int(2)])?
    assert sql.scalar<i64>("SELECT sum(n) FROM t", [])? == 3
}
```

`duckdb.Engine` adds:

- `append(table, rows)`: bulk load with DuckDB's Appender, much faster than `INSERT`. All or nothing.
- `last_error()`: DuckDB's message for the most recent failure. `sql.Error` carries only the kind.

`duckdb.library_version()` returns the linked libduckdb version, such as `v2.0.1`.

## Files and the network

DuckDB can read and write files and URLs from SQL. This adapter turns that off: it sets
`enable_external_access = false`, turns off extension autoload, autoinstall and community extensions,
and then sets `lock_configuration = true`, so SQL cannot turn any of it back on.

`Open(..., allow_dirs: [...])` lets SQL read and write files in the listed folders (`read_json`,
`read_csv`, `read_parquet`, `COPY ... TO`) and nowhere else. Since `Open` needs `std.sys.Fs`, a program
must hold file access to use it. Network reads (`httpfs`) are not available.

## Values

| DuckDB | `sql.Val` |
|---|---|
| `NULL` | `Null` |
| `BOOLEAN` | `Bool` |
| `TINYINT` ... `BIGINT`, `UTINYINT` ... `UINTEGER` | `Int` |
| `UBIGINT`, `HUGEINT`, `UHUGEINT` | `Int` when the value fits in i64, otherwise exact decimal `Text` |
| `FLOAT`, `DOUBLE` | `Real` |
| `VARCHAR` | `Text` |
| `BLOB` | `Bytes` |
| `DECIMAL` | exact `Text`, such as `"12.50"` |
| `DATE`, `TIME`, `TIMESTAMP*`, `INTERVAL` | `Text` in DuckDB's own format, such as `"2026-12-30 16:20:01.25"` |
| `UUID`, `ENUM` | `Text` |
| `LIST`, `STRUCT`, `MAP`, `ARRAY`, `UNION` | not decoded: the row fails `Decode`. Cast it in SQL (`::VARCHAR`, `to_json(...)`) |

`sum()` of an integer column returns `HUGEINT` in DuckDB, so the i64 rule above lets
`sql.scalar<i64>("SELECT sum(n) ...")` work.

Parameters bind as their own types. `?`, `?1` and `$1` placeholders all work. `Ext` values tagged
`Dialect.Duckdb` bind as text and DuckDB casts them.

## Transactions

`sql.tx`, `sql.tx_write` and `sql.Db.begin(mode)` work. `TxMode.ReadOnly` runs `BEGIN TRANSACTION READ
ONLY`. The other modes all run `BEGIN TRANSACTION`, since DuckDB has one kind.

DuckDB has no savepoints, so transactions cannot nest. A nested `sql.tx` under `sql.InTx` fails
`sql.Error.Usage`, and the outer transaction rolls back. Running helpers flat inside one transaction with
`sql.InTx(tx.id())` works.

Each layer holds one DuckDB connection. A transaction owns it from `begin` to `commit` or `rollback`: other
calls made meanwhile without the transaction's ID fail `sql.Error.Busy` rather than waiting.

## Errors

| DuckDB | `sql.Error` |
|---|---|
| unique or primary key | `UniqueViolation` |
| foreign key | `ForeignKeyViolation` |
| `NOT NULL`, `CHECK` | `Constraint` |
| parser | `Syntax { at: 0 }` |
| write conflict between transactions | `Busy` |
| interrupted | `Timeout` |
| unknown table or column, refused file access, wrong parameter count, nested transaction | `Usage` |
| failed `COMMIT` | `Transaction` |
| connection and I/O | `Connection` |

## Build and test

```sh
blood test                 # Blood tests, against an in-memory DuckDB
shim/test/run.sh           # the C shim's own tests
```

`include_dirs` must stay inside the package, so `vendor/include/duckdb.h` is a copy of DuckDB 2.0.1's
header. The shim uses only the stable C API, so newer 2.x libraries work with it.

On macOS the linker may warn that Homebrew's libduckdb was built for a newer macOS. The warning is
harmless.

## Licence

MIT, like DuckDB and Blood. See [LICENSE](LICENSE) and [THIRD_PARTY.md](THIRD_PARTY.md).
