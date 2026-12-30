# Third-party code

| Component | Where | Used by | License |
|---|---|---|---|
| [tiny-regex-c](https://github.com/kokke/tiny-regex-c) | `src/re.c`, `src/re.h` | core | Unlicense (public domain) |
| [SQLite](https://sqlite.org) | `libs/sqlite/sqlite3.c`, `sqlite3.h` | SQLite library only | Public domain |
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 2.28.9 | `libs/http/mbedtls/` | HTTP library only | Apache 2.0, see `libs/http/mbedtls/LICENSE` |

The core (`src/`) contains neither SQLite nor Mbed TLS. If you ship `just_http` built with TLS,
include the Mbed TLS license with your distribution. Just itself is MIT, see `LICENSE`.
