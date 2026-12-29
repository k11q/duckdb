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
struct view { const void *data; const uint64_t *validity; const uint32_t *sel; uint64_t count; };

// How DuckDB stores text and blobs: up to 12 bytes right here, longer ones behind the pointer.
union bytes {
    struct { uint32_t len; char data[12]; } here;
    struct { uint32_t len; char prefix[4]; const char *data; } there;
};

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
    F(result_get_result_type, (handle result, int *out, handle *err)) \
    F(result_get_schema, (handle result, handle *out, handle *err)) \
    F(schema_get_count, (handle schema, uint64_t *out, handle *err)) \
    F(schema_get_field, (handle schema, uint64_t ix, text *name, handle *type, handle *err)) \
    F(schema_destroy, (handle *schema)) \
    F(connection_get_factory, (handle conn, handle *out, handle *err)) \
    F(factory_create_type_from_id, (handle factory, int id, const text *names, const handle *values, uint64_t count, handle *out, handle *err)) \
    F(logical_type_get_id, (handle type, int *out, handle *err)) \
    F(logical_type_to_text, (handle type, char *out, uint64_t cap, uint64_t *len, handle *err)) \
    F(logical_type_destroy, (handle *type)) \
    F(data_chunk_create, (handle factory, const handle *types, uint64_t count, handle *out, handle *err)) \
    F(data_chunk_get_size, (handle chunk, uint64_t *out, handle *err)) \
    F(data_chunk_get_vector, (handle chunk, uint64_t ix, handle *out, handle *err)) \
    F(data_chunk_destroy, (handle *chunk)) \
    F(vector_cast, (handle factory, handle from, handle to, int mode, bool *whole, handle *row_err, handle *err)) \
    F(vector_flatten, (handle vector, handle *err)) \
    F(vector_get_view, (handle vector, struct view *out, handle *err))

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
    handle factory;  // of the connection, so that casts use its settings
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
    } else if (!failed(db, duck.connection_create(db->instance, &db->conn, &err), &err)) {
        failed(db, duck.connection_get_factory(db->conn, &db->factory, &err), &err);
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
enum { WAITING, CHUNK, FINISHED, CANCELLED };          // of result_step
enum { ROWS, CHANGES };                                // of result_get_result_type
enum { VARCHAR = 25, BLOB = 26, METADATA_DEFERRED = 2005 };

struct column {
    int type;
    struct view cells;  // of the current chunk, as `union bytes`
};

struct blood_duckdb_stmt {
    struct blood_duckdb *db;
    handle sql;
    handle result;
    int state;
    int gives;  // ROWS, CHANGES or neither; -1 until it is known
    handle schema;
    struct column *columns;
    uint64_t column_count;  // 0 unless it gives rows
    handle chunk;           // the rows as DuckDB gives them
    handle written;         // the same rows as text
    uint64_t row, row_count;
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
    s->gives = -1;
    return s;
}

static void drop_chunk(struct blood_duckdb_stmt *s) {
    if (s->chunk != NULL) duck.data_chunk_destroy(&s->chunk);
    s->row = s->row_count = 0;
}

// Lets go of the connection, so that another statement can run. DuckDB undoes what is not finished.
static void end(struct blood_duckdb_stmt *s, int state) {
    drop_chunk(s);
    if (s->result != NULL) duck.result_destroy(&s->result);
    s->state = state;
}

// Finds out what the statement gives. Some only know once they run, so this can leave it open.
static bool describe(struct blood_duckdb_stmt *s) {
    struct blood_duckdb *db = s->db;
    handle err = NULL, type = NULL;
    int gives = 0;
    int code = duck.result_get_result_type(s->result, &gives, &err);
    if (code == METADATA_DEFERRED) {
        duck.error_info_destroy(&err);
        return true;
    }
    if (failed(db, code, &err)) return false;
    s->gives = gives;
    if (gives != ROWS) return true;

    uint64_t count = 0;
    if (failed(db, duck.result_get_schema(s->result, &s->schema, &err), &err)) return false;
    if (failed(db, duck.schema_get_count(s->schema, &count, &err), &err)) return false;
    s->columns = calloc(count, sizeof *s->columns);
    handle *types = calloc(count, sizeof *types);
    bool good = s->columns != NULL && types != NULL;
    if (!good) set_message(db, OUT_OF_MEMORY, "out of memory", 13);
    good = good && !failed(db, duck.factory_create_type_from_id(db->factory, VARCHAR, NULL, NULL, 0, &type, &err), &err);
    for (uint64_t i = 0; good && i < count; i++) {
        text name;
        handle borrowed = NULL;
        types[i] = type;
        good = !failed(db, duck.schema_get_field(s->schema, i, &name, &borrowed, &err), &err)
            && !failed(db, duck.logical_type_get_id(borrowed, &s->columns[i].type, &err), &err);
    }
    good = good && !failed(db, duck.data_chunk_create(db->factory, types, count, &s->written, &err), &err);
    if (type != NULL) duck.logical_type_destroy(&type);
    free(types);
    s->column_count = good ? count : 0;
    return good;
}

// Lets DuckDB write the whole chunk as text, as its own casts lose nothing. Blobs stay bytes.
static bool write_chunk(struct blood_duckdb_stmt *s) {
    handle err = NULL;
    for (uint64_t i = 0; i < s->column_count; i++) {
        handle cells = NULL, from;
        if (failed(s->db, duck.data_chunk_get_vector(s->chunk, i, &cells, &err), &err)) return false;
        if (s->columns[i].type != BLOB) {
            from = cells;
            if (failed(s->db, duck.data_chunk_get_vector(s->written, i, &cells, &err), &err)) return false;
            if (failed(s->db, duck.vector_cast(s->db->factory, from, cells, 0, NULL, NULL, &err), &err)) return false;
        }
        if (failed(s->db, duck.vector_flatten(cells, &err), &err)) return false;
        if (failed(s->db, duck.vector_get_view(cells, &s->columns[i].cells, &err), &err)) return false;
    }
    return true;
}

// Runs until there is a chunk with rows, or the end.
static void run(struct blood_duckdb_stmt *s) {
    handle err = NULL;
    if (s->state == NEW) {
        if (failed(s->db, duck.statement_execute(s->db->conn, s->sql, NULL, NULL, 0, &s->result, &err), &err)) return end(s, FAILED);
        s->state = RUNNING;
    }
    drop_chunk(s);
    while (s->row_count == 0) {
        int status = WAITING;
        drop_chunk(s);
        if (failed(s->db, duck.result_step(s->result, &s->chunk, &status, &err), &err)) return end(s, FAILED);
        if (status == WAITING) continue;
        if (s->gives == -1 && !describe(s)) return end(s, FAILED);
        if (status == FINISHED) return end(s, DONE);
        if (s->gives != ROWS) continue;
        if (failed(s->db, duck.data_chunk_get_size(s->chunk, &s->row_count, &err), &err) || !write_chunk(s)) return end(s, FAILED);
    }
}

// Returns 1 for a row, 0 at the end and -1 for a failure.
int32_t blood_duckdb_step(struct blood_duckdb_stmt *s) {
    if (s->row + 1 < s->row_count) s->row++;
    else if (s->state == NEW || s->state == RUNNING) run(s);
    return s->state == DONE ? 0 : s->state == FAILED ? -1 : 1;
}

int32_t blood_duckdb_column_count(struct blood_duckdb_stmt *s) { return (int32_t)s->column_count; }
int32_t blood_duckdb_column_type(struct blood_duckdb_stmt *s, int32_t i) { return s->columns[i].type; }

// These return the full length, which can be more than was copied.
size_t blood_duckdb_column_name(struct blood_duckdb_stmt *s, int32_t i, uint8_t *out, size_t cap) {
    text name = {0};
    handle type;
    duck.schema_get_field(s->schema, (uint64_t)i, &name, &type, NULL);
    return copy_out(name.ptr, name.len, out, cap);
}

size_t blood_duckdb_column_type_name(struct blood_duckdb_stmt *s, int32_t i, uint8_t *out, size_t cap) {
    text name;
    handle type = NULL;
    uint64_t len = 0;
    if (duck.schema_get_field(s->schema, (uint64_t)i, &name, &type, NULL) != 0) return 0;
    if (duck.logical_type_to_text(type, NULL, 0, &len, NULL) != 0 || cap == 0) return len;
    // DuckDB also writes a zero byte at the end.
    char *buf = malloc(len + 1);
    if (buf == NULL) return 0;
    if (duck.logical_type_to_text(type, buf, len + 1, &len, NULL) != 0) len = 0;
    copy_out(buf, len, out, cap);
    free(buf);
    return len;
}

// NULL if the value is, or if there is no such column or no row.
static const union bytes *cell(const struct blood_duckdb_stmt *s, int32_t i) {
    if (i < 0 || (uint64_t)i >= s->column_count || s->row >= s->row_count) return NULL;
    const struct view *v = &s->columns[i].cells;
    uint64_t at = v->sel == NULL ? s->row : v->sel[s->row];
    if (v->validity != NULL && !(v->validity[at / 64] >> (at % 64) & 1)) return NULL;
    return (const union bytes *)v->data + at;
}

int32_t blood_duckdb_is_null(struct blood_duckdb_stmt *s, int32_t i) { return cell(s, i) == NULL; }

size_t blood_duckdb_value(struct blood_duckdb_stmt *s, int32_t i, uint8_t *out, size_t cap) {
    const union bytes *b = cell(s, i);
    if (b == NULL) return 0;
    return copy_out(b->here.len <= sizeof b->here.data ? b->here.data : b->there.data, b->here.len, out, cap);
}

void blood_duckdb_finalize(struct blood_duckdb_stmt *s) {
    end(s, DONE);
    if (s->written != NULL) duck.data_chunk_destroy(&s->written);
    if (s->schema != NULL) duck.schema_destroy(&s->schema);
    free(s->columns);
    duck.sql_statement_destroy(&s->sql);
    free(s);
}
