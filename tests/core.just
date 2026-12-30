// Core tests: no libraries needed.
func counter() { let n = 0; return () => { n++; return n } }
let c = counter()
c()
assert(c() == 2, "closures")
assert([1, 2, 3].map(x => x * 2).filter(x => x > 2).length == 2, "arrays")
let o = { a: { b: 1 } }
o.a.b += 1
assert(o.a.b == 2 && o?.x?.y == null, "objects")
assert(`n=${1 + 1}` == "n=2", "templates")
assert("é".length == 1, "utf-8")
assert(json_parse(json(o)).a.b == 2, "json")
let caught = false
try { throw "boom" } catch (e) { caught = e == "boom" }
assert(caught, "exceptions")

// Networking and databases are not part of the core.
for (name in ["http_get", "http_post", "db_open", "db_query"]) {
    assert(!defined(name), name + " must not be in the core")
}
assert(load_plugin("no_such_library") == false, "missing plugin")
print("core: OK")

// JSON escaping, cycles and deep nesting must not crash.
let text = "q\"uote \\ line\n\t é"
assert(json_parse(json({ "k\"ey": text }))["k\"ey"] == text, "json escaping")
assert(json_parse("\"\\u00e9\\ud83d\\ude00\"") == "é😀", "json unicode")
let big = "x"
for (i in 17) { big += big }
assert(json_parse(json(big)).length == 131072, "long json string")
let loop = [1]
loop.push(loop)
assert(str(loop) == "[1, [...]]", "printing a cycle")
func fails(f) { try { f() } catch (e) { return true } return false }
assert(fails(() => json(loop)), "json of a cycle")
assert(fails(() => json_parse(repeat("[", 100000))), "deep json")
assert(json_parse("[1, @@").length >= 1, "malformed json terminates")
print("json: OK")
