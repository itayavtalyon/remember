#ifndef REMEMBER_HARNESS_H
#define REMEMBER_HARNESS_H

#include <stdbool.h>
#include <stddef.h>
#include <string.h>

/* Shared test constants (enum so a header include never warns "unused"). */
enum {
    ERR_BUFSIZE = 256,      /* store_open error-message buffer */
    EXIT_SPAWN_FAIL = 127,  /* child exit / result code when exec or spawn fails */
    PERM_BITS_MASK = 0777,  /* st_mode permission bits (cast to unsigned at bitwise use) */
    DIR_PERMS = 0700,       /* store directory mode */
    DB_FILE_PERMS = 0600,   /* db-file / blocker-file mode */
    ASCII_DEL = 0x7f,       /* DEL control byte (invalid in tokens) */
    UTF8_STRAY_CONT = 0x80, /* lone continuation byte (never a valid lead) */
    UTF8_INVALID_FE = 0xfe, /* never a valid UTF-8 byte */
    UTF8_INVALID_FF = 0xff  /* never a valid UTF-8 byte */
};

/* A SQL query paired with its expected one-line result (assert_query_is). */
typedef struct {
    const char *sql;
    const char *want;
} QueryExpect;

/* Path to the remember binary under test (set from argv in test_main). Write-once
   process-global; no const-init available at startup. */
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables)
extern const char *g_remember_bin;

typedef struct {
    char *out; /* stdout, heap, may be empty string */
    char *err; /* stderr, heap, may be empty string */
    int exit_code;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} CmdResult;

void cmd_result_free(CmdResult *r);

/*
 * Run: remember --db <db_path> <args...>
 * stdin_data: optional body for commands that read stdin (may be NULL).
 * Returns captured exit/stdout/stderr. Always frees prior contents of *r if any
 * is caller's job — this fills a fresh CmdResult.
 */
CmdResult run_remember(const char *db_path, const char *const *args, size_t nargs,
                       const char *stdin_data);

/* Convenience: run with a freshly created temp db path (caller frees db_path). */
char *make_temp_db_path(void);
/* Clears REMEMBER_DB and points HOME and XDG_DATA_HOME at a fresh temp folder; exits 2 when it
   cannot. Every test runner calls it before its first suite, so no suite reaches this
   machine's own brain or home. */
void harness_pin_environment(void);

/* Trim trailing newline(s) in place for comparing single-line stdout. */
void trim_trailing_newlines(char *s);

/* Parse leading integer id from stdout; returns -1 on failure. */
long parse_id_stdout(const char *out);

/* True if s is NULL or only whitespace. */
bool str_is_blank(const char *s);

/*
 * Run `sqlite3 <db> <sql>` and return the first line of stdout (heap; caller
 * frees), or NULL when the statement printed nothing (an UPDATE, no row).
 * A run that cannot do its job fails the calling test at the caller's line:
 * the command does not fit the buffer, the shell cannot start, or sqlite3
 * exits non-zero (not on PATH, an SQL error). Fixture SQL never fails quietly.
 */
/* Where a harness call came from, so a failure names the caller's line. */
typedef struct {
    const char *file;
    long line;
} HarnessSite;

char *harness_sqlite_query_line_at(const char *db_path, const char *sql, HarnessSite site);
#define harness_sqlite_query_line(db_path, sql)                                                    \
    harness_sqlite_query_line_at((db_path), (sql), (HarnessSite){__FILE__, __LINE__})

/*
 * Rewrite a v6 brain this build wrote into the v5 shape, in place, so
 * `import --from-db` (v4 and v5 sources until plan 23) can read it: entries
 * get the v5 columns back (id = local_id, sync_id = id, source = the creating
 * actor's kind), live links keep from_id/to_id/kind/times, the v6-only tables
 * go, and empty E12 tables come back. A file that is not at v6 is left as is.
 * Fails the calling test like harness_sqlite_query_line.
 */
void harness_make_v5_source_at(const char *db_path, HarnessSite site);
#define harness_make_v5_source(db_path)                                                            \
    harness_make_v5_source_at((db_path), (HarnessSite){__FILE__, __LINE__})

/* Write len bytes to path, making each missing folder above it (mode 0700). A fixture that
   cannot be written fails the calling test at the caller's line. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) path, then the bytes
void harness_write_bytes_at(const char *path, const char *bytes, size_t len, HarnessSite site);
#define harness_write_file(path, text)                                                             \
    harness_write_bytes_at((path), (text), strlen(text), (HarnessSite){__FILE__, __LINE__})

/* Remove dir and everything under it (best effort). For mkdtemp folders a test
   made itself, which also hold each brain's <db>.d folder. */
void harness_remove_tree(const char *dir);

/* <db_path><suffix> (heap; caller frees). Never NULL: a NULL argument or an
   allocation failure aborts the test run. */
__attribute__((returns_nonnull)) char *harness_side_path(const char *db_path, const char *suffix);

/* The device id file, <db_path>.d/device_id (heap; caller frees). Never NULL. */
__attribute__((returns_nonnull)) char *harness_sidecar_path(const char *db_path);

/* Copy the file at from to to, replacing to. 0 on success, -1 on any failure.
   In-process, so no path goes through a shell. */
int harness_copy_file(const char *from, const char *to);

/* First line of path without its newline (heap), or NULL when there is none. */
char *harness_read_line(const char *path);

/* The whole file at path (heap, NUL-terminated; *len excludes the NUL), or
   NULL when it cannot be read. */
char *harness_read_file(const char *path, size_t *len);

/* The plugin folder "hooker" of this run's data dir ($XDG_DATA_HOME/remember/plugins/hooker),
   and its plugin.json (heap; caller frees). Never NULL. */
__attribute__((returns_nonnull)) char *harness_hooker_manifest_path(void);

/* One action of a plugin manifest: its events (a JSON array text) and an optional filter
   (FILTER(...) or ""). */
#define ACTION(events, filter)                                                                     \
    "{\"name\":\"go\",\"events\":" events ",\"run\":{\"command\":[\"/bin/echo\"]}" filter "}"
#define FILTER(body) ",\"filter\":{" body "}"
#define ALL_TYPES "[\"memory.*\"]"

/* Install plugin "hooker" with these actions (the JSON between the brackets of "actions"). A
   fixture that cannot be written fails the calling test at the caller's line. */
void harness_install_hooker_at(const char *actions, HarnessSite site);
#define harness_install_hooker(actions)                                                            \
    harness_install_hooker_at((actions), (HarnessSite){__FILE__, __LINE__})

/* Record trust for the installed hooker as `plugin add` would (plan 33): the guard of
   `settings set plugin.hooker.enabled true` passes after it. harness_install_hooker does it; a
   test that writes the manifest itself calls this after. A failure aborts the test run. */
void harness_trust_hooker_at(HarnessSite site);

/* The same for any plugin installed in the data dir: 0, or -1 when it cannot be trusted (no
   plugin.json, or a manifest with an error). A fixture that installs a broken plugin on purpose
   ignores the result. */
int harness_trust_plugin(const char *name);
#define harness_trust_hooker() harness_trust_hooker_at((HarnessSite){__FILE__, __LINE__})

/* Directory containing path (heap; caller frees). */
char *dir_of_path(const char *file_path);

#endif /* REMEMBER_HARNESS_H */
