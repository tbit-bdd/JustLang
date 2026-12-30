# Writing a library

A library is ordinary C that uses only `just.h`.

```c
#include "just.h"

static Value* twice(JustState *j, Value **args, int n) {
    if (n < 1 || just_get_type(args[0]) != TYPE_NUMBER) {
        just_error(j, "twice(x): number expected");
        return just_null();
    }
    return just_number(just_as_number(args[0]) * 2);
}

static void twice_register(JustState *j) {
    just_register_function(j, "twice", twice);
}

JUST_PLUGIN_EXPORT int just_plugin_init(JustState *j) {
    twice_register(j);
    return JUST_PLUGIN_ABI;
}
```

```
gcc -shared -fPIC -Isrc twice.c -o twice.so          # Linux (the host is linked with -rdynamic)
gcc -shared -Isrc twice.c libjust.a -o twice.dll     # Windows, after build.bat
```
```just
load_plugin("twice")
print(twice(21))
```

## API for libraries

| Function | Purpose |
|---|---|
| `just_register_function(j, name, fn)` | add a native function; an existing name is not replaced |
| `just_error(j, msg)` | raise a script error that `try` can catch; return right after it |
| `just_has_capability(j, JUST_CAP_*)` | respect the host's sandbox settings |
| `just_set_lib_data(j, key, ptr, destroy)` | store per-interpreter state; `destroy(ptr)` runs in `just_destroy`, before plugins are unloaded. Returns `false` if the key is taken |
| `just_get_lib_data(j, key)` | read it back, `NULL` if absent |

Rules:
- Keep state in lib data, not in globals: one process can have several interpreters.
- Values from `just_number` / `just_string` are owned by the interpreter once you return them
  or put them into an object or array created with `just_object_new` / `just_array_new`.
- Do not keep a `Value*` after your function returns.
- Plugins are native code with full access to the process. Capabilities do not contain them.

Plugins built for 1.x (`init_plugin`) are still looked up, but must be **recompiled** against the new
`just.h`, because the layout of `JustState` changed.
