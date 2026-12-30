#include "just.h"
#include <stdatomic.h>
#include <limits.h>

#include "re.c"

static void add_native_func(JustState *j, const char *name, NativeFunc func);

static JustState* plugin_state = NULL;

static atomic_flag plugin_lock = ATOMIC_FLAG_INIT;
static void plugin_lock_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&plugin_lock, memory_order_acquire)) {

    }
}
static void plugin_lock_release(void) {
    atomic_flag_clear_explicit(&plugin_lock, memory_order_release);
}

static void plugin_adapter(const char *name, NativeFunc func) {
    if (plugin_state) {
        add_native_func(plugin_state, name, func);
    }
}

char* str_dup(const char *s) {
    if (!s) return NULL;
    char *d = malloc(strlen(s) + 1);
    if (d) strcpy(d, s);
    return d;
}

static void rt_error_at(JustState *j, int line, const char *fmt, ...);
void just_error(JustState *j, const char *msg) {
    if (!msg) msg = "(no message)";
    if (!j) { fprintf(stderr, "\nERROR: %s\n", msg); return; }
    rt_error_at(j, 0, "%s", msg);
}

#ifdef _WIN32
void just_sleep_ms(int ms) { Sleep(ms); }
#else
void just_sleep_ms(int ms) { usleep(ms * 1000); }
#endif

static void gc_add_node(JustState *j, Value *v);
static void adopt_into_gc(JustState *j, Value *v);
static bool gc_mark_roots(JustState *j);
static void gc_sweep(JustState *j);
static Value* pool_new_value(JustState *j);
static void env_gc_reset(JustState *j);
static void gc_collect(JustState *j);
static Value* create_value(JustState *j, ValueType type);
static Value* create_number(JustState *j, double n);
static Value* create_string(JustState *j, const char *s);
static Value* create_bool(JustState *j, bool b);
static Value* create_object(JustState *j);
static Value* create_array(JustState *j);
static Value* clone_value_internal(JustState *j, Value *v, int depth);
static Value* clone_value(JustState *j, Value *v);
static void object_set(Value *obj, const char *key, Value *val);
static Value* object_get(Value *obj, const char *key);
static bool object_has(Value *obj, const char *key);
static void array_push(Value *arr, Value *val);
static Value* array_get(Value *arr, int index);
static int normalize_index(int index, int len);
static uint32_t xorshift32(uint32_t *state);
static void array_set(Value *arr, int index, Value *val);
static double value_to_number(Value *v);
static bool values_equal(Value *l, Value *r);
static bool value_to_bool(Value *v);
static char* value_to_string_raw(Value *v);
static Value* value_to_string(JustState *j, Value *v);
static Value* value_to_json(JustState *j, Value *v);
static Value* json_parse_value(JustState *j, const char **p);
static Function* find_func(JustState *j, const char *name);
Value* call_function_value(JustState *j, Value *fn, Value **args, int argc);
static void global_declare(JustState *j, const char *name, Value *v, bool is_const);
static void register_extended_builtins(JustState *j);
Value* builtin_sort(JustState *j, Value **args, int count);
static Value** env_slot(Env *e, const char *name, Env **owner, uint8_t **cflag);
struct Function_fwd;
static Function* native_lookup(JustState *j, const char *iname);
static void native_rehash(JustState *j);
static const char* intern(JustState *j, const char *s);
static void register_builtins(JustState *j);
static void run_code(JustState *j, const char *src);
static void shutdown_cleanup(JustState *j);
static void add_native_func(JustState *j, const char *name, NativeFunc func);

void gc_add_node(JustState *j, Value *v) {
    if (!v) return;
    GCNode *node = malloc(sizeof(GCNode));
    if (!node) { just_error(j, "GC: Out of memory"); exit(1); }
    node->value = v;
    node->next = NULL;
    node->owner = j;
    if (j->gc_tail) {
        j->gc_tail->next = node;
        j->gc_tail = node;
    } else {
        j->gc_head = j->gc_tail = node;
    }
    v->gc_node = node;
    j->gc_count++;
    j->total_allocations++;
}

void adopt_into_gc(JustState *j, Value *v) {
    if (!v) return;
    if (!v->gc_node) gc_add_node(j, v);

    switch (v->type) {
        case TYPE_OBJECT:
            for (int i = 0; i < v->data.object.count; i++) {
                Value *child = v->data.object.values[i];
                if (child && !child->gc_node) adopt_into_gc(j, child);
            }
            break;
        case TYPE_ARRAY:
            for (int i = 0; i < v->data.array.count; i++) {
                Value *child = v->data.array.items[i];
                if (child && !child->gc_node) adopt_into_gc(j, child);
            }
            break;
        default: break;
    }
}

/* Mark one complete object graph using a single worklist for the entire GC
 * cycle. The previous implementation allocated/freed a worklist separately
 * for every root variable. In games with many globals/scopes that meant a
 * large number of allocator calls during the stop-the-world pause. */
/* Push a not-yet-marked value onto the reusable GC worklist. The worklist
 * belongs to JustState and is retained after a collection, so normal GC
 * cycles do not repeatedly malloc/free their traversal buffer. */
static bool gc_worklist_push(JustState *j, size_t *count, Value *v) {
    if (!v || v->marked) return true;
    /* leaves (numbers, strings, bools, null, native functions) have no children:
       mark them in place instead of queueing them */
    if (v->type != TYPE_OBJECT && v->type != TYPE_ARRAY && v->type != TYPE_FUNCTION) { v->marked = true; return true; }
    if (*count >= j->gc_worklist_capacity) {
        size_t next = j->gc_worklist_capacity ? j->gc_worklist_capacity : 256;
        if (j->gc_worklist_capacity) {
            if (next > SIZE_MAX / 2) return false;
            next *= 2;
        }
        if (next > SIZE_MAX / sizeof(Value *)) return false;
        Value **grown = (Value **)realloc(j->gc_worklist, next * sizeof(Value *));
        if (!grown) return false;
        j->gc_worklist = grown;
        j->gc_worklist_capacity = next;
    }
    v->marked = true;
    j->gc_worklist[(*count)++] = v;
    return true;
}



/* Portable wall-clock timer. timespec_get() is missing from Android < 29 and
 * from older MinGW runtimes, so each platform uses its native clock. */
static uint64_t gc_now_ns(void) {
#ifdef _WIN32
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (t - UINT64_C(116444736000000000)) * 100;   /* 1601 -> 1970 */
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
#endif
}

static void gc_record_duration(JustState *j, uint64_t started) {
    uint64_t ended = gc_now_ns();
    uint64_t elapsed = (started && ended >= started) ? ended - started : 0;
    j->gc_last_duration_ns = elapsed;
    if (UINT64_MAX - j->gc_total_duration_ns < elapsed)
        j->gc_total_duration_ns = UINT64_MAX;
    else
        j->gc_total_duration_ns += elapsed;
    if (elapsed > j->gc_max_duration_ns) j->gc_max_duration_ns = elapsed;
}

void gc_collect(JustState *j) {
    if (!j) return;
    uint64_t gc_started = gc_now_ns();
    GCNode *node = j->gc_head;
    size_t scanned = 0;
    while (node) {
        if (node->value) node->value->marked = false;
        scanned++;
        node = node->next;
    }
    env_gc_reset(j);
    /* Marking uses a growable worklist. If allocation fails, skip this GC
       cycle entirely: sweeping with incomplete marks could free live values. */
    if (!gc_mark_roots(j)) {
        /* A failed worklist growth must never fall through to sweep. */
        gc_record_duration(j, gc_started);
        return;
    }
    j->gc_last_scanned = scanned;
    j->gc_last_allocations = j->total_allocations > 0 ? (size_t)j->total_allocations : 0;
    gc_sweep(j);
    j->gc_collections++;

    /* Heap-proportional interval: collect again after roughly twice as many new
       allocations as there are live values (never below the configured base).
       Full-heap marking cost is then amortised O(1) per allocation, instead of
       re-scanning a large live heap every few thousand allocations. */
    if (j->gc_base_threshold > 0) {
        size_t want = j->gc_last_live * 2 > (size_t)j->gc_base_threshold ? j->gc_last_live * 2 : (size_t)j->gc_base_threshold;
        if (want > (size_t)(INT_MAX / 2)) want = (size_t)(INT_MAX / 2);
        j->gc_threshold = (int)want;
    }
    j->total_allocations = 0;
    gc_record_duration(j, gc_started);
}

Value* create_value(JustState *j, ValueType type) {
    Value *v = pool_new_value(j);
    v->type = type;
    return v;
}

Value* create_number(JustState *j, double n) {
    Value *v = create_value(j, TYPE_NUMBER);
    v->data.number = n;
    return v;
}

Value* create_string(JustState *j, const char *s) {
    Value *v = create_value(j, TYPE_STRING);
    v->data.string = s ? str_dup(s) : str_dup("");
    return v;
}

Value* create_bool(JustState *j, bool b) {
    Value *v = create_value(j, TYPE_BOOL);
    v->data.boolean = b;
    return v;
}

// --- Object hash index -------------------------------------------------
// djb2. Only needs to be a decent, fast string hash for identifier-shaped
// keys (item ids, recipe ids, translation keys, etc.) -- not
// cryptographic, not adversary-resistant (game scripts are trusted code,
// not attacker-supplied).
static unsigned long object_hash_str(const char *s) {
    unsigned long h = 5381;
    int c;
    while ((c = (unsigned char)*s++)) h = ((h << 5) + h) + (unsigned long)c;
    return h;
}

// Allocates a fresh hash_slots array of the given (power-of-two) capacity,
// all slots empty (-1). Caller is responsible for freeing any prior table.
static int* object_hash_alloc(int capacity) {
    int *slots = malloc(sizeof(int) * (size_t)capacity);
    for (int i = 0; i < capacity; i++) slots[i] = -1;
    return slots;
}

// Finds key's slot in obj's hash table via linear probing.
// If found: *out_record_index is set to the record's index into
// keys/values and the return value is the slot index.
// If not found: *out_record_index is set to -1 and the return value is
// the first empty slot key would be inserted into.
static int object_hash_probe(Value *obj, const char *key, int *out_record_index) {
    int cap = obj->data.object.hash_capacity;
    unsigned long h = object_hash_str(key);
    int slot = (int)(h & (unsigned long)(cap - 1));
    while (obj->data.object.hash_slots[slot] != -1) {
        int rec = obj->data.object.hash_slots[slot];
        if (strcmp(obj->data.object.keys[rec], key) == 0) {
            *out_record_index = rec;
            return slot;
        }
        slot = (slot + 1) & (cap - 1);
    }
    *out_record_index = -1;
    return slot;
}

// Rebuilds the hash table at double capacity. Only ever called after a
// NEW key is added (never on update-in-place), so record order in
// keys/values is untouched -- this only touches hash_slots.
static void object_hash_grow(Value *obj) {
    int new_cap = obj->data.object.hash_capacity * 2;
    int *new_slots = object_hash_alloc(new_cap);
    int old_cap = obj->data.object.hash_capacity;
    int *old_slots = obj->data.object.hash_slots;
    obj->data.object.hash_capacity = new_cap;
    obj->data.object.hash_slots = new_slots;
    for (int i = 0; i < old_cap; i++) {
        if (old_slots[i] == -1) continue;
        int rec = old_slots[i];
        int dummy;
        int slot = object_hash_probe(obj, obj->data.object.keys[rec], &dummy);
        obj->data.object.hash_slots[slot] = rec;
    }
    free(old_slots);
}

Value* create_object(JustState *j) {
    Value *v = create_value(j, TYPE_OBJECT);
    v->data.object.capacity = 8;
    v->data.object.keys = malloc(sizeof(char*) * 8);
    v->data.object.values = malloc(sizeof(Value*) * 8);
    v->data.object.count = 0;
    v->data.object.hash_capacity = 16;
    v->data.object.hash_slots = object_hash_alloc(16);
    return v;
}

Value* create_array(JustState *j) {
    Value *v = create_value(j, TYPE_ARRAY);
    v->data.array.capacity = 8;
    v->data.array.items = malloc(sizeof(Value*) * 8);
    v->data.array.count = 0;
    return v;
}

Value* object_get(Value *obj, const char *key) {
    if (!obj || obj->type != TYPE_OBJECT) return NULL;
    int rec;
    object_hash_probe(obj, key, &rec);
    if (rec == -1) return NULL;
    obj->data.object.values[rec]->marked = true;
    return obj->data.object.values[rec];
}

void object_set(Value *obj, const char *key, Value *val) {
    if (!obj || obj->type != TYPE_OBJECT) return;
    int rec;
    int slot = object_hash_probe(obj, key, &rec);
    if (rec != -1) {
        obj->data.object.values[rec] = val;
        return;
    }
    if (obj->data.object.count >= obj->data.object.capacity) {
        obj->data.object.capacity *= 2;
        obj->data.object.keys = realloc(obj->data.object.keys, sizeof(char*) * obj->data.object.capacity);
        obj->data.object.values = realloc(obj->data.object.values, sizeof(Value*) * obj->data.object.capacity);
    }
    int new_rec = obj->data.object.count;
    obj->data.object.keys[new_rec] = str_dup(key);
    obj->data.object.values[new_rec] = val;
    obj->data.object.count++;
    // Load factor > 0.7 -> grow (and rebuild the whole table, so the slot
    // found above may be stale -- always re-probe growth aside, growing
    // first then inserting keeps this simple and correct).
    if (obj->data.object.count * 10 >= obj->data.object.hash_capacity * 7) {
        object_hash_grow(obj);
        int dummy;
        slot = object_hash_probe(obj, key, &dummy);
    }
    obj->data.object.hash_slots[slot] = new_rec;
}

bool object_has(Value *obj, const char *key) {
    if (!obj || obj->type != TYPE_OBJECT) return false;
    int rec;
    object_hash_probe(obj, key, &rec);
    return rec != -1;
}

Value* clone_value_internal(JustState *j, Value *v, int depth) {
    if (depth > 1000) return create_value(j, TYPE_NULL);
    if (!v) return create_value(j, TYPE_NULL);
    switch (v->type) {
        case TYPE_NULL: return create_value(j, TYPE_NULL);
        case TYPE_NUMBER: return create_number(j, v->data.number);
        case TYPE_BOOL: return create_bool(j, v->data.boolean);
        case TYPE_STRING: return create_string(j, v->data.string);
        case TYPE_OBJECT: {
            Value *n = create_object(j);
            for (int i = 0; i < v->data.object.count; i++)
                object_set(n, v->data.object.keys[i], clone_value_internal(j, v->data.object.values[i], depth + 1));
            return n;
        }
        case TYPE_ARRAY: {
            Value *n = create_array(j);
            for (int i = 0; i < v->data.array.count; i++)
                array_push(n, clone_value_internal(j, v->data.array.items[i], depth + 1));
            return n;
        }
        default: return v;
    }
}

Value* clone_value(JustState *j, Value *v) {
    return clone_value_internal(j, v, 0);
}

uint32_t xorshift32(uint32_t *state) {
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

int normalize_index(int index, int len) {
    if (index < 0) index += len;
    return index;
}

static GCNode out_of_range_gc_sentinel;

Value* array_get(Value *arr, int index) {
    if (!arr || arr->type != TYPE_ARRAY) {
        static Value out_of_range_null = { .type = TYPE_NULL, .gc_node = &out_of_range_gc_sentinel, .marked = true };
        return &out_of_range_null;
    }
    index = normalize_index(index, arr->data.array.count);
    if (index < 0 || index >= arr->data.array.count) {

        static Value out_of_range_null = { .type = TYPE_NULL, .gc_node = &out_of_range_gc_sentinel, .marked = true };
        return &out_of_range_null;
    }
    arr->data.array.items[index]->marked = true;
    return arr->data.array.items[index];
}

void array_push(Value *arr, Value *val) {
    if (!arr || arr->type != TYPE_ARRAY) return;
    if (arr->data.array.count >= arr->data.array.capacity) {
        arr->data.array.capacity *= 2;
        arr->data.array.items = realloc(arr->data.array.items, sizeof(Value*) * arr->data.array.capacity);
    }
    arr->data.array.items[arr->data.array.count++] = val;
}

void array_set(Value *arr, int index, Value *val) {
    if (!arr || arr->type != TYPE_ARRAY || index < 0 || index >= arr->data.array.count) return;
    arr->data.array.items[index] = val;
}

double value_to_number(Value *v) {
    if (!v) return 0;
    switch (v->type) {
        case TYPE_NUMBER: return v->data.number;
        case TYPE_BOOL: return v->data.boolean ? 1.0 : 0.0;
        case TYPE_STRING: return atof(v->data.string);
        default: return 0;
    }
}

bool values_equal(Value *l, Value *r) {
    if (!l || !r) return l == r;
    if (l->type == TYPE_STRING && r->type == TYPE_STRING)
        return strcmp(l->data.string, r->data.string) == 0;
    if (l->type == TYPE_NULL || r->type == TYPE_NULL)
        return l->type == r->type;
    if (l->type == TYPE_BOOL && r->type == TYPE_BOOL)
        return l->data.boolean == r->data.boolean;
    if (l->type == TYPE_ARRAY || l->type == TYPE_OBJECT || r->type == TYPE_ARRAY || r->type == TYPE_OBJECT)
        return l == r;
    return value_to_number(l) == value_to_number(r);
}

bool value_to_bool(Value *v) {
    if (!v) return false;
    switch (v->type) {
        case TYPE_BOOL: return v->data.boolean;
        case TYPE_NUMBER: return v->data.number != 0;
        case TYPE_STRING: return strlen(v->data.string) > 0;
        case TYPE_NULL: return false;
        case TYPE_OBJECT: return true;
        case TYPE_ARRAY: return true;
        default: return true;
    }
}

static void format_double(double d, char *buf, size_t bufsize) {
    if (isnan(d)) { snprintf(buf, bufsize, "nan"); return; }
    if (isinf(d)) { snprintf(buf, bufsize, d > 0 ? "inf" : "-inf"); return; }
    if (d == trunc(d) && fabs(d) <= 9007199254740992.0 ) {
        snprintf(buf, bufsize, "%lld", (long long)d);
        return;
    }
    for (int prec = 15; prec <= 17; prec++) {
        snprintf(buf, bufsize, "%.*g", prec, d);
        if (strtod(buf, NULL) == d) return;
    }
}

/* Nesting limit for printing and JSON, and a growable string buffer. */
#define JUST_MAX_NESTING 200
typedef struct { char *s; size_t len, cap; } StrBuf;
static void sb_add(StrBuf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 64;
        while (cap < b->len + n + 1) cap *= 2;
        char *grown = (char*)realloc(b->s, cap);
        if (!grown) return;
        b->s = grown; b->cap = cap;
    }
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}
static void sb_str(StrBuf *b, const char *s) { sb_add(b, s, strlen(s)); }
/* true if v is one of its own parents (a cycle) or nesting is too deep */
static bool too_nested(Value **path, int depth, Value *v) {
    if (depth >= JUST_MAX_NESTING) return true;
    for (int i = 0; i < depth; i++) if (path[i] == v) return true;
    return false;
}

static void print_value(StrBuf *b, Value *v, Value **path, int depth) {
    if (!v) { sb_str(b, "null"); return; }
    switch (v->type) {
        case TYPE_NULL: sb_str(b, "null"); break;
        case TYPE_NUMBER: { char n[64]; format_double(v->data.number, n, sizeof(n)); sb_str(b, n); break; }
        case TYPE_STRING: sb_str(b, v->data.string); break;
        case TYPE_BOOL: sb_str(b, v->data.boolean ? "true" : "false"); break;
        case TYPE_OBJECT:
        case TYPE_ARRAY: {
            bool obj = v->type == TYPE_OBJECT;
            if (too_nested(path, depth, v)) { sb_str(b, obj ? "{...}" : "[...]"); break; }
            path[depth] = v;
            sb_str(b, obj ? "{" : "[");
            int n = obj ? v->data.object.count : v->data.array.count;
            for (int i = 0; i < n; i++) {
                if (i) sb_str(b, ", ");
                if (obj) { sb_str(b, v->data.object.keys[i]); sb_str(b, ": "); }
                print_value(b, obj ? v->data.object.values[i] : v->data.array.items[i], path, depth + 1);
            }
            sb_str(b, obj ? "}" : "]");
            break;
        }
        default: sb_str(b, "<function>");
    }
}

char* value_to_string_raw(Value *v) {
    StrBuf b = {0};
    Value *path[JUST_MAX_NESTING];
    print_value(&b, v, path, 0);
    return b.s ? b.s : str_dup("");
}

Value* value_to_string(JustState *j, Value *v) {
    if (!v) return create_string(j, "null");
    if (v->type == TYPE_STRING) return v;
    char *s = value_to_string_raw(v);
    Value *r = create_string(j, s);
    free(s);
    return r;
}

static void json_quote(StrBuf *b, const char *s) {
    sb_str(b, "\"");
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"') sb_str(b, "\\\"");
        else if (c == '\\') sb_str(b, "\\\\");
        else if (c == '\n') sb_str(b, "\\n");
        else if (c == '\r') sb_str(b, "\\r");
        else if (c == '\t') sb_str(b, "\\t");
        else if (c < 0x20) { char u[8]; snprintf(u, sizeof(u), "\\u%04x", c); sb_str(b, u); }
        else sb_add(b, s, 1);
    }
    sb_str(b, "\"");
}

static bool write_json(StrBuf *b, Value *v, Value **path, int depth) {
    if (!v) { sb_str(b, "null"); return true; }
    switch (v->type) {
        case TYPE_NUMBER: {
            char n[64];
            if (isnan(v->data.number) || isinf(v->data.number)) sb_str(b, "null");
            else { format_double(v->data.number, n, sizeof(n)); sb_str(b, n); }
            return true;
        }
        case TYPE_BOOL: sb_str(b, v->data.boolean ? "true" : "false"); return true;
        case TYPE_STRING: json_quote(b, v->data.string); return true;
        case TYPE_OBJECT:
        case TYPE_ARRAY: {
            bool obj = v->type == TYPE_OBJECT;
            if (too_nested(path, depth, v)) return false;
            path[depth] = v;
            sb_str(b, obj ? "{" : "[");
            int n = obj ? v->data.object.count : v->data.array.count;
            for (int i = 0; i < n; i++) {
                if (i) sb_str(b, ",");
                if (obj) { json_quote(b, v->data.object.keys[i]); sb_str(b, ":"); }
                if (!write_json(b, obj ? v->data.object.values[i] : v->data.array.items[i], path, depth + 1)) return false;
            }
            sb_str(b, obj ? "}" : "]");
            return true;
        }
        default: sb_str(b, "null"); return true;
    }
}

Value* value_to_json(JustState *j, Value *v) {
    StrBuf b = {0};
    Value *path[JUST_MAX_NESTING];
    bool ok = write_json(&b, v, path, 0);
    if (!ok) just_error(j, "json: value is cyclic or nested too deeply");
    Value *r = create_string(j, ok && b.s ? b.s : "null");
    free(b.s);
    return r;
}

static void json_skip(const char **p) {
    while (**p == ' ' || **p == ',' || **p == ':' || **p == '\n' || **p == '\t' || **p == '\r') (*p)++;
}

static int json_hex4(const char *s) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        int c = (unsigned char)s[i];
        if (c >= '0' && c <= '9') v = v * 16 + c - '0';
        else if ((c | 32) >= 'a' && (c | 32) <= 'f') v = v * 16 + (c | 32) - 'a' + 10;
        else return -1;
    }
    return v;
}

/* *p points at the opening quote; returns a malloc'd string */
static char* json_read_string(const char **p) {
    StrBuf b = {0};
    sb_add(&b, "", 0);
    (*p)++;
    while (**p && **p != '"') {
        if (**p != '\\' || !(*p)[1]) { sb_add(&b, *p, 1); (*p)++; continue; }
        (*p)++;
        char c = **p;
        (*p)++;
        if (c == 'n') sb_add(&b, "\n", 1);
        else if (c == 't') sb_add(&b, "\t", 1);
        else if (c == 'r') sb_add(&b, "\r", 1);
        else if (c == 'f') sb_add(&b, "\f", 1);
        else if (c == 'b') sb_add(&b, "\b", 1);
        else if (c == 'u' && json_hex4(*p) >= 0) {
            unsigned cp = (unsigned)json_hex4(*p);
            *p += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && (*p)[0] == '\\' && (*p)[1] == 'u') {
                int lo = json_hex4(*p + 2);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); *p += 6; }
            }
            char u[4]; int n;
            if (cp < 0x80) { u[0] = (char)cp; n = 1; }
            else if (cp < 0x800) { u[0] = (char)(0xC0 | (cp >> 6)); u[1] = (char)(0x80 | (cp & 63)); n = 2; }
            else if (cp < 0x10000) { u[0] = (char)(0xE0 | (cp >> 12)); u[1] = (char)(0x80 | ((cp >> 6) & 63)); u[2] = (char)(0x80 | (cp & 63)); n = 3; }
            else { u[0] = (char)(0xF0 | (cp >> 18)); u[1] = (char)(0x80 | ((cp >> 12) & 63)); u[2] = (char)(0x80 | ((cp >> 6) & 63)); u[3] = (char)(0x80 | (cp & 63)); n = 4; }
            if (cp) sb_add(&b, u, n);
        }
        else sb_add(&b, &c, 1);
    }
    if (**p == '"') (*p)++;
    return b.s ? b.s : str_dup("");
}

static Value* json_parse_nested(JustState *j, const char **p, int depth) {
    while (**p == ' ' || **p == '\n' || **p == '\t' || **p == '\r') (*p)++;
    if (**p == '{' || **p == '[') {
        if (depth >= JUST_MAX_NESTING) {
            just_error(j, "json_parse: nested too deeply");
            *p += strlen(*p);
            return create_value(j, TYPE_NULL);
        }
        bool obj = **p == '{';
        char close = obj ? '}' : ']';
        (*p)++;
        Value *c = obj ? create_object(j) : create_array(j);
        for (;;) {
            json_skip(p);
            if (!**p || **p == close) break;
            const char *before = *p;
            if (obj) {
                if (**p != '"') break;
                char *key = json_read_string(p);
                json_skip(p);
                object_set(c, key, json_parse_nested(j, p, depth + 1));
                free(key);
            } else {
                array_push(c, json_parse_nested(j, p, depth + 1));
            }
            if (*p == before) break;          /* malformed input: stop, do not loop */
        }
        if (**p == close) (*p)++;
        return c;
    }
    if (**p == '"') {
        char *str = json_read_string(p);
        Value *r = create_string(j, str);
        free(str);
        return r;
    }
    if (**p == 't' || **p == 'f') {
        bool b = (**p == 't');
        while (**p && isalpha((unsigned char)**p)) (*p)++;
        return create_bool(j, b);
    }
    if (**p == 'n') {
        while (**p && isalpha((unsigned char)**p)) (*p)++;
        return create_value(j, TYPE_NULL);
    }
    char *ep;
    double n = strtod(*p, &ep);
    if (ep != *p) {
        *p = ep;
        return create_number(j, n);
    }
    return create_value(j, TYPE_NULL);
}

Value* json_parse_value(JustState *j, const char **p) { return json_parse_nested(j, p, 0); }

Value* builtin_print(JustState *j, Value **args, int count) {
    for (int i = 0; i < count; i++) {
        char *s = value_to_string_raw(args[i]);
        printf("%s", s);
        free(s);
        if (i < count - 1) printf(" ");
    }
    printf("\n");
    return create_value(j, TYPE_NULL);
}

Value* builtin_type(JustState *j, Value **args, int count) {
    if (count < 1) return create_string(j, "null");
    char *t[] = {"null","number","string","bool","object","array","function","native_function"};
    return create_string(j, t[args[0]->type]);
}

static int utf8_charlen(const char *p) {
    unsigned char c = (unsigned char)*p;
    int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
    for (int i = 1; i < n; i++) if (((unsigned char)p[i] & 0xC0) != 0x80) return 1;
    return n;
}
static int utf8_count_n(const char *s, size_t nbytes) {
    int n = 0; const char *e = s + nbytes;
    while (s < e && *s) { s += utf8_charlen(s); n++; }
    return n;
}
static int utf8_count(const char *s) {
    int n = 0;
    while (*s) { s += utf8_charlen(s); n++; }
    return n;
}
/* byte offset of the idx-th character (clamped to the end of the string) */
static size_t utf8_offset(const char *s, int idx) {
    const char *p = s;
    while (*p && idx > 0) { p += utf8_charlen(p); idx--; }
    return (size_t)(p - s);
}

Value* builtin_len(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    Value *v = args[0];
    if (v->type == TYPE_STRING) return create_number(j, utf8_count(v->data.string));
    if (v->type == TYPE_ARRAY) return create_number(j, v->data.array.count);
    if (v->type == TYPE_OBJECT) return create_number(j, v->data.object.count);
    return create_number(j, 0);
}

Value* builtin_input(JustState *j, Value **args, int count) {
    (void)args; (void)count;
    char b[MAX_STRING];
    if (fgets(b, MAX_STRING, stdin)) {
        b[strcspn(b, "\n")] = 0;
        return create_string(j, b);
    }
    return create_string(j, "");
}

Value* builtin_int(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, (int)value_to_number(args[0]));
}

Value* builtin_str(JustState *j, Value **args, int count) {
    if (count < 1) return create_string(j, "");
    return value_to_string(j, args[0]);
}

Value* builtin_bool(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, value_to_bool(args[0]));
}

Value* builtin_range(JustState *j, Value **args, int count) {
    Value *a = create_array(j);
    if (count >= 1) {
        int s = 0, e = (int)value_to_number(args[0]), st = 1;
        if (count >= 2) {
            s = e;
            e = (int)value_to_number(args[1]);
        }
        if (count >= 3) st = (int)value_to_number(args[2]);
        if (st > 0)
            for (int i = s; i < e; i += st) array_push(a, create_number(j, i));
        else if (st < 0)
            for (int i = s; i > e; i += st) array_push(a, create_number(j, i));
    }
    return a;
}

Value* builtin_keys(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_OBJECT) return create_array(j);
    Value *a = create_array(j);
    for (int i = 0; i < args[0]->data.object.count; i++)
        array_push(a, create_string(j, args[0]->data.object.keys[i]));
    return a;
}

Value* builtin_values(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_OBJECT) return create_array(j);
    Value *a = create_array(j);
    for (int i = 0; i < args[0]->data.object.count; i++)
        array_push(a, clone_value(j, args[0]->data.object.values[i]));
    return a;
}

Value* builtin_has(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_OBJECT || args[1]->type != TYPE_STRING)
        return create_bool(j, false);
    return create_bool(j, object_has(args[0], args[1]->data.string));
}

Value* builtin_read_file(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_FILES)) { just_error(j, "File access disabled for this interpreter"); return create_value(j, TYPE_NULL); }
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    FILE *f = fopen(args[0]->data.string, "r");
    if (!f) return create_string(j, "");
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc(sz + 1);
    size_t _rd = fread(b, 1, sz, f); (void)_rd;
    b[sz] = '\0';
    fclose(f);
    Value *v = create_string(j, b);
    free(b);
    return v;
}

Value* builtin_write_file(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_FILES)) { just_error(j, "File access disabled for this interpreter"); return create_bool(j, false); }
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_bool(j, false);
    FILE *f = fopen(args[0]->data.string, "w");
    if (!f) return create_bool(j, false);
    fprintf(f, "%s", args[1]->data.string);
    fclose(f);
    return create_bool(j, true);
}

Value* builtin_json_export(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING) return create_bool(j, false);
    FILE *f = fopen(args[0]->data.string, "w");
    if (!f) { return create_bool(j, false); }
    Value *jv = value_to_json(j, args[1]);
    fprintf(f, "%s", jv->data.string);
    fclose(f);
    return create_bool(j, true);
}

Value* builtin_json(JustState *j, Value **args, int count) {
    if (count < 1) return create_string(j, "null");
    return value_to_json(j, args[0]);
}

Value* builtin_json_parse(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_value(j, TYPE_NULL);
    const char *p = args[0]->data.string;
    return json_parse_value(j, &p);
}

Value* builtin_import_json(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_value(j, TYPE_NULL);
    FILE *f = fopen(args[0]->data.string, "r");
    if (!f) return create_value(j, TYPE_NULL);
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc(sz + 1);
    size_t _rd = fread(b, 1, sz, f); (void)_rd;
    b[sz] = '\0';
    fclose(f);
    const char *p = b;
    Value *v = json_parse_value(j, &p);
    free(b);
    return v;
}

Value* builtin_split(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_array(j);
    char *s = str_dup(args[0]->data.string), *d = args[1]->data.string;
    Value *a = create_array(j);
    char *saveptr, *token = strtok_r(s, d, &saveptr);
    while (token) {
        array_push(a, create_string(j, token));
        token = strtok_r(NULL, d, &saveptr);
    }
    free(s);
    return a;
}

Value* builtin_upper(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *s = str_dup(args[0]->data.string);
    for (int i = 0; s[i]; i++) s[i] = toupper(s[i]);
    Value *v = create_string(j, s);
    free(s);
    return v;
}

Value* builtin_lower(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *s = str_dup(args[0]->data.string);
    for (int i = 0; s[i]; i++) s[i] = tolower(s[i]);
    Value *v = create_string(j, s);
    free(s);
    return v;
}

Value* builtin_replace(JustState *j, Value **args, int count) {
    if (count < 3 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING || args[2]->type != TYPE_STRING)
        return create_string(j, "");
    char *s = str_dup(args[0]->data.string), *f = args[1]->data.string, *t = args[2]->data.string;
    char *p;
    while ((p = strstr(s, f))) {
        int pl = p - s;
        int nl = pl + strlen(t) + strlen(p + strlen(f)) + 1;
        char *n = malloc(nl);
        strncpy(n, s, pl);
        n[pl] = '\0';
        strcat(n, t);
        strcat(n, p + strlen(f));
        free(s);
        s = n;
    }
    Value *v = create_string(j, s);
    free(s);
    return v;
}

Value* builtin_regex_match(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_bool(j, false);
    int matchlength;
    int idx = re_match(args[1]->data.string, args[0]->data.string, &matchlength);
    return create_bool(j, idx >= 0);
}

Value* builtin_regex_find(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_value(j, TYPE_NULL);
    int matchlength;
    int idx = re_match(args[1]->data.string, args[0]->data.string, &matchlength);
    if (idx < 0) return create_value(j, TYPE_NULL);
    char *out = malloc((size_t)matchlength + 1);
    memcpy(out, args[0]->data.string + idx, (size_t)matchlength);
    out[matchlength] = '\0';
    Value *v = create_string(j, out);
    free(out);
    return v;
}

Value* builtin_regex_find_all(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_array(j);
    Value *result = create_array(j);
    const char *s = args[0]->data.string;
    int offset = 0;
    int total = (int)strlen(s);
    while (offset <= total) {
        int matchlength;
        int idx = re_match(args[1]->data.string, s + offset, &matchlength);
        if (idx < 0) break;
        if (matchlength == 0) {
            offset += idx + 1;
            continue;
        }
        char *out = malloc((size_t)matchlength + 1);
        memcpy(out, s + offset + idx, (size_t)matchlength);
        out[matchlength] = '\0';
        array_push(result, create_string(j, out));
        free(out);
        offset += idx + matchlength;
    }
    return result;
}

Value* builtin_regex_replace(JustState *j, Value **args, int count) {
    if (count < 3 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING || args[2]->type != TYPE_STRING)
        return create_string(j, args[0]->type == TYPE_STRING ? args[0]->data.string : "");
    const char *s = args[0]->data.string;
    const char *pattern = args[1]->data.string;
    const char *repl = args[2]->data.string;
    size_t cap = strlen(s) + 1;
    char *out = malloc(cap);
    out[0] = '\0';
    size_t out_len = 0;
    int offset = 0;
    int total = (int)strlen(s);

    while (offset <= total) {
        int matchlength;
        int idx = re_match(pattern, s + offset, &matchlength);
        if (idx < 0) break;
        size_t prefix_len = (size_t)idx;
        size_t need = out_len + prefix_len + strlen(repl) + 1;
        if (need > cap) { cap = need * 2; out = realloc(out, cap); }
        memcpy(out + out_len, s + offset, prefix_len);
        out_len += prefix_len;
        memcpy(out + out_len, repl, strlen(repl));
        out_len += strlen(repl);
        out[out_len] = '\0';

        if (matchlength == 0) {
            size_t need2 = out_len + 2;
            if (need2 > cap) { cap = need2 * 2; out = realloc(out, cap); }
            if (offset + idx < total) out[out_len++] = s[offset + idx];
            out[out_len] = '\0';
            offset += idx + 1;
        } else {
            offset += idx + matchlength;
        }
    }

    if (offset < total) {
        size_t rest = (size_t)(total - offset);
        size_t need = out_len + rest + 1;
        if (need > cap) { cap = need; out = realloc(out, cap); }
        memcpy(out + out_len, s + offset, rest);
        out_len += rest;
        out[out_len] = '\0';
    }
    Value *v = create_string(j, out);
    free(out);
    return v;
}

Value* builtin_sqrt(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, sqrt(value_to_number(args[0])));
}

Value* builtin_random(JustState *j, Value **args, int count) {

    /* random()         -> [0, 1)
       random(max)      -> [0, max)
       random(min, max) -> [min, max)   (FIX: used to ignore `min` and return [0, min)) */
    double lo_bound = 0.0;
    double hi_bound = 1.0;
    if (count >= 2) {
        lo_bound = value_to_number(args[0]);
        hi_bound = value_to_number(args[1]);
    } else if (count == 1) {
        hi_bound = value_to_number(args[0]);
    }
    double span = 4294967296.0;
    double hi = (double)xorshift32(&j->rand_seed) / span;
    double lo = (double)xorshift32(&j->rand_seed) / span;
    double r = hi + lo / span;
    if (r >= 1.0) r = 0.999999999999;
    return create_number(j, lo_bound + r * (hi_bound - lo_bound));
}

Value* builtin_substr(JustState *j, Value **args, int count) {

    if (count < 2 || args[0]->type != TYPE_STRING) return create_string(j, "");
    const char *s = args[0]->data.string;
    int len = utf8_count(s);
    int start = (int)value_to_number(args[1]);
    if (start < 0) start += len;
    if (start < 0) start = 0;
    if (start > len) start = len;
    int take = len - start;
    if (count >= 3) {
        take = (int)value_to_number(args[2]);
        if (take < 0) take = 0;
    }
    if (start + take > len) take = len - start;
    size_t b0 = utf8_offset(s, start);
    size_t b1 = b0 + utf8_offset(s + b0, take);
    size_t nb = b1 - b0;
    char *out = malloc(nb + 1);
    memcpy(out, s + b0, nb);
    out[nb] = '\0';
    Value *v = create_string(j, out);
    free(out);
    return v;
}

Value* builtin_sin(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, sin(value_to_number(args[0])));
}

Value* builtin_cos(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, cos(value_to_number(args[0])));
}

Value* builtin_tan(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, tan(value_to_number(args[0])));
}

Value* builtin_asin(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, asin(value_to_number(args[0])));
}

Value* builtin_acos(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, acos(value_to_number(args[0])));
}

Value* builtin_atan(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, atan(value_to_number(args[0])));
}

Value* builtin_atan2(JustState *j, Value **args, int count) {
    if (count < 2) return create_number(j, 0);
    return create_number(j, atan2(value_to_number(args[0]), value_to_number(args[1])));
}

Value* builtin_log(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, log(value_to_number(args[0])));
}

Value* builtin_exp(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, exp(value_to_number(args[0])));
}

#define NATIVE_ROOT(v) do { if (j->tn < (1 << 20)) j->troots[j->tn++] = (v); } while (0)

Value* builtin_filter(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY ||
        (args[1]->type != TYPE_NATIVE_FUNC && args[1]->type != TYPE_FUNCTION))
        return create_array(j);

    Value *result = create_array(j);
    NATIVE_ROOT(result);
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *item = args[0]->data.array.items[i];
        Value *cond = call_function_value(j, args[1], &item, 1);
        if (value_to_bool(cond)) array_push(result, item);
    }
    return result;
}

Value* builtin_map(JustState *j, Value **args, int count) {

    if (count < 2 || args[0]->type != TYPE_ARRAY ||
        (args[1]->type != TYPE_NATIVE_FUNC && args[1]->type != TYPE_FUNCTION))
        return create_array(j);
    Value *result = create_array(j);
    NATIVE_ROOT(result);
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *item = args[0]->data.array.items[i];
        Value *mapped = call_function_value(j, args[1], &item, 1);
        array_push(result, mapped);
    }
    return result;
}

Value* builtin_reduce(JustState *j, Value **args, int count) {

    if (count < 2 || args[0]->type != TYPE_ARRAY ||
        (args[1]->type != TYPE_NATIVE_FUNC && args[1]->type != TYPE_FUNCTION))
        return create_value(j, TYPE_NULL);
    Value *acc;
    int start = 0;
    if (count >= 3) {
        acc = args[2];
    } else if (args[0]->data.array.count > 0) {
        acc = args[0]->data.array.items[0];
        start = 1;
    } else {
        return create_value(j, TYPE_NULL);
    }
    int acc_slot = j->tn;
    NATIVE_ROOT(acc);
    for (int i = start; i < args[0]->data.array.count; i++) {
        Value *pair[2] = { acc, args[0]->data.array.items[i] };
        acc = call_function_value(j, args[1], pair, 2);
        if (acc_slot < j->tn) j->troots[acc_slot] = acc;
    }
    return acc;
}

Value* builtin_find(JustState *j, Value **args, int count) {

    if (count < 2 || args[0]->type != TYPE_ARRAY ||
        (args[1]->type != TYPE_NATIVE_FUNC && args[1]->type != TYPE_FUNCTION))
        return create_value(j, TYPE_NULL);
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *item = args[0]->data.array.items[i];
        Value *cond = call_function_value(j, args[1], &item, 1);
        if (value_to_bool(cond)) return item;
    }
    return create_value(j, TYPE_NULL);
}

Value* builtin_index_of(JustState *j, Value **args, int count) {

    if (count < 2) return create_number(j, -1);
    if (args[0]->type == TYPE_ARRAY) {
        for (int i = 0; i < args[0]->data.array.count; i++)
            if (values_equal(args[0]->data.array.items[i], args[1])) return create_number(j, i);
        return create_number(j, -1);
    }
    if (args[0]->type == TYPE_STRING && args[1]->type == TYPE_STRING) {
        char *p = strstr(args[0]->data.string, args[1]->data.string);
        return create_number(j, p ? (double)utf8_count_n(args[0]->data.string, (size_t)(p - args[0]->data.string)) : -1);
    }
    return create_number(j, -1);
}

Value* builtin_includes(JustState *j, Value **args, int count) {
    if (count < 2) return create_bool(j, false);
    Value *idx = builtin_index_of(j, args, count);
    return create_bool(j, value_to_number(idx) >= 0);
}

Value* builtin_slice(JustState *j, Value **args, int count) {

    if (count < 2) return create_value(j, TYPE_NULL);
    if (args[0]->type == TYPE_ARRAY) {
        int len = args[0]->data.array.count;
        int start = normalize_index((int)value_to_number(args[1]), len);
        int end = count >= 3 ? normalize_index((int)value_to_number(args[2]), len) : len;
        if (start < 0) start = 0;
        if (end > len) end = len;
        Value *result = create_array(j);
        for (int i = start; i < end; i++) array_push(result, args[0]->data.array.items[i]);
        return result;
    }
    if (args[0]->type == TYPE_STRING) {
        Value *sargs[3];
        sargs[0] = args[0];
        sargs[1] = args[1];
        int n = 2;
        if (count >= 3) {
            int len = utf8_count(args[0]->data.string);
            int start = normalize_index((int)value_to_number(args[1]), len);
            int end = normalize_index((int)value_to_number(args[2]), len);
            sargs[2] = create_number(j, end - start > 0 ? end - start : 0);
            n = 3;
        }
        return builtin_substr(j, sargs, n);
    }
    return create_value(j, TYPE_NULL);
}

Value* builtin_concat(JustState *j, Value **args, int count) {

    Value *result = create_array(j);
    for (int a = 0; a < count; a++) {
        if (args[a]->type != TYPE_ARRAY) continue;
        for (int i = 0; i < args[a]->data.array.count; i++)
            array_push(result, args[a]->data.array.items[i]);
    }
    return result;
}

Value* builtin_unique(JustState *j, Value **args, int count) {

    if (count < 1 || args[0]->type != TYPE_ARRAY) return create_array(j);
    Value *result = create_array(j);
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *item = args[0]->data.array.items[i];
        bool seen = false;
        for (int k = 0; k < result->data.array.count; k++) {
            if (values_equal(result->data.array.items[k], item)) { seen = true; break; }
        }
        if (!seen) array_push(result, item);
    }
    return result;
}

Value* builtin_sum(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY) return create_number(j, 0);
    double total = 0;
    for (int i = 0; i < args[0]->data.array.count; i++)
        total += value_to_number(args[0]->data.array.items[i]);
    return create_number(j, total);
}

Value* builtin_clamp(JustState *j, Value **args, int count) {
    if (count < 3) return create_number(j, count >= 1 ? value_to_number(args[0]) : 0);
    double v = value_to_number(args[0]), lo = value_to_number(args[1]), hi = value_to_number(args[2]);
    if (v < lo) v = lo;
    if (v > hi) v = hi;
    return create_number(j, v);
}

static Value* pad_string(JustState *j, Value **args, int count, bool at_start) {
    if (count < 2 || args[0]->type != TYPE_STRING) return create_string(j, "");
    const char *s = args[0]->data.string;
    int target = (int)value_to_number(args[1]);
    char pad = (count >= 3 && args[2]->type == TYPE_STRING && args[2]->data.string[0]) ? args[2]->data.string[0] : ' ';
    int len = utf8_count(s);
    if (len >= target) return create_string(j, s);
    size_t bytes = strlen(s), padlen = (size_t)(target - len);
    char *out = malloc(bytes + padlen + 1);
    if (at_start) { memset(out, pad, padlen); memcpy(out + padlen, s, bytes + 1); }
    else { memcpy(out, s, bytes); memset(out + bytes, pad, padlen); out[bytes + padlen] = 0; }
    Value *v = create_string(j, out);
    free(out);
    return v;
}
Value* builtin_pad_start(JustState *j, Value **args, int count) { return pad_string(j, args, count, true); }
Value* builtin_pad_end(JustState *j, Value **args, int count) { return pad_string(j, args, count, false); }

Value* builtin_merge(JustState *j, Value **args, int count) {

    Value *result = create_object(j);
    for (int a = 0; a < count; a++) {
        if (args[a]->type != TYPE_OBJECT) continue;
        for (int i = 0; i < args[a]->data.object.count; i++)
            object_set(result, args[a]->data.object.keys[i], args[a]->data.object.values[i]);
    }
    return result;
}

Value* builtin_entries(JustState *j, Value **args, int count) {

    if (count < 1 || args[0]->type != TYPE_OBJECT) return create_array(j);
    Value *result = create_array(j);
    for (int i = 0; i < args[0]->data.object.count; i++) {
        Value *pair = create_array(j);
        array_push(pair, create_string(j, args[0]->data.object.keys[i]));
        array_push(pair, args[0]->data.object.values[i]);
        array_push(result, pair);
    }
    return result;
}

Value* builtin_floor(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, floor(value_to_number(args[0])));
}

Value* builtin_ceil(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, ceil(value_to_number(args[0])));
}

Value* builtin_round(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    return create_number(j, round(value_to_number(args[0])));
}

Value* builtin_now(JustState *j, Value **args, int count) {
    (void)args; (void)count;
    time_t t = time(NULL);
    struct tm *tm = localtime(&t);
    char buf[128];

    if (count >= 1 && args[0]->type == TYPE_STRING) {

        strftime(buf, sizeof(buf), args[0]->data.string, tm);
    } else {

        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", tm);
    }
    return create_string(j, buf);
}

Value* builtin_exec(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_EXEC)) { just_error(j, "Shell exec disabled for this interpreter"); return create_string(j, ""); }
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *cmd = args[0]->data.string;
    char buf[MAX_STRING];
    FILE *fp = popen(cmd, "r");
    if (!fp) return create_string(j, "");
    int total = 0;
    while (fgets(buf + total, MAX_STRING - total - 1, fp))
        total = strlen(buf);
    pclose(fp);
    return create_string(j, buf);
}

Value* builtin_sleep(JustState *j, Value **args, int count) {
    if (count < 1) return create_value(j, TYPE_NULL);
    int ms = (int)value_to_number(args[0]);
    if (ms < 0) ms = 0;
    if (ms > 60000) ms = 60000;
    just_sleep_ms(ms);
    return create_value(j, TYPE_NULL);
}

Value* builtin_env(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *val = getenv(args[0]->data.string);
    return val ? create_string(j, val) : create_string(j, "");
}

Value* builtin_color(JustState *j, Value **args, int count, const char *ansi_code, int win_color) {
    (void)win_color;
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *text = args[0]->data.string;
#ifdef _WIN32
    if (j->win10_ansi_supported) {
        char buf[MAX_STRING];
        snprintf(buf, MAX_STRING, "\033[%sm%s\033[0m", ansi_code, text);
        return create_string(j, buf);
    } else {
        return create_string(j, text);
    }
#else
    char buf[MAX_STRING];
    snprintf(buf, MAX_STRING, "\033[%sm%s\033[0m", ansi_code, text);
    return create_string(j, buf);
#endif
}

Value* builtin_red(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "31", 12);
}
Value* builtin_green(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "32", 10);
}
Value* builtin_yellow(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "33", 14);
}
Value* builtin_blue(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "34", 9);
}
Value* builtin_magenta(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "35", 13);
}
Value* builtin_cyan(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "36", 11);
}
Value* builtin_bold(JustState *j, Value **args, int count) {
    return builtin_color(j, args, count, "1", 15);
}

Value* builtin_task(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_value(j, TYPE_NULL);
    Value **slot = env_slot(j->global_env, intern(j, args[0]->data.string), NULL, NULL);
    if (!slot || (*slot)->type != TYPE_FUNCTION) {
        just_error(j, "Task not found");
        return create_value(j, TYPE_NULL);
    }
    return call_function_value(j, *slot, NULL, 0);
}

Value* builtin_watch(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING) return create_value(j, TYPE_NULL);
    char *filepath = args[0]->data.string;
    struct stat st;
    if (stat(filepath, &st) != 0) {
        just_error(j, "watch: file not found");
        return create_value(j, TYPE_NULL);
    }
    time_t last_modified = st.st_mtime;
    printf("Watching: %s\n", filepath);

    long max_checks = j->max_iterations;
    if (count >= 3) {
        double mc = value_to_number(args[2]);
        if (mc > 0) max_checks = (long)mc;
    }
    for (long iter = 0; iter < max_checks; iter++) {
        just_sleep_ms(500);
        if (stat(filepath, &st) == 0 && st.st_mtime != last_modified) {
            last_modified = st.st_mtime;
            if (args[1]->type == TYPE_STRING) {
                Value *ta[1] = {args[1]};
                builtin_task(j, ta, 1);
            }
        }
    }
    return create_value(j, TYPE_NULL);
}

Value* builtin_error(JustState *j, Value **args, int count) {

    const char *msg = (count >= 1 && args[0]->type == TYPE_STRING) ? args[0]->data.string : "error";
    just_error(j, msg);
    free(j->error_message);
    j->error_message = str_dup(msg);
    j->error_value = create_string(j, msg);
    j->current_flow = FLOW_ERROR;
    return create_value(j, TYPE_NULL);
}

Value* builtin_load_plugin(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_PLUGIN)) { just_error(j, "Plugin loading disabled for this interpreter"); return create_bool(j, false); }
    if (count < 1 || args[0]->type != TYPE_STRING) return create_bool(j, false);
    char *name = args[0]->data.string;
    char fn[MAX_STRING];

    plugin_lock_acquire();

    plugin_state = j;

#ifdef _WIN32
    snprintf(fn, MAX_STRING, "%s.dll", name);
    HMODULE h = LoadLibraryA(fn);
    if (!h) {
        plugin_state = NULL;
        plugin_lock_release();
        return create_bool(j, false);
    }
    int (*entry)(JustState*) = (int(*)(JustState*))(void*)GetProcAddress(h, "just_plugin_init");
    void (*init)(RegisterFunc) = (void(*)(RegisterFunc))(void*)GetProcAddress(h, "init_plugin");
    bool ok = false;
    if (entry) ok = entry(j) == JUST_PLUGIN_ABI;
    else if (init) { init(plugin_adapter); ok = true; }
    if (!ok) {
        FreeLibrary(h);
        plugin_state = NULL;
        plugin_lock_release();
        return create_bool(j, false);
    }
#else
    snprintf(fn, MAX_STRING, "./%s.so", name);
    void *h = dlopen(fn, RTLD_NOW);
    if (!h) {
        plugin_state = NULL;
        plugin_lock_release();
        return create_bool(j, false);
    }
    int (*entry)(JustState*) = (int(*)(JustState*))dlsym(h, "just_plugin_init");
    void (*init)(RegisterFunc) = (void(*)(RegisterFunc))dlsym(h, "init_plugin");
    bool ok = false;
    if (entry) ok = entry(j) == JUST_PLUGIN_ABI;
    else if (init) { init(plugin_adapter); ok = true; }
    if (!ok) {
        dlclose(h);
        plugin_state = NULL;
        plugin_lock_release();
        return create_bool(j, false);
    }
#endif

    j->loaded_plugins = realloc(j->loaded_plugins, sizeof(void*) * (j->loaded_plugin_count + 1));
    j->loaded_plugins[j->loaded_plugin_count++] = h;

    plugin_state = NULL;
    plugin_lock_release();
    return create_bool(j, true);
}

Value* builtin_pow(JustState *j, Value **args, int count) {
    if (count < 2) return create_number(j, 0);
    return create_number(j, pow(value_to_number(args[0]), value_to_number(args[1])));
}

Value* builtin_min(JustState *j, Value **args, int count) {
    if (count < 2) return create_number(j, 0);
    double a = value_to_number(args[0]), b = value_to_number(args[1]);
    return create_number(j, a < b ? a : b);
}

Value* builtin_max(JustState *j, Value **args, int count) {
    if (count < 2) return create_number(j, 0);
    double a = value_to_number(args[0]), b = value_to_number(args[1]);
    return create_number(j, a > b ? a : b);
}

Value* builtin_abs(JustState *j, Value **args, int count) {
    if (count < 1) return create_number(j, 0);
    double v = value_to_number(args[0]);
    return create_number(j, v < 0 ? -v : v);
}

Value* builtin_join(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY || args[1]->type != TYPE_STRING)
        return create_string(j, "");
    Value *a = args[0];
    char *d = args[1]->data.string;
    char buf[MAX_STRING] = "";
    for (int i = 0; i < a->data.array.count; i++) {
        if (i > 0) strcat(buf, d);
        char *s = value_to_string_raw(a->data.array.items[i]);
        strcat(buf, s);
        free(s);
    }
    return create_string(j, buf);
}

Value* builtin_trim(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    char *s = str_dup(args[0]->data.string);
    char *start = s;
    while (*start == ' ') start++;
    if (*start == '\0') {
        free(s);
        return create_string(j, "");
    }
    char *end = start + strlen(start) - 1;
    while (end > start && *end == ' ') end--;
    *(end+1) = '\0';
    Value *v = create_string(j, start);
    free(s);
    return v;
}

Value* builtin_read_json(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_FILES)) { just_error(j, "File access disabled for this interpreter"); return create_value(j, TYPE_NULL); }
    return builtin_import_json(j, args, count);
}

Value* builtin_write_json(JustState *j, Value **args, int count) {
    if (!(j->capabilities & JUST_CAP_FILES)) { just_error(j, "File access disabled for this interpreter"); return create_bool(j, false); }
    if (count < 2 || args[0]->type != TYPE_STRING) return create_bool(j, false);
    return builtin_json_export(j, args, count);
}

Value* builtin_exists(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_bool(j, false);
    FILE *f = fopen(args[0]->data.string, "r");
    if (f) {
        fclose(f);
        return create_bool(j, true);
    }
    return create_bool(j, false);
}

Value* builtin_contains(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_bool(j, false);
    return create_bool(j, strstr(args[0]->data.string, args[1]->data.string) != NULL);
}

Value* builtin_starts_with(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_bool(j, false);

    char *str = args[0]->data.string;
    char *prefix = args[1]->data.string;
    int len = strlen(prefix);

    return create_bool(j, strncmp(str, prefix, len) == 0);
}

Value* builtin_ends_with(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING || args[1]->type != TYPE_STRING)
        return create_bool(j, false);

    char *str = args[0]->data.string;
    char *suffix = args[1]->data.string;
    int str_len = strlen(str);
    int suffix_len = strlen(suffix);

    if (suffix_len > str_len) return create_bool(j, false);
    return create_bool(j, strcmp(str + str_len - suffix_len, suffix) == 0);
}

Value* builtin_repeat(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_STRING)
        return create_string(j, "");

    char *str = args[0]->data.string;
    int n = (int)value_to_number(args[1]);
    if (n < 0) n = 0;
    if (n > 10000) n = 10000;

    int len = strlen(str);
    char *result = malloc(len * n + 1);
    if (!result) return create_string(j, "");

    result[0] = '\0';
    for (int i = 0; i < n; i++) {
        strcat(result, str);
    }

    Value *v = create_string(j, result);
    free(result);
    return v;
}

Value* builtin_is_number(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_NUMBER);
}

Value* builtin_is_string(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_STRING);
}

Value* builtin_is_bool(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_BOOL);
}

Value* builtin_is_array(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_ARRAY);
}

Value* builtin_is_object(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_OBJECT);
}

Value* builtin_is_function(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_FUNCTION || args[0]->type == TYPE_NATIVE_FUNC);
}

Value* builtin_is_null(JustState *j, Value **args, int count) {
    if (count < 1) return create_bool(j, false);
    return create_bool(j, args[0]->type == TYPE_NULL);
}

Value* builtin_array_push(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY) return create_value(j, TYPE_NULL);
    array_push(args[0], args[1]);
    return args[0];
}

Value* builtin_array_pop(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY || args[0]->data.array.count == 0)
        return create_value(j, TYPE_NULL);
    Value *last = args[0]->data.array.items[args[0]->data.array.count - 1];
    args[0]->data.array.count--;
    return last;
}

Value* builtin_first(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY || args[0]->data.array.count == 0)
        return create_value(j, TYPE_NULL);

    args[0]->data.array.items[0]->marked = true;
    return args[0]->data.array.items[0];
}

Value* builtin_last(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY || args[0]->data.array.count == 0)
        return create_value(j, TYPE_NULL);

    int last = args[0]->data.array.count - 1;
    args[0]->data.array.items[last]->marked = true;
    return args[0]->data.array.items[last];
}

Value* builtin_reverse(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY)
        return create_array(j);

    Value *arr = args[0];
    Value *result = create_array(j);

    for (int i = arr->data.array.count - 1; i >= 0; i--) {
        array_push(result, arr->data.array.items[i]);
    }

    return result;
}


Value* builtin_dirname(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING)
        return create_string(j, "");

    char *path = args[0]->data.string;
    char *last_slash = strrchr(path, '/');
#ifdef _WIN32
    char *last_backslash = strrchr(path, '\\');
    if (last_backslash > last_slash) last_slash = last_backslash;
#endif

    if (!last_slash) return create_string(j, ".");

    int len = last_slash - path;
    char *result = malloc(len + 1);
    strncpy(result, path, len);
    result[len] = '\0';

    Value *v = create_string(j, result);
    free(result);
    return v;
}

Value* builtin_basename(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING)
        return create_string(j, "");

    char *path = args[0]->data.string;
    char *last_slash = strrchr(path, '/');
#ifdef _WIN32
    char *last_backslash = strrchr(path, '\\');
    if (last_backslash > last_slash) last_slash = last_backslash;
#endif

    if (!last_slash) return create_string(j, path);
    return create_string(j, last_slash + 1);
}

Value* builtin_extname(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING)
        return create_string(j, "");

    char *path = args[0]->data.string;
    char *last_slash = strrchr(path, '/');
#ifdef _WIN32
    char *last_backslash = strrchr(path, '\\');
    if (last_backslash > last_slash) last_slash = last_backslash;
#endif

    char *start = last_slash ? last_slash + 1 : path;
    char *dot = strrchr(start, '.');

    if (!dot || dot == start) return create_string(j, "");
    return create_string(j, dot);
}

Value* builtin_join_path(JustState *j, Value **args, int count) {
    if (count < 1) return create_string(j, "");

    char result[MAX_STRING] = "";

    for (int i = 0; i < count; i++) {
        if (args[i]->type != TYPE_STRING) continue;
        char *part = args[i]->data.string;

        if (i > 0 && result[0] != '\0') {
            int len = strlen(result);
#ifdef _WIN32
            if (result[len-1] != '\\' && result[len-1] != '/') {
                strcat(result, "\\");
            }
#else
            if (result[len-1] != '/') {
                strcat(result, "/");
            }
#endif
        }
        strcat(result, part);
    }

    return create_string(j, result);
}

Value* builtin_help(JustState *j, Value **args, int count) {
    if (count < 1) {
        printf("Available built-in functions:\n  ");
        for (int i = 0; i < j->func_count; i++) {
            printf("%s", j->funcs[i].name);
            if (i < j->func_count - 1) printf((i + 1) % 8 == 0 ? "\n  " : ", ");
        }
        printf("\n\nTotal: %d functions\n", j->func_count);
    } else if (args[0]->type == TYPE_STRING) {
        Function *f = find_func(j, args[0]->data.string);
        if (f) printf("Function: %s\n  Type: native (built-in)\n", f->name);
        else printf("Function '%s' not found\n", args[0]->data.string);
    }
    return create_value(j, TYPE_NULL);
}

Value* builtin_debug(JustState *j, Value **args, int count) {
    printf("DEBUG: ");
    for (int i = 0; i < count; i++) {
        char *s = value_to_string_raw(args[i]);
        printf("%s", s);
        free(s);
        if (i < count - 1) printf(" ");
    }
    printf("\n");
    return create_value(j, TYPE_NULL);
}

Value* builtin_dump(JustState *j, Value **args, int count) {
    if (count < 1) return create_value(j, TYPE_NULL);
    char *s = value_to_string_raw(args[0]);
    printf("DUMP: %s\n", s);
    free(s);
    return create_value(j, TYPE_NULL);
}


Value* builtin_gc_get_count(JustState *j, Value **args, int count) {
    (void)args; (void)count;
    return create_number(j, j->gc_count);
}

Value* builtin_gc_get_allocations(JustState *j, Value **args, int count) {
    (void)args; (void)count;
    return create_number(j, j->total_allocations);
}

void add_native_func(JustState *j, const char *name, NativeFunc func) {
    if (!j) return;
    const char *in = intern(j, name);
    if (native_lookup(j, in)) return;
    if (j->func_count >= j->func_capacity) {
        j->func_capacity = j->func_capacity ? j->func_capacity * 2 : 64;
        j->funcs = (Function*)realloc(j->funcs, sizeof(Function) * j->func_capacity);
    }
    Function *f = &j->funcs[j->func_count];
    f->name = str_dup(name);
    f->iname = in;
    f->is_native = true;
    f->native_func = func;
    j->func_count++;
    native_rehash(j);
}

void register_builtins(JustState *j) {
	if (j->builtins_registered) return;
	j->builtins_registered = true;

    add_native_func(j, "print", builtin_print);
    add_native_func(j, "type", builtin_type);
    add_native_func(j, "len", builtin_len);
    add_native_func(j, "input", builtin_input);
    add_native_func(j, "int", builtin_int);
    add_native_func(j, "str", builtin_str);
    add_native_func(j, "bool", builtin_bool);
    add_native_func(j, "range", builtin_range);
    add_native_func(j, "keys", builtin_keys);
    add_native_func(j, "values", builtin_values);
    add_native_func(j, "has", builtin_has);
    add_native_func(j, "read", builtin_read_file);
    add_native_func(j, "write", builtin_write_file);
    add_native_func(j, "json", builtin_json);
    add_native_func(j, "export", builtin_json_export);
    add_native_func(j, "import_json", builtin_import_json);
    add_native_func(j, "split", builtin_split);
    add_native_func(j, "upper", builtin_upper);
    add_native_func(j, "lower", builtin_lower);
    add_native_func(j, "replace", builtin_replace);
    add_native_func(j, "regex_match", builtin_regex_match);
    add_native_func(j, "regex_find", builtin_regex_find);
    add_native_func(j, "regex_find_all", builtin_regex_find_all);
    add_native_func(j, "regex_replace", builtin_regex_replace);
    add_native_func(j, "sqrt", builtin_sqrt);
    add_native_func(j, "random", builtin_random);
	add_native_func(j, "sin", builtin_sin);
	add_native_func(j, "cos", builtin_cos);
	add_native_func(j, "tan", builtin_tan);
	add_native_func(j, "asin", builtin_asin);
	add_native_func(j, "acos", builtin_acos);
	add_native_func(j, "atan", builtin_atan);
	add_native_func(j, "atan2", builtin_atan2);
	add_native_func(j, "log", builtin_log);
	add_native_func(j, "exp", builtin_exp);
	global_declare(j, "PI", create_number(j, 3.141592653589793), true);
    global_declare(j, "E", create_number(j, 2.718281828459045), true);
    add_native_func(j, "floor", builtin_floor);
    add_native_func(j, "ceil", builtin_ceil);
    add_native_func(j, "round", builtin_round);
    add_native_func(j, "now", builtin_now);
    add_native_func(j, "exec", builtin_exec);
    add_native_func(j, "sleep", builtin_sleep);
    add_native_func(j, "env", builtin_env);
    add_native_func(j, "red", builtin_red);
    add_native_func(j, "green", builtin_green);
    add_native_func(j, "yellow", builtin_yellow);
    add_native_func(j, "blue", builtin_blue);
    add_native_func(j, "magenta", builtin_magenta);
    add_native_func(j, "cyan", builtin_cyan);
    add_native_func(j, "bold", builtin_bold);
    add_native_func(j, "json_parse", builtin_json_parse);
    add_native_func(j, "load_plugin", builtin_load_plugin);
    add_native_func(j, "filter", builtin_filter);
    add_native_func(j, "map", builtin_map);
    add_native_func(j, "reduce", builtin_reduce);
    add_native_func(j, "find", builtin_find);
    add_native_func(j, "index_of", builtin_index_of);
    add_native_func(j, "includes", builtin_includes);
    add_native_func(j, "slice", builtin_slice);
    add_native_func(j, "concat", builtin_concat);
    add_native_func(j, "unique", builtin_unique);
    add_native_func(j, "sum", builtin_sum);
    add_native_func(j, "clamp", builtin_clamp);
    add_native_func(j, "pad_start", builtin_pad_start);
    add_native_func(j, "pad_end", builtin_pad_end);
    add_native_func(j, "merge", builtin_merge);
    add_native_func(j, "entries", builtin_entries);
    add_native_func(j, "task", builtin_task);
    add_native_func(j, "watch", builtin_watch);
    add_native_func(j, "error", builtin_error);
    add_native_func(j, "pow", builtin_pow);
    add_native_func(j, "min", builtin_min);
    add_native_func(j, "max", builtin_max);
    add_native_func(j, "abs", builtin_abs);
    add_native_func(j, "trim", builtin_trim);
    add_native_func(j, "contains", builtin_contains);
    add_native_func(j, "join", builtin_join);
    add_native_func(j, "read_json", builtin_read_json);
    add_native_func(j, "write_json", builtin_write_json);
    add_native_func(j, "exists", builtin_exists);
    add_native_func(j, "array_push", builtin_array_push);
    add_native_func(j, "array_pop", builtin_array_pop);
	add_native_func(j, "is_number", builtin_is_number);
	add_native_func(j, "is_string", builtin_is_string);
	add_native_func(j, "is_bool", builtin_is_bool);
	add_native_func(j, "is_array", builtin_is_array);
	add_native_func(j, "is_object", builtin_is_object);
	add_native_func(j, "is_function", builtin_is_function);
	add_native_func(j, "is_null", builtin_is_null);
	add_native_func(j, "debug", builtin_debug);
	add_native_func(j, "help", builtin_help);
	add_native_func(j, "dump", builtin_dump);
	add_native_func(j, "dirname", builtin_dirname);
	add_native_func(j, "basename", builtin_basename);
	add_native_func(j, "extname", builtin_extname);
	add_native_func(j, "join_path", builtin_join_path);
	add_native_func(j, "starts_with", builtin_starts_with);
	add_native_func(j, "ends_with", builtin_ends_with);
	add_native_func(j, "repeat", builtin_repeat);
	add_native_func(j, "first", builtin_first);
	add_native_func(j, "last", builtin_last);
	add_native_func(j, "reverse", builtin_reverse);
	add_native_func(j, "sort", builtin_sort);
	add_native_func(j, "substr", builtin_substr);
	add_native_func(j, "gc_get_count", builtin_gc_get_count);
	add_native_func(j, "gc_get_allocations", builtin_gc_get_allocations);
    register_extended_builtins(j);
}

Value* just_number(double n) {
    Value *v = calloc(1, sizeof(Value));
    if (!v) return NULL;
    v->type = TYPE_NUMBER;
    v->data.number = n;
    v->marked = true;
    return v;
}
Value* just_string(const char *s) {
    Value *v = calloc(1, sizeof(Value));
    if (!v) return NULL;
    v->type = TYPE_STRING;
    v->data.string = s ? str_dup(s) : str_dup("");
    v->marked = true;
    return v;
}
Value* just_bool(bool b) {
    Value *v = calloc(1, sizeof(Value));
    if (!v) return NULL;
    v->type = TYPE_BOOL;
    v->data.boolean = b;
    v->marked = true;
    return v;
}
Value* just_null(void) {
    Value *v = calloc(1, sizeof(Value));
    if (!v) return NULL;
    v->type = TYPE_NULL;
    v->marked = true;
    return v;
}
double just_as_number(Value *v) { return value_to_number(v); }
const char* just_as_string(Value *v) {
    return v && v->type == TYPE_STRING ? v->data.string : "";
}
bool just_as_bool(Value *v) { return value_to_bool(v); }

/* ======================================================================
 *  Just core: lexer -> parser -> AST -> tree interpreter
 *  (replaces the old token-walking evaluator)
 * ====================================================================== */
#include <stdarg.h>
#include <setjmp.h>

/* ---------- arena ---------- */
typedef struct JArenaChunk { struct JArenaChunk *next; size_t used, cap; } JArenaChunk;
typedef struct { JArenaChunk *head; } JArena;

static void* arena_alloc(JArena *a, size_t n) {
    n = (n + 7) & ~(size_t)7;
    if (!a->head || a->head->used + n > a->head->cap) {
        size_t cap = n > 16384 ? n : 16384;
        JArenaChunk *c = (JArenaChunk*)malloc(sizeof(JArenaChunk) + cap);
        if (!c) { fprintf(stderr, "FATAL: out of memory\n"); exit(1); }
        c->next = a->head; c->used = 0; c->cap = cap; a->head = c;
    }
    void *p = (char*)(a->head + 1) + a->head->used;
    a->head->used += n;
    memset(p, 0, n);
    return p;
}
static char* arena_strdup(JArena *a, const char *s, size_t len) {
    char *d = (char*)arena_alloc(a, len + 1);
    memcpy(d, s, len); d[len] = 0;
    return d;
}
static void arena_free(JArena *a) {
    JArenaChunk *c = a->head;
    while (c) { JArenaChunk *n = c->next; free(c); c = n; }
    a->head = NULL;
}

/* ---------- interned identifiers (pointer equality) ---------- */
typedef struct { const char **slots; size_t cap, count; } JInternTable;

static unsigned int str_hash32(const char *s) {
    unsigned int h = 2166136261u;
    while (*s) { h ^= (unsigned char)*s++; h *= 16777619u; }
    return h;
}

static const char* intern(JustState *j, const char *s) {
    JInternTable *t = (JInternTable*)j->intern_tab;
    if (!t) { t = (JInternTable*)calloc(1, sizeof(JInternTable)); j->intern_tab = t; }
    if ((t->count + 1) * 2 > t->cap) {
        size_t ncap = t->cap ? t->cap * 2 : 1024;
        const char **ns = (const char**)calloc(ncap, sizeof(char*));
        for (size_t i = 0; i < t->cap; i++) {
            if (!t->slots[i]) continue;
            size_t k = str_hash32(t->slots[i]) & (ncap - 1);
            while (ns[k]) k = (k + 1) & (ncap - 1);
            ns[k] = t->slots[i];
        }
        free(t->slots); t->slots = ns; t->cap = ncap;
    }
    size_t k = str_hash32(s) & (t->cap - 1);
    while (t->slots[k]) {
        if (strcmp(t->slots[k], s) == 0) return t->slots[k];
        k = (k + 1) & (t->cap - 1);
    }
    char *d = str_dup(s);
    t->slots[k] = d; t->count++;
    return d;
}
static const char* intern_n(JustState *j, const char *s, size_t n) {
    char tmp[256];
    if (n < sizeof tmp) { memcpy(tmp, s, n); tmp[n] = 0; return intern(j, tmp); }
    char *b = (char*)malloc(n + 1); memcpy(b, s, n); b[n] = 0;
    const char *r = intern(j, b); free(b); return r;
}
static void intern_free(JustState *j) {
    JInternTable *t = (JInternTable*)j->intern_tab;
    if (!t) return;
    for (size_t i = 0; i < t->cap; i++) free((void*)t->slots[i]);
    free(t->slots); free(t); j->intern_tab = NULL;
}

/* ---------- tokens ---------- */
enum {
    JT_EOF, JT_NUM, JT_STR, JT_TPL, JT_ID,
    JT_LP, JT_RP, JT_LB, JT_RB, JT_LC, JT_RC, JT_COMMA, JT_SEMI, JT_COLON,
    JT_DOT, JT_QDOT, JT_QMARK, JT_COAL, JT_ARROW, JT_ELLIPSIS,
    JT_ASSIGN, JT_PLUSEQ, JT_MINUSEQ, JT_STAREQ, JT_SLASHEQ, JT_PCTEQ,
    JT_PLUS, JT_MINUS, JT_STAR, JT_SLASH, JT_PCT, JT_POW,
    JT_EQ, JT_NE, JT_SEQ, JT_SNE, JT_LT, JT_GT, JT_LE, JT_GE,
    JT_AND, JT_OR, JT_NOT, JT_AMP, JT_PIPE, JT_CARET, JT_TILDE, JT_SHL, JT_SHR,
    JT_INC, JT_DEC
};
typedef struct { int kind; int line; bool nl; const char *s; double num; } JTok;

/* ---------- AST ---------- */
enum {
    N_NUM, N_STR, N_TRUE, N_FALSE, N_NULL, N_ID, N_ARRAY, N_OBJECT, N_TPL,
    N_UNARY, N_BIN, N_AND, N_OR, N_COAL, N_COND, N_INDEX, N_MEMBER, N_CALL,
    N_FUNC, N_PARAM, N_ASSIGN, N_INCDEC,
    N_BLOCK, N_SEQ, N_LET, N_IF, N_WHILE, N_DOWHILE, N_FOR, N_FORIN,
    N_RETURN, N_BREAK, N_CONTINUE, N_THROW, N_TRY, N_FUNCDECL, N_IMPORT,
    N_SWITCH, N_CASE, N_EXPR, N_NOP
};
enum {
    OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_MOD, OP_POW,
    OP_EQ, OP_NE, OP_SEQ, OP_SNE, OP_LT, OP_GT, OP_LE, OP_GE,
    OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR,
    OP_NEG, OP_NOT, OP_BNOT, OP_PLUS, OP_ASSIGN
};

typedef struct JNode JNode;
struct JNode {
    uint8_t type, op;
    bool flag;      /* meaning depends on type (const / optional / prefix / expr-body / rest / default-case) */
    bool pure;      /* evaluating this subtree can never run script code (no calls) */
    bool needs_env; /* N_BLOCK: declares let/const/func directly inside */
    bool has_funcdecl;
    int line;
    JNode *a, *b, *c, *d;
    JNode **list; int n;
    const char *s, *s2;
    double num;
    void *cache;
};

typedef struct JProgram {
    JArena arena;
    JNode *root;
    bool has_funcs;
    bool marked;
    int active;      /* >0 while code from this program is running */
    struct JProgram *next;
} JProgram;

typedef struct {
    JustState *j;
    JArena *A;
    JTok *t; int n, p;
    JTok *sub_tokens;       /* in-flight template tokens (freed on error) */
    jmp_buf jb;
    char err[256];
    int errline;
    bool has_funcs;
    int nfuncs;
    int depth;
    struct JProgram *prog;
} JParser;

static void perr(JParser *P, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(P->err, sizeof P->err, fmt, ap);
    va_end(ap);
    P->errline = line;
    longjmp(P->jb, 1);
}

/* ---------- lexer ---------- */
static int utf8_encode(unsigned int cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F)); return 4;
}
static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static JTok* lex(JParser *P, const char *src, int line, int *out_n, JTok **track) {
    JustState *j = P->j;
    int cap = 256, n = 0;
    JTok *t = (JTok*)malloc(sizeof(JTok) * cap);
    *track = t;
    const char *p = src;
    bool nl = false;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
#define PUSHTOK(k_, s_, num_) do { \
        if (n >= cap) { cap *= 2; t = (JTok*)realloc(t, sizeof(JTok) * cap); *track = t; } \
        t[n].kind = (k_); t[n].line = line; t[n].nl = nl; t[n].s = (s_); t[n].num = (num_); n++; nl = false; \
    } while (0)
    for (;;) {
        while (*p) {
            if (*p == '\n') { line++; nl = true; p++; }
            else if (isspace((unsigned char)*p)) p++;
            else if (p[0] == '/' && p[1] == '/') { while (*p && *p != '\n') p++; }
            else if (p[0] == '/' && p[1] == '*') {
                int start = line;
                p += 2;
                while (*p && !(p[0] == '*' && p[1] == '/')) { if (*p == '\n') { line++; nl = true; } p++; }
                if (!*p) perr(P, start, "Unterminated /* comment");
                p += 2;
            } else break;
        }
        if (!*p) break;
        unsigned char c = (unsigned char)*p;

        /* numbers */
        if (isdigit(c)) {
            char buf[128]; int bl = 0;
            double val;
            if (c == '0' && (p[1] == 'x' || p[1] == 'X') && hexval(p[2]) >= 0) {
                p += 2; double v = 0;
                while (hexval(*p) >= 0 || *p == '_') { if (*p != '_') v = v * 16 + hexval(*p); p++; }
                val = v;
            } else if (c == '0' && (p[1] == 'b' || p[1] == 'B') && (p[2] == '0' || p[2] == '1')) {
                p += 2; double v = 0;
                while (*p == '0' || *p == '1' || *p == '_') { if (*p != '_') v = v * 2 + (*p - '0'); p++; }
                val = v;
            } else {
                while ((isdigit((unsigned char)*p) || *p == '_') && bl < 100) { if (*p != '_') buf[bl++] = *p; p++; }
                if (*p == '.' && isdigit((unsigned char)p[1])) {
                    buf[bl++] = *p++;
                    while ((isdigit((unsigned char)*p) || *p == '_') && bl < 100) { if (*p != '_') buf[bl++] = *p; p++; }
                }
                if ((*p == 'e' || *p == 'E') && (isdigit((unsigned char)p[1]) || ((p[1] == '+' || p[1] == '-') && isdigit((unsigned char)p[2])))) {
                    buf[bl++] = *p++;
                    if (*p == '+' || *p == '-') buf[bl++] = *p++;
                    while (isdigit((unsigned char)*p) && bl < 120) buf[bl++] = *p++;
                }
                buf[bl] = 0;
                val = strtod(buf, NULL);
            }
            PUSHTOK(JT_NUM, NULL, val);
            continue;
        }

        /* identifiers / keywords */
        if (isalpha(c) || c == '_' || c >= 0x80) {
            const char *st = p;
            while (isalnum((unsigned char)*p) || *p == '_' || (unsigned char)*p >= 0x80) p++;
            size_t len = (size_t)(p - st);
            if (len == 3 && !strncmp(st, "and", 3)) { PUSHTOK(JT_AND, NULL, 0); continue; }
            if (len == 2 && !strncmp(st, "or", 2))  { PUSHTOK(JT_OR, NULL, 0); continue; }
            if (len == 3 && !strncmp(st, "not", 3)) { PUSHTOK(JT_NOT, NULL, 0); continue; }
            PUSHTOK(JT_ID, intern_n(j, st, len), 0);
            continue;
        }

        /* strings */
        if (c == '"' || c == '\'' || c == '`') {
            char q = (char)c;
            int start = line;
            size_t sc = 64, sl = 0;
            char *sb = (char*)malloc(sc);
            p++;
            bool closed = false;
            while (*p) {
                if (*p == q) { closed = true; p++; break; }
                if (sl + 8 >= sc) { sc *= 2; sb = (char*)realloc(sb, sc); }
                if (*p == '\n') { if (q != '`') { free(sb); perr(P, start, "Unterminated string"); } line++; }
                if (*p == '\\' && p[1]) {
                    p++;
                    if (q == '`' && (*p == '$' || *p == '`')) { sb[sl++] = *p++; continue; }
                    switch (*p) {
                        case 'n': sb[sl++] = '\n'; p++; break;
                        case 't': sb[sl++] = '\t'; p++; break;
                        case 'r': sb[sl++] = '\r'; p++; break;
                        case '0': sb[sl++] = '\0' + 0; if (sl > 0) sl--; p++; break;
                        case '\\': sb[sl++] = '\\'; p++; break;
                        case '"': sb[sl++] = '"'; p++; break;
                        case '\'': sb[sl++] = '\''; p++; break;
                        case 'x':
                            if (hexval(p[1]) >= 0 && hexval(p[2]) >= 0) { sb[sl++] = (char)(hexval(p[1]) * 16 + hexval(p[2])); p += 3; }
                            else { sb[sl++] = '\\'; sb[sl++] = 'x'; p++; }
                            break;
                        case 'u':
                            if (hexval(p[1]) >= 0 && hexval(p[2]) >= 0 && hexval(p[3]) >= 0 && hexval(p[4]) >= 0) {
                                unsigned int cp = (unsigned)(hexval(p[1]) << 12 | hexval(p[2]) << 8 | hexval(p[3]) << 4 | hexval(p[4]));
                                sl += (size_t)utf8_encode(cp, sb + sl); p += 5;
                            } else { sb[sl++] = '\\'; sb[sl++] = 'u'; p++; }
                            break;
                        default:
                            /* unknown escape: keep it verbatim (regex patterns like "\\d" rely on this) */
                            sb[sl++] = '\\'; sb[sl++] = *p++; break;
                    }
                    continue;
                }
                sb[sl++] = *p++;
            }
            if (!closed) { free(sb); perr(P, start, "Unterminated string"); }
            char *s = arena_strdup(P->A, sb, sl);
            free(sb);
            if (q == '`') { int sl2 = line; line = start; PUSHTOK(JT_TPL, s, 0); line = sl2; }
            else { int sl2 = line; line = start; PUSHTOK(JT_STR, s, (double)sl); line = sl2; }
            continue;
        }

        /* operators */
        int k = -1, len = 1;
        char c1 = p[1], c2 = c1 ? p[2] : 0;
        switch (c) {
            case '(': k = JT_LP; break;   case ')': k = JT_RP; break;
            case '[': k = JT_LB; break;   case ']': k = JT_RB; break;
            case '{': k = JT_LC; break;   case '}': k = JT_RC; break;
            case ',': k = JT_COMMA; break; case ';': k = JT_SEMI; break;
            case ':': k = JT_COLON; break; case '~': k = JT_TILDE; break;
            case '^': k = JT_CARET; break;
            case '.':
                if (c1 == '.' && c2 == '.') { k = JT_ELLIPSIS; len = 3; } else k = JT_DOT; break;
            case '?':
                if (c1 == '?') { k = JT_COAL; len = 2; }
                else if (c1 == '.' && !isdigit((unsigned char)c2)) { k = JT_QDOT; len = 2; }
                else k = JT_QMARK;
                break;
            case '=':
                if (c1 == '=' && c2 == '=') { k = JT_SEQ; len = 3; }
                else if (c1 == '=') { k = JT_EQ; len = 2; }
                else if (c1 == '>') { k = JT_ARROW; len = 2; }
                else k = JT_ASSIGN;
                break;
            case '!':
                if (c1 == '=' && c2 == '=') { k = JT_SNE; len = 3; }
                else if (c1 == '=') { k = JT_NE; len = 2; }
                else k = JT_NOT;
                break;
            case '<':
                if (c1 == '=') { k = JT_LE; len = 2; } else if (c1 == '<') { k = JT_SHL; len = 2; } else k = JT_LT; break;
            case '>':
                if (c1 == '=') { k = JT_GE; len = 2; } else if (c1 == '>') { k = JT_SHR; len = 2; } else k = JT_GT; break;
            case '&': if (c1 == '&') { k = JT_AND; len = 2; } else k = JT_AMP; break;
            case '|': if (c1 == '|') { k = JT_OR; len = 2; } else k = JT_PIPE; break;
            case '+':
                if (c1 == '+') { k = JT_INC; len = 2; } else if (c1 == '=') { k = JT_PLUSEQ; len = 2; } else k = JT_PLUS; break;
            case '-':
                if (c1 == '-') { k = JT_DEC; len = 2; } else if (c1 == '=') { k = JT_MINUSEQ; len = 2; } else k = JT_MINUS; break;
            case '*':
                if (c1 == '*') { k = JT_POW; len = 2; } else if (c1 == '=') { k = JT_STAREQ; len = 2; } else k = JT_STAR; break;
            case '/': if (c1 == '=') { k = JT_SLASHEQ; len = 2; } else k = JT_SLASH; break;
            case '%': if (c1 == '=') { k = JT_PCTEQ; len = 2; } else k = JT_PCT; break;
            default: break;
        }
        if (k < 0) perr(P, line, "Unexpected character '%c'", (c >= 32 && c < 127) ? c : '?');
        PUSHTOK(k, NULL, 0);
        p += len;
    }
    PUSHTOK(JT_EOF, NULL, 0);
#undef PUSHTOK
    *out_n = n;
    return t;
}

/* ---------- parser ---------- */
static JNode* mk(JParser *P, int type, int line) {
    JNode *n = (JNode*)arena_alloc(P->A, sizeof(JNode));
    n->type = (uint8_t)type; n->line = line;
    return n;
}
static JNode* mk_pure(JParser *P, int type, int line, JNode *a, JNode *b) {
    JNode *n = mk(P, type, line);
    n->a = a; n->b = b;
    n->pure = (!a || a->pure) && (!b || b->pure);
    return n;
}

static JTok* cur(JParser *P) { return &P->t[P->p]; }
static JTok* peek(JParser *P, int k) { int i = P->p + k; if (i >= P->n) i = P->n - 1; return &P->t[i]; }
static bool at(JParser *P, int kind) { return P->t[P->p].kind == kind; }
static bool at_kw(JParser *P, const char *kw) { JTok *t = cur(P); return t->kind == JT_ID && strcmp(t->s, kw) == 0; }
static bool tok_kw(JTok *t, const char *kw) { return t->kind == JT_ID && strcmp(t->s, kw) == 0; }
static JTok* advance(JParser *P) { JTok *t = cur(P); if (t->kind != JT_EOF) P->p++; return t; }
static bool acceptk(JParser *P, int kind) { if (at(P, kind)) { P->p++; return true; } return false; }
static const char* tok_desc(JTok *t) {
    static char buf[64];
    switch (t->kind) {
        case JT_EOF: return "end of file";
        case JT_ID: snprintf(buf, sizeof buf, "'%s'", t->s); return buf;
        case JT_NUM: return "number";
        case JT_STR: case JT_TPL: return "string";
        case JT_RC: return "'}'"; case JT_RP: return "')'"; case JT_RB: return "']'";
        case JT_LC: return "'{'"; case JT_LP: return "'('"; case JT_LB: return "'['";
        case JT_COMMA: return "','"; case JT_COLON: return "':'"; case JT_SEMI: return "';'";
        case JT_ASSIGN: return "'='";
        default: return "token";
    }
}
static void expect(JParser *P, int kind, const char *what) {
    if (!at(P, kind)) perr(P, cur(P)->line, "Expected %s but found %s", what, tok_desc(cur(P)));
    P->p++;
}
static const char* expect_ident(JParser *P, const char *what) {
    JTok *t = cur(P);
    if (t->kind != JT_ID) perr(P, t->line, "Expected %s but found %s", what, tok_desc(t));
    P->p++;
    return t->s;
}

static JNode* parse_expr(JParser *P);
static JNode* parse_assign(JParser *P);
static JNode* parse_statement(JParser *P);
static JNode* parse_block(JParser *P);
static JNode* parse_unary(JParser *P);
static JNode* parse_function_rest(JParser *P, const char *name, int line);

static void finish_block(JNode *blk) {
    blk->needs_env = false; blk->has_funcdecl = false;
    for (int i = 0; i < blk->n; i++) {
        int t = blk->list[i]->type;
        if (t == N_LET) blk->needs_env = true;
        if (t == N_SEQ) { /* let a=1, b=2 */
            for (int k = 0; k < blk->list[i]->n; k++) if (blk->list[i]->list[k]->type == N_LET) blk->needs_env = true;
        }
        if (t == N_FUNCDECL) { blk->needs_env = true; blk->has_funcdecl = true; }
    }
}

typedef struct { JNode **v; int n, cap; } JNodeVec;
static void nv_push(JNodeVec *nv, JNode *x) {
    if (nv->n >= nv->cap) { nv->cap = nv->cap ? nv->cap * 2 : 8; nv->v = (JNode**)realloc(nv->v, sizeof(JNode*) * nv->cap); }
    nv->v[nv->n++] = x;
}
/* copy a JNodeVec into the arena and free the temporary buffer */
static void nv_commit(JParser *P, JNodeVec *nv, JNode *owner) {
    owner->n = nv->n;
    if (nv->n) {
        owner->list = (JNode**)arena_alloc(P->A, sizeof(JNode*) * nv->n);
        memcpy(owner->list, nv->v, sizeof(JNode*) * nv->n);
    }
    free(nv->v); nv->v = NULL; nv->n = nv->cap = 0;
}
/* JNodeVec buffers are malloc'd; on a syntax error longjmp would leak them,
   so every vec is registered in the parser and released by the caller. */

static bool is_assign_tok(int k) {
    return k == JT_ASSIGN || k == JT_PLUSEQ || k == JT_MINUSEQ || k == JT_STAREQ || k == JT_SLASHEQ || k == JT_PCTEQ;
}

/* ---- template strings: `text ${expr} text` ---- */
static JNode* parse_expr_from_source(JParser *P, const char *src, int line) {
    JParser Q;
    memset(&Q, 0, sizeof Q);
    Q.j = P->j; Q.A = P->A; Q.prog = P->prog; Q.depth = P->depth;
    if (setjmp(Q.jb)) {
        free(Q.sub_tokens);
        P->has_funcs |= Q.has_funcs;
        perr(P, Q.errline ? Q.errline : line, "%s", Q.err);
    }
    Q.t = lex(&Q, src, line, &Q.n, &Q.sub_tokens);
    JNode *e = parse_expr(&Q);
    if (!at(&Q, JT_EOF)) perr(&Q, cur(&Q)->line, "Unexpected %s in template expression", tok_desc(cur(&Q)));
    free(Q.sub_tokens);
    P->has_funcs |= Q.has_funcs;
    return e;
}

static JNode* parse_template(JParser *P, JTok *tk) {
    const char *s = tk->s;
    JNodeVec parts = {0};
    size_t i = 0, len = strlen(s), lit_start = 0;
    int line = tk->line;
    while (i <= len) {
        if (i == len || (s[i] == '$' && s[i + 1] == '{')) {
            if (i > lit_start) {
                JNode *ln = mk(P, N_STR, line); ln->pure = true;
                ln->s = arena_strdup(P->A, s + lit_start, i - lit_start);
                nv_push(&parts, ln);
            }
            if (i == len) break;
            size_t j2 = i + 2; int depth = 1;
            while (j2 < len && depth > 0) {
                if (s[j2] == '{') depth++;
                else if (s[j2] == '}') { depth--; if (!depth) break; }
                else if (s[j2] == '"' || s[j2] == '\'') {
                    char q = s[j2++];
                    while (j2 < len && s[j2] != q) { if (s[j2] == '\\') j2++; j2++; }
                }
                j2++;
            }
            if (depth) { free(parts.v); perr(P, line, "Unterminated ${ in template string"); }
            char *sub = arena_strdup(P->A, s + i + 2, j2 - (i + 2));
            JNode *e = parse_expr_from_source(P, sub, line);
            nv_push(&parts, e);
            i = j2 + 1; lit_start = i;
            continue;
        }
        i++;
    }
    JNode *n = mk(P, N_TPL, line);
    n->pure = true;
    for (int k = 0; k < parts.n; k++) if (!parts.v[k]->pure) n->pure = false;
    nv_commit(P, &parts, n);
    return n;
}

/* ---- primary ---- */

static JNode* parse_arrow_body(JParser *P, JNode *fn) {
    if (at(P, JT_LC)) { fn->a = parse_block(P); fn->flag = false; }
    else { fn->a = parse_assign(P); fn->flag = true; }
    fn->pure = true;
    P->has_funcs = true; P->nfuncs++; fn->cache = P->prog;
    return fn;
}

static int find_matching_paren(JParser *P) {
    int depth = 0;
    for (int i = P->p; i < P->n; i++) {
        int k = P->t[i].kind;
        if (k == JT_LP) depth++;
        else if (k == JT_RP) { depth--; if (depth == 0) return i; }
        else if (k == JT_EOF) return -1;
    }
    return -1;
}

static void parse_param_list(JParser *P, JNode *fn) {
    JNodeVec ps = {0};
    expect(P, JT_LP, "'('");
    while (!at(P, JT_RP)) {
        JNode *pn = mk(P, N_PARAM, cur(P)->line);
        if (acceptk(P, JT_ELLIPSIS)) pn->flag = true;
        if (!at(P, JT_ID)) { free(ps.v); perr(P, cur(P)->line, "Expected parameter name but found %s", tok_desc(cur(P))); }
        pn->s = advance(P)->s;
        if (acceptk(P, JT_ASSIGN)) pn->a = parse_assign(P);
        nv_push(&ps, pn);
        if (!acceptk(P, JT_COMMA)) break;
    }
    expect(P, JT_RP, "')'");
    nv_commit(P, &ps, fn);
}

static JNode* parse_function_rest(JParser *P, const char *name, int line) {
    JNode *fn = mk(P, N_FUNC, line);
    fn->s = name; fn->pure = true;
    P->has_funcs = true; P->nfuncs++; fn->cache = P->prog;
    parse_param_list(P, fn);
    if (!at(P, JT_LC)) perr(P, cur(P)->line, "Expected '{' before function body but found %s", tok_desc(cur(P)));
    fn->a = parse_block(P);
    return fn;
}

static JNode* parse_object_literal(JParser *P) {
    int line = cur(P)->line;
    expect(P, JT_LC, "'{'");
    JNodeVec kv = {0};
    bool pure = true;
    while (!at(P, JT_RC)) {
        JTok *kt = cur(P);
        JNode *key = mk(P, N_STR, kt->line); key->pure = true;
        JNode *val = NULL;
        bool computed = false, was_ident = false;
        if (kt->kind == JT_ID) { key->s = kt->s; P->p++; was_ident = true; }
        else if (kt->kind == JT_STR) { key->s = intern(P->j, kt->s); P->p++; }
        else if (kt->kind == JT_NUM) {
            char nb[64]; snprintf(nb, sizeof nb, "%.15g", kt->num);
            key->s = intern(P->j, nb); P->p++;
        } else if (kt->kind == JT_LB) {
            P->p++; key = parse_assign(P); expect(P, JT_RB, "']'"); computed = true;
        } else { free(kv.v); perr(P, kt->line, "Expected property name but found %s", tok_desc(kt)); }
        if (acceptk(P, JT_COLON)) val = parse_assign(P);
        else if (was_ident && at(P, JT_LP)) val = parse_function_rest(P, key->s, kt->line);       /* method shorthand */
        else if (was_ident) { val = mk(P, N_ID, kt->line); val->s = key->s; val->pure = true; }  /* {x, y} */
        else { free(kv.v); perr(P, cur(P)->line, "Expected ':' after property name but found %s", tok_desc(cur(P))); }
        if (val->type == N_FUNC && !val->s && !computed) val->s = key->s;
        key->flag = computed;
        if (!key->pure || !val->pure) pure = false;
        nv_push(&kv, key); nv_push(&kv, val);
        if (!acceptk(P, JT_COMMA)) break;
    }
    if (!at(P, JT_RC)) { free(kv.v); perr(P, cur(P)->line, "Expected '}' to close object literal but found %s", tok_desc(cur(P))); }
    P->p++;
    JNode *o = mk(P, N_OBJECT, line);
    o->pure = pure;
    nv_commit(P, &kv, o);
    return o;
}

static JNode* parse_array_literal(JParser *P) {
    int line = cur(P)->line;
    expect(P, JT_LB, "'['");
    JNodeVec el = {0};
    bool pure = true;
    while (!at(P, JT_RB)) {
        JNode *e = parse_assign(P);
        if (!e->pure) pure = false;
        nv_push(&el, e);
        if (!acceptk(P, JT_COMMA)) break;
    }
    if (!at(P, JT_RB)) { free(el.v); perr(P, cur(P)->line, "Expected ']' to close array literal but found %s", tok_desc(cur(P))); }
    P->p++;
    JNode *a = mk(P, N_ARRAY, line);
    a->pure = pure;
    nv_commit(P, &el, a);
    return a;
}

static JNode* parse_primary(JParser *P) {
    JTok *t = cur(P);
    int line = t->line;
    switch (t->kind) {
        case JT_NUM: { P->p++; JNode *n = mk(P, N_NUM, line); n->num = t->num; n->pure = true; return n; }
        case JT_STR: { P->p++; JNode *n = mk(P, N_STR, line); n->s = t->s; n->pure = true; return n; }
        case JT_TPL: { P->p++; return parse_template(P, t); }
        case JT_LB: return parse_array_literal(P);
        case JT_LC: return parse_object_literal(P);
        case JT_LP: {
            int close = find_matching_paren(P);
            if (close > 0 && close + 1 < P->n && P->t[close + 1].kind == JT_ARROW) {
                JNode *fn = mk(P, N_FUNC, line);
                parse_param_list(P, fn);
                expect(P, JT_ARROW, "'=>'");
                return parse_arrow_body(P, fn);
            }
            P->p++;
            JNode *e = parse_expr(P);
            expect(P, JT_RP, "')'");
            return e;
        }
        case JT_ID: {
            const char *s = t->s;
            if (!strcmp(s, "true"))  { P->p++; JNode *n = mk(P, N_TRUE, line);  n->pure = true; return n; }
            if (!strcmp(s, "false")) { P->p++; JNode *n = mk(P, N_FALSE, line); n->pure = true; return n; }
            if (!strcmp(s, "null"))  { P->p++; JNode *n = mk(P, N_NULL, line);  n->pure = true; return n; }
            if (!strcmp(s, "func") || !strcmp(s, "function")) {
                P->p++;
                const char *name = NULL;
                if (at(P, JT_ID)) name = advance(P)->s;
                return parse_function_rest(P, name, line);
            }
            if (peek(P, 1)->kind == JT_ARROW) {   /* x => expr */
                JNode *fn = mk(P, N_FUNC, line);
                JNode *pn = mk(P, N_PARAM, line);
                pn->s = s; P->p += 2;
                fn->list = (JNode**)arena_alloc(P->A, sizeof(JNode*)); fn->list[0] = pn; fn->n = 1;
                return parse_arrow_body(P, fn);
            }
            P->p++;
            JNode *n = mk(P, N_ID, line);
            n->s = s; n->pure = true;
            return n;
        }
        default:
            perr(P, line, "Unexpected %s in expression", tok_desc(t));
    }
    return NULL;
}

static JNode* parse_postfix(JParser *P) {
    JNode *e = parse_primary(P);
    for (;;) {
        JTok *t = cur(P);
        int line = t->line;
        if (t->kind == JT_DOT || t->kind == JT_QDOT) {
            P->p++;
            JTok *nt = cur(P);
            if (nt->kind != JT_ID) perr(P, nt->line, "Expected property name after '.' but found %s", tok_desc(nt));
            P->p++;
            JNode *m = mk_pure(P, N_MEMBER, line, e, NULL);
            m->s = nt->s; m->flag = (t->kind == JT_QDOT);
            e = m;
        } else if (t->kind == JT_LB && !t->nl) {
            P->p++;
            JNode *idx = parse_expr(P);
            expect(P, JT_RB, "']'");
            e = mk_pure(P, N_INDEX, line, e, idx);
        } else if (t->kind == JT_LP && !t->nl) {
            P->p++;
            JNodeVec args = {0};
            while (!at(P, JT_RP)) {
                nv_push(&args, parse_assign(P));
                if (!acceptk(P, JT_COMMA)) break;
            }
            if (!at(P, JT_RP)) { free(args.v); perr(P, cur(P)->line, "Expected ')' after arguments but found %s", tok_desc(cur(P))); }
            P->p++;
            JNode *c = mk(P, N_CALL, line);
            c->a = e; c->pure = false;
            nv_commit(P, &args, c);
            e = c;
        } else if ((t->kind == JT_INC || t->kind == JT_DEC) && !t->nl &&
                   (e->type == N_ID || e->type == N_MEMBER || e->type == N_INDEX)) {
            P->p++;
            JNode *n = mk_pure(P, N_INCDEC, line, e, NULL);
            n->op = (t->kind == JT_INC) ? OP_ADD : OP_SUB; n->flag = false;
            e = n;
        } else break;
    }
    return e;
}

static JNode* parse_power(JParser *P) {
    JNode *base = parse_postfix(P);
    if (at(P, JT_POW)) {
        int line = cur(P)->line; P->p++;
        JNode *ex = parse_unary(P);          /* right-associative, allows 2 ** -1 */
        JNode *n = mk_pure(P, N_BIN, line, base, ex); n->op = OP_POW;
        return n;
    }
    return base;
}

static JNode* parse_unary(JParser *P) {
    JTok *t = cur(P);
    int line = t->line;
    switch (t->kind) {
        case JT_MINUS: {
            P->p++;
            JNode *o = parse_unary(P);
            if (o->type == N_NUM) { o->num = -o->num; return o; }
            JNode *n = mk_pure(P, N_UNARY, line, o, NULL); n->op = OP_NEG; return n;
        }
        case JT_PLUS: { P->p++; JNode *o = parse_unary(P); JNode *n = mk_pure(P, N_UNARY, line, o, NULL); n->op = OP_PLUS; return n; }
        case JT_NOT:  { P->p++; JNode *o = parse_unary(P); JNode *n = mk_pure(P, N_UNARY, line, o, NULL); n->op = OP_NOT; return n; }
        case JT_TILDE:{ P->p++; JNode *o = parse_unary(P); JNode *n = mk_pure(P, N_UNARY, line, o, NULL); n->op = OP_BNOT; return n; }
        case JT_INC: case JT_DEC: {
            P->p++;
            JNode *o = parse_unary(P);
            if (o->type != N_ID && o->type != N_MEMBER && o->type != N_INDEX) perr(P, line, "Invalid target for ++/--");
            JNode *n = mk_pure(P, N_INCDEC, line, o, NULL);
            n->op = (t->kind == JT_INC) ? OP_ADD : OP_SUB; n->flag = true;
            return n;
        }
        default: return parse_power(P);
    }
}

#define BIN_LEVEL(NAME, NEXT, COND_EXPR) \
static JNode* NAME(JParser *P) { \
    JNode *l = NEXT(P); \
    for (;;) { \
        JTok *t = cur(P); int op = 0; \
        COND_EXPR; \
        if (!op) break; \
        P->p++; \
        JNode *r = NEXT(P); \
        JNode *n = mk_pure(P, N_BIN, t->line, l, r); n->op = (uint8_t)op; l = n; \
    } \
    return l; \
}
BIN_LEVEL(parse_mul, parse_unary,
    (t->kind == JT_STAR ? (op = OP_MUL) : t->kind == JT_SLASH ? (op = OP_DIV) : t->kind == JT_PCT ? (op = OP_MOD) : 0))
BIN_LEVEL(parse_add, parse_mul,
    (t->kind == JT_PLUS ? (op = OP_ADD) : t->kind == JT_MINUS ? (op = OP_SUB) : 0))
BIN_LEVEL(parse_shift, parse_add,
    (t->kind == JT_SHL ? (op = OP_SHL) : t->kind == JT_SHR ? (op = OP_SHR) : 0))
BIN_LEVEL(parse_rel, parse_shift,
    (t->kind == JT_LT ? (op = OP_LT) : t->kind == JT_GT ? (op = OP_GT) : t->kind == JT_LE ? (op = OP_LE) : t->kind == JT_GE ? (op = OP_GE) : 0))
BIN_LEVEL(parse_eq, parse_rel,
    (t->kind == JT_EQ ? (op = OP_EQ) : t->kind == JT_NE ? (op = OP_NE) : t->kind == JT_SEQ ? (op = OP_SEQ) : t->kind == JT_SNE ? (op = OP_SNE) : 0))
BIN_LEVEL(parse_band, parse_eq, (t->kind == JT_AMP ? (op = OP_BAND) : 0))
BIN_LEVEL(parse_bxor, parse_band, (t->kind == JT_CARET ? (op = OP_BXOR) : 0))
BIN_LEVEL(parse_bor, parse_bxor, (t->kind == JT_PIPE ? (op = OP_BOR) : 0))

static JNode* parse_and(JParser *P) {
    JNode *l = parse_bor(P);
    while (at(P, JT_AND)) { int line = cur(P)->line; P->p++; JNode *r = parse_bor(P); l = mk_pure(P, N_AND, line, l, r); }
    return l;
}
static JNode* parse_or(JParser *P) {
    JNode *l = parse_and(P);
    while (at(P, JT_OR)) { int line = cur(P)->line; P->p++; JNode *r = parse_and(P); l = mk_pure(P, N_OR, line, l, r); }
    return l;
}
static JNode* parse_coalesce(JParser *P) {
    JNode *l = parse_or(P);
    while (at(P, JT_COAL)) { int line = cur(P)->line; P->p++; JNode *r = parse_or(P); l = mk_pure(P, N_COAL, line, l, r); }
    return l;
}
static JNode* parse_ternary(JParser *P) {
    JNode *c = parse_coalesce(P);
    if (at(P, JT_QMARK)) {
        int line = cur(P)->line; P->p++;
        JNode *a = parse_assign(P);
        expect(P, JT_COLON, "':' in conditional expression");
        JNode *b = parse_assign(P);
        JNode *n = mk(P, N_COND, line);
        n->a = c; n->b = a; n->c = b;
        n->pure = c->pure && a->pure && b->pure;
        return n;
    }
    return c;
}
static JNode* parse_assign_inner(JParser *P);
static JNode* parse_assign(JParser *P) {
    if (++P->depth > 200) perr(P, cur(P)->line, "Expression nested too deeply");
    JNode *r = parse_assign_inner(P);
    P->depth--;
    return r;
}
static JNode* parse_assign_inner(JParser *P) {
    JNode *l = parse_ternary(P);
    JTok *t = cur(P);
    if (is_assign_tok(t->kind)) {
        if (l->type != N_ID && l->type != N_MEMBER && l->type != N_INDEX)
            perr(P, t->line, "Invalid assignment target");
        P->p++;
        JNode *r = parse_assign(P);
        JNode *n = mk_pure(P, N_ASSIGN, t->line, l, r);
        switch (t->kind) {
            case JT_ASSIGN: n->op = OP_ASSIGN; break;
            case JT_PLUSEQ: n->op = OP_ADD; break;
            case JT_MINUSEQ: n->op = OP_SUB; break;
            case JT_STAREQ: n->op = OP_MUL; break;
            case JT_SLASHEQ: n->op = OP_DIV; break;
            default: n->op = OP_MOD; break;
        }
        if (r->type == N_FUNC && !r->s && l->type == N_ID) r->s = l->s;
        return n;
    }
    return l;
}
static JNode* parse_expr(JParser *P) { return parse_assign(P); }

/* ---- statements ---- */
static void end_statement(JParser *P) { acceptk(P, JT_SEMI); }

static JNode* parse_block(JParser *P) {
    int line = cur(P)->line;
    expect(P, JT_LC, "'{'");
    JNodeVec st = {0};
    while (!at(P, JT_RC)) {
        if (at(P, JT_EOF)) { free(st.v); perr(P, line, "Unclosed '{' (block starting here is never closed)"); }
        nv_push(&st, parse_statement(P));
    }
    P->p++;
    JNode *b = mk(P, N_BLOCK, line);
    nv_commit(P, &st, b);
    finish_block(b);
    return b;
}

/* body of if/while/for: a block or a single statement (wrapped as a block) */
static JNode* parse_body(JParser *P) {
    if (at(P, JT_LC)) return parse_block(P);
    int line = cur(P)->line;
    JNode *s = parse_statement(P);
    JNode *b = mk(P, N_BLOCK, line);
    b->list = (JNode**)arena_alloc(P->A, sizeof(JNode*)); b->list[0] = s; b->n = 1;
    finish_block(b);
    return b;
}

static JNode* parse_let(JParser *P, bool is_const) {
    int line = cur(P)->line;
    P->p++;   /* let / const / var */
    JNodeVec decls = {0};
    do {
        const char *name = expect_ident(P, "variable name");
        JNode *d = mk(P, N_LET, line);
        d->s = name; d->flag = is_const;
        if (acceptk(P, JT_ASSIGN)) {
            d->a = parse_assign(P);
            if (d->a->type == N_FUNC && !d->a->s) d->a->s = name;
        }
        nv_push(&decls, d);
    } while (acceptk(P, JT_COMMA));
    JNode *res;
    if (decls.n == 1) { res = decls.v[0]; free(decls.v); }
    else { res = mk(P, N_SEQ, line); nv_commit(P, &decls, res); }
    end_statement(P);
    return res;
}

static JNode* parse_if(JParser *P) {
    int line = cur(P)->line;
    P->p++;
    JNode *n = mk(P, N_IF, line);
    n->a = parse_expr(P);
    n->b = parse_body(P);
    if (at_kw(P, "else")) {
        P->p++;
        if (at_kw(P, "if")) n->c = parse_if(P);
        else n->c = parse_body(P);
    }
    return n;
}

static bool looks_like_forin(JParser *P) {
    int k = 0;
    if (tok_kw(peek(P, k), "let") || tok_kw(peek(P, k), "const") || tok_kw(peek(P, k), "var")) k++;
    if (peek(P, k)->kind != JT_ID) return false;
    k++;
    if (tok_kw(peek(P, k), "in")) return true;
    if (peek(P, k)->kind == JT_COMMA && peek(P, k + 1)->kind == JT_ID && tok_kw(peek(P, k + 2), "in")) return true;
    return false;
}

static JNode* parse_for(JParser *P) {
    int line = cur(P)->line;
    P->p++;
    bool paren = acceptk(P, JT_LP);
    if (looks_like_forin(P)) {
        JNode *n = mk(P, N_FORIN, line);
        if (at_kw(P, "let") || at_kw(P, "const") || at_kw(P, "var")) P->p++;
        n->s = advance(P)->s;
        if (acceptk(P, JT_COMMA)) n->s2 = advance(P)->s;
        P->p++;   /* 'in' */
        n->a = parse_expr(P);
        if (paren) expect(P, JT_RP, "')'");
        n->d = parse_body(P);
        return n;
    }
    JNode *n = mk(P, N_FOR, line);
    int funcs_before = P->nfuncs;
    if (!at(P, JT_SEMI)) {
        if (at_kw(P, "let") || at_kw(P, "const") || at_kw(P, "var")) n->a = parse_let(P, at_kw(P, "const"));
        else { JNode *e = mk(P, N_EXPR, cur(P)->line); e->a = parse_expr(P); n->a = e; acceptk(P, JT_SEMI); }
    } else P->p++;
    if (!at(P, JT_SEMI)) n->b = parse_expr(P);
    expect(P, JT_SEMI, "';' in for header");
    if (!(paren ? at(P, JT_RP) : at(P, JT_LC))) n->c = parse_expr(P);
    if (paren) expect(P, JT_RP, "')'");
    n->d = parse_body(P);
    n->flag = P->nfuncs > funcs_before;
    return n;
}

static JNode* parse_switch(JParser *P) {
    int line = cur(P)->line;
    P->p++;
    JNode *n = mk(P, N_SWITCH, line);
    n->a = parse_expr(P);
    expect(P, JT_LC, "'{' after switch");
    JNodeVec cases = {0};
    while (!at(P, JT_RC)) {
        if (at(P, JT_EOF)) { free(cases.v); perr(P, line, "Unclosed switch"); }
        JNode *c = mk(P, N_CASE, cur(P)->line);
        if (at_kw(P, "case")) {
            P->p++;
            JNodeVec conds = {0};
            do { nv_push(&conds, parse_ternary(P)); } while (acceptk(P, JT_COMMA));
            nv_commit(P, &conds, c);
        } else if (at_kw(P, "default")) { P->p++; c->flag = true; }
        else { free(cases.v); perr(P, cur(P)->line, "Expected 'case' or 'default' in switch but found %s", tok_desc(cur(P))); }
        if (!at(P, JT_COLON) ) { free(cases.v); perr(P, cur(P)->line, "Expected ':' after case but found %s", tok_desc(cur(P))); }
        P->p++;
        JNodeVec body = {0};
        while (!at(P, JT_RC) && !at_kw(P, "case") && !at_kw(P, "default")) {
            if (at(P, JT_EOF)) { free(cases.v); free(body.v); perr(P, line, "Unclosed switch"); }
            nv_push(&body, parse_statement(P));
        }
        JNode *blk = mk(P, N_BLOCK, c->line);
        nv_commit(P, &body, blk);
        finish_block(blk);
        c->a = blk;
        nv_push(&cases, c);
    }
    P->p++;
    nv_commit(P, &cases, n);
    return n;
}

static JNode* parse_try(JParser *P) {
    int line = cur(P)->line;
    P->p++;
    JNode *n = mk(P, N_TRY, line);
    n->a = parse_block(P);
    if (at_kw(P, "catch")) {
        P->p++;
        if (acceptk(P, JT_LP)) {
            if (at(P, JT_ID)) n->s = advance(P)->s;
            expect(P, JT_RP, "')'");
        } else if (at(P, JT_ID) && peek(P, 1)->kind == JT_LC) n->s = advance(P)->s;
        n->b = parse_block(P);
    }
    if (at_kw(P, "finally")) { P->p++; n->c = parse_block(P); }
    if (!n->b && !n->c) perr(P, line, "'try' needs a 'catch' or 'finally' block");
    return n;
}

static JNode* parse_statement_inner(JParser *P);
static JNode* parse_statement(JParser *P) {
    if (++P->depth > 200) perr(P, cur(P)->line, "Statements nested too deeply");
    JNode *r = parse_statement_inner(P);
    P->depth--;
    return r;
}
static JNode* parse_statement_inner(JParser *P) {
    JTok *t = cur(P);
    int line = t->line;
    if (t->kind == JT_SEMI) { P->p++; return mk(P, N_NOP, line); }
    if (t->kind == JT_LC) return parse_block(P);
    if (t->kind == JT_ID) {
        const char *s = t->s;
        if (!strcmp(s, "let") || !strcmp(s, "var")) {
            if (peek(P, 1)->kind == JT_ID) return parse_let(P, false);
        } else if (!strcmp(s, "const")) {
            if (peek(P, 1)->kind == JT_ID) return parse_let(P, true);
        } else if (!strcmp(s, "func") || !strcmp(s, "function")) {
            if (peek(P, 1)->kind == JT_ID && peek(P, 2)->kind == JT_LP) {
                P->p++;
                const char *name = advance(P)->s;
                JNode *d = mk(P, N_FUNCDECL, line);
                d->s = name;
                d->a = parse_function_rest(P, name, line);
                return d;
            }
        } else if (!strcmp(s, "if")) return parse_if(P);
        else if (!strcmp(s, "while")) {
            P->p++;
            JNode *n = mk(P, N_WHILE, line);
            n->a = parse_expr(P);
            n->b = parse_body(P);
            return n;
        } else if (!strcmp(s, "do")) {
            P->p++;
            JNode *n = mk(P, N_DOWHILE, line);
            n->b = parse_body(P);
            if (!at_kw(P, "while")) perr(P, cur(P)->line, "Expected 'while' after do-block but found %s", tok_desc(cur(P)));
            P->p++;
            n->a = parse_expr(P);
            end_statement(P);
            return n;
        } else if (!strcmp(s, "for")) return parse_for(P);
        else if (!strcmp(s, "switch")) return parse_switch(P);
        else if (!strcmp(s, "try")) return parse_try(P);
        else if (!strcmp(s, "return")) {
            P->p++;
            JNode *n = mk(P, N_RETURN, line);
            JTok *nx = cur(P);
            if (!(nx->kind == JT_SEMI || nx->kind == JT_RC || nx->kind == JT_EOF || nx->nl)) n->a = parse_expr(P);
            end_statement(P);
            return n;
        } else if (!strcmp(s, "break")) { P->p++; end_statement(P); return mk(P, N_BREAK, line); }
        else if (!strcmp(s, "continue")) { P->p++; end_statement(P); return mk(P, N_CONTINUE, line); }
        else if (!strcmp(s, "throw")) {
            P->p++;
            JNode *n = mk(P, N_THROW, line);
            n->a = parse_expr(P);
            end_statement(P);
            return n;
        } else if (!strcmp(s, "import")) {
            P->p++;
            JNode *n = mk(P, N_IMPORT, line);
            if (!at(P, JT_STR)) perr(P, cur(P)->line, "import expects a file name string, e.g. import \"lib.just\"");
            n->s = advance(P)->s;
            end_statement(P);
            return n;
        }
    }
    JNode *e = mk(P, N_EXPR, line);
    e->a = parse_expr(P);
    end_statement(P);
    return e;
}

/* Parse a whole source text. Returns NULL (and fills err/errline) on syntax error. */
static JProgram* parse_program(JustState *j, const char *src, char *err, size_t errsz, int *errline) {
    JProgram *volatile prog = (JProgram*)calloc(1, sizeof(JProgram));
    JParser P;
    memset(&P, 0, sizeof P);
    P.j = j; P.A = &prog->arena; P.prog = prog;
    JTok *volatile toks = NULL;
    JNodeVec *dummy = NULL; (void)dummy;
    if (setjmp(P.jb)) {
        free(toks);
        free(P.sub_tokens);
        snprintf(err, errsz, "%s", P.err);
        if (errline) *errline = P.errline;
        arena_free(&prog->arena);
        free(prog);
        return NULL;
    }
    P.t = lex(&P, src, 1, &P.n, (JTok**)&toks);
    JNodeVec st = {0};
    int line0 = cur(&P)->line;
    while (!at(&P, JT_EOF)) {
        if (at(&P, JT_RC)) perr(&P, cur(&P)->line, "Unexpected '}'");
        nv_push(&st, parse_statement(&P));
    }
    JNode *root = mk(&P, N_BLOCK, line0);
    nv_commit(&P, &st, root);
    finish_block(root);
    free(toks);
    prog->root = root;
    prog->has_funcs = P.has_funcs;
    return prog;
}

/* ---------- environments (lexical scopes; closures capture them by reference) ---------- */
#define ENV_INL 6
struct Env {
    Env *parent, *gc_next;
    int count, cap;
    const char **names;
    Value **vals;
    uint8_t *cflags;
    int *hslots; int hcap;
    bool marked;
    const char *inl_names[ENV_INL];
    Value *inl_vals[ENV_INL];
    uint8_t inl_flags[ENV_INL];
};

#define TROOT_MAX (1 << 20)
#define EROOT_MAX (1 << 20)

static Env* new_env(JustState *j, Env *parent) {
    Env *e = (Env*)calloc(1, sizeof(Env));
    if (!e) { fprintf(stderr, "FATAL: out of memory\n"); exit(1); }
    e->parent = parent;
    e->names = e->inl_names; e->vals = e->inl_vals; e->cflags = e->inl_flags;
    e->cap = ENV_INL;
    e->gc_next = j->env_head; j->env_head = e;
    j->env_count++;
    j->total_allocations++;
    return e;
}
static void env_free(Env *e) {
    if (e->names != e->inl_names) { free(e->names); free(e->vals); free(e->cflags); }
    free(e->hslots);
    free(e);
}
static inline unsigned int ptr_hash(const char *p) { return (unsigned int)(((uintptr_t)p >> 3) * 2654435761u); }

static void env_rehash(Env *e) {
    int cap = 16;
    while (cap < e->count * 4) cap <<= 1;
    free(e->hslots);
    e->hslots = (int*)malloc(sizeof(int) * cap);
    e->hcap = cap;
    for (int i = 0; i < cap; i++) e->hslots[i] = -1;
    for (int i = 0; i < e->count; i++) {
        unsigned int h = ptr_hash(e->names[i]) & (cap - 1);
        while (e->hslots[h] != -1) h = (h + 1) & (cap - 1);
        e->hslots[h] = i;
    }
}

static inline int env_index(Env *e, const char *name) {
    if (e->hslots) {
        unsigned int h = ptr_hash(name) & (e->hcap - 1);
        while (e->hslots[h] != -1) {
            if (e->names[e->hslots[h]] == name) return e->hslots[h];
            h = (h + 1) & (e->hcap - 1);
        }
        return -1;
    }
    for (int i = e->count - 1; i >= 0; i--) if (e->names[i] == name) return i;
    return -1;
}

static inline Value** env_slot(Env *e, const char *name, Env **owner, uint8_t **cflag) {
    for (; e; e = e->parent) {
        int i = env_index(e, name);
        if (i >= 0) { if (owner) *owner = e; if (cflag) *cflag = &e->cflags[i]; return &e->vals[i]; }
    }
    return NULL;
}

static void env_declare(Env *e, const char *name, Value *val, bool is_const) {
    int i = env_index(e, name);
    if (i >= 0) { e->vals[i] = val; e->cflags[i] = is_const ? 1 : 0; return; }
    if (e->count >= e->cap) {
        int ncap = e->cap * 2;
        if (e->names == e->inl_names) {
            const char **nn = (const char**)malloc(sizeof(char*) * ncap);
            Value **nv = (Value**)malloc(sizeof(Value*) * ncap);
            uint8_t *nf = (uint8_t*)malloc(ncap);
            memcpy(nn, e->names, sizeof(char*) * e->count);
            memcpy(nv, e->vals, sizeof(Value*) * e->count);
            memcpy(nf, e->cflags, e->count);
            e->names = nn; e->vals = nv; e->cflags = nf;
        } else {
            e->names = (const char**)realloc((void*)e->names, sizeof(char*) * ncap);
            e->vals = (Value**)realloc(e->vals, sizeof(Value*) * ncap);
            e->cflags = (uint8_t*)realloc(e->cflags, ncap);
        }
        e->cap = ncap;
    }
    e->names[e->count] = name; e->vals[e->count] = val; e->cflags[e->count] = is_const ? 1 : 0;
    e->count++;
    if (e->hslots) {
        if (e->count * 2 > e->hcap) env_rehash(e);
        else {
            unsigned int h = ptr_hash(name) & (e->hcap - 1);
            while (e->hslots[h] != -1) h = (h + 1) & (e->hcap - 1);
            e->hslots[h] = e->count - 1;
        }
    } else if (e->count > 12) env_rehash(e);
}

static inline Env* env_enter(JustState *j, Env *parent) {
    Env *e = new_env(j, parent);
    j->eroots[j->en++] = j->cur_env;
    j->cur_env = e;
    return e;
}
static inline void env_leave(JustState *j) { j->cur_env = j->eroots[--j->en]; }

/* ---------- native function registry (pointer-keyed hash) ---------- */
static Function* native_lookup(JustState *j, const char *iname) {
    if (!j->fhash) return NULL;
    unsigned int h = ptr_hash(iname) & (j->fhash_cap - 1);
    while (j->fhash[h] != -1) {
        Function *f = &j->funcs[j->fhash[h]];
        if (f->iname == iname) return f;
        h = (h + 1) & (j->fhash_cap - 1);
    }
    return NULL;
}
static void native_rehash(JustState *j) {
    int cap = 256;
    while (cap < j->func_count * 3) cap <<= 1;
    free(j->fhash);
    j->fhash = (int*)malloc(sizeof(int) * cap);
    j->fhash_cap = cap;
    for (int i = 0; i < cap; i++) j->fhash[i] = -1;
    for (int i = 0; i < j->func_count; i++) {
        unsigned int h = ptr_hash(j->funcs[i].iname) & (cap - 1);
        while (j->fhash[h] != -1) h = (h + 1) & (cap - 1);
        j->fhash[h] = i;
    }
}
static Function* find_func(JustState *j, const char *name) {
    if (!j || !name) return NULL;
    return native_lookup(j, intern(j, name));
}

/* ---------- errors ---------- */
static void capture_trace(JustState *j) {
    free(j->error_trace); j->error_trace = NULL;
    if (j->call_depth <= 0) return;
    size_t cap = 256, len = 0;
    char *b = (char*)malloc(cap); b[0] = 0;
    int shown = 0;
    len += (size_t)snprintf(b + len, cap - len, "  Call stack (innermost first):\n");
    for (int s = j->call_depth - 1; s >= 0 && shown < 15; s--, shown++) {
        const char *nm = j->call_stack[s] ? j->call_stack[s] : "?";
        if (len + strlen(nm) + 32 >= cap) { cap *= 2; b = (char*)realloc(b, cap); }
        len += (size_t)snprintf(b + len, cap - len, "    at %s()\n", nm);
    }
    if (j->call_depth > shown) {
        if (len + 64 >= cap) { cap *= 2; b = (char*)realloc(b, cap); }
        snprintf(b + len, cap - len, "    ... (%d more frame%s omitted)\n", j->call_depth - shown, (j->call_depth - shown) == 1 ? "" : "s");
    }
    j->error_trace = b;
}

static void rt_error_at(JustState *j, int line, const char *fmt, ...) {
    if (j->current_flow == FLOW_ERROR) return;
    char buf[512];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (line > 0) j->current_line = line;
    free(j->error_message);
    j->error_message = str_dup(buf);
    j->error_value = create_string(j, buf);
    j->error_line = j->current_line;
    if (j->try_depth == 0) capture_trace(j);
    j->current_flow = FLOW_ERROR;
}

static void rt_throw_value(JustState *j, int line, Value *v) {
    if (j->current_flow == FLOW_ERROR) return;
    if (line > 0) j->current_line = line;
    char *msg = value_to_string_raw(v);
    free(j->error_message);
    j->error_message = str_dup(msg ? msg : "thrown error");
    free(msg);
    j->error_value = v;
    j->error_line = j->current_line;
    if (j->try_depth == 0) capture_trace(j);
    j->current_flow = FLOW_ERROR;
}

/* print (and clear) an uncaught error */
static void report_uncaught(JustState *j) {
    fprintf(stderr, "\nERROR %s(line %d): %s\n", j->script_name ? j->script_name : "", j->error_line ? j->error_line : j->current_line,
            j->error_message ? j->error_message : "error");
    if (j->error_trace) fputs(j->error_trace, stderr);
    free(j->error_trace); j->error_trace = NULL;
    free(j->error_message); j->error_message = NULL;
    j->error_value = NULL;
    j->current_flow = FLOW_NORMAL;
    j->had_error = true;
}

/* ---------- helpers ---------- */
#define NULLV (j->null_v)
#define BOOLV(b) ((b) ? j->true_v : j->false_v)
#define ERRD() (j->current_flow == FLOW_ERROR)
#define RPUSH(v) do { if (j->tn >= TROOT_MAX) { rt_error_at(j, n->line, "Expression too deeply nested"); return NULLV; } j->troots[j->tn++] = (v); } while (0)

static const char* type_label(Value *v) {
    switch (v->type) {
        case TYPE_NULL: return "null"; case TYPE_NUMBER: return "number"; case TYPE_STRING: return "string";
        case TYPE_BOOL: return "bool"; case TYPE_OBJECT: return "object"; case TYPE_ARRAY: return "array";
        default: return "function";
    }
}

static Value* make_closure(JustState *j, JNode *fn, Env *env) {
    Value *v = create_value(j, TYPE_FUNCTION);
    v->is_lambda = true;
    v->data.lambda.node = fn;
    v->data.lambda.env = env;
    return v;
}

static Value* eval(JustState *j, JNode *n);
static void exec(JustState *j, JNode *n);
static void exec_list(JustState *j, JNode *blk);
static Value* call_closure(JustState *j, Value *fn, Value **args, int argc, Value *thisv);

static Value* call_native_fn(JustState *j, NativeFunc fn, Value **args, int argc, int line) {
    if (line > 0) j->current_line = line;
    Value *r = fn(j, args, argc);
    if (!r) return NULLV;
    if (!r->gc_node) adopt_into_gc(j, r);   /* host-API values (just_number...) are adopted here */
    return r;
}

/* generic call used by natives (map/filter/sort...) and the host API */
Value* call_function_value(JustState *j, Value *fn, Value **args, int argc) {
    if (!fn) return NULLV;
    if (fn->type == TYPE_NATIVE_FUNC) return call_native_fn(j, fn->data.native_func, args, argc, 0);
    if (fn->type == TYPE_FUNCTION) {
        return call_closure(j, fn, args, argc, NULL);
    }
    rt_error_at(j, 0, "Value of type %s is not callable", type_label(fn));
    return NULLV;
}

static Value* concat_values(JustState *j, Value *l, Value *r) {
    char *ls = value_to_string_raw(l), *rs = value_to_string_raw(r);
    size_t a = strlen(ls), b = strlen(rs);
    char *res = (char*)malloc(a + b + 1);
    memcpy(res, ls, a); memcpy(res + a, rs, b + 1);
    free(ls); free(rs);
    Value *v = create_value(j, TYPE_STRING);
    v->data.string = res;
    return v;
}

static bool deep_equal(Value *a, Value *b, int depth) {
    if (a == b) return true;
    if (depth > 64 || a->type != b->type) return values_equal(a, b);
    if (a->type == TYPE_ARRAY) {
        if (a->data.array.count != b->data.array.count) return false;
        for (int i = 0; i < a->data.array.count; i++) if (!deep_equal(a->data.array.items[i], b->data.array.items[i], depth + 1)) return false;
        return true;
    }
    if (a->type == TYPE_OBJECT) {
        if (a->data.object.count != b->data.object.count) return false;
        for (int i = 0; i < a->data.object.count; i++) {
            Value *o = object_get(b, a->data.object.keys[i]);
            if (!o || !deep_equal(a->data.object.values[i], o, depth + 1)) return false;
        }
        return true;
    }
    return values_equal(a, b);
}

static Value* binop(JustState *j, int op, Value *l, Value *r, int line) {
    switch (op) {
        case OP_ADD:
            if (l->type == TYPE_NUMBER && r->type == TYPE_NUMBER) return create_number(j, l->data.number + r->data.number);
            if (l->type == TYPE_STRING || r->type == TYPE_STRING) return concat_values(j, l, r);
            return create_number(j, value_to_number(l) + value_to_number(r));
        case OP_SUB: return create_number(j, value_to_number(l) - value_to_number(r));
        case OP_MUL: return create_number(j, value_to_number(l) * value_to_number(r));
        case OP_DIV: {
            double b = value_to_number(r);
            if (b == 0) { rt_error_at(j, line, "Division by zero"); return NULLV; }
            return create_number(j, value_to_number(l) / b);
        }
        case OP_MOD: {
            double b = value_to_number(r);
            if (b == 0) { rt_error_at(j, line, "Modulo by zero"); return NULLV; }
            return create_number(j, fmod(value_to_number(l), b));
        }
        case OP_POW: return create_number(j, pow(value_to_number(l), value_to_number(r)));
        case OP_EQ: return BOOLV(deep_equal(l, r, 0));
        case OP_NE: return BOOLV(!deep_equal(l, r, 0));
        case OP_SEQ: return BOOLV(l->type == r->type && values_equal(l, r));
        case OP_SNE: return BOOLV(!(l->type == r->type && values_equal(l, r)));
        case OP_LT: case OP_GT: case OP_LE: case OP_GE: {
            bool res;
            if (l->type == TYPE_STRING && r->type == TYPE_STRING) {
                int c = strcmp(l->data.string, r->data.string);
                res = op == OP_LT ? c < 0 : op == OP_GT ? c > 0 : op == OP_LE ? c <= 0 : c >= 0;
            } else {
                double a = value_to_number(l), b = value_to_number(r);
                res = op == OP_LT ? a < b : op == OP_GT ? a > b : op == OP_LE ? a <= b : a >= b;
            }
            return BOOLV(res);
        }
        case OP_BAND: return create_number(j, (double)((int64_t)value_to_number(l) & (int64_t)value_to_number(r)));
        case OP_BOR:  return create_number(j, (double)((int64_t)value_to_number(l) | (int64_t)value_to_number(r)));
        case OP_BXOR: return create_number(j, (double)((int64_t)value_to_number(l) ^ (int64_t)value_to_number(r)));
        case OP_SHL:  return create_number(j, (double)((int64_t)value_to_number(l) << ((int)value_to_number(r) & 63)));
        case OP_SHR:  return create_number(j, (double)((int64_t)value_to_number(l) >> ((int)value_to_number(r) & 63)));
    }
    return NULLV;
}

/* ---- property / index access ---- */
static Value* prop_get(JustState *j, Value *obj, const char *name, int line, bool optional) {
    switch (obj->type) {
        case TYPE_OBJECT: { Value *v = object_get(obj, name); return v ? v : NULLV; }
        case TYPE_ARRAY:
            if (name[0] == 'l' && !strcmp(name, "length")) return create_number(j, obj->data.array.count);
            return NULLV;
        case TYPE_STRING:
            if (name[0] == 'l' && !strcmp(name, "length")) return create_number(j, (double)utf8_count(obj->data.string));
            return NULLV;
        case TYPE_NULL:
            if (optional) return NULLV;
            if (j->strict) { rt_error_at(j, line, "Cannot read property '%s' of null", name); }
            return NULLV;
        default:
            if (j->strict && !optional) rt_error_at(j, line, "Cannot read property '%s' of %s", name, type_label(obj));
            return NULLV;
    }
}

static Value* index_get(JustState *j, Value *base, Value *idx, int line, bool optional) {
    switch (base->type) {
        case TYPE_ARRAY: {
            if (idx->type != TYPE_NUMBER && idx->type != TYPE_STRING && idx->type != TYPE_BOOL) return NULLV;
            double d = value_to_number(idx);
            int i = (int)d;
            int cnt = base->data.array.count;
            if (i < 0) i += cnt;
            if (i < 0 || i >= cnt) return NULLV;
            return base->data.array.items[i];
        }
        case TYPE_OBJECT: {
            char *key = value_to_string_raw(idx);
            Value *v = object_get(base, key);
            free(key);
            return v ? v : NULLV;
        }
        case TYPE_STRING: {
            int len = utf8_count(base->data.string);
            int i = (int)value_to_number(idx);
            if (i < 0) i += len;
            if (i < 0 || i >= len) return NULLV;
            const char *cp = base->data.string + utf8_offset(base->data.string, i);
            char tmp[5] = {0};
            memcpy(tmp, cp, (size_t)utf8_charlen(cp));
            return create_string(j, tmp);
        }
        case TYPE_NULL:
            if (optional) return NULLV;
            if (j->strict) rt_error_at(j, line, "Cannot index null");
            return NULLV;
        default:
            if (j->strict && !optional) rt_error_at(j, line, "Cannot index a value of type %s", type_label(base));
            return NULLV;
    }
}

static void index_set(JustState *j, Value *base, Value *idx, Value *val, int line) {
    if (base->type == TYPE_ARRAY) {
        int i = (int)value_to_number(idx);
        int cnt = base->data.array.count;
        if (i < 0) i += cnt;
        if (i == cnt) { array_push(base, val); return; }
        if (i < 0 || i > cnt) { rt_error_at(j, line, "Array index %d out of range (length %d)", (int)value_to_number(idx), cnt); return; }
        base->data.array.items[i] = val;
    } else if (base->type == TYPE_OBJECT) {
        char *key = value_to_string_raw(idx);
        object_set(base, key, val);
        free(key);
    } else {
        rt_error_at(j, line, "Cannot assign by index to a value of type %s", type_label(base));
    }
}

static void prop_set(JustState *j, Value *obj, const char *name, Value *val, int line) {
    if (obj->type == TYPE_OBJECT) object_set(obj, name, val);
    else rt_error_at(j, line, "Cannot set property '%s' of %s", name, type_label(obj));
}

/* ---- assignment / ++ / -- (one place, container evaluated once) ---- */
static Value* eval_modify(JustState *j, JNode *n, JNode *tg, int op, JNode *rhs, bool incdec, bool prefix) {
    Value *newv = NULL, *oldv = NULL;
    int base = j->tn;
    if (tg->type == N_ID) {
        Env *owner; uint8_t *cf;
        Value **slot = env_slot(j->cur_env, tg->s, &owner, &cf);
        if (!slot) {
            if (op == OP_ASSIGN && !incdec && !j->strict) {
                Value *v = eval(j, rhs);
                if (ERRD()) return NULLV;
                env_declare(j->cur_env, tg->s, v, false);
                return v;
            }
            rt_error_at(j, n->line, "Assignment to undeclared variable '%s' (declare it with let)", tg->s);
            return NULLV;
        }
        if (*cf) { rt_error_at(j, n->line, "Cannot reassign constant '%s'", tg->s); return NULLV; }
        if (incdec) {
            oldv = *slot;
            newv = create_number(j, value_to_number(oldv) + (op == OP_ADD ? 1 : -1));
        } else if (op == OP_ASSIGN) {
            newv = eval(j, rhs);
            if (ERRD()) return NULLV;
        } else {
            Value *cv = *slot;
            if (!rhs->pure) RPUSH(cv);
            Value *r = eval(j, rhs);
            if (!rhs->pure) j->tn--;
            if (ERRD()) return NULLV;
            newv = binop(j, op, cv, r, n->line);
            if (ERRD()) return NULLV;
        }
        /* re-resolve: evaluating the right-hand side may have declared variables */
        slot = env_slot(j->cur_env, tg->s, NULL, NULL);
        if (slot) *slot = newv;
        return (incdec && !prefix) ? create_number(j, value_to_number(oldv)) : newv;
    }

    /* member / index targets */
    Value *obj = eval(j, tg->a);
    if (ERRD()) return NULLV;
    RPUSH(obj);
    Value *idx = NULL;
    if (tg->type == N_INDEX) {
        idx = eval(j, tg->b);
        if (ERRD()) { j->tn = base; return NULLV; }
        RPUSH(idx);
    }
    if (obj->type == TYPE_NULL) {
        rt_error_at(j, n->line, "Cannot assign to a property of null");
        j->tn = base; return NULLV;
    }
    if (incdec || op != OP_ASSIGN) {
        Value *cv = (tg->type == N_MEMBER) ? prop_get(j, obj, tg->s, n->line, false) : index_get(j, obj, idx, n->line, false);
        if (ERRD()) { j->tn = base; return NULLV; }
        if (incdec) {
            oldv = cv;
            newv = create_number(j, value_to_number(cv) + (op == OP_ADD ? 1 : -1));
        } else {
            RPUSH(cv);
            Value *r = eval(j, rhs);
            if (ERRD()) { j->tn = base; return NULLV; }
            newv = binop(j, op, cv, r, n->line);
            if (ERRD()) { j->tn = base; return NULLV; }
        }
    } else {
        newv = eval(j, rhs);
        if (ERRD()) { j->tn = base; return NULLV; }
    }
    if (tg->type == N_MEMBER) prop_set(j, obj, tg->s, newv, n->line);
    else index_set(j, obj, idx, newv, n->line);
    j->tn = base;
    if (ERRD()) return NULLV;
    return (incdec && !prefix) ? create_number(j, value_to_number(oldv)) : newv;
}

/* ---- calls ---- */
static Value* eval_call(JustState *j, JNode *n) {
    JNode *cal = n->a;
    int base = j->tn;
    Value *thisv = NULL, *fv = NULL;
    Function *nat = NULL;
    bool have_recv = false;

    bool method = false;
    if (cal->type == N_MEMBER) {
        Value *obj = eval(j, cal->a);
        if (ERRD()) return NULLV;
        if (cal->flag && obj->type == TYPE_NULL) return NULLV;     /* a?.f() */
        RPUSH(obj);
        have_recv = true;
        thisv = obj;
        if (obj->type == TYPE_OBJECT) {
            fv = object_get(obj, cal->s);
            if (fv && (fv->type == TYPE_FUNCTION || fv->type == TYPE_NATIVE_FUNC)) method = true;
            else fv = NULL;
        }
        if (!method) {   /* uniform call syntax: x.f(a) == f(x, a) */
            Value **slot = env_slot(j->cur_env, cal->s, NULL, NULL);
            if (slot && ((*slot)->type == TYPE_FUNCTION || (*slot)->type == TYPE_NATIVE_FUNC)) fv = *slot;
            else nat = native_lookup(j, cal->s);
            if (!fv && !nat) {
                if (obj->type == TYPE_NULL) rt_error_at(j, n->line, "Cannot call method '%s' on null", cal->s);
                else rt_error_at(j, n->line, "%s has no method '%s'", type_label(obj), cal->s);
                j->tn = base; return NULLV;
            }
        }
    } else if (cal->type == N_ID) {
        Value **slot = env_slot(j->cur_env, cal->s, NULL, NULL);
        if (slot) fv = *slot;
        else {
            nat = native_lookup(j, cal->s);
            if (!nat) {
                rt_error_at(j, n->line, "Undefined function '%s'", cal->s);
                return NULLV;
            }
        }
    } else {
        fv = eval(j, cal);
        if (ERRD()) return NULLV;
        RPUSH(fv);
    }

    /* the receiver (if any) already occupies troots[base]; arguments follow */
    bool ufcs = have_recv && !method;
    int arg_base = ufcs ? base : j->tn;   /* UFCS: receiver (already at troots[base]) is the first argument */
    for (int i = 0; i < n->n; i++) {
        Value *a = eval(j, n->list[i]);
        if (ERRD()) { j->tn = base; return NULLV; }
        RPUSH(a);
    }
    Value **args = j->troots + arg_base;
    int argc = j->tn - arg_base;
    Value *r;
    if (nat) {
        r = call_native_fn(j, nat->native_func, args, argc, n->line);
    } else if (!fv) {
        rt_error_at(j, n->line, "Cannot call null (undefined function)");
        r = NULLV;
    } else if (fv->type == TYPE_NATIVE_FUNC) {
        r = call_native_fn(j, fv->data.native_func, args, argc, n->line);
    } else if (fv->type == TYPE_FUNCTION) {
        j->current_line = n->line;
        r = call_closure(j, fv, args, argc, (have_recv && !ufcs) ? thisv : NULL);
    } else {
        rt_error_at(j, n->line, "Value of type %s is not callable", type_label(fv));
        r = NULLV;
    }
    j->tn = base;
    return ERRD() ? NULLV : r;
}

static Value* call_closure(JustState *j, Value *fn, Value **args, int argc, Value *thisv) {
    JNode *fnode = (JNode*)fn->data.lambda.node;
    if (j->call_depth >= j->max_call_depth) {
        rt_error_at(j, 0, "Maximum call stack size exceeded");
        return NULLV;
    }
    if (j->stack_base) {
        char probe;
        size_t used = (size_t)(j->stack_base > &probe ? j->stack_base - &probe : &probe - j->stack_base);
        if (used > j->stack_limit) { rt_error_at(j, 0, "Maximum call stack size exceeded (out of C stack)"); return NULLV; }
    }
    JProgram *prog = (JProgram*)fnode->cache;
    if (prog) prog->active++;
    Env *e = new_env(j, (Env*)fn->data.lambda.env);
    Env *saved = j->cur_env;
    j->eroots[j->en++] = saved;
    j->cur_env = e;
    j->call_stack[j->call_depth++] = fnode->s ? fnode->s : "<lambda>";
    int saved_line = j->current_line;
    int base = j->tn;

    if (thisv) env_declare(e, j->s_this, thisv, false);
    for (int i = 0; i < fnode->n; i++) {
        JNode *p = fnode->list[i];
        Value *v;
        if (p->flag) {                                   /* ...rest */
            Value *arr = create_array(j);
            for (int k = i; k < argc; k++) array_push(arr, args[k]);
            v = arr;
        } else if (i < argc) v = args[i];
        else if (p->a) {
            v = eval(j, p->a);
            if (ERRD()) break;
        } else v = NULLV;
        env_declare(e, p->s, v, false);
    }

    Value *result = NULLV;
    if (!ERRD()) {
        if (fnode->flag) {                               /* expression-bodied arrow function */
            result = eval(j, fnode->a);
        } else {
            exec_list(j, fnode->a);
            if (j->current_flow == FLOW_RETURN) {
                result = j->return_value ? j->return_value : NULLV;
                j->return_value = NULL;
                j->current_flow = FLOW_NORMAL;
            } else if (j->current_flow == FLOW_BREAK || j->current_flow == FLOW_CONTINUE) {
                j->current_flow = FLOW_NORMAL;
            }
        }
    }
    j->tn = base;
    j->call_depth--;
    j->cur_env = saved;
    j->en--;
    j->current_line = saved_line;
    if (prog) prog->active--;
    return ERRD() ? NULLV : result;
}

/* ---------- expression evaluation ---------- */
static Value* eval(JustState *j, JNode *n) {
    switch (n->type) {
        case N_NUM:   return create_number(j, n->num);
        case N_STR:   return create_string(j, n->s);
        case N_TRUE:  return j->true_v;
        case N_FALSE: return j->false_v;
        case N_NULL:  return NULLV;
        case N_ID: {
            Value **slot = env_slot(j->cur_env, n->s, NULL, NULL);
            if (slot) return *slot;
            Function *f = native_lookup(j, n->s);
            if (f) { Value *fv = create_value(j, TYPE_NATIVE_FUNC); fv->data.native_func = f->native_func; return fv; }
            if (j->strict) { rt_error_at(j, n->line, "Undefined variable '%s'", n->s); }
            return NULLV;
        }
        case N_ARRAY: {
            Value *arr = create_array(j);
            int base = j->tn;
            RPUSH(arr);
            for (int i = 0; i < n->n; i++) {
                Value *v = eval(j, n->list[i]);
                if (ERRD()) { j->tn = base; return NULLV; }
                array_push(arr, v);
            }
            j->tn = base;
            return arr;
        }
        case N_OBJECT: {
            Value *o = create_object(j);
            int base = j->tn;
            RPUSH(o);
            for (int i = 0; i + 1 < n->n; i += 2) {
                JNode *kn = n->list[i];
                Value *v;
                const char *key;
                char *tmp = NULL;
                if (kn->flag) {
                    Value *kv = eval(j, kn);
                    if (ERRD()) { j->tn = base; return NULLV; }
                    tmp = value_to_string_raw(kv); key = tmp;
                } else key = kn->s;
                v = eval(j, n->list[i + 1]);
                if (ERRD()) { free(tmp); j->tn = base; return NULLV; }
                object_set(o, key, v);
                free(tmp);
            }
            j->tn = base;
            return o;
        }
        case N_TPL: {
            int base = j->tn;
            size_t cap = 64, len = 0;
            char *buf = (char*)malloc(cap);
            for (int i = 0; i < n->n; i++) {
                JNode *pt = n->list[i];
                char *piece;
                if (pt->type == N_STR) piece = str_dup(pt->s);
                else {
                    Value *v = eval(j, pt);
                    if (ERRD()) { free(buf); j->tn = base; return NULLV; }
                    piece = value_to_string_raw(v);
                }
                size_t pl = strlen(piece);
                while (len + pl + 1 > cap) { cap *= 2; buf = (char*)realloc(buf, cap); }
                memcpy(buf + len, piece, pl); len += pl; buf[len] = 0;
                free(piece);
            }
            Value *v = create_value(j, TYPE_STRING);
            v->data.string = buf;
            return v;
        }
        case N_UNARY: {
            Value *o = eval(j, n->a);
            if (ERRD()) return NULLV;
            switch (n->op) {
                case OP_NEG: return create_number(j, -value_to_number(o));
                case OP_PLUS: return create_number(j, value_to_number(o));
                case OP_NOT: return BOOLV(!value_to_bool(o));
                case OP_BNOT: return create_number(j, (double)(~(int64_t)value_to_number(o)));
            }
            return NULLV;
        }
        case N_BIN: {
            Value *l = eval(j, n->a);
            if (ERRD()) return NULLV;
            if (n->b->pure) {
                Value *r = eval(j, n->b);
                if (ERRD()) return NULLV;
                if (l->type == TYPE_NUMBER && r->type == TYPE_NUMBER) {
                    double a = l->data.number, b = r->data.number;
                    switch (n->op) {
                        case OP_ADD: return create_number(j, a + b);
                        case OP_SUB: return create_number(j, a - b);
                        case OP_MUL: return create_number(j, a * b);
                        case OP_LT: return BOOLV(a < b);
                        case OP_GT: return BOOLV(a > b);
                        case OP_LE: return BOOLV(a <= b);
                        case OP_GE: return BOOLV(a >= b);
                        case OP_EQ: case OP_SEQ: return BOOLV(a == b);
                        case OP_NE: case OP_SNE: return BOOLV(a != b);
                        default: break;
                    }
                }
                return binop(j, n->op, l, r, n->line);
            }
            int base = j->tn;
            RPUSH(l);
            Value *r = eval(j, n->b);
            j->tn = base;
            if (ERRD()) return NULLV;
            return binop(j, n->op, l, r, n->line);
        }
        case N_AND: {
            Value *l = eval(j, n->a);
            if (ERRD()) return NULLV;
            if (!value_to_bool(l)) return l;
            return eval(j, n->b);
        }
        case N_OR: {
            Value *l = eval(j, n->a);
            if (ERRD()) return NULLV;
            if (value_to_bool(l)) return l;
            return eval(j, n->b);
        }
        case N_COAL: {
            Value *l = eval(j, n->a);
            if (ERRD()) return NULLV;
            if (l->type != TYPE_NULL) return l;
            return eval(j, n->b);
        }
        case N_COND: {
            Value *c = eval(j, n->a);
            if (ERRD()) return NULLV;
            return eval(j, value_to_bool(c) ? n->b : n->c);
        }
        case N_MEMBER: {
            Value *o = eval(j, n->a);
            if (ERRD()) return NULLV;
            return prop_get(j, o, n->s, n->line, n->flag);
        }
        case N_INDEX: {
            Value *o = eval(j, n->a);
            if (ERRD()) return NULLV;
            if (n->b->pure) {
                Value *i = eval(j, n->b);
                if (ERRD()) return NULLV;
                return index_get(j, o, i, n->line, false);
            }
            int base = j->tn;
            RPUSH(o);
            Value *i = eval(j, n->b);
            j->tn = base;
            if (ERRD()) return NULLV;
            return index_get(j, o, i, n->line, false);
        }
        case N_CALL: return eval_call(j, n);
        case N_FUNC: return make_closure(j, n, j->cur_env);
        case N_ASSIGN: return eval_modify(j, n, n->a, n->op, n->b, false, false);
        case N_INCDEC: return eval_modify(j, n, n->a, n->op, NULL, true, n->flag);
        default:
            rt_error_at(j, n->line, "Internal error: cannot evaluate node type %d", n->type);
            return NULLV;
    }
}

/* ---------- statements ---------- */
static JProgram* parse_or_report(JustState *j, const char *src, const char *what);
static void run_import(JustState *j, JNode *n);

static void hoist_funcs(JustState *j, JNode *blk) {
    for (int i = 0; i < blk->n; i++) {
        JNode *s = blk->list[i];
        if (s->type == N_FUNCDECL) env_declare(j->cur_env, s->s, make_closure(j, s->a, j->cur_env), false);
    }
}

static void exec_list(JustState *j, JNode *blk) {
    if (blk->has_funcdecl) hoist_funcs(j, blk);
    for (int i = 0; i < blk->n; i++) {
        exec(j, blk->list[i]);
        if (j->current_flow != FLOW_NORMAL) break;
    }
}

/* run a block with its own scope only when it declares something */
static void exec_block(JustState *j, JNode *blk) {
    if (blk->needs_env) {
        env_enter(j, j->cur_env);
        exec_list(j, blk);
        env_leave(j);
    } else exec_list(j, blk);
}

/* returns true if the loop must stop; handles break/continue consumption */
static inline bool loop_flow(JustState *j) {
    switch (j->current_flow) {
        case FLOW_NORMAL: return false;
        case FLOW_BREAK: j->current_flow = FLOW_NORMAL; return true;
        case FLOW_CONTINUE: j->current_flow = FLOW_NORMAL; return false;
        default: return true;      /* return / error propagate */
    }
}

/* one for-in iteration; returns true when the loop must stop */
static bool forin_iter(JustState *j, JNode *n, Value *v1, Value *v2) {
    env_enter(j, j->cur_env);
    env_declare(j->cur_env, n->s, v1, false);
    if (n->s2 && v2) env_declare(j->cur_env, n->s2, v2, false);
    exec_block(j, n->d);
    env_leave(j);
    return loop_flow(j);
}

static void exec_forin(JustState *j, JNode *n) {
    Value *it = eval(j, n->a);
    if (ERRD()) return;
    int base = j->tn;
    if (j->tn >= TROOT_MAX) { rt_error_at(j, n->line, "Expression too deeply nested"); return; }
    j->troots[j->tn++] = it;
    long iters = 0;
    if (it->type == TYPE_STRING) {
        const char *p = it->data.string;
        for (int i = 0; *p; i++) {
            if (++iters > j->max_iterations) { rt_error_at(j, n->line, "Loop exceeded the maximum number of iterations"); break; }
            int cl = utf8_charlen(p);
            char tmp[5] = {0};
            memcpy(tmp, p, (size_t)cl);
            p += cl;
            Value *ch = create_string(j, tmp);
            bool stop = n->s2 ? forin_iter(j, n, create_number(j, i), ch) : forin_iter(j, n, ch, NULL);
            if (stop) break;
        }
    } else if (it->type == TYPE_ARRAY || it->type == TYPE_OBJECT || it->type == TYPE_NUMBER) {
        for (int i = 0;; i++) {
            int count = it->type == TYPE_ARRAY ? it->data.array.count : it->type == TYPE_OBJECT ? it->data.object.count : (int)value_to_number(it);
            if (i >= count) break;
            if (++iters > j->max_iterations) { rt_error_at(j, n->line, "Loop exceeded the maximum number of iterations"); break; }
            Value *v1, *v2 = NULL;
            if (it->type == TYPE_ARRAY) {
                v1 = n->s2 ? create_number(j, i) : it->data.array.items[i];
                v2 = n->s2 ? it->data.array.items[i] : NULL;
            } else if (it->type == TYPE_OBJECT) {
                v1 = create_string(j, it->data.object.keys[i]);
                v2 = n->s2 ? it->data.object.values[i] : NULL;
            } else v1 = create_number(j, i);
            if (forin_iter(j, n, v1, v2)) break;
        }
    } else if (it->type != TYPE_NULL || j->strict) {
        rt_error_at(j, n->line, "Cannot iterate over a value of type %s", type_label(it));
    }
    j->tn = base;
}

static void exec_try(JustState *j, JNode *n) {
    j->try_depth++;
    env_enter(j, j->cur_env);
    exec_list(j, n->a);
    env_leave(j);
    j->try_depth--;

    int base = j->tn;
    if (j->current_flow == FLOW_ERROR && n->b) {
        Value *ev = j->error_value ? j->error_value : create_string(j, j->error_message ? j->error_message : "error");
        free(j->error_message); j->error_message = NULL;
        j->error_value = NULL;
        free(j->error_trace); j->error_trace = NULL;
        j->current_flow = FLOW_NORMAL;
        if (j->tn < TROOT_MAX) j->troots[j->tn++] = ev;
        env_enter(j, j->cur_env);
        if (n->s) env_declare(j->cur_env, n->s, ev, false);
        exec_list(j, n->b);
        env_leave(j);
    }
    if (n->c) {
        ControlFlow pf = j->current_flow;
        Value *pr = j->return_value, *pev = j->error_value;
        char *pmsg = j->error_message; char *ptr = j->error_trace;
        int pline = j->error_line;
        j->error_message = NULL; j->error_trace = NULL; j->error_value = NULL;
        if (j->tn < TROOT_MAX) j->troots[j->tn++] = pr;
        if (j->tn < TROOT_MAX) j->troots[j->tn++] = pev;
        j->current_flow = FLOW_NORMAL;
        env_enter(j, j->cur_env);
        exec_list(j, n->c);
        env_leave(j);
        if (j->current_flow == FLOW_NORMAL) {
            j->current_flow = pf; j->return_value = pr;
            j->error_value = pev; j->error_message = pmsg; j->error_trace = ptr; j->error_line = pline;
        } else { free(pmsg); free(ptr); }
    }
    j->tn = base;
}

static void exec(JustState *j, JNode *n) {
    if (j->total_allocations >= j->gc_threshold) gc_collect(j);
    j->current_line = n->line;
    switch (n->type) {
        case N_EXPR: {
            Value *v = eval(j, n->a);
            if (!ERRD()) j->last_value = v;
            break;
        }
        case N_LET: {
            Value *v = n->a ? eval(j, n->a) : NULLV;
            if (ERRD()) break;
            env_declare(j->cur_env, n->s, v, n->flag);
            break;
        }
        case N_SEQ:
            for (int i = 0; i < n->n && !ERRD(); i++) exec(j, n->list[i]);
            break;
        case N_FUNCDECL: break;       /* hoisted at block entry */
        case N_BLOCK: exec_block(j, n); break;
        case N_IF: {
            Value *c = eval(j, n->a);
            if (ERRD()) break;
            if (value_to_bool(c)) exec_block(j, n->b);
            else if (n->c) { if (n->c->type == N_IF) exec(j, n->c); else exec_block(j, n->c); }
            break;
        }
        case N_WHILE: {
            long iters = 0;
            for (;;) {
                Value *c = eval(j, n->a);
                if (ERRD() || !value_to_bool(c)) break;
                if (++iters > j->max_iterations) { rt_error_at(j, n->line, "Loop exceeded the maximum number of iterations"); break; }
                exec_block(j, n->b);
                if (loop_flow(j)) break;
            }
            break;
        }
        case N_DOWHILE: {
            long iters = 0;
            for (;;) {
                if (++iters > j->max_iterations) { rt_error_at(j, n->line, "Loop exceeded the maximum number of iterations"); break; }
                exec_block(j, n->b);
                if (loop_flow(j)) break;
                Value *c = eval(j, n->a);
                if (ERRD() || !value_to_bool(c)) break;
            }
            break;
        }
        case N_FOR: {
            long iters = 0;
            env_enter(j, j->cur_env);
            if (n->a) exec(j, n->a);
            while (!ERRD()) {
                if (n->b) {
                    Value *c = eval(j, n->b);
                    if (ERRD() || !value_to_bool(c)) break;
                }
                if (++iters > j->max_iterations) { rt_error_at(j, n->line, "Loop exceeded the maximum number of iterations"); break; }
                exec_block(j, n->d);
                if (loop_flow(j)) break;
                if (n->flag) {   /* closures were created in this loop: give each iteration its own copy of the loop variables */
                    Env *old = j->cur_env;
                    Env *fresh = new_env(j, old->parent);
                    for (int k = 0; k < old->count; k++) env_declare(fresh, old->names[k], old->vals[k], old->cflags[k]);
                    j->cur_env = fresh;
                }
                if (n->c) { eval(j, n->c); if (ERRD()) break; }
            }
            env_leave(j);
            break;
        }
        case N_FORIN: exec_forin(j, n); break;
        case N_RETURN: {
            Value *v = n->a ? eval(j, n->a) : NULLV;
            if (!ERRD()) { j->return_value = v; j->current_flow = FLOW_RETURN; }
            break;
        }
        case N_BREAK: j->current_flow = FLOW_BREAK; break;
        case N_CONTINUE: j->current_flow = FLOW_CONTINUE; break;
        case N_THROW: {
            Value *v = eval(j, n->a);
            if (!ERRD()) rt_throw_value(j, n->line, v);
            break;
        }
        case N_TRY: exec_try(j, n); break;
        case N_SWITCH: {
            Value *d = eval(j, n->a);
            if (ERRD()) break;
            int base = j->tn;
            if (j->tn < TROOT_MAX) j->troots[j->tn++] = d;
            JNode *match = NULL, *dflt = NULL;
            for (int i = 0; i < n->n && !match && !ERRD(); i++) {
                JNode *c = n->list[i];
                if (c->flag) { dflt = c; continue; }
                for (int k = 0; k < c->n; k++) {
                    Value *cv = eval(j, c->list[k]);
                    if (ERRD()) break;
                    if (values_equal(d, cv)) { match = c; break; }
                }
            }
            j->tn = base;
            if (ERRD()) break;
            if (!match) match = dflt;
            if (match) {
                exec_block(j, match->a);
                if (j->current_flow == FLOW_BREAK) j->current_flow = FLOW_NORMAL;
            }
            break;
        }
        case N_IMPORT: run_import(j, n); break;
        case N_NOP: break;
        default: rt_error_at(j, n->line, "Internal error: cannot execute node type %d", n->type); break;
    }
}

/* ---------- programs ---------- */
static JProgram* parse_or_report(JustState *j, const char *src, const char *what) {
    char err[256]; int line = 0;
    JProgram *p = parse_program(j, src, err, sizeof err, &line);
    if (!p) {
        fprintf(stderr, "\nSYNTAX ERROR %s%s(line %d): %s\n", what ? what : "", what ? " " : "", line, err);
        j->had_error = true;
    }
    return p;
}

static void program_retain_or_free(JustState *j, JProgram *p) {
    if (p->has_funcs) { p->next = (JProgram*)j->programs; j->programs = p; }
    else { arena_free(&p->arena); free(p); }
}

/* execute a parsed program in the global scope */
static void run_program(JustState *j, JProgram *p) {
    j->eroots[j->en++] = j->cur_env;
    j->cur_env = j->global_env;
    j->current_flow = FLOW_NORMAL;
    j->return_value = NULL;
    p->active++;
    exec_list(j, p->root);
    p->active--;
    if (j->current_flow == FLOW_ERROR) report_uncaught(j);
    j->current_flow = (j->current_flow == FLOW_RETURN) ? FLOW_NORMAL : j->current_flow;
    j->cur_env = j->eroots[--j->en];
}

static char* read_whole_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *code = (char*)malloc((size_t)sz + 1);
    size_t rd = fread(code, 1, (size_t)sz, f);
    code[rd] = 0;
    fclose(f);
    return code;
}

static void run_import(JustState *j, JNode *n) {
    if (!(j->capabilities & JUST_CAP_FILES)) { rt_error_at(j, n->line, "import: file access is disabled in this sandbox"); return; }
    const char *name = n->s;
    for (int i = 0; i < j->imported_file_count; i++)
        if (strcmp(j->imported_files[i], name) == 0) return;
    char *code = read_whole_file(name);
    char pathbuf[1024];
    if (!code && j->base_dir) {
        snprintf(pathbuf, sizeof pathbuf, "%s/%s", j->base_dir, name);
        code = read_whole_file(pathbuf);
    }
    if (!code) { rt_error_at(j, n->line, "Cannot import '%s' (file not found)", name); return; }
    if (j->imported_file_count >= j->imported_cap) {
        j->imported_cap = j->imported_cap ? j->imported_cap * 2 : 16;
        j->imported_files = (char**)realloc(j->imported_files, sizeof(char*) * j->imported_cap);
    }
    j->imported_files[j->imported_file_count++] = str_dup(name);
    JProgram *p = parse_or_report(j, code, name);
    free(code);
    if (!p) { rt_error_at(j, n->line, "Syntax error in imported file '%s'", name); return; }
    j->eroots[j->en++] = j->cur_env;
    j->cur_env = j->global_env;
    int sl = j->current_line;
    p->active++;
    exec_list(j, p->root);
    p->active--;
    if (j->current_flow == FLOW_RETURN) j->current_flow = FLOW_NORMAL;
    j->cur_env = j->eroots[--j->en];
    j->current_line = sl;
    program_retain_or_free(j, p);
}

void run_code(JustState *j, const char *src) {
    register_builtins(j);
    JProgram *p = parse_or_report(j, src, j->script_name);
    if (!p) return;
    j->last_value = NULL;
    run_program(j, p);
    program_retain_or_free(j, p);
}

/* ---------- GC integration: roots, env marking, sweep ---------- */
static bool gc_mark_env(JustState *j, size_t *count, Env *e) {
    for (; e && !e->marked; e = e->parent) {
        e->marked = true;
        for (int i = 0; i < e->count; i++)
            if (!gc_worklist_push(j, count, e->vals[i])) return false;
    }
    return true;
}

static bool gc_mark_roots(JustState *j) {
    size_t count = 0;
    bool ok = true;
    if (!gc_mark_env(j, &count, j->global_env)) ok = false;
    if (ok && !gc_mark_env(j, &count, j->cur_env)) ok = false;
    for (int i = 0; ok && i < j->en; i++) if (!gc_mark_env(j, &count, j->eroots[i])) ok = false;
    for (int i = 0; ok && i < j->tn; i++) if (!gc_worklist_push(j, &count, j->troots[i])) ok = false;
    if (ok && !gc_worklist_push(j, &count, j->return_value)) ok = false;
    if (ok && !gc_worklist_push(j, &count, j->error_value)) ok = false;
    if (ok && !gc_worklist_push(j, &count, j->last_value)) ok = false;

    while (ok && count > 0) {
        Value *cur = j->gc_worklist[--count];
        switch (cur->type) {
            case TYPE_OBJECT:
                for (int i = 0; i < cur->data.object.count; i++)
                    if (!gc_worklist_push(j, &count, cur->data.object.values[i])) { ok = false; break; }
                break;
            case TYPE_ARRAY:
                for (int i = 0; i < cur->data.array.count; i++)
                    if (!gc_worklist_push(j, &count, cur->data.array.items[i])) { ok = false; break; }
                break;
            case TYPE_FUNCTION: {
                JProgram *pg = (JProgram*)((JNode*)cur->data.lambda.node)->cache;
                if (pg) pg->marked = true;
                if (!gc_mark_env(j, &count, (Env*)cur->data.lambda.env)) ok = false;
                break;
            }
            default: break;
        }
    }
    return ok;
}

static void env_gc_reset(JustState *j) {
    for (Env *e = j->env_head; e; e = e->gc_next) e->marked = false;
    for (JProgram *p = (JProgram*)j->programs; p; p = p->next) p->marked = false;
}

/* free programs that no live closure references any more */
static void prog_sweep(JustState *j) {
    JProgram **link = (JProgram**)&j->programs;
    while (*link) {
        JProgram *p = *link;
        if (!p->marked && p->active == 0) { *link = p->next; arena_free(&p->arena); free(p); }
        else link = &p->next;
    }
}

static void env_sweep(JustState *j) {
    Env **link = &j->env_head;
    while (*link) {
        Env *e = *link;
        if (!e->marked) { *link = e->gc_next; env_free(e); j->env_count--; }
        else link = &e->gc_next;
    }
}

typedef struct JVBlock { Value v; GCNode n; struct JVBlock *next; } JVBlock;
typedef struct JVChunk { struct JVChunk *next; } JVChunk;
#define VPOOL_CHUNK 1024

static Value* pool_new_value(JustState *j) {
    JVBlock *b = (JVBlock*)j->vpool_free;
    if (!b) {
        JVChunk *c = (JVChunk*)malloc(sizeof(JVChunk) + sizeof(JVBlock) * VPOOL_CHUNK);
        if (!c) { fprintf(stderr, "FATAL: out of memory\n"); exit(1); }
        c->next = (JVChunk*)j->vpool_chunks; j->vpool_chunks = c;
        JVBlock *arr = (JVBlock*)(c + 1);
        for (int i = 0; i < VPOOL_CHUNK; i++) arr[i].next = (i + 1 < VPOOL_CHUNK) ? &arr[i + 1] : NULL;
        b = arr;
    }
    j->vpool_free = b->next;
    memset(&b->v, 0, sizeof(Value));
    b->v.pooled = true;
    b->n.value = &b->v; b->n.next = NULL; b->n.owner = j;
    if (j->gc_tail) { j->gc_tail->next = &b->n; j->gc_tail = &b->n; }
    else { j->gc_head = j->gc_tail = &b->n; }
    b->v.gc_node = &b->n;
    j->gc_count++;
    j->total_allocations++;
    return &b->v;
}

static void value_free_payload(Value *v) {
    switch (v->type) {
        case TYPE_STRING: free(v->data.string); break;
        case TYPE_OBJECT:
            for (int i = 0; i < v->data.object.count; i++) free(v->data.object.keys[i]);
            free(v->data.object.keys); free(v->data.object.values); free(v->data.object.hash_slots);
            break;
        case TYPE_ARRAY: free(v->data.array.items); break;
        default: break;
    }
}

void gc_sweep(JustState *j) {
    GCNode *prev = NULL, *curr = j->gc_head;
    size_t live = 0, swept = 0;
    while (curr) {
        GCNode *next = curr->next;
        Value *v = curr->value;
        if (v && !v->marked) {
            swept++;
            value_free_payload(v);
            j->gc_count--;
            if (prev) prev->next = next; else j->gc_head = next;
            if (curr == j->gc_tail) j->gc_tail = prev;
            if (v->pooled) {
                JVBlock *b = (JVBlock*)v;
                v->type = TYPE_NULL; v->gc_node = NULL;
                b->next = (JVBlock*)j->vpool_free; j->vpool_free = b;
            } else {
                v->gc_node = NULL;
                free(v);
                free(curr);
            }
        } else {
            live++;
            prev = curr;
        }
        curr = next;
    }
    env_sweep(j);
    prog_sweep(j);
    j->gc_last_live = live;
    j->gc_last_swept = swept;
}

/* ---------- state lifecycle ---------- */
static void global_declare(JustState *j, const char *name, Value *v, bool is_const) {
    env_declare(j->global_env, intern(j, name), v, is_const);
}

static Value* make_immortal(ValueType t) {
    Value *v = (Value*)calloc(1, sizeof(Value));
    v->type = t; v->marked = true;
    v->gc_node = (GCNode*)v;      /* non-NULL: never adopted into / swept by the GC */
    return v;
}

JustState* just_init(void) { return just_init_ex(JUST_CAP_ALL); }

JustState* just_init_ex(int capabilities) {
    JustState *j = (JustState*)calloc(1, sizeof(JustState));
    if (!j) return NULL;
    j->capabilities = capabilities;
    j->gc_threshold = GC_THRESHOLD;
    j->gc_base_threshold = GC_THRESHOLD;
    j->rand_seed = (uint32_t)time(NULL) ^ (uint32_t)(uintptr_t)j ^ (uint32_t)clock();
    if (j->rand_seed == 0) j->rand_seed = 0xA5A5A5A5u;
    j->max_iterations = MAX_ITERATIONS;
    j->max_call_depth = 1000;
    j->max_tokens = MAX_TOKENS;
    j->strict = true;
    j->stack_limit = 700 * 1024;
#ifdef _WIN32
    InitializeCriticalSection(&j->eval_lock);
    j->win10_ansi_supported = false;
#else
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&j->eval_lock, &attr);
    pthread_mutexattr_destroy(&attr);
#endif
    j->troots = (Value**)malloc(sizeof(Value*) * TROOT_MAX);
    j->eroots = (Env**)malloc(sizeof(Env*) * EROOT_MAX);
    j->null_v = make_immortal(TYPE_NULL);
    j->true_v = make_immortal(TYPE_BOOL);  j->true_v->data.boolean = true;
    j->false_v = make_immortal(TYPE_BOOL); j->false_v->data.boolean = false;
    j->s_this = intern(j, "this");
    j->global_env = new_env(j, NULL);
    j->cur_env = j->global_env;
    return j;
}

static void just_lock(JustState *j) {
#ifdef _WIN32
    EnterCriticalSection(&j->eval_lock);
#else
    pthread_mutex_lock(&j->eval_lock);
#endif
}
static void just_unlock(JustState *j) {
#ifdef _WIN32
    LeaveCriticalSection(&j->eval_lock);
#else
    pthread_mutex_unlock(&j->eval_lock);
#endif
}

Value* just_get_var(JustState *j, const char *name) {
    if (!j) return just_null();
    just_lock(j);
    Value **slot = env_slot(j->global_env, intern(j, name), NULL, NULL);
    Value *r = slot ? *slot : j->null_v;
    just_unlock(j);
    return r;
}

void just_set_var(JustState *j, const char *name, Value *val) {
    if (!j) return;
    just_lock(j);
    adopt_into_gc(j, val);
    const char *in = intern(j, name);
    uint8_t *cf;
    Value **slot = env_slot(j->global_env, in, NULL, &cf);
    if (slot && *cf) fprintf(stderr, "\nERROR: just_set_var: cannot reassign constant '%s'\n", name);
    else if (slot) *slot = val;
    else env_declare(j->global_env, in, val, false);
    just_unlock(j);
}

void just_set_const(JustState *j, const char *name, Value *val) {
    if (!j) return;
    just_lock(j);
    adopt_into_gc(j, val);
    env_declare(j->global_env, intern(j, name), val, true);
    just_unlock(j);
}

void just_set_strict(JustState *j, bool strict) { if (j) j->strict = strict; }
void just_set_stack_limit(JustState *j, size_t bytes) { if (j) j->stack_limit = bytes; }
bool just_had_error(JustState *j) { return j ? j->had_error : false; }
void just_set_script_name(JustState *j, const char *name) {
    if (!j) return;
    j->script_name = name ? intern(j, name) : NULL;
}
void just_set_args(JustState *j, int argc, char **argv) {
    if (!j) return;
    just_lock(j);
    Value *arr = create_array(j);
    for (int i = 0; i < argc; i++) array_push(arr, create_string(j, argv[i]));
    env_declare(j->global_env, intern(j, "ARGS"), arr, true);
    just_unlock(j);
}

Value* just_eval(JustState *j, const char *code) {
    if (!j) return just_null();
    just_lock(j);
    char marker; bool own_stack = !j->stack_base; if (own_stack) j->stack_base = &marker;
    run_code(j, code);
    if (own_stack) j->stack_base = NULL;
    Value *r = j->return_value ? j->return_value : (j->last_value ? j->last_value : j->null_v);
    just_unlock(j);
    return r;
}

static Value* just_call_internal(JustState *j, Value *fv, Function *nat, Value **args, int argc) {
    int base = j->tn;
    for (int i = 0; i < argc; i++) {
        if (args[i] && !args[i]->gc_node) adopt_into_gc(j, args[i]);
        if (j->tn < TROOT_MAX) j->troots[j->tn++] = args[i] ? args[i] : j->null_v;
    }
    if (j->total_allocations >= j->gc_threshold) gc_collect(j);
    j->eroots[j->en++] = j->cur_env;
    j->cur_env = j->global_env;
    j->current_flow = FLOW_NORMAL;
    j->return_value = NULL;
    Value **a = j->troots + base;
    Value *r;
    if (nat) r = call_native_fn(j, nat->native_func, a, argc, 0);
    else if (fv->type == TYPE_NATIVE_FUNC) r = call_native_fn(j, fv->data.native_func, a, argc, 0);
    else r = call_closure(j, fv, a, argc, NULL);
    if (j->current_flow == FLOW_ERROR) { report_uncaught(j); r = j->null_v; }
    j->current_flow = FLOW_NORMAL;
    j->cur_env = j->eroots[--j->en];
    j->tn = base;
    j->last_value = r;
    return r;
}

Value* just_call(JustState *j, const char *func_name, Value **args, int argc) {
    if (!j || !func_name) return just_null();
    just_lock(j);
    register_builtins(j);
    const char *in = intern(j, func_name);
    Value **slot = env_slot(j->global_env, in, NULL, NULL);
    Value *fv = slot ? *slot : NULL;
    Function *nat = fv ? NULL : native_lookup(j, in);
    Value *r;
    if (fv && fv->type != TYPE_FUNCTION && fv->type != TYPE_NATIVE_FUNC) { fv = NULL; }
    if (!fv && !nat) {
        fprintf(stderr, "\nERROR: just_call: function '%s' is not defined\n", func_name);
        j->had_error = true;
        r = j->null_v;
    } else {
        char marker; bool own_stack = !j->stack_base; if (own_stack) j->stack_base = &marker;
        r = just_call_internal(j, fv, nat, args, argc);
        if (own_stack) j->stack_base = NULL;
    }
    just_unlock(j);
    return r;
}

Value* just_call_value(JustState *j, Value *fn, Value **args, int argc) {
    if (!j || !fn || (fn->type != TYPE_FUNCTION && fn->type != TYPE_NATIVE_FUNC)) return just_null();
    just_lock(j);
    char marker; bool own_stack = !j->stack_base; if (own_stack) j->stack_base = &marker;
    Value *r = just_call_internal(j, fn, NULL, args, argc);
    if (own_stack) j->stack_base = NULL;
    just_unlock(j);
    return r;
}

void just_eval_file(JustState *j, const char *filename) {
    if (!j) return;
    char *code = read_whole_file(filename);
    if (!code) {
        fprintf(stderr, "Error: Cannot open '%s'\n", filename);
        j->had_error = true;
        return;
    }
    just_lock(j);
    if (!j->script_name) j->script_name = intern(j, filename);
    if (!j->base_dir) {
        const char *slash = strrchr(filename, '/');
        const char *bs = strrchr(filename, '\\');
        if (bs && (!slash || bs > slash)) slash = bs;
        if (slash) { size_t n = (size_t)(slash - filename); j->base_dir = (char*)malloc(n + 1); memcpy(j->base_dir, filename, n); j->base_dir[n] = 0; }
    }
    char marker; bool own_stack = !j->stack_base; if (own_stack) j->stack_base = &marker;
    run_code(j, code);
    if (own_stack) j->stack_base = NULL;
    just_unlock(j);
    free(code);
}

void just_print_state(JustState *j) {
    if (!j) { printf("State: NULL\n"); return; }
    printf("JustState:\n");
    printf("  GC count: %d\n", j->gc_count);
    printf("  Allocations: %d\n", j->total_allocations);
    printf("  Environments: %d\n", j->env_count);
    printf("  Functions (native): %d\n", j->func_count);
    printf("  Current line: %d\n", j->current_line);
}

void shutdown_cleanup(JustState *j) {
#ifdef _WIN32
    DeleteCriticalSection(&j->eval_lock);
#else
    pthread_mutex_destroy(&j->eval_lock);
#endif
    for (int i = 0; i < j->func_count; i++) free(j->funcs[i].name);
    free(j->funcs); free(j->fhash);
    /* libraries release their resources first, while their code is still loaded */
    while (j->lib_data) {
        JustLibData *d = j->lib_data;
        j->lib_data = d->next;
        if (d->destroy) d->destroy(d->data);
        free(d->key);
        free(d);
    }
    for (int i = 0; i < j->loaded_plugin_count; i++) {
#ifdef _WIN32
        FreeLibrary((HMODULE)j->loaded_plugins[i]);
#else
        dlclose(j->loaded_plugins[i]);
#endif
    }
    free(j->loaded_plugins);
    for (int i = 0; i < j->imported_file_count; i++) free(j->imported_files[i]);
    free(j->imported_files);
    free(j->base_dir);
    free(j->error_message);
    free(j->error_trace);

    GCNode *node = j->gc_head;
    while (node) {
        GCNode *next = node->next;
        Value *v = node->value;
        if (v) {
            value_free_payload(v);
            if (!v->pooled) { free(v); free(node); }
        }
        node = next;
    }
    j->gc_head = j->gc_tail = NULL;
    JVChunk *c = (JVChunk*)j->vpool_chunks;
    while (c) { JVChunk *n = c->next; free(c); c = n; }
    Env *e = j->env_head;
    while (e) { Env *n = e->gc_next; env_free(e); e = n; }
    JProgram *p = (JProgram*)j->programs;
    while (p) { JProgram *n = p->next; arena_free(&p->arena); free(p); p = n; }
    free(j->troots); free(j->eroots);
    free(j->null_v); free(j->true_v); free(j->false_v);
    intern_free(j);
    free(j->gc_worklist);
}




void just_register_function(JustState *j, const char *name, NativeFunc func) {
    if (!j) return;
    just_lock(j);
    add_native_func(j, name, func);
    just_unlock(j);
}








/* ======================================================================
 *  Extended standard library (arrays, objects, strings, math, time, misc)
 * ====================================================================== */
#define NULLRET create_value(j, TYPE_NULL)

static bool is_callable(Value *v) { return v && (v->type == TYPE_FUNCTION || v->type == TYPE_NATIVE_FUNC); }

static void object_remove_at(Value *o, int idx) {
    free(o->data.object.keys[idx]);
    for (int i = idx; i < o->data.object.count - 1; i++) {
        o->data.object.keys[i] = o->data.object.keys[i + 1];
        o->data.object.values[i] = o->data.object.values[i + 1];
    }
    o->data.object.count--;
    /* rebuild the hash index (no tombstones) */
    int *hs = o->data.object.hash_slots;
    if (hs) {
        int cap = o->data.object.hash_capacity;
        for (int i = 0; i < cap; i++) hs[i] = -1;
        for (int i = 0; i < o->data.object.count; i++) {
            unsigned int h = (unsigned int)(object_hash_str(o->data.object.keys[i]) & (unsigned long)(cap - 1));
            while (hs[h] != -1) h = (h + 1) & (cap - 1);
            hs[h] = i;
        }
    }
}

/* remove(arr, index) -> removed element; remove(obj, key) -> removed value */
Value* builtin_remove(JustState *j, Value **args, int count) {
    if (count < 2) return NULLRET;
    if (args[0]->type == TYPE_ARRAY) {
        Value *a = args[0];
        int i = (int)value_to_number(args[1]);
        if (i < 0) i += a->data.array.count;
        if (i < 0 || i >= a->data.array.count) return NULLRET;
        Value *r = a->data.array.items[i];
        for (int k = i; k < a->data.array.count - 1; k++) a->data.array.items[k] = a->data.array.items[k + 1];
        a->data.array.count--;
        return r;
    }
    if (args[0]->type == TYPE_OBJECT) {
        char *key = value_to_string_raw(args[1]);
        Value *o = args[0];
        for (int i = 0; i < o->data.object.count; i++) {
            if (strcmp(o->data.object.keys[i], key) == 0) {
                Value *r = o->data.object.values[i];
                object_remove_at(o, i);
                free(key);
                return r;
            }
        }
        free(key);
    }
    return NULLRET;
}

Value* builtin_insert(JustState *j, Value **args, int count) {
    if (count < 3 || args[0]->type != TYPE_ARRAY) return NULLRET;
    Value *a = args[0];
    int i = (int)value_to_number(args[1]);
    if (i < 0) i += a->data.array.count;
    if (i < 0) i = 0;
    if (i > a->data.array.count) i = a->data.array.count;
    array_push(a, args[2]);
    for (int k = a->data.array.count - 1; k > i; k--) a->data.array.items[k] = a->data.array.items[k - 1];
    a->data.array.items[i] = args[2];
    return a;
}

Value* builtin_shift(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY || args[0]->data.array.count == 0) return NULLRET;
    Value *a = args[0];
    Value *r = a->data.array.items[0];
    for (int k = 0; k < a->data.array.count - 1; k++) a->data.array.items[k] = a->data.array.items[k + 1];
    a->data.array.count--;
    return r;
}

Value* builtin_unshift(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY) return NULLRET;
    Value *tmp[3] = { args[0], create_number(j, 0), args[1] };
    return builtin_insert(j, tmp, 3);
}

Value* builtin_clear(JustState *j, Value **args, int count) {
    if (count < 1) return NULLRET;
    if (args[0]->type == TYPE_ARRAY) args[0]->data.array.count = 0;
    else if (args[0]->type == TYPE_OBJECT) {
        Value *o = args[0];
        for (int i = 0; i < o->data.object.count; i++) free(o->data.object.keys[i]);
        o->data.object.count = 0;
        if (o->data.object.hash_slots) for (int i = 0; i < o->data.object.hash_capacity; i++) o->data.object.hash_slots[i] = -1;
    }
    return args[0];
}

Value* builtin_copy(JustState *j, Value **args, int count) {   /* shallow copy */
    if (count < 1) return NULLRET;
    Value *v = args[0];
    if (v->type == TYPE_ARRAY) {
        Value *r = create_array(j);
        for (int i = 0; i < v->data.array.count; i++) array_push(r, v->data.array.items[i]);
        return r;
    }
    if (v->type == TYPE_OBJECT) {
        Value *r = create_object(j);
        for (int i = 0; i < v->data.object.count; i++) object_set(r, v->data.object.keys[i], v->data.object.values[i]);
        return r;
    }
    return v;
}
Value* builtin_clone(JustState *j, Value **args, int count) {  /* deep copy */
    if (count < 1) return NULLRET;
    return clone_value(j, args[0]);
}

Value* builtin_fill(JustState *j, Value **args, int count) {   /* fill(n, value) */
    if (count < 1) return create_array(j);
    int n = (int)value_to_number(args[0]);
    if (n < 0) n = 0;
    if (n > 100000000) n = 100000000;
    Value *r = create_array(j);
    for (int i = 0; i < n; i++) {
        Value *v = count > 1 ? args[1] : j->null_v;
        if (count > 1 && (v->type == TYPE_ARRAY || v->type == TYPE_OBJECT)) v = clone_value(j, v);
        array_push(r, v);
    }
    return r;
}

static int cmp_default(Value *a, Value *b) {
    if (a->type == TYPE_NUMBER && b->type == TYPE_NUMBER) return a->data.number < b->data.number ? -1 : a->data.number > b->data.number ? 1 : 0;
    if (a->type == TYPE_STRING && b->type == TYPE_STRING) return strcmp(a->data.string, b->data.string);
    if (a->type == TYPE_NUMBER) return -1;
    if (b->type == TYPE_NUMBER) return 1;
    if (a->type == TYPE_STRING) return -1;
    if (b->type == TYPE_STRING) return 1;
    return 0;
}

typedef struct { JustState *j; Value *cmp; } JSortCtx;
static int sort_cmp(JSortCtx *c, Value *a, Value *b) {
    if (!c->cmp) return cmp_default(a, b);
    Value *pair[2] = { a, b };
    Value *r = call_function_value(c->j, c->cmp, pair, 2);
    double d = value_to_number(r);
    return d < 0 ? -1 : d > 0 ? 1 : 0;
}
static void merge_sort(JSortCtx *c, Value **v, Value **tmp, int n) {
    if (n < 2) return;
    int mid = n / 2;
    merge_sort(c, v, tmp, mid);
    merge_sort(c, v + mid, tmp, n - mid);
    int i = 0, k = mid, o = 0;
    while (i < mid && k < n) tmp[o++] = (sort_cmp(c, v[k], v[i]) < 0) ? v[k++] : v[i++];
    while (i < mid) tmp[o++] = v[i++];
    while (k < n) tmp[o++] = v[k++];
    memcpy(v, tmp, sizeof(Value*) * n);
}

/* sort(arr [, compare]) -> new sorted array (stable merge sort) */
Value* builtin_sort(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY) return create_array(j);
    Value *res = create_array(j);
    int n = args[0]->data.array.count;
    for (int i = 0; i < n; i++) array_push(res, args[0]->data.array.items[i]);
    if (n > 1) {
        JSortCtx c = { j, (count > 1 && is_callable(args[1])) ? args[1] : NULL };
        Value **tmp = (Value**)malloc(sizeof(Value*) * n);
        NATIVE_ROOT(res);
        merge_sort(&c, res->data.array.items, tmp, n);
        free(tmp);
    }
    return res;
}

Value* builtin_shuffle(JustState *j, Value **args, int count) {   /* in place */
    if (count < 1 || args[0]->type != TYPE_ARRAY) return NULLRET;
    Value *a = args[0];
    for (int i = a->data.array.count - 1; i > 0; i--) {
        int k = (int)(xorshift32(&j->rand_seed) % (uint32_t)(i + 1));
        Value *t = a->data.array.items[i]; a->data.array.items[i] = a->data.array.items[k]; a->data.array.items[k] = t;
    }
    return a;
}
Value* builtin_choice(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_ARRAY || args[0]->data.array.count == 0) return NULLRET;
    return args[0]->data.array.items[xorshift32(&j->rand_seed) % (uint32_t)args[0]->data.array.count];
}
Value* builtin_some(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY || !is_callable(args[1])) return j->false_v;
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *it = args[0]->data.array.items[i];
        if (value_to_bool(call_function_value(j, args[1], &it, 1))) return j->true_v;
    }
    return j->false_v;
}
Value* builtin_every(JustState *j, Value **args, int count) {
    if (count < 2 || args[0]->type != TYPE_ARRAY || !is_callable(args[1])) return j->false_v;
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *it = args[0]->data.array.items[i];
        if (!value_to_bool(call_function_value(j, args[1], &it, 1))) return j->false_v;
    }
    return j->true_v;
}

/* ---- numbers ---- */
Value* builtin_sign(JustState *j, Value **args, int count) { double x = count ? value_to_number(args[0]) : 0; return create_number(j, x > 0 ? 1 : x < 0 ? -1 : 0); }
Value* builtin_lerp(JustState *j, Value **args, int count) {
    if (count < 3) return create_number(j, 0);
    double a = value_to_number(args[0]), b = value_to_number(args[1]), t = value_to_number(args[2]);
    return create_number(j, a + (b - a) * t);
}
Value* builtin_fract(JustState *j, Value **args, int count) { double x = count ? value_to_number(args[0]) : 0; return create_number(j, x - floor(x)); }
Value* builtin_trunc(JustState *j, Value **args, int count) { return create_number(j, count ? trunc(value_to_number(args[0])) : 0); }
Value* builtin_deg(JustState *j, Value **args, int count) { return create_number(j, count ? value_to_number(args[0]) * 180.0 / 3.141592653589793 : 0); }
Value* builtin_rad(JustState *j, Value **args, int count) { return create_number(j, count ? value_to_number(args[0]) * 3.141592653589793 / 180.0 : 0); }
Value* builtin_hypot(JustState *j, Value **args, int count) {
    if (count < 2) return create_number(j, 0);
    return create_number(j, hypot(value_to_number(args[0]), value_to_number(args[1])));
}
Value* builtin_dist(JustState *j, Value **args, int count) {
    if (count < 4) return create_number(j, 0);
    return create_number(j, hypot(value_to_number(args[2]) - value_to_number(args[0]), value_to_number(args[3]) - value_to_number(args[1])));
}
Value* builtin_mod(JustState *j, Value **args, int count) {   /* floored modulo: mod(-1, 5) == 4 */
    if (count < 2) return create_number(j, 0);
    double a = value_to_number(args[0]), b = value_to_number(args[1]);
    if (b == 0) return create_number(j, 0);
    double r = fmod(a, b);
    if (r != 0 && ((r < 0) != (b < 0))) r += b;
    return create_number(j, r);
}
Value* builtin_seed(JustState *j, Value **args, int count) {
    uint32_t s = count ? (uint32_t)(int64_t)value_to_number(args[0]) : 0;
    j->rand_seed = s ? s : 0xA5A5A5A5u;
    return NULLRET;
}
Value* builtin_random_int(JustState *j, Value **args, int count) {   /* inclusive range */
    int64_t lo = 0, hi = 1;
    if (count == 1) hi = (int64_t)value_to_number(args[0]);
    else if (count >= 2) { lo = (int64_t)value_to_number(args[0]); hi = (int64_t)value_to_number(args[1]); }
    if (hi < lo) { int64_t t = lo; lo = hi; hi = t; }
    uint64_t span = (uint64_t)(hi - lo) + 1;
    return create_number(j, (double)(lo + (int64_t)(xorshift32(&j->rand_seed) % span)));
}
Value* builtin_number(JustState *j, Value **args, int count) {   /* parse; null if not a number */
    if (count < 1) return NULLRET;
    if (args[0]->type == TYPE_NUMBER) return args[0];
    if (args[0]->type == TYPE_STRING) {
        char *end; const char *s = args[0]->data.string;
        double d = strtod(s, &end);
        while (*end && isspace((unsigned char)*end)) end++;
        if (end == s || *end) return NULLRET;
        return create_number(j, d);
    }
    if (args[0]->type == TYPE_BOOL) return create_number(j, args[0]->data.boolean ? 1 : 0);
    return NULLRET;
}
Value* builtin_is_nan(JustState *j, Value **args, int count) { return (count && args[0]->type == TYPE_NUMBER && isnan(args[0]->data.number)) ? j->true_v : j->false_v; }

/* ---- strings ---- */
Value* builtin_chr(JustState *j, Value **args, int count) {
    char buf[8] = {0};
    if (count) { int n = utf8_encode((unsigned int)value_to_number(args[0]), buf); buf[n] = 0; }
    return create_string(j, buf);
}
Value* builtin_ord(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING || !args[0]->data.string[0]) return NULLRET;
    const unsigned char *s = (const unsigned char*)args[0]->data.string;
    unsigned int cp = s[0];
    if (cp >= 0xF0 && s[1] && s[2] && s[3]) cp = ((cp & 7) << 18) | ((s[1] & 63) << 12) | ((s[2] & 63) << 6) | (s[3] & 63);
    else if (cp >= 0xE0 && s[1] && s[2]) cp = ((cp & 15) << 12) | ((s[1] & 63) << 6) | (s[2] & 63);
    else if (cp >= 0xC0 && s[1]) cp = ((cp & 31) << 6) | (s[1] & 63);
    return create_number(j, cp);
}

Value* builtin_format(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return create_string(j, "");
    const char *f = args[0]->data.string;
    size_t cap = strlen(f) + 64, len = 0;
    char *out = (char*)malloc(cap);
    int ai = 1;
#define OUT_ENSURE(n_) do { while (len + (n_) + 1 > cap) { cap *= 2; out = (char*)realloc(out, cap); } } while (0)
    for (const char *p = f; *p; p++) {
        if (*p != '%') { OUT_ENSURE(1); out[len++] = *p; continue; }
        p++;
        if (*p == '%') { OUT_ENSURE(1); out[len++] = '%'; continue; }
        char spec[32]; int sl = 0;
        spec[sl++] = '%';
        while (*p && strchr("-+ #0123456789.", *p) && sl < 20) spec[sl++] = *p++;
        char conv = *p;
        if (!conv) break;
        Value *arg = ai < count ? args[ai++] : j->null_v;
        char tmp[512];
        int n = 0;
        switch (conv) {
            case 'd': case 'i': spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = 'd'; spec[sl] = 0;
                n = snprintf(tmp, sizeof tmp, spec, (long long)value_to_number(arg)); break;
            case 'x': case 'X': case 'o': spec[sl++] = 'l'; spec[sl++] = 'l'; spec[sl++] = conv; spec[sl] = 0;
                n = snprintf(tmp, sizeof tmp, spec, (unsigned long long)(long long)value_to_number(arg)); break;
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': spec[sl++] = conv; spec[sl] = 0;
                n = snprintf(tmp, sizeof tmp, spec, value_to_number(arg)); break;
            case 'c': spec[sl++] = 'c'; spec[sl] = 0; n = snprintf(tmp, sizeof tmp, spec, (int)value_to_number(arg)); break;
            case 's': default: {
                char *s = value_to_string_raw(arg);
                spec[sl++] = 's'; spec[sl] = 0;
                size_t need = strlen(s) + 64;
                char *big = (char*)malloc(need + 256);
                n = snprintf(big, need + 256, spec, s);
                OUT_ENSURE((size_t)n);
                memcpy(out + len, big, (size_t)n); len += (size_t)n;
                free(big); free(s);
                n = -1;
                break;
            }
        }
        if (n > 0) { OUT_ENSURE((size_t)n); memcpy(out + len, tmp, (size_t)n); len += (size_t)n; }
    }
#undef OUT_ENSURE
    out[len] = 0;
    Value *v = create_value(j, TYPE_STRING);
    v->data.string = out;
    return v;
}

/* ---- time ---- */
Value* builtin_clock(JustState *j, Value **args, int count) {   /* monotonic seconds, high resolution */
    (void)args; (void)count;
#ifdef _WIN32
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return create_number(j, (double)c.QuadPart / (double)f.QuadPart);
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return create_number(j, (double)ts.tv_sec + (double)ts.tv_nsec / 1e9);
#endif
}
Value* builtin_time(JustState *j, Value **args, int count) {    /* unix time in seconds */
    (void)args; (void)count;
    return create_number(j, (double)gc_now_ns() / 1e9);
}

/* ---- misc ---- */
Value* builtin_assert(JustState *j, Value **args, int count) {
    if (count < 1 || !value_to_bool(args[0])) {
        char *m = (count > 1) ? value_to_string_raw(args[1]) : str_dup("assertion failed");
        rt_error_at(j, 0, "Assertion failed: %s", m);
        free(m);
    }
    return NULLRET;
}
Value* builtin_exit(JustState *j, Value **args, int count) {
    (void)j;
    fflush(stdout);
    exit(count ? (int)value_to_number(args[0]) : 0);
    return NULL;
}
Value* builtin_defined(JustState *j, Value **args, int count) {
    if (count < 1 || args[0]->type != TYPE_STRING) return j->false_v;
    const char *in = intern(j, args[0]->data.string);
    if (env_slot(j->cur_env, in, NULL, NULL)) return j->true_v;
    return native_lookup(j, in) ? j->true_v : j->false_v;
}
Value* builtin_gc(JustState *j, Value **args, int count) {
    (void)args; (void)count;
    gc_collect(j);
    return create_number(j, j->gc_count);
}
Value* builtin_object_from_entries(JustState *j, Value **args, int count) {
    Value *o = create_object(j);
    if (count < 1 || args[0]->type != TYPE_ARRAY) return o;
    for (int i = 0; i < args[0]->data.array.count; i++) {
        Value *e = args[0]->data.array.items[i];
        if (e->type == TYPE_ARRAY && e->data.array.count >= 2) {
            char *k = value_to_string_raw(e->data.array.items[0]);
            object_set(o, k, e->data.array.items[1]);
            free(k);
        }
    }
    return o;
}

static void register_extended_builtins(JustState *j) {
    add_native_func(j, "push", builtin_array_push);
    add_native_func(j, "pop", builtin_array_pop);
    add_native_func(j, "shift", builtin_shift);
    add_native_func(j, "unshift", builtin_unshift);
    add_native_func(j, "insert", builtin_insert);
    add_native_func(j, "remove", builtin_remove);
    add_native_func(j, "delete", builtin_remove);
    add_native_func(j, "clear", builtin_clear);
    add_native_func(j, "copy", builtin_copy);
    add_native_func(j, "clone", builtin_clone);
    add_native_func(j, "fill", builtin_fill);
    add_native_func(j, "shuffle", builtin_shuffle);
    add_native_func(j, "choice", builtin_choice);
    add_native_func(j, "some", builtin_some);
    add_native_func(j, "every", builtin_every);
    add_native_func(j, "from_entries", builtin_object_from_entries);
    add_native_func(j, "sign", builtin_sign);
    add_native_func(j, "lerp", builtin_lerp);
    add_native_func(j, "fract", builtin_fract);
    add_native_func(j, "trunc", builtin_trunc);
    add_native_func(j, "deg", builtin_deg);
    add_native_func(j, "rad", builtin_rad);
    add_native_func(j, "hypot", builtin_hypot);
    add_native_func(j, "dist", builtin_dist);
    add_native_func(j, "mod", builtin_mod);
    add_native_func(j, "seed", builtin_seed);
    add_native_func(j, "random_int", builtin_random_int);
    add_native_func(j, "number", builtin_number);
    add_native_func(j, "float", builtin_number);
    add_native_func(j, "is_nan", builtin_is_nan);
    add_native_func(j, "chr", builtin_chr);
    add_native_func(j, "ord", builtin_ord);
    add_native_func(j, "format", builtin_format);
    add_native_func(j, "clock", builtin_clock);
    add_native_func(j, "time", builtin_time);
    add_native_func(j, "assert", builtin_assert);
    add_native_func(j, "exit", builtin_exit);
    add_native_func(j, "defined", builtin_defined);
    add_native_func(j, "gc", builtin_gc);
}

void just_destroy(JustState *j) {
    if (!j) return;
    shutdown_cleanup(j);
    free(j);
}


void just_gc_collect(JustState *j) {
    if (!j) return;
    just_lock(j);
    gc_collect(j);
    just_unlock(j);
}

void just_gc_set_threshold(JustState *j, int threshold) {

    if (!j || threshold <= 0) return;
    j->gc_base_threshold = threshold;
    j->gc_threshold = threshold;
}

void just_set_max_iterations(JustState *j, int n) {
    if (!j || n <= 0) return;
    j->max_iterations = n;
}

void just_set_max_call_depth(JustState *j, int n) {
    if (!j || n <= 0) return;
    if (n > MAX_CALL_DEPTH) n = MAX_CALL_DEPTH;
    j->max_call_depth = n;
}

void just_set_max_tokens(JustState *j, long n) {
    if (!j || n <= 0) return;
    j->max_tokens = n;
}

int just_gc_get_count(JustState *j) {
    return j ? j->gc_count : 0;
}

int just_gc_get_allocations(JustState *j) {
    return j ? j->total_allocations : 0;
}

Value* just_object_new(JustState *j) {
    return j ? create_object(j) : just_null();
}

void just_object_set(Value *obj, const char *key, Value *val) {
    if (obj && obj->gc_node && obj->type == TYPE_OBJECT && obj->gc_node->owner && val && !val->gc_node) adopt_into_gc(obj->gc_node->owner, val);
    object_set(obj, key, val);
}

Value* just_object_get(Value *obj, const char *key) {
    return object_get(obj, key);
}

bool just_object_has(Value *obj, const char *key) {
    return object_has(obj, key);
}

Value* just_array_new(JustState *j) {
    return j ? create_array(j) : just_null();
}

void just_array_push(Value *arr, Value *val) {
    if (arr && arr->gc_node && arr->type == TYPE_ARRAY && arr->gc_node->owner && val && !val->gc_node) adopt_into_gc(arr->gc_node->owner, val);
    array_push(arr, val);
}

Value* just_array_get(Value *arr, int index) {
    return array_get(arr, index);
}

void just_array_set(Value *arr, int index, Value *val) {
    if (arr && arr->gc_node && arr->type == TYPE_ARRAY && arr->gc_node->owner && val && !val->gc_node) adopt_into_gc(arr->gc_node->owner, val);
    array_set(arr, index, val);
}

int just_array_length(Value *arr) {
    if (!arr || arr->type != TYPE_ARRAY) return 0;
    return arr->data.array.count;
}

ValueType just_get_type(Value *v) {
    return v ? v->type : TYPE_NULL;
}

const char* just_type_name(Value *v) {
    static const char *names[] = {
        "null", "number", "string", "bool",
        "object", "array", "function", "native_function"
    };
    if (!v) return "null";
    if (v->type < 0 || v->type > TYPE_NATIVE_FUNC) return "unknown";
    return names[v->type];
}

char* just_to_json(JustState *j, Value *v) {
    if (!j || !v) return str_dup("null");
    Value *jv = value_to_json(j, v);
    char *result = str_dup(jv->data.string);
    return result;
}

Value* just_from_json(JustState *j, const char *json) {
    if (!j || !json) return just_null();
    const char *p = json;
    return json_parse_value(j, &p);
}

char* just_to_string(JustState *j, Value *v) {
    if (!j || !v) return str_dup("null");
    char *result = value_to_string_raw(v);
    return result;
}

void just_set_debug(JustState *j, bool on) {
    (void)j;
    (void)on;
}


const char* just_version(void) {
    return "2.0.0";
}

int just_version_major(void) {
    return 2;
}

int just_version_minor(void) {
    return 0;
}

int just_version_patch(void) {
    return 0;
}

/* ---------- library support ---------- */
bool just_has_capability(JustState *j, int cap) {
    return j && (j->capabilities & cap) != 0;
}

void* just_get_lib_data(JustState *j, const char *key) {
    for (JustLibData *d = j ? j->lib_data : NULL; d; d = d->next)
        if (strcmp(d->key, key) == 0) return d->data;
    return NULL;
}

bool just_set_lib_data(JustState *j, const char *key, void *data, void (*destroy)(void *)) {
    if (!j || !key || just_get_lib_data(j, key)) return false;
    JustLibData *d = (JustLibData*)malloc(sizeof *d);
    if (!d) return false;
    d->key = str_dup(key);
    d->data = data;
    d->destroy = destroy;
    d->next = j->lib_data;
    j->lib_data = d;
    return true;
}
