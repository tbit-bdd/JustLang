// Offline smoke test: loading and failure handling.
assert(load_plugin("just_http"), "cannot load just_http")
assert(defined("http_get") && defined("http_post"), "functions registered")
assert(http_get("http://127.0.0.1:1/") == "", "refused connection gives empty string")
print("http: OK")
