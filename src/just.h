#ifndef JUST_H
#define JUST_H

#ifndef _WIN32
    #ifndef _POSIX_C_SOURCE
        #define _POSIX_C_SOURCE 200809L
    #endif
    #ifndef _DEFAULT_SOURCE
        #define _DEFAULT_SOURCE
    #endif
#endif

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdbool.h>
#include <math.h>
#include <time.h>
#include <sys/stat.h>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <dlfcn.h>
    #include <pthread.h>
    #include <unistd.h>
#endif

#ifndef MAX_CODE
    #define MAX_CODE 100000000
#endif
#ifndef MAX_TOKENS
    #define MAX_TOKENS 10000000
#endif
#ifndef MAX_VARS
    #define MAX_VARS 1000000
#endif
#ifndef MAX_FUNCS
    #define MAX_FUNCS 100000
#endif
#ifndef MAX_ARGS
    #define MAX_ARGS 256
#endif
#ifndef MAX_STRING
    #define MAX_STRING 65536
#endif
#ifndef MAX_SCOPE_DEPTH
    #define MAX_SCOPE_DEPTH 100000
#endif
#ifndef MAX_ITERATIONS
    #define MAX_ITERATIONS 100000000
#endif
#ifndef GC_THRESHOLD
    #define GC_THRESHOLD 50000
#endif

#define JUST_CAP_EXEC    (1 << 0)
#define JUST_CAP_FILES   (1 << 1)
#define JUST_CAP_NET     (1 << 2)
#define JUST_CAP_PLUGIN  (1 << 3)
#define JUST_CAP_DB      (1 << 4)
#define JUST_CAP_ALL     (~0)
#ifndef MAX_CALL_DEPTH

    #define MAX_CALL_DEPTH 100000
#endif

typedef struct Value Value;
typedef struct GCNode GCNode;
typedef struct JustState JustState;

typedef Value* (*NativeFunc)(JustState*, Value**, int);
typedef void (*RegisterFunc)(const char*, NativeFunc);

struct GCNode {
    Value *value;
    GCNode *next;
    JustState *owner;   /* so host-API setters can adopt children into the right GC */
};

typedef enum {
    TYPE_NULL,
    TYPE_NUMBER,
    TYPE_STRING,
    TYPE_BOOL,
    TYPE_OBJECT,
    TYPE_ARRAY,
    TYPE_FUNCTION,
    TYPE_NATIVE_FUNC
} ValueType;

struct Value {
    ValueType type;
    GCNode *gc_node;
    union {
        double number;
        char *string;
        bool boolean;
        struct {
            char **keys;
            Value **values;
            int count, capacity;
            // Hash index for O(1) get/set/has, added to support dynamic
            // (runtime-computed) key lookup at real-dict speed instead of
            // linear scan. Parallel to keys/values, NOT a replacement for
            // them: keys/values stay insertion-ordered (JSON export,
            // clone, keys()/values()/merge()/entries() all still iterate
            // those arrays directly and are completely unaffected).
            // hash_slots[i] holds the record's index into keys/values, or
            // -1 for an empty slot. Open addressing, linear probing, power-
            // of-two sized, rehashed on growth. No delete/tombstone support
            // needed: Just has no object-key-delete builtin as of this
            // writing (only array_pop mutates in place; if one gets added
            // later, this table will need tombstone slots, not blind clear).
            int *hash_slots;
            int hash_capacity;
        } object;
        struct {
            Value **items;
            int count, capacity;
        } array;
        NativeFunc native_func;
        struct {
            void *node;   /* AST function node (owned by its Program) */
            void *env;    /* defining scope, captured BY REFERENCE */
        } lambda;
    } data;
    bool marked;
    bool is_lambda;
    bool pooled;   /* allocated from the interpreter's value pool */
};

typedef enum {
    FLOW_NORMAL,
    FLOW_BREAK,
    FLOW_CONTINUE,
    FLOW_RETURN,
    FLOW_ERROR

} ControlFlow;

typedef struct Env Env;

typedef struct {
    char *name;
    const char *iname;      /* interned name (pointer-comparable) */
    bool is_native;
    NativeFunc native_func;
} Function;

/* Per-interpreter data owned by a library; destroyed by just_destroy(). */
typedef struct JustLibData {
    char *key;
    void *data;
    void (*destroy)(void *);
    struct JustLibData *next;
} JustLibData;

struct JustState {

    GCNode *gc_head;
    GCNode *gc_tail;
    int gc_count;
    int total_allocations;
    int gc_threshold;             /* Current allocation interval. */
    int gc_base_threshold;        /* User-configured minimum interval. */
    uint64_t gc_collections;
    size_t gc_last_scanned;
    size_t gc_last_live;
    size_t gc_last_swept;
    size_t gc_last_allocations;
    /* Wall-clock diagnostics; nanoseconds from the portable C11 UTC clock.
       These are profiling signals, not a hard real-time guarantee. */
    uint64_t gc_last_duration_ns;
    uint64_t gc_total_duration_ns;
    uint64_t gc_max_duration_ns;

    /* Reusable mark worklist. Keeping capacity between collections avoids
       allocator traffic inside repeated stop-the-world GC cycles. */
    Value **gc_worklist;
    size_t gc_worklist_capacity;

    /* lexical environments (closures capture them by reference) */
    Env *global_env;
    Env *cur_env;
    Env *env_head;          /* all environments, for GC */
    int env_count;
    Env **eroots;           /* saved environments of active calls/blocks (GC roots) */
    int en;
    Value **troots;         /* temporaries held by the evaluator (GC roots, also call arguments) */
    int tn;
    Value *null_v, *true_v, *false_v;   /* immortal singletons */
    void *intern_tab;
    const char *s_this;

    Function *funcs;        /* native function registry */
    int func_count;
    int func_capacity;
    int *fhash;
    int fhash_cap;

    void *programs;         /* parsed programs kept alive because closures reference them */
    char *stack_base;       /* address of a local in the outermost API call (stack-depth guard) */
    size_t stack_limit;     /* max bytes of C stack the interpreter may use */
    void *vpool_free;
    void *vpool_chunks;

    ControlFlow current_flow;
    Value *return_value;
    char *error_message;
    Value *error_value;
    char *error_trace;
    int error_line;
    int try_depth;
    bool had_error;
    bool strict;            /* undefined variables / functions / null member access are errors */
    Value *last_value;      /* value of the last expression statement */
    const char *script_name;
    char *base_dir;
    int call_depth;
    const char *call_stack[MAX_CALL_DEPTH];

    int current_line;
    void **loaded_plugins;
    int loaded_plugin_count;

    bool builtins_registered;
    char **imported_files;
    int imported_file_count;
    int imported_cap;

    JustLibData *lib_data;

    uint32_t rand_seed;
    int capabilities;

    int max_iterations;
    int max_call_depth;   /* default 1000; also limited by stack_limit */
    long max_tokens;

#ifdef _WIN32
    CRITICAL_SECTION eval_lock;
#else
    pthread_mutex_t eval_lock;
#endif

#ifdef _WIN32
    bool win10_ansi_supported;
#endif
};

JustState* just_init(void);
JustState* just_init_ex(int capabilities);
void just_destroy(JustState *j);

Value* just_eval(JustState *j, const char *code);
void just_eval_file(JustState *j, const char *filename);

Value* just_call(JustState *j, const char *func_name, Value **args, int argc);

void just_register_function(JustState *j, const char *name, NativeFunc func);

Value* just_get_var(JustState *j, const char *name);
void just_set_var(JustState *j, const char *name, Value *val);
void just_set_const(JustState *j, const char *name, Value *val);

Value* just_number(double n);
Value* just_string(const char *s);
Value* just_bool(bool b);
Value* just_null(void);

double just_as_number(Value *v);
const char* just_as_string(Value *v);
bool just_as_bool(Value *v);
ValueType just_get_type(Value *v);
const char* just_type_name(Value *v);

void just_gc_collect(JustState *j);
void just_gc_set_threshold(JustState *j, int threshold);
int just_gc_get_count(JustState *j);
int just_gc_get_allocations(JustState *j);

void just_set_max_iterations(JustState *j, int n);
void just_set_max_call_depth(JustState *j, int n);
void just_set_max_tokens(JustState *j, long n);
void just_set_strict(JustState *j, bool strict);
void just_set_stack_limit(JustState *j, size_t bytes);
void just_set_args(JustState *j, int argc, char **argv);
void just_set_script_name(JustState *j, const char *name);
bool just_had_error(JustState *j);
Value* just_call_value(JustState *j, Value *fn, Value **args, int argc);

Value* just_object_new(JustState *j);
void just_object_set(Value *obj, const char *key, Value *val);
Value* just_object_get(Value *obj, const char *key);
bool just_object_has(Value *obj, const char *key);

Value* just_array_new(JustState *j);
void just_array_push(Value *arr, Value *val);
Value* just_array_get(Value *arr, int index);
void just_array_set(Value *arr, int index, Value *val);
int just_array_length(Value *arr);

char* just_to_json(JustState *j, Value *v);
Value* just_from_json(JustState *j, const char *json);
char* just_to_string(JustState *j, Value *v);

void just_set_debug(JustState *j, bool on);
void just_print_state(JustState *j);

/* ---------- for libraries (see docs/writing-libraries.md) ---------- */
/* A plugin exports `int just_plugin_init(JustState *j)` and returns JUST_PLUGIN_ABI. */
#define JUST_PLUGIN_ABI 2
#ifdef _WIN32
    #define JUST_PLUGIN_EXPORT __declspec(dllexport)
#else
    #define JUST_PLUGIN_EXPORT __attribute__((visibility("default")))
#endif

void  just_error(JustState *j, const char *msg);   /* raise a catchable script error */
bool  just_has_capability(JustState *j, int cap);
void* just_get_lib_data(JustState *j, const char *key);
bool  just_set_lib_data(JustState *j, const char *key, void *data, void (*destroy)(void *));

const char* just_version(void);
int just_version_major(void);
int just_version_minor(void);
int just_version_patch(void);

#endif