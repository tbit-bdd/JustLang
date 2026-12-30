# Official libraries

Since 2.0 the core has no networking and no database code. Both live in `libs/` and are added only when you need them.

| Library | Functions | Needs |
|---|---|---|
| `libs/sqlite` | `db_*` | nothing (SQLite is bundled) |
| `libs/http` | `http_get`, `http_post` | Mbed TLS for `https://`, nothing for `http://` |

There are two ways to use a library.

## A. Plugin, loaded by a script

```just
if (!load_plugin("just_sqlite")) { throw "just_sqlite is missing" }
let db = db_open("game.db")
```

`load_plugin(name)` returns `false` if the file cannot be loaded. On Linux and macOS it opens `./name.so`
in the **current working directory**. On Windows it opens `name.dll` using the system DLL search order.
The interpreter needs the `JUST_CAP_PLUGIN` capability.

### Build on Linux / macOS
```
make sqlite       # just_sqlite.so
make http         # just_http.so with HTTPS (install the mbedTLS development package first)
make http-plain   # just_http.so, http:// only
```

### Build on Windows (MinGW-w64)
```
build.bat sqlite
build.bat http
build.bat all
```
The DLLs link against `just.exe`, so they work with that executable. In your own program use option B.

**Mbed TLS and 64-bit.** The `.a` files in `libs/http/mbedtls/library` are **32-bit** (built for a UCRT toolchain). For a 64-bit
compiler, build Mbed TLS 2.28 yourself and point the script at it:
```
git clone -b v2.28.9 --depth 1 https://github.com/Mbed-TLS/mbedtls
mingw32-make -C mbedtls/library CC=gcc WINDOWS_BUILD=1 static
set MBEDTLS_DIR=mbedtls
build.bat http
```

## B. Linked into your C program

Compile the library source together with the core and register it. No `load_plugin` needed.
This is the recommended way for games and for Android.

```c
#include "just.h"
#include "just_sqlite.h"

int main(void) {
    JustState *j = just_init_ex(JUST_CAP_DB);
    just_sqlite_register(j);
    just_eval(j, "let db = db_open(\":memory:\")");
    int failed = just_had_error(j);
    just_destroy(j);
    return failed;
}
```
```
gcc -std=c11 -O2 -pthread -D_GNU_SOURCE -Isrc -Ilibs/sqlite app.c src/just.c \
    libs/sqlite/just_sqlite.c libs/sqlite/sqlite3.c -o app -lm -ldl
```

## SQLite reference

| Function | Result |
|---|---|
| `db_open(path)` | database handle (`":memory:"` works) |
| `db_close(db)` | `null` |
| `db_query(db, sql)` / `db_exec(db, sql)` | array of rows if the SQL contains `SELECT` or `select`, otherwise `true`. Values in rows are **strings** |
| `db_prepare(db, sql)` | statement handle |
| `db_bind(stmt, index, value)` | `true` on success, index starts at 1 |
| `db_step(stmt)` | next row with typed values, or `null` when done |
| `db_finalize(stmt)` | `null` |
| `db_last_insert_id(db)` `db_changes(db)` | number |
| `db_begin(db)` `db_commit(db)` `db_rollback(db)` | `true` on success |
| `db_error(db)` | last error message |

SQL errors and wrong handles raise catchable errors. Open handles are released by `just_destroy`.
Use `db_prepare` + `db_bind` for any value that comes from a user. The bundled build of SQLite
is compiled with your compiler's defaults; do not share one database handle between threads.

## HTTP reference

| Function | Result |
|---|---|
| `http_get(url)` | response body as a string, `""` if the connection fails |
| `http_post(url, body)` | same; the body is sent as `application/json` |

Requires `JUST_CAP_NET`.

### Limitations, read before using
- **HTTPS does not verify the server certificate.** Traffic is encrypted, but an attacker in the
  middle can impersonate the server. Do not send passwords, tokens or anything private.
- The status code and headers are not returned; redirects are not followed; chunked responses
  are not decoded. Requests have no timeout.
