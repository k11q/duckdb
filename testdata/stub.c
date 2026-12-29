// A library that says it is DuckDB, but has none of its other functions. See check.sh.
const char *duckdb_library_version(void);
const char *duckdb_library_version(void) { return VERSION; }
