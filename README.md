# duckdb

[DuckDB](https://duckdb.org) for [Blood](https://blood-lang.org). DuckDB's library is not linked: your
program says where it is, and it is loaded from there. So a program can start without it, and ask before
it downloads 19 MB.

Early development: the API will change. Tested with DuckDB 2.0.1, on macOS (arm64) with Blood 0.0.25.

## Install

Add this to `package.blood`, then run `blood pkg lock`. `allow_ffi` is needed because the package
calls C.

```blood
deps: [
    Dep { name: "duckdb", source: .Git { url: "https://github.com/k11q/duckdb.git", tag: "v0.1.0" }, allow_ffi: true }
]
```

Then get `libduckdb.dylib` (65 MB) out of
`https://github.com/duckdb/duckdb/releases/download/v2.0.1/duckdb-shared-libs-osx-ARCH.tar.gz`. Check the
SHA-256 of the archive before you use it, because a library can do all that your program can:

| ARCH | SHA-256 |
| --- | --- |
| `arm64` | `d71e4800350f1135bc3f80a2e5cbcc01e199ca03759edf5a376db308b514b341` |
| `amd64` | `e12f174ef01575590ec6e27a5d475308680a9e15292691623d9848c0fc5a9ba8` |

## Use

```blood
fn print_users(path: str) needs { duckdb.Sys, std.sys.Stdio } fails { duckdb.Error } {
    duckdb.load("/path/to/libduckdb.dylib")?
    let db = duckdb.Db.open(path, .ReadOnly, [])?
    defer db.close()
    let users = db.prepare("select id, name from users where id > ?")?
    defer users.finalize()
    users.bind(1, .Some("10"))?
    while users.step()? {
        std.sys.Stdio.eprintln("${users.preview(0, 100)}: ${users.preview(1, 100)}")
    }
}
```

- `load` is needed once. Only versions 2.0.x are accepted.
- `Db.open` takes `.ReadOnly`, `.ReadWrite` or `.Create`, and an absolute path or `:memory:`.
- `Db.read` runs a statement and keeps at most as many rows as you say. `Stmt.step` goes through any
  number of rows, and only a few thousand are in memory at a time.
- Values are text as DuckDB writes them, with all digits, or bytes for a blob. `Stmt.columns` tells the
  name, type and rough kind of each column, from the first `step` on.
- Parameters are text or NULL, and DuckDB turns them into the type it needs.
- `Db.split` splits text into statements. `Db.prepare` takes exactly one.
- `Db.changes` counts the rows that the last statement changed.
- `Db.set_time_limit` stops statements that run too long. A `Stopper` stops them from another thread.
- `Error.kind` tells whether the library is missing, the file is open elsewhere, or you stopped it.
- `duckdb.quote_name` makes a table or column name safe to put in SQL.

**A statement that changes data and returns rows must run to its end**, or DuckDB undoes it. `Db.read`
and `Db.run` do that. If you leave the rows of `Stmt.step` early, call `Stmt.finish`.

## Security

Statements cannot read or write other files, use the network, load extensions or change settings. To
allow that, give `Db.open` other settings, such as `[("enable_external_access", "true")]` or
`[("lock_configuration", "false")]`. Other settings go there too, such as `TimeZone` or `memory_limit`.

## Limits

- One program at a time can change a file. While it is open for that, others cannot even read it: the
  error has the kind `Locked` and names the program. The same file twice in your own program is also
  `Locked`, so use one `Db` for it.
- macOS drops the lock on a file when your program opens and closes that file in any other way, also
  through a hard link. Do not read a database file yourself while it is open here.
- A few statements stop late or not at all, such as a join of two large tables on nothing but an
  inequality, because DuckDB does not look. The time limit is only looked at between pieces of work.
- One statement of a database runs at a time. `Stmt.step` finds mistakes such as a missing table, not
  `Db.prepare`.
- Parameters are `?` or `$1`, not `$name`.
- A file with `?` in its name can be read but not changed.
- What does not fit into memory goes to a directory of its own in `$TMPDIR`.
- Uses the new C API of DuckDB 2.0, which DuckDB still calls unstable. Another version of it needs
  another version of this package.
- Not tested on Intel Macs.

## Test

```sh
./check.sh
```

This downloads DuckDB into `.duckdb` the first time, unless `DUCKDB_LIBRARY` is the path of its library.
