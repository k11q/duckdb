// Loads DuckDB's library from a path and calls the parts of its C API that Blood cannot call directly:
// function pointers, output pointers and borrowed text. Every buffer arrives as a pointer and a length.
//
// Nothing is linked, so what is used of `duckdb_v2.h` is declared here. That API may still change
// between versions of DuckDB, which is why only 2.0.x is accepted.
#include <dlfcn.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define VERSION "v2.0."

typedef void *handle;  // whatever DuckDB owns: an instance, a connection, a result, an error, ...
typedef struct { const char *ptr; uint64_t len; } text;

// Name and arguments of each function. All return a code, where zero is success, and `err` receives
// the details of a failure.
#define FUNCTIONS(F) \
    F(environment_create, (handle *out, handle *err)) \
    F(instance_create_with_options, (handle env, const text *names, const text *values, uint64_t count, handle *out, handle *err)) \
    F(instance_attach, (handle instance, const text *name, const text *path, handle options, bool make_default, handle *err)) \
    F(instance_destroy, (handle *instance)) \
    F(attach_options_create, (handle instance, handle *out, handle *err)) \
    F(attach_options_set, (handle options, const text *key, const text *value, handle *err)) \
    F(attach_options_destroy, (handle *options)) \
    F(connection_create, (handle instance, handle *out, handle *err)) \
    F(connection_destroy, (handle *conn)) \
    F(connection_get_config, (handle conn, handle *out, handle *err)) \
    F(config_set_option_text, (handle config, const text *name, const text *value, int scope, handle *err)) \
    F(error_info_get_raw_text, (handle err, text *out)) \
    F(error_info_destroy, (handle *err)) \
    F(parse_sql, (handle conn, const char *sql, bool spoil_transaction, handle *out, handle *err)) \
    F(statement_iterator_next, (handle iterator, handle *out, handle *err)) \
    F(statement_iterator_destroy, (handle *iterator)) \
    F(statement_execute, (handle conn, handle sql, const text *names, const handle *values, uint64_t count, handle *out, handle *err)) \
    F(sql_statement_destroy, (handle *sql)) \
    F(result_step, (handle result, handle *chunk, int *status, handle *err)) \
    F(result_destroy, (handle *result)) \
    F(data_chunk_destroy, (handle *chunk))

static struct {
#define F(name, args) int (*name) args;
    FUNCTIONS(F)
#undef F
} duck;

static handle environment;  // shared by all databases, so that DuckDB notices a file opened twice
static pthread_mutex_t loading = PTHREAD_MUTEX_INITIALIZER;

static size_t copy_out(const void *from, size_t len, uint8_t *out, size_t cap) {
    if (from != NULL && len != 0 && cap != 0) memcpy(out, from, len < cap ? len : cap);
    return len;
}

static text text_of(const char *s) { return (text){s, strlen(s)}; }

// `path` must end with a zero byte. Returns the problem as text for `free`, or NULL.
static char *load(const char *path) {
    char *problem = NULL;
    struct stat file;
    if (stat(path, &file) != 0 || !S_ISREG(file.st_mode)) {
        asprintf(&problem, "there is no DuckDB library at %s", path);
        return problem;
    }
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        asprintf(&problem, "the DuckDB library cannot be loaded: %s", dlerror());
        return problem;
    }
    const char *(*version)(void) = (const char *(*)(void))dlsym(lib, "duckdb_library_version");
    if (version == NULL) {
        asprintf(&problem, "this is not a DuckDB library: %s", path);
    } else if (strncmp(version(), VERSION, strlen(VERSION)) != 0) {
        asprintf(&problem, "DuckDB %s does not work here, only versions 2.0.x", version());
    }
#define F(name, args) \
    if (problem == NULL && (duck.name = (int (*) args)dlsym(lib, "duckdb_v2_" #name)) == NULL) \
        asprintf(&problem, "this DuckDB library has no function duckdb_v2_%s", #name);
    FUNCTIONS(F)
#undef F
    if (problem == NULL && duck.environment_create(&environment, NULL) != 0) problem = strdup("DuckDB does not start");
    if (problem != NULL) dlclose(lib);
    return problem;
}

// Returns the length of the problem, which can be more than was copied. Zero means it is loaded.
size_t blood_duckdb_load(const uint8_t *path, uint8_t *out, size_t cap) {
    pthread_mutex_lock(&loading);
    char *problem = environment == NULL ? load((const char *)path) : NULL;
    pthread_mutex_unlock(&loading);
    if (problem == NULL) return 0;
    size_t len = copy_out(problem, strlen(problem), out, cap);
    free(problem);
    return len;
}

int32_t blood_duckdb_is_loaded(void) {
    pthread_mutex_lock(&loading);
    int32_t loaded = environment != NULL;
    pthread_mutex_unlock(&loading);
    return loaded;
}

enum { INVALID = 2001, IN_USE = 3001, OUT_OF_MEMORY = 3002 };  // DuckDB's codes

struct blood_duckdb {
    handle instance;
    handle conn;
    int code;       // of the last failure
    char *message;  // may be NULL
    size_t message_len;
};

static void set_message(struct blood_duckdb *db, int code, const char *message, size_t len) {
    free(db->message);
    db->code = code;
    db->message = malloc(len + 1);
    db->message_len = db->message == NULL ? 0 : len;
    if (db->message != NULL && len != 0) memcpy(db->message, message, len);
}

// Keeps what DuckDB says about a failure. Returns whether there was one.
static bool failed(struct blood_duckdb *db, int code, handle *err) {
    if (code != 0) {
        text message = {0};
        if (*err != NULL) duck.error_info_get_raw_text(*err, &message);
        set_message(db, code, message.ptr, message.len);
    }
    if (*err != NULL) duck.error_info_destroy(err);
    return code != 0;
}

// Without this, DuckDB would write what does not fit into memory to the current directory.
static void temporary_directory(char *out, size_t cap) {
    static atomic_uint count;
    const char *dir = getenv("TMPDIR");
    if (dir == NULL || dir[0] != '/') dir = "/tmp";
    snprintf(out, cap, "%s/blood-duckdb-%d-%u", dir, (int)getpid(), atomic_fetch_add(&count, 1));
}

static void open_database(struct blood_duckdb *db, const char *path, bool read_only) {
    handle err = NULL, options = NULL;
    char temporary[1200];
    temporary_directory(temporary, sizeof temporary);
    // These are for the start, because attaching a file could already fetch an extension.
    const text names[] = {text_of("autoinstall_known_extensions"), text_of("autoload_known_extensions"), text_of("errors_as_json"), text_of("temp_directory")};
    const text values[] = {text_of("false"), text_of("false"), text_of("true"), text_of(temporary)};
    if (failed(db, duck.instance_create_with_options(environment, names, values, 4, &db->instance, &err), &err)) return;
    if (failed(db, duck.attach_options_create(db->instance, &options, &err), &err)) return;
    const text key = text_of("READ_ONLY"), yes = text_of("true"), at = text_of(path);
    if ((read_only && failed(db, duck.attach_options_set(options, &key, &yes, &err), &err))
        || failed(db, duck.instance_attach(db->instance, NULL, &at, options, true, &err), &err)) {
        // DuckDB has no code of its own for a file that another program holds.
        if (db->message != NULL && memmem(db->message, db->message_len, "Could not set lock on file", 26) != NULL) db->code = IN_USE;
    } else {
        failed(db, duck.connection_create(db->instance, &db->conn, &err), &err);
    }
    duck.attach_options_destroy(&options);
}

// `path` must end with a zero byte. Returns NULL only when out of memory; check errcode.
struct blood_duckdb *blood_duckdb_open(const uint8_t *path, int32_t read_only) {
    struct blood_duckdb *db = calloc(1, sizeof *db);
    if (db != NULL) open_database(db, (const char *)path, read_only);
    return db;
}

int32_t blood_duckdb_exists(const uint8_t *path) {
    struct stat file;
    return stat((const char *)path, &file) == 0;
}

void blood_duckdb_close(struct blood_duckdb *db) {
    if (db->conn != NULL) duck.connection_destroy(&db->conn);
    if (db->instance != NULL) duck.instance_destroy(&db->instance);
    free(db->message);
    free(db);
}

int32_t blood_duckdb_errcode(struct blood_duckdb *db) { return db->code; }

size_t blood_duckdb_errmsg(struct blood_duckdb *db, uint8_t *out, size_t cap) {
    return copy_out(db->message, db->message_len, out, cap);
}

// Returns whether it worked.
int32_t blood_duckdb_set(struct blood_duckdb *db, const uint8_t *name, size_t name_len, const uint8_t *value, size_t value_len) {
    handle config = NULL, err = NULL;
    const text n = {(const char *)name, name_len}, v = {(const char *)value, value_len};
    if (failed(db, duck.connection_get_config(db->conn, &config, &err), &err)) return 0;
    return !failed(db, duck.config_set_option_text(config, &n, &v, 0, &err), &err);
}

enum { NEW, RUNNING, DONE, FAILED };

struct blood_duckdb_stmt {
    struct blood_duckdb *db;
    handle sql;
    handle result;
    int state;
};

// The statements in `sql`, which must end with a zero byte. NULL is a failure.
handle blood_duckdb_parse(struct blood_duckdb *db, const uint8_t *sql) {
    handle all = NULL, err = NULL;
    failed(db, duck.parse_sql(db->conn, (const char *)sql, false, &all, &err), &err);
    return all;
}

void blood_duckdb_parsed(handle all) { duck.statement_iterator_destroy(&all); }

// NULL with errcode zero means there are no more.
struct blood_duckdb_stmt *blood_duckdb_next(struct blood_duckdb *db, handle all) {
    handle sql = NULL, err = NULL;
    db->code = 0;
    if (failed(db, duck.statement_iterator_next(all, &sql, &err), &err) || sql == NULL) return NULL;
    struct blood_duckdb_stmt *s = calloc(1, sizeof *s);
    if (s == NULL) {
        duck.sql_statement_destroy(&sql);
        set_message(db, OUT_OF_MEMORY, "out of memory", 13);
        return NULL;
    }
    s->db = db;
    s->sql = sql;
    return s;
}

// Lets go of the connection, so that another statement can run. DuckDB undoes what is not finished.
static int end(struct blood_duckdb_stmt *s, int state) {
    if (s->result != NULL) duck.result_destroy(&s->result);
    s->state = state;
    return state;
}

static int run(struct blood_duckdb_stmt *s) {
    handle err = NULL;
    if (s->state == NEW) {
        if (failed(s->db, duck.statement_execute(s->db->conn, s->sql, NULL, NULL, 0, &s->result, &err), &err)) return end(s, FAILED);
        s->state = RUNNING;
    }
    for (;;) {
        handle chunk = NULL;
        int status = 0;
        if (failed(s->db, duck.result_step(s->result, &chunk, &status, &err), &err)) return end(s, FAILED);
        if (chunk != NULL) duck.data_chunk_destroy(&chunk);
        if (status == 2) return end(s, DONE);
    }
}

// Returns 1 for a row, 0 at the end and -1 for a failure.
int32_t blood_duckdb_step(struct blood_duckdb_stmt *s) {
    if (s->state == NEW || s->state == RUNNING) run(s);
    return s->state == DONE ? 0 : s->state == FAILED ? -1 : 1;
}

void blood_duckdb_finalize(struct blood_duckdb_stmt *s) {
    end(s, DONE);
    duck.sql_statement_destroy(&s->sql);
    free(s);
}
