/* Just SQLite library. Build as a plugin or link it into your host.
 * Compile sqlite3.c alongside this file, or link with -lsqlite3. */
#include "just_sqlite.h"
#include "sqlite3.h"

/* Handles are typed, so passing a statement where a database is expected
 * raises a script error instead of crashing. */
typedef struct { void *ptr; bool is_stmt; } Handle;
typedef struct { Handle *items; int count; } Handles;

static void handles_destroy(void *data) {
    Handles *h = (Handles*)data;
    for (int i = 0; i < h->count; i++)            /* statements first */
        if (h->items[i].ptr && h->items[i].is_stmt) sqlite3_finalize(h->items[i].ptr);
    for (int i = 0; i < h->count; i++)
        if (h->items[i].ptr && !h->items[i].is_stmt) sqlite3_close_v2(h->items[i].ptr);
    free(h->items);
    free(h);
}

static Handles* handles(JustState *j) { return (Handles*)just_get_lib_data(j, "sqlite"); }

static int handle_add(JustState *j, void *ptr, bool is_stmt) {
    Handles *h = handles(j);
    int i = 0;
    while (i < h->count && h->items[i].ptr) i++;
    if (i == h->count) {
        Handle *grown = (Handle*)realloc(h->items, sizeof(Handle) * (h->count + 1));
        if (!grown) return -1;
        h->items = grown;
        h->count++;
    }
    h->items[i].ptr = ptr;
    h->items[i].is_stmt = is_stmt;
    return i;
}

static void* handle_arg(JustState *j, Value **args, int count, bool is_stmt) {
    Handles *h = handles(j);
    if (count > 0 && just_get_type(args[0]) == TYPE_NUMBER) {
        double d = just_as_number(args[0]);
        if (d >= 0 && d < h->count) {
            Handle *item = &h->items[(int)d];
            if (item->ptr && item->is_stmt == is_stmt) return item->ptr;
        }
    }
    just_error(j, is_stmt ? "Invalid statement handle" : "Invalid database handle");
    return NULL;
}

static void handle_drop(JustState *j, Value *id) { handles(j)->items[(int)just_as_number(id)].ptr = NULL; }

static Value* db_open(JustState *j, Value **args, int count) {
    if (!just_has_capability(j, JUST_CAP_DB)) {
        just_error(j, "Database access disabled for this interpreter");
        return just_null();
    }
    if (count < 1 || just_get_type(args[0]) != TYPE_STRING) return just_null();
    sqlite3 *db = NULL;
    if (sqlite3_open(just_as_string(args[0]), &db) != SQLITE_OK) {
        sqlite3_close(db);
        just_error(j, "Cannot open database");
        return just_null();
    }
    return just_number(handle_add(j, db, false));
}

static Value* db_close(JustState *j, Value **args, int count) {
    sqlite3 *db = handle_arg(j, args, count, false);
    if (db) { sqlite3_close_v2(db); handle_drop(j, args[0]); }
    return just_null();
}

typedef struct { JustState *j; Value *rows; } Query;

static int collect_row(void *data, int argc, char **argv, char **names) {
    Query *q = (Query*)data;
    Value *row = just_object_new(q->j);
    for (int i = 0; i < argc; i++)
        just_object_set(row, names[i], argv[i] ? just_string(argv[i]) : just_null());
    just_array_push(q->rows, row);
    return 0;
}

static Value* run_sql(JustState *j, sqlite3 *db, const char *sql, Query *q) {
    char *err = NULL;
    if (sqlite3_exec(db, sql, q ? collect_row : NULL, q, &err) != SQLITE_OK) {
        just_error(j, err);
        sqlite3_free(err);
        return just_bool(false);
    }
    return q ? q->rows : just_bool(true);
}

/* SQL containing SELECT returns an array of rows, anything else returns true. */
static Value* db_query(JustState *j, Value **args, int count) {
    if (count < 2 || just_get_type(args[1]) != TYPE_STRING) return just_null();
    sqlite3 *db = handle_arg(j, args, count, false);
    if (!db) return just_null();
    const char *sql = just_as_string(args[1]);
    if (strstr(sql, "SELECT") || strstr(sql, "select")) {
        Query q = { j, just_array_new(j) };
        return run_sql(j, db, sql, &q);
    }
    return run_sql(j, db, sql, NULL);
}

static Value* db_prepare(JustState *j, Value **args, int count) {
    if (count < 2 || just_get_type(args[1]) != TYPE_STRING) return just_null();
    sqlite3 *db = handle_arg(j, args, count, false);
    if (!db) return just_null();
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, just_as_string(args[1]), -1, &stmt, NULL) != SQLITE_OK) {
        just_error(j, sqlite3_errmsg(db));
        return just_null();
    }
    if (!stmt) return just_null();
    return just_number(handle_add(j, stmt, true));
}

static Value* db_bind(JustState *j, Value **args, int count) {
    if (count < 3) return just_bool(false);
    sqlite3_stmt *stmt = handle_arg(j, args, count, true);
    if (!stmt) return just_bool(false);
    int i = (int)just_as_number(args[1]), rc;
    switch (just_get_type(args[2])) {
        case TYPE_NULL:   rc = sqlite3_bind_null(stmt, i); break;
        case TYPE_NUMBER: rc = sqlite3_bind_double(stmt, i, just_as_number(args[2])); break;
        /* TRANSIENT: SQLite copies the text, the script value may be collected */
        case TYPE_STRING: rc = sqlite3_bind_text(stmt, i, just_as_string(args[2]), -1, SQLITE_TRANSIENT); break;
        case TYPE_BOOL:   rc = sqlite3_bind_int(stmt, i, just_as_bool(args[2])); break;
        default:          return just_bool(false);
    }
    return just_bool(rc == SQLITE_OK);
}

static Value* db_step(JustState *j, Value **args, int count) {
    sqlite3_stmt *stmt = handle_arg(j, args, count, true);
    if (!stmt) return just_null();
    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) return just_null();
    if (rc != SQLITE_ROW) {
        just_error(j, sqlite3_errmsg(sqlite3_db_handle(stmt)));
        return just_null();
    }
    Value *row = just_object_new(j);
    for (int i = 0; i < sqlite3_column_count(stmt); i++) {
        Value *v;
        switch (sqlite3_column_type(stmt, i)) {
            case SQLITE_INTEGER: v = just_number((double)sqlite3_column_int64(stmt, i)); break;
            case SQLITE_FLOAT:   v = just_number(sqlite3_column_double(stmt, i)); break;
            case SQLITE_TEXT:    v = just_string((const char*)sqlite3_column_text(stmt, i)); break;
            default:             v = just_null(); break;
        }
        just_object_set(row, sqlite3_column_name(stmt, i), v);
    }
    return row;
}

static Value* db_finalize(JustState *j, Value **args, int count) {
    sqlite3_stmt *stmt = handle_arg(j, args, count, true);
    if (stmt) { sqlite3_finalize(stmt); handle_drop(j, args[0]); }
    return just_null();
}

static Value* db_last_insert_id(JustState *j, Value **args, int count) {
    sqlite3 *db = handle_arg(j, args, count, false);
    return db ? just_number((double)sqlite3_last_insert_rowid(db)) : just_null();
}

static Value* db_changes(JustState *j, Value **args, int count) {
    sqlite3 *db = handle_arg(j, args, count, false);
    return db ? just_number(sqlite3_changes(db)) : just_null();
}

static Value* transaction(JustState *j, Value **args, int count, const char *sql) {
    sqlite3 *db = handle_arg(j, args, count, false);
    return db ? run_sql(j, db, sql, NULL) : just_bool(false);
}
static Value* db_begin(JustState *j, Value **a, int n)    { return transaction(j, a, n, "BEGIN TRANSACTION"); }
static Value* db_commit(JustState *j, Value **a, int n)   { return transaction(j, a, n, "COMMIT"); }
static Value* db_rollback(JustState *j, Value **a, int n) { return transaction(j, a, n, "ROLLBACK"); }

static Value* db_error(JustState *j, Value **args, int count) {
    sqlite3 *db = handle_arg(j, args, count, false);
    return db ? just_string(sqlite3_errmsg(db)) : just_null();
}

void just_sqlite_register(JustState *j) {
    if (!handles(j)) {
        Handles *h = (Handles*)calloc(1, sizeof *h);
        if (!h || !just_set_lib_data(j, "sqlite", h, handles_destroy)) { free(h); return; }
    }
    static const struct { const char *name; NativeFunc fn; } funcs[] = {
        {"db_open", db_open}, {"db_close", db_close}, {"db_query", db_query}, {"db_exec", db_query},
        {"db_prepare", db_prepare}, {"db_bind", db_bind}, {"db_step", db_step},
        {"db_finalize", db_finalize}, {"db_last_insert_id", db_last_insert_id},
        {"db_changes", db_changes}, {"db_begin", db_begin}, {"db_commit", db_commit},
        {"db_rollback", db_rollback}, {"db_error", db_error},
    };
    for (size_t i = 0; i < sizeof funcs / sizeof funcs[0]; i++)
        just_register_function(j, funcs[i].name, funcs[i].fn);
}

#ifdef JUST_BUILD_PLUGIN
JUST_PLUGIN_EXPORT int just_plugin_init(JustState *j) {
    just_sqlite_register(j);
    return JUST_PLUGIN_ABI;
}
#endif
