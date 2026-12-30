# Changelog

## 2.0.0

### Breaking: databases and networking left the core
- `db_*`, `http_get` and `http_post` are **no longer built in**. They are separate libraries in
  `libs/sqlite` and `libs/http`. A script that uses them must load the library first
  (`load_plugin("just_sqlite")`, `load_plugin("just_http")`), or the host must register it.
- The `JUST_NO_SQLITE` and `JUST_NO_TLS` flags no longer affect the core (`JUST_NO_TLS` now
  applies to the HTTP library only).
- The core no longer needs `sqlite3.c`, Mbed TLS or `-lws2_32`.

### Breaking: language and C API (compared with 1.x)
- New parser and AST interpreter replace the old evaluator.
- Strict mode by default, block scoping, closures by reference, short-circuit `&&` / `||`
  that return an operand, UTF-8 aware strings.
- `Value` and `JustState` changed layout: rebuild hosts and plugins.
- See "Upgrading from 1.x" in the README.

### Added
- Library API: `just_error`, `just_has_capability`, `just_set_lib_data`, `just_get_lib_data`.
- Plugin entry point `just_plugin_init`.
- `Makefile`, rewritten `build.bat`, tests in `tests/`.

### Fixed
- Calling the host API from a native function or plugin during a script no longer deadlocks
  on POSIX (the interpreter lock is recursive).
- SQLite: wrong handle type no longer crashes; bound strings are copied.
- `http_get` with a very long URL raises an error instead of reading past its buffer.
- Build with older MinGW runtimes (`timespec_get`).
- `json` escapes quotes, backslashes and control characters, so its output is valid JSON.
- `json_parse` decodes `\uXXXX`, no longer truncates long strings and no longer uses 64 KB of stack per nesting level.
- Printing or serialising a cyclic value, and parsing very deep JSON, no longer crash (limit: 200 levels).

### Migration
| Before | After |
|---|---|
| `let db = db_open("a.db")` | `load_plugin("just_sqlite")` once, then the same code |
| `http_get(url)` | `load_plugin("just_http")` once, then the same code |
| C host relies on built-ins | add the library source to the build and call `just_sqlite_register(j)` / `just_http_register(j)` |
