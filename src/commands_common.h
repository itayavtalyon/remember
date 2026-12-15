#ifndef REMEMBER_COMMANDS_COMMON_H
#define REMEMBER_COMMANDS_COMMON_H

/*
 * Shared helpers for command TUs only (cmd_*.c). Not a public API —
 * callers outside the commands layer use commands.h.
 */

#include "diag.h"
#include "normalize.h"
#include "store.h"

#include <stdbool.h>
#include <stddef.h>

/* Stack buffer size for a canonical ISO-8601 UTC timestamp
   ("YYYY-MM-DDTHH:MM:SS.mmmZ", 24 bytes + NUL). Must be >= 25. */
enum { ISO_TS_BUFSIZE = 32 };

/* CMake sets the version; a bare compile (lint, analyzers) gets this one. */
#ifndef REMEMBER_VERSION
#define REMEMBER_VERSION "0.3.0"
#endif

/* After the parameter list, so clang-format 18 keeps a pointer return on one line. */
#ifndef REMEMBER_PRINTF
#ifdef __GNUC__
#define REMEMBER_PRINTF(fmt_at, args_at) __attribute__((format(printf, fmt_at, args_at)))
#else
#define REMEMBER_PRINTF(fmt_at, args_at)
#endif
#endif

void err_msg(DiagCode code, const char *msg);
void err_fmt(DiagCode code, const char *fmt, ...) REMEMBER_PRINTF(2, 3);
/* printf into a new buffer the caller frees. NULL when out of memory. */
char *fmt_alloc(const char *fmt, ...) REMEMBER_PRINTF(1, 2);
/* Days in a Gregorian month; 0 for a month outside 1..12. */
int days_in_month(int year, int month);

/* SQLITE failures (E4.7 class → E4.8 text + E4.9 detail); anything else keeps
   the code_for_store_status code with the legacy store_status_message text. */
void err_store(const Store *s, StoreStatus st);
void err_norm(NormStatus st, const char *kind);

/* usage, except "out of memory" and the internal sentences D9 names. */
DiagCode code_for_cmd_text(const char *msg);

/* store_open / device err buffer. decision:plan16-open-message-codes. */
DiagCode code_for_store_text(const char *msg);

DiagCode code_for_store_status(StoreStatus st);
DiagCode code_for_norm(NormStatus st);

/* Structured failure class → catalog code (NONE is a store bug: internal). */
DiagCode code_for_store_class(StoreErrorClass error_class);

/* Emit one captured SQLite failure (E4.8 text, E4.9 detail with path).
   A NULL or NONE detail is a store bug: internal error. */
void err_store_sqlite(const StoreError *detail, const char *path);

/* Parse a positive entry id token. 0 ok, -1 invalid (does not print). */
int parse_entry_id(const char *raw, long long *out_id);

/* 0: raw is digits and *out_id is that local id. 1: raw is a canonical UUID
   (the memory id). -1: neither. Does not print. */
int classify_memory_positional(const char *raw, long long *out_id);

/* C-01 positional locator (JE-3.4). value is the token the user typed. */
void err_not_a_memory_id(const char *value);

const char *norm_token_message(NormStatus st, const char *kind);

const char *action_name(StoreAddAction a);

/* Growable argv-alias list (tags). Does not own the strings. */
int push_cstr_ptr(const char ***arr, size_t *n, size_t *cap, const char *t);

/* Result of take_value: rc 0 with value set, or rc -1 with err (the missing_msg). */
typedef struct {
    const char *value;
    const char *err;
    int rc;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} TakeValue;

/* Take the next token as an option value; advances *i on success. */
TakeValue take_value(int *i, int rest_argc, const char **rest_argv, const char *missing_msg);

int normalize_tags(const char *const *tag_raw, size_t ntag_raw, char ***out_tags, size_t *out_ntags,
                   const char **err);
void free_tag_list(char **tags, size_t ntags);

/* Map store status to process exit; prints the E4.8 line for SQLITE failures. */
int store_status_to_exit(const Store *s, StoreStatus st);

/* C-01 wrong-list line, or for STORE_ERR_NOT_DELETED the wrong_bin line of a purge of a row that
   is neither deleted nor expired. label is the key, or the id when the row has no key. */
int exit_wrong_list(StoreStatus st, const char *label);

/* Parsed --expired / --deleted / --trash (the Deleted bin). */
typedef struct {
    bool expired;
    bool deleted;
    bool trash;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[5]; /* explicit tail padding (kept -Wpadded-clean) */
} CmdBinOpts;

/* 1 if arg is a bin flag and was recorded; 0 if not a bin flag. */
int cmd_bin_take_flag(const char *arg, CmdBinOpts *opts);

/* --hooks and --no-hooks as typed (H-4.3). Both set is a usage error: cmd_apply_hooks. */
typedef struct {
    bool on;
    bool off;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[6]; /* explicit tail padding (kept -Wpadded-clean) */
} CmdHooks;

/* --as KIND and --actor ID. NULL means the flag was omitted. */
typedef struct {
    const char *kind;
    const char *id;
    CmdHooks hooks;
} CmdActorFlags;

/* --hooks and --no-hooks (H-16.11): every write accepts them (src/events.h says what they do). */
bool cmd_is_hooks_flag(const char *arg);

/* True when arg is --hooks or --no-hooks, which it records in *hooks. */
bool cmd_take_hooks_flag(const char *arg, CmdHooks *hooks);

/* Give the store the mode the flags chose (H-4.3), before the command writes. 0, or -1 after a
   usage error: both flags were typed (decision:2026-11-18-plan31-grill-hooks-flags-together). */
int cmd_apply_hooks(Store *s, const CmdHooks *hooks);

/* 1 if arg was --as, --actor, --hooks, or --no-hooks. 0 if not. -1 on a missing
   value (*err set, not printed). */
int cmd_take_write_flag(const char *arg, int *i, int rest_argc, const char **rest_argv,
                        CmdActorFlags *out, const char **err);

/* Canonical actor JSON for a write. Prints on failure. 0 ok, -1 error. */
int cmd_actor_json(const CmdActorFlags *flags, char out[ACTOR_JSON_CAP]);

/* 0 when kind is NULL or a stored kind (human, agent, tool, share, import). */
int cmd_reject_filter_kind(const char *flag, const char *kind);

/* --trash warns and selects Deleted. --expired with --trash or --deleted is an error. 0 ok. */
int cmd_bin_resolve(const CmdBinOpts *opts, StoreBin *out);

/* Compact *n in place, freeing neighbors whose bin is deleted. */
void cmd_neighbors_drop_deleted(StoreNeighbor *rows, size_t *n, const char *now);

/*
 * Load body from argv token or stdin. Applies body_trim_copy (64 KiB / UTF-8 /
 * empty). On success *out_body is heap-owned. Returns 0 or -1 with *err.
 *
 * dash_is_stdin non-zero: body_raw "-" reads stdin (CLI convention).
 * dash_is_stdin zero: "-" is a literal one-character body (after `--` on add,
 * or `--text=-` on update).
 */
int load_body(const char *body_raw, int dash_is_stdin, char **out_body, size_t *out_len,
              const char **err);

/* The mutually-exclusive --ttl / --expires flag values (either may be NULL). */
typedef struct {
    const char *ttl_raw;
    const char *expires_raw;
} ExpiryFlags;

/* Result of resolve_expiry_flags: rc 0 with expires (NULL if neither flag given,
   else points into the caller's out buffer), or rc -1 with err. */
typedef struct {
    const char *expires;
    const char *err;
    int rc;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} ExpiryResult;

/*
 * Resolve the --ttl / --expires mutex. On rc 0, expires is NULL (neither) or points
 * into out (canonical .mmmZ); out must outlive use of expires. rc -1 sets err.
 */
ExpiryResult resolve_expiry_flags(ExpiryFlags flags, const char *now, char *out, size_t outlen);

/*
 * Filter timestamp (E5.2a–E5.2c). On 0, out holds the canonical
 * YYYY-MM-DDTHH:MM:SS.mmmZ form. On -1, out is unchanged. Does not print.
 * out must hold ISO_TS_BUFSIZE bytes. Date-only is local midnight.
 */
int parse_filter_ts(const char *in, char out[ISO_TS_BUFSIZE]);

/* Unpadded base64url (RFC 4648 section 5). NULL is out of memory. */
char *base64url_encode(const unsigned char *raw, size_t len);

/* 0 decoded (NUL-terminated, caller frees), -1 out of memory, -2 not
   base64url or over 64 KiB. Callers re-encode and compare. */
int base64url_decode(const char *text, unsigned char **out, size_t *out_len);

#endif /* REMEMBER_COMMANDS_COMMON_H */
