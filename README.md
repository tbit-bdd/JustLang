# Just

A small, embeddable scripting language written in C. The core is `just.c` + `just.h` (plus `re.c`): closures, modules, exceptions, a garbage collector, capability switches and a C API for embedding in games and tools.

> **New in 2.0: databases and HTTP/HTTPS are no longer part of the core.** They are optional libraries in [`libs/`](docs/libraries.md). Scripts that use `db_*` or `http_*` must load them first. See the [changelog](CHANGELOG.md).

```just
const enemies = [{ name: "orc", hp: 30 }, { name: "bat", hp: 8 }]

func damage(target, amount) {
    target.hp -= amount
    return target.hp <= 0
}

for (e in enemies) {
    if (damage(e, 10)) { print(`${e.name} is dead`) }
    else               { print(`${e.name} has ${e.hp} hp left`) }
}
```

## Contents
1. [Quick start](#quick-start)
2. [Language tour](#language-tour)
3. [Standard library](#standard-library)
4. [Errors and strict mode](#errors-and-strict-mode)
5. [Embedding in C](#embedding-in-c)
6. [Building](#building)
7. [Upgrading from 1.x](#upgrading-from-1x)

## Quick start

```
just                     # REPL
just game.just a b       # run a script; ARGS == ["a", "b"]
just -e "print(1 + 2)"   # run a snippet
just --lenient x.just    # run in lenient mode (see "Errors and strict mode")
```

An uncaught error prints the message, the line and a call stack, and the process exits with code 1.

## Language tour

### Values and variables
Types: `null`, `bool`, `number` (64-bit float), `string`, `array`, `object`, `function`.

```just
let x = 10          // mutable
const PI2 = PI * 2  // cannot be reassigned (the value itself may still be mutated)
let a = 1, b = 2    // several at once
let n               // null
```
Scopes are lexical: every `{ }` block that declares something gets its own scope. Assigning to an undeclared name is an error (declare it with `let`).

### Operators
| | |
|---|---|
| arithmetic | `+ - * / % **` (`**` is right-associative; `/` and `%` by zero are errors) |
| comparison | `== != < > <= >=` (`==` compares arrays/objects by content), `===` / `!==` also compare types |
| logic | `&& \|\| !` or `and or not` — short-circuiting; `&&`/`\|\|` return one of their operands (`name \|\| "anon"`) |
| bitwise | `& \| ^ ~ << >>` |
| other | `c ? a : b`, `a ?? b` (default if null), `a?.b` (null-safe access), `+=  -=  *=  /=  %=  ++  --` |

`+` concatenates when either side is a string: `"hp: " + 5`.

### Strings
```just
let s = "line\n\ttab \"quoted\" \u00e9 \x41"
let t = `hp=${hp}, next=${hp + 1}`     // template string, any expression inside ${ }
s[0]  s[-1]  s.length                  // indexing and length count characters (UTF-8 aware)
```

### Control flow
```just
if (x > 0) { ... } else if (x == 0) { ... } else { ... }
if x > 0 { ... }                       // parentheses are optional
while (cond) { ... }       do { ... } while (cond)
for (let i = 0; i < 10; i++) { ... }
for (v in array) { ... }               // values
for (i, v in array) { ... }            // index, value
for (k, v in object) { ... }           // key, value
for (ch in "text") { ... }             // characters (UTF-8 aware)
for (i in 5) { ... }                   // 0..4
break   continue   return
```
`switch` has no fall-through; `case a, b:` matches several values and `break` is optional:
```just
switch (state) {
    case "idle", "wait": print("resting")
    case "run":          print("running")
    default:             print("?")
}
```

### Functions and closures
```just
func add(a, b = 1, ...rest) { return a + b + rest.length }   // defaults and rest parameters
let sq = x => x * x                                          // arrow function
let mul = (a, b) => a * b
let big = func(x) { return x * 1000 }                        // function expression
```
Functions declared with `func name` are hoisted, so they can be used before their definition. Closures capture variables **by reference**:

```just
func counter() {
    let n = 0
    return { inc: func() { n++; return n }, get: () => n }
}
let c = counter()
c.inc(); c.inc()
print(c.get())    // 2
```

### Arrays and objects
```just
let a = [1, 2, 3]
a[0] = 9;  a[-1];  a.length;  a[a.length] = 4      // assigning at index == length appends
let o = { name: "orc", "hit points": 30, [key]: 1, x, y }   // quoted/computed keys, shorthand
o.name;  o["hit points"];  o.pos.x = 5;  grid[y][x] += 1   // nested assignment works
```
Methods: a function stored in an object gets `this` when called as `o.f()`.
**Method-call syntax works for every function**: `x.f(a)` is the same as `f(x, a)`, so `list.push(1)`, `name.upper()`, `nums.map(x => x * 2).filter(x => x > 4)` all work.

### Errors
```just
try {
    risky()
} catch (e) {
    print("failed:", e)
} finally {
    cleanup()
}
throw "message"          // or throw any value: throw { code: 404 }
```

### Modules
```just
import "lib/math.just"     // runs the file once in the global scope
```
Paths are tried relative to the working directory, then to the directory of the main script.

## Standard library

| Area | Functions |
|---|---|
| Output / input | `print` `input` `debug` `dump` `help` |
| Types | `type` `int` `float`/`number` `str` `bool` `is_number` `is_string` `is_bool` `is_array` `is_object` `is_function` `is_null` `is_nan` |
| Arrays | `len` `push` `pop` `shift` `unshift` `insert(a,i,v)` `remove(a,i)` `clear` `slice` `concat` `reverse` `sort(a [,cmp])` `unique` `first` `last` `index_of` `includes` `join` `range` `fill(n,v)` `shuffle` `choice` `copy` `clone` |
| Functional | `map` `filter` `reduce` `find` `some` `every` |
| Objects | `keys` `values` `entries` `from_entries` `has` `remove(o,key)` `merge` `copy` `clone` |
| Strings | `upper` `lower` `trim` `split` `replace` `substr` `starts_with` `ends_with` `contains` `repeat` `pad_start` `pad_end` `chr` `ord` `format("%5.2f %d %s %x", ...)` |
| Regex | `regex_match` `regex_find` `regex_find_all` `regex_replace` |
| Math | `sqrt` `pow` `abs` `min` `max` `floor` `ceil` `round` `trunc` `sign` `clamp` `lerp` `fract` `mod` `hypot` `dist(x1,y1,x2,y2)` `deg` `rad` `sin cos tan asin acos atan atan2` `log` `exp`; constants `PI` `E` |
| Random | `random()` `random(n)` `random(a,b)` `random_int(a,b)` (inclusive) `seed(n)` for reproducible runs |
| Time | `clock()` monotonic seconds, `time()` unix seconds, `now()` date string, `sleep(ms)` |
| JSON | `json` `json_parse` `read_json` `write_json` `import_json` `export` |
| Files / paths | `read` `write` `exists` `dirname` `basename` `extname` `join_path` |
| System | `exec` `env` `exit(code)` `load_plugin` `watch` `task` |
| Debug | `assert(cond, msg)` `defined("name")` `gc()` `gc_get_count` `gc_get_allocations` |
| Terminal | `red green yellow blue magenta cyan bold` |

`sort` is a stable merge sort and returns a **new** array. Without a comparator it orders numbers numerically and strings alphabetically; with one, `cmp(a, b)` returns a negative number, zero, or a positive number.

### Libraries
Not built in. Load them when you need them ([full reference](docs/libraries.md), [write your own](docs/writing-libraries.md)):

```just
load_plugin("just_sqlite")   // db_open, db_query, db_prepare, ...
load_plugin("just_http")     // http_get, http_post
```

## Errors and strict mode

By default Just is **strict**, to catch typos early. These are runtime errors (catchable with `try`/`catch`):

- reading an undefined variable, calling an undefined function
- assigning to an undeclared variable, reassigning a `const`
- reading a property of `null` (use `a?.b`), writing outside an array
- division/modulo by zero, calling a non-function, exceeding the call depth or the C stack
- an error inside a built-in (bad arguments, failed file/network/database call): catchable like any other
- a loop running more than `MAX_ITERATIONS` iterations (default 100 million)

Reading a missing property of an *object* still gives `null`. To get the old forgiving behaviour run `just --lenient`, or call `just_set_strict(j, false)` from C. Use `defined("name")` to test whether a name exists.

Error messages carry the script name, line number and a call stack:
```
ERROR game.just(line 12): Undefined variable 'scoer'
  Call stack (innermost first):
    at update()
    at tick()
```

## Embedding in C

```c
#include "just.h"

static Value* native_clamp01(JustState *j, Value **args, int n) {
    double v = n ? just_as_number(args[0]) : 0;
    return just_number(v < 0 ? 0 : v > 1 ? 1 : v);
}

int main(void) {
    JustState *j = just_init();                    // or just_init_ex(JUST_CAP_FILES | JUST_CAP_NET)
    just_register_function(j, "clamp01", native_clamp01);
    just_set_var(j, "player", just_object_new(j));
    just_eval_file(j, "main.just");                // defines update(dt), draw() ...

    for (;;) {                                     // game loop
        Value *dt[1] = { just_number(0.016) };
        just_call(j, "update", dt, 1);             // call a script function by name
        if (just_had_error(j)) break;
    }
    just_destroy(j);
}
```

- **Values** you create with `just_number/just_string/just_object_new/...` are adopted by the garbage collector when you pass them to the interpreter. Objects/arrays created with `just_object_new(j)` / `just_array_new(j)` adopt their children automatically.
- A `Value*` returned by `just_call` / `just_eval` stays valid until the next call into the interpreter. Copy what you need (or store it with `just_set_var`).
- The collector runs automatically at safe points (statement boundaries) — also in the middle of long loops inside functions. `just_gc_set_threshold(j, n)` sets the minimum interval; the actual interval grows with the live heap.
- `just_call_value(j, fn, args, argc)` calls a function value (e.g. a callback a script stored in a variable).
- Other API: `just_set_const`, `just_get_var`, `just_set_args`, `just_set_script_name`, `just_set_strict`, `just_set_max_call_depth`, `just_set_max_iterations`, `just_to_json`, `just_from_json`.
- Each call is guarded by a mutex, so a state can be used from several threads, one call at a time.
- **Sandbox:** `JUST_CAP_EXEC | FILES | NET | PLUGIN | DB` control what scripts may touch (`NET` and `DB` are checked by the libraries; `just_init()` enables everything); `just_init_ex(0)` gives a pure-computation interpreter. `import` needs `JUST_CAP_FILES`.
- Stack: the interpreter recurses on the C stack (~1 KB per script call). It measures its own stack use and raises a script error instead of crashing: the default is 1000 calls / 700 KB, so it is safe on a 1 MB thread stack. If your thread has more, raise `just_set_max_call_depth` and `just_set_stack_limit` together (the `just` executable runs on a 256 MB stack and allows 100000 nested calls).
- Memory: parsed scripts that define functions are freed by the GC once no closure references them, so calling `just_eval` with code that defines functions every frame does not leak (prefer `just_call` for per-frame calls anyway).

## Building

Linux / macOS:
```
make              # ./just, core only
make sqlite       # just_sqlite.so
make http         # just_http.so (needs the mbedTLS development package)
make test         # core tests
make test-libs    # library tests
```
Windows (MinGW-w64):
```
build.bat         # just.exe, core only
build.bat all     # core + libraries, see docs/libraries.md for Mbed TLS
```
By hand:
```
gcc -std=c11 -O2 -pthread -D_GNU_SOURCE src/just.c src/main.c -o just -rdynamic -lm -ldl
```
`src/just.c` includes `re.c` itself. `-rdynamic` lets plugins see the host API.

Layout: `src/` core, `libs/` optional libraries, `tests/`, `docs/`.

## Upgrading from 1.x

2.0 replaces the evaluator with a real parser and AST interpreter. Scripts that follow the documented language keep working, and run roughly 4–8× faster. Things that behave differently:

| 1.x | 2.0 |
|---|---|
| Undefined variables / functions silently gave `null` | runtime error (`--lenient` restores the old behaviour) |
| Closures copied variables at creation | closures share variables by reference |
| Blocks leaked their variables / loop bodies kept state between iterations | proper block scope, a fresh scope per iteration; closures created in a `for (let i...)` loop each get their own `i` |
| `func` had to be declared before use | declarations are hoisted |
| `a && b` evaluated both sides | short-circuit |
| `-x` modified `x`; `-o.v`, `!o.f` returned `null` | fixed |
| `m[i][j] = v`, `o.a.b = v`, `a.l[i] = v` silently did nothing | work |
| `o.f()` and `f()()` unsupported | supported (with `this`) |
| `sort` ignored the comparator and only sorted numbers | stable sort with comparator, strings too |
| Errors printed immediately even when caught; errors inside built-ins only printed | printed only if uncaught, with a call stack; built-in errors are catchable exceptions |
| `a && b` / `a \|\| b` gave `true`/`false` | return the deciding operand |
| Strings were byte arrays (`len("é") == 2`) | `len`, `.length`, `s[i]`, `substr`, `slice`, `index_of`, `pad_*` and `for-in` work on characters |
| Sorting, callbacks and `map`/`filter` ran with the GC disabled | the GC runs normally everywhere |
| Script mode printed a banner | quiet; exit code 1 on error |
| GC only ran between top-level statements | runs inside functions and long loops |
| Call depth 150 | 1000 by default (100000 in the `just` executable), guarded against C stack overflow |

For C hosts: `Value`/`JustState` changed layout (rebuild plugins against the new `just.h`), `Value.data.lambda` now holds an AST node and a scope, and `random(min, max)` is `[min, max)`.

## Known limits
- `repeat` caps the count at 10000. Printing and JSON stop at 200 levels of nesting.
- **Not safe for untrusted scripts yet.** Capabilities block access to files, processes and the network, but there is no memory limit (a script that keeps doubling a string can crash the process) and the loop limit is per loop, so nested loops can hang the host. The limit error can also be caught by `try`.
- The garbage collector is stop-the-world (mark & sweep). It is paced by the live heap size, so pauses stay short for game-sized heaps (about 1 ms per 10 000 live values) but grow with very large ones.
- Strings are NUL-terminated C strings: a `\0` character cannot be stored in one. Case conversion, `trim`, `upper`/`lower` work on ASCII only.
- A `Value*` returned to C is valid only until the next call into the interpreter.
- `switch` never falls through (by design); a `break` inside a `switch` leaves the switch, not an enclosing loop.
- Loops stop with an error after `MAX_ITERATIONS` (100 million) iterations, as a sandbox safety net.
