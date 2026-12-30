# Just 2.0 — compact language reference (for LLMs writing Just code)

Syntax is JavaScript-like. Semicolons optional. `//` and `/* */` comments. Strict mode: undefined variables/functions, assignment to undeclared names, and property access on `null` are runtime errors.

```just
let x = 1, y = 2          // mutable      const K = 3   // no reassignment
func f(a, b = 2, ...rest) { return a + b }      // hoisted; defaults + rest
let g = x => x * 2;  let h = (a, b) => a + b     // arrows
let o = { name: "a", "k k": 1, [expr]: 2, x, y } // object literal (shorthand, computed keys)
o.name  o["k k"]  o?.a?.b  o.f()  // `this` = o inside f
a[0]  a[-1]  a.length  s[0]  s.length   // strings index/measure by character (UTF-8)
grid[y][x] += 1;  o.a.b = 5       // nested assignment
`hp=${hp}`                        // template string
c ? a : b     a ?? b     && || !  (also and/or/not; short-circuit; && and || return an operand: name || "anon")
** % & | ^ ~ << >>   += -= *= /= %= ++ --
if (c) {} else if (d) {} else {}      while (c) {}      do {} while (c)
for (let i = 0; i < n; i++) {}        for (v in arr) {}   for (i, v in arr) {}
for (k, v in obj) {}   for (ch in "str") {}   for (i in 5) {}     // break / continue
switch (v) { case 1, 2: ...  default: ... }   // no fall-through
try {} catch (e) {} finally {}        throw "msg"  // or any value
import "other.just"
```

- Method-call sugar: `x.f(a)` == `f(x, a)` for any function (`list.push(1)`, `s.upper()`, `xs.map(x => x * 2)`).
- Closures capture variables by reference. `==` compares arrays/objects by content. `+` concatenates if either side is a string.
- `sort(a, cmp)` returns a new array; `shuffle` is in place; `remove(a, i)` / `remove(o, key)`; `insert(a, i, v)`.
- Random: `random()`, `random(n)`, `random(a,b)`, `random_int(a,b)` inclusive, `seed(n)`.
- Time: `clock()` (monotonic s), `time()` (unix s).  Format: `format("%5.2f %d %s %x", ...)`.
- Globals: `PI`, `E`, `ARGS` (script arguments).  Test existence with `defined("name")`.
- Full function list: see README.md → Standard library.
- **Not built in:** databases and HTTP. Call `load_plugin("just_sqlite")` before any `db_*`, and `load_plugin("just_http")` before `http_get` / `http_post`. See docs/libraries.md.
