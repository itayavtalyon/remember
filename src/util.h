#ifndef REMEMBER_UTIL_H
#define REMEMBER_UTIL_H

#include <stdarg.h>
#include <stddef.h>

/* After the parameter list, so clang-format 18 keeps a pointer return on one line. */
#ifndef REMEMBER_PRINTF
#ifdef __GNUC__
#define REMEMBER_PRINTF(fmt_at, args_at) __attribute__((format(printf, fmt_at, args_at)))
#else
#define REMEMBER_PRINTF(fmt_at, args_at)
#endif
#endif

/*
 * Memory guard only, far above the 64 KiB post-trim body limit. body_trim_copy
 * owns the real size rule so stdin and argv bodies share one enforcer.
 */
#define REMEMBER_STDIN_MAX ((size_t)16U * 1024U * 1024U)

/* The error text for a database path of "-", from --db, REMEMBER_DB or a default-db line.
   Settled by Story Weaver (decision:open-2026-12-19-pr98-db-dash-scope, 2026-12-20): "-" is not
   stdin or stdout for a SQLite file and would create a file named "-". The fix line is in
   diag.c (diag_db_path_dash). */
#define REMEMBER_DB_DASH_ERR "database path cannot be \"-\"."

/* Precedence: --db > REMEMBER_DB > the absolute path in ~/.remember/default-db
 * > ~/.remember/remember.db (specs/DEFAULT-DB.md). Never creates default-db.
 * Rejects "-" (REMEMBER_DB_DASH_ERR), :memory: and file: URIs (silent data-loss via sqlite
 * open flags).
 */
int util_resolve_db_path(const char *cli_db, char *buf, size_t buflen, char *err, size_t errlen);

/* user.db path. Does not create the file.
   REMEMBER_USER_DB when it is set and non-empty, else
   $XDG_DATA_HOME/remember/user.db when XDG_DATA_HOME is set and non-empty,
   else $HOME/.remember/user.db. An empty variable counts as unset.
   Rejects :memory: and file: URIs. */
int util_resolve_user_db_path(char *buf, size_t buflen, char *err, size_t errlen);

/* The data dir (decision:g-01): $XDG_DATA_HOME/remember when XDG_DATA_HOME is set
   and non-empty, else $HOME/.remember. user.db, brains.json and plugins/ live in it.
   REMEMBER_USER_DB moves user.db only. Does not create the folder. */
int util_resolve_data_dir(char *buf, size_t buflen, char *err, size_t errlen);

/* Substring markers only (not a real FS-type probe). Callers warn on stderr. */
int util_path_looks_synced(const char *path);

/* Heap buffer, NUL-terminated. -2 if content exceeds max_len; -1 I/O or OOM. */
int util_read_stdin(char **out, size_t *out_len, size_t max_len);

/*
 * Absolute form of path (D7): a relative path joins the cwd; "." and ".."
 * normalize lexically with no symlink resolution. Applies equally to --db,
 * REMEMBER_DB, and the built-in path. 0 on success, -1 on bad input, getcwd
 * failure, or a short buffer.
 */
int util_absolute_path(const char *path, char *buf, size_t buflen);

/* printf into a new buffer the caller frees. NULL when vsnprintf or malloc fails.
   The one shared measure-then-write helper (engine layer, so every TU can use it). */
char *str_vfmt(const char *fmt, va_list vargs) REMEMBER_PRINTF(1, 0);
char *str_fmt(const char *fmt, ...) REMEMBER_PRINTF(1, 2);

/* ASCII decimal digits only. Rejects empty text, space, any sign, trailing junk, and ERANGE. */
int util_parse_nonneg(const char *raw, unsigned long long *out);

#endif /* REMEMBER_UTIL_H */
