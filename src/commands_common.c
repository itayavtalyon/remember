#include "commands_common.h"

#include "diag.h"
#include "exit_codes.h"
#include "normalize.h"
#include "store.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "test_alloc.h" // IWYU pragma: keep

/* Radix for all decimal integer parsing. */
enum { DECIMAL_BASE = 10 };

/* Seconds in each TTL unit (m/h/d/w). Enumerators are int; they promote without
   loss where the TTL/overflow math below is unsigned long long or long long. */
enum {
    SECS_PER_MIN = 60,
    SECS_PER_HOUR = 3600,
    SECS_PER_DAY = 86400,
    SECS_PER_WEEK = 604800,
};

/* Time-of-day bounds and struct tm base offsets. */
enum {
    HOUR_MAX = 23,
    MINUTE_MAX = 59,
    SECOND_MAX = 59,
    MS_MAX = 999,
    YEAR_MAX = 9999,
    TM_YEAR_BASE = 1900,
    MONTH_MAX = 12,
    MONTH_FEB = 2,
    DAY_MAX_LONG = 31,
    DAY_MAX_SHORT = 30,
    DAY_MAX_LEAP = 29,
    DAY_MAX_FEB = 28,
};

/* Howard Hinnant civil<->days algorithm constants (see days_from_civil). */
enum {
    DAYS_PER_ERA = 146097,     /* days in a 400-year Gregorian era */
    DAYS_CIVIL_EPOCH = 719468, /* days from 0000-03-01 to 1970-01-01 */
    YEARS_PER_ERA = 400,
    YEARS_PER_CENTURY = 100,
    YEARS_PER_LEAP = 4,
    DAYS_PER_COMMON_YEAR = 365,
    DOY_NUMERATOR_MUL = 153, /* month->day-of-year: (153*mp + 2)/5 */
    DOY_DENOMINATOR = 5,
    MONTH_JANFEB_OFFSET = 9, /* month-index shift for Jan/Feb */
};

/* Canonical UTC stamp layout: "YYYY-MM-DDTHH:MM:SS.mmmZ" (24 chars + NUL).
 *_OFF_* are field byte offsets; *_SEP_* are the separator byte offsets. */
enum {
    ISO_LEN = 24,
    ISO_BUFSIZE = 25,       /* includes NUL; minimum outlen for a canonical stamp */
    ISO_DATE_LEN = 10,      /* "YYYY-MM-DD" prefix */
    ISO_SECONDS_LEN = 19,   /* "YYYY-MM-DDTHH:MM:SS" */
    ISO_MINZ_LEN = 20,      /* seconds precision + 'Z' */
    ISO_FRACZ_MIN_LEN = 22, /* seconds + '.' + >=1 frac digit + 'Z' */
    ISO_OFF_MONTH = 5,
    ISO_SEP_MONTH_DAY = 7,
    ISO_OFF_DAY = 8,
    ISO_SEP_DATE_TIME = 10,
    ISO_OFF_HOUR = 11,
    ISO_SEP_HOUR_MIN = 13,
    ISO_OFF_MIN = 14,
    ISO_SEP_MIN_SEC = 16,
    ISO_OFF_SEC = 17,
    ISO_OFF_DOT = 19,
    ISO_OFF_FRAC = 20,
    ISO_OFF_Z = 23,
};

int parse_entry_id(const char *raw, long long *out_id)
{
    char *end = NULL;
    long long id = 0;

    if (raw == NULL || out_id == NULL) {
        return -1;
    }
    errno = 0;
    id = strtoll(raw, &end, DECIMAL_BASE);
    if (end == raw || (end != NULL && *end != '\0') || errno == ERANGE || id < 1) {
        return -1;
    }
    *out_id = id;
    return 0;
}

/* Digits only. A sign or a space is not a local id (JE-3.4). */
static int all_digits(const char *raw)
{
    const unsigned char *p = (const unsigned char *)raw;

    if (raw == NULL || *p == '\0') {
        return 0;
    }
    for (; *p != '\0'; p++) {
        if (*p < '0' || *p > '9') {
            return 0;
        }
    }
    return 1;
}

int classify_memory_positional(const char *raw, long long *out_id)
{
    if (store_sync_id_is_canonical(raw) != 0) {
        return 1;
    }
    if (all_digits(raw) && parse_entry_id(raw, out_id) == 0) {
        return 0;
    }
    return -1;
}

/* COPY-PENDING C-01. The plain line joins these two sentences. */
static const char k_locator_fix[] = "Use a number from 'remember list', a UUID, or --key KEY.";

void err_not_a_memory_id(const char *value)
{
    int wrote = 0;
    char *buf = NULL;

    wrote = snprintf(NULL, 0, "\"%s\" isn't a memory id.", value);
    if (wrote < 0) {
        err_msg(DIAG_INTERNAL, "internal error");
        return;
    }
    buf = (char *)malloc((size_t)wrote + 1U);
    if (buf == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return;
    }
    if (snprintf(buf, (size_t)wrote + 1U, "\"%s\" isn't a memory id.", value) != wrote) {
        err_msg(DIAG_INTERNAL, "internal error");
        free(buf);
        return;
    }
    (void)diag_error_split(DIAG_INVALID_ARGUMENT,
                           (DiagSplit){.message = buf, .fix = k_locator_fix});
    free(buf);
}

static const char *norm_body_message(NormStatus st)
{
    switch (st) {
    case NORM_OK:
        return "ok";
    case NORM_ERR_EMPTY:
        return "empty body after trim";
    case NORM_ERR_TOO_LONG:
        return "body exceeds 64 KiB";
    case NORM_ERR_INVALID_UTF8:
        return "invalid UTF-8 in body";
    case NORM_ERR_OOM:
        return "out of memory";
    case NORM_ERR_INVALID_CHAR:
    case NORM_ERR_INTERNAL:
    default:
        return "invalid body";
    }
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h); used by tests */
const char *norm_token_message(NormStatus st, const char *kind)
{
    int is_key = (kind != NULL && strcmp(kind, "key") == 0);

    switch (st) {
    case NORM_OK:
        return "ok";
    case NORM_ERR_EMPTY:
        return is_key ? "empty key" : "empty tag";
    case NORM_ERR_TOO_LONG:
        return is_key ? "key exceeds 64 bytes" : "tag exceeds 64 bytes";
    case NORM_ERR_INVALID_UTF8:
        return is_key ? "invalid UTF-8 in key" : "invalid UTF-8 in tag";
    case NORM_ERR_INVALID_CHAR:
        return is_key ? "invalid key" : "invalid tag";
    case NORM_ERR_OOM:
        return "out of memory";
    case NORM_ERR_INTERNAL:
    default:
        return is_key ? "invalid key" : "invalid tag";
    }
}

void err_msg(DiagCode code, const char *msg)
{
    (void)diag_error(code, msg);
}

#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wallocator-wrappers"
#endif
/* Measure, then write. The measure pass uses a copy: a va_list can be
   consumed only once. NULL when vsnprintf or malloc fails. */
static char *fmt_valloc(const char *fmt, va_list vargs) REMEMBER_PRINTF(1, 0);
static char *fmt_valloc(const char *fmt, va_list vargs)
{
    /* NOLINTNEXTLINE(cppcoreguidelines-init-variables) */
    va_list measure;
    int wrote = 0;
    char *buf = NULL;

    va_copy(measure, vargs);
    /* NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized) -- array va_list mismatch */
    wrote = vsnprintf(NULL, 0, fmt, measure);
    va_end(measure);
    if (wrote < 0) {
        return NULL;
    }
    buf = (char *)malloc((size_t)wrote + 1U);
    if (buf == NULL) {
        return NULL;
    }
    /* NOLINTNEXTLINE(clang-analyzer-valist.Uninitialized) -- array va_list mismatch */
    if (vsnprintf(buf, (size_t)wrote + 1U, fmt, vargs) != wrote) {
        free(buf);
        return NULL;
    }
    return buf;
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h) */
char *fmt_alloc(const char *fmt, ...)
{
    /* NOLINTNEXTLINE(cppcoreguidelines-init-variables) */
    va_list vargs;
    char *buf = NULL;

    va_start(vargs, fmt);
    buf = fmt_valloc(fmt, vargs);
    va_end(vargs);
    return buf;
}
#ifdef __clang__
#pragma clang diagnostic pop
#endif

void err_fmt(DiagCode code, const char *fmt, ...)
{
    /* NOLINTNEXTLINE(cppcoreguidelines-init-variables) */
    va_list vargs;
    char *buf = NULL;

    va_start(vargs, fmt);
    buf = fmt_valloc(fmt, vargs);
    va_end(vargs);
    if (buf == NULL) {
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return;
    }
    err_msg(code, buf);
    free(buf);
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h); used by tests */
DiagCode code_for_store_status(StoreStatus st)
{
    switch (st) {
    case STORE_OK:
        return DIAG_INTERNAL;
    case STORE_ERR_NOT_FOUND:
        return DIAG_NOT_FOUND;
    case STORE_ERR_SQLITE:
        return DIAG_DATABASE;
    case STORE_ERR_OOM:
        return DIAG_OUT_OF_MEMORY;
    case STORE_ERR_INTERNAL:
        return DIAG_INTERNAL;
    case STORE_ERR_CONFLICT:
        return DIAG_BODY_CONFLICT;
    case STORE_ERR_EXPIRED:
    case STORE_ERR_NOT_EXPIRED:
    case STORE_ERR_DELETED:
    case STORE_ERR_NOT_DELETED:
        return DIAG_WRONG_BIN;
    case STORE_ERR_NOT_SINGLE_DEVICE:
        return DIAG_NOT_SINGLE_DEVICE;
    case STORE_ERR_SELF_LINK:
        return DIAG_SELF_LINK;
    case STORE_ERR_CYCLE:
        return DIAG_CYCLE;
    case STORE_ERR_SOURCE_TOO_OLD:
        return DIAG_SOURCE_TOO_OLD;
    case STORE_ERR_SOURCE_TOO_NEW:
        return DIAG_NEWER_DATABASE;
    case STORE_ERR_UNIQUE_TAKEN:
        return DIAG_UNIQUE_TAKEN;
    case STORE_ERR_STALE:
        return DIAG_STALE;
    case STORE_ERR_BAD_VV:
        return DIAG_USAGE;
    case STORE_ERR_AUTHOR_UNCLEAR:
        return DIAG_INVALID_ARGUMENT;
    case STORE_ERR_SCHEMA_TOO_NEW:
        return DIAG_SCHEMA_TOO_NEW;
    default:
        return DIAG_INTERNAL;
    }
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h); used by tests */
DiagCode code_for_store_class(StoreErrorClass error_class)
{
    switch (error_class) {
    case STORE_ERROR_BUSY:
        return DIAG_BUSY;
    case STORE_ERROR_READ_ONLY:
        return DIAG_READ_ONLY;
    case STORE_ERROR_DISK_FULL:
        return DIAG_DISK_FULL;
    case STORE_ERROR_CANNOT_OPEN:
        return DIAG_CANNOT_OPEN;
    case STORE_ERROR_NOT_A_DATABASE:
        return DIAG_NOT_A_DATABASE;
    case STORE_ERROR_CORRUPT:
        return DIAG_CORRUPT;
    case STORE_ERROR_IO_ERROR:
        return DIAG_IO_ERROR;
    case STORE_ERROR_DATABASE:
        return DIAG_DATABASE;
    case STORE_ERROR_NONE:
    default:
        return DIAG_INTERNAL;
    }
}

void err_store_sqlite(const StoreError *detail, const char *path)
{
    if (detail == NULL || detail->error_class == STORE_ERROR_NONE) {
        err_msg(DIAG_INTERNAL, "internal error");
        return;
    }
    (void)diag_error_sqlite(code_for_store_class(detail->error_class), detail, path);
}

/* The approved fix of each wrong-bin status (C-01, C-42): the code is one, wrong_bin, and this says
   which bin the command wanted. */
static const char *wrong_bin_fix(StoreStatus st)
{
    if (st == STORE_ERR_EXPIRED) {
        return "Add --expired to use it.";
    }
    if (st == STORE_ERR_NOT_EXPIRED) {
        return "Run the command without --expired.";
    }
    if (st == STORE_ERR_DELETED) {
        return "Add --trash to use it.";
    }
    return "Run 'remember delete' on it first.";
}

void err_store(const Store *s, StoreStatus st)
{
    if (code_for_store_status(st) == DIAG_WRONG_BIN) {
        (void)diag_error_json_fix(DIAG_WRONG_BIN, store_status_message(st), wrong_bin_fix(st));
        return;
    }
    if (st == STORE_ERR_SQLITE && s != NULL) {
        const StoreError *detail = store_last_error(s);

        if (detail != NULL && detail->error_class != STORE_ERROR_NONE) {
            err_store_sqlite(detail, store_path(s));
            return;
        }
    }
    err_msg(code_for_store_status(st), store_status_message(st));
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h); used by tests */
DiagCode code_for_norm(NormStatus st)
{
    if (st == NORM_ERR_OOM) {
        return DIAG_OUT_OF_MEMORY;
    }
    return DIAG_USAGE;
}

void err_norm(NormStatus st, const char *kind)
{
    err_msg(code_for_norm(st), norm_token_message(st, kind));
}

DiagCode code_for_cmd_text(const char *msg)
{
    if (msg != NULL && strcmp(msg, "out of memory") == 0) {
        return DIAG_OUT_OF_MEMORY;
    }
    if (msg != NULL && (strcmp(msg, "internal error") == 0 ||
                        strcmp(msg, "failed to read body from stdin") == 0)) {
        return DIAG_INTERNAL;
    }
    return DIAG_USAGE;
}

static bool store_text_has_prefix(const char *msg, const char *prefix)
{
    return strncmp(msg, prefix, strlen(prefix)) == 0;
}

DiagCode code_for_store_text(const char *msg)
{
    if (msg == NULL || msg[0] == '\0') {
        return DIAG_INTERNAL;
    }
    if (strcmp(msg, "out of memory") == 0) {
        return DIAG_OUT_OF_MEMORY;
    }
    if (strcmp(msg, "database is newer than this remember") == 0) {
        return DIAG_NEWER_DATABASE;
    }
    if (strcmp(msg, "unsupported database version") == 0) {
        return DIAG_UNSUPPORTED_DATABASE;
    }
    if (strcmp(msg, "migration left a dangling reference") == 0 ||
        strcmp(msg, "migration failed the integrity check") == 0) {
        return DIAG_CORRUPT;
    }
    if (strcmp(msg, "database path component is not a directory") == 0 ||
        strcmp(msg, "cannot create the device id folder") == 0 ||
        strcmp(msg, "cannot create user.db") == 0 || strcmp(msg, "cannot read default-db") == 0 ||
        store_text_has_prefix(msg, "cannot create database directory")) {
        return DIAG_CANNOT_OPEN;
    }
    if (strcmp(msg, "invalid database path") == 0 ||
        strcmp(msg, "database path is too long") == 0 || strcmp(msg, "empty database path") == 0 ||
        strcmp(msg, "HOME is not set; pass --db PATH") == 0 ||
        strcmp(msg, "HOME is not set") == 0 ||
        strcmp(msg, "database path must be a regular file (not :memory: or file: URI)") == 0) {
        return DIAG_USAGE;
    }
    if (strcmp(msg, "internal error") == 0 ||
        strcmp(msg, "internal error: path buffer missing") == 0 ||
        strcmp(msg, "cannot write device_id sidecar") == 0 ||
        strcmp(msg, "invalid device_id sidecar") == 0 ||
        strcmp(msg, "cannot mint device_id") == 0 || strcmp(msg, "cannot mint sync_id") == 0) {
        return DIAG_INTERNAL;
    }
    if (strcmp(msg, "cannot rebuild search index") == 0 || store_text_has_prefix(msg, "sqlite:") ||
        store_text_has_prefix(msg, "cannot read user_version") ||
        store_text_has_prefix(msg, "cannot open database")) {
        return DIAG_DATABASE;
    }
    return DIAG_INTERNAL;
}

const char *action_name(StoreAddAction a)
{
    switch (a) {
    case STORE_ADD_CREATED:
        return "created";
    case STORE_ADD_MERGED:
        return "merged";
    case STORE_ADD_UPDATED:
        return "updated";
    default:
        return "created";
    }
}

int push_cstr_ptr(const char ***arr, size_t *n, size_t *cap, const char *t)
{
    if (*n == *cap) {
        size_t ncap = (*cap == 0U) ? 4U : (*cap * 2U);
        const char **grown = (const char **)realloc((void *)*arr, ncap * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        *arr = grown;
        *cap = ncap;
    }
    (*arr)[*n] = t;
    (*n)++;
    return 0;
}

TakeValue take_value(int *i, int rest_argc, const char **rest_argv, const char *missing_msg)
{
    if (*i + 1 >= rest_argc) {
        return (TakeValue){.rc = -1, .value = NULL, .err = missing_msg};
    }
    *i += 1;
    return (TakeValue){.rc = 0, .value = rest_argv[*i], .err = NULL};
}

/* ISO C11: avoid strdup (POSIX; hidden under -std=c11 without feature macros). */
static char *dup_cstr(const char *s)
{
    size_t n = 0;
    char *p = NULL;

    if (s == NULL) {
        return NULL;
    }
    n = strlen(s);
    p = (char *)malloc(n + 1U);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, s, n + 1U);
    return p;
}

int normalize_tags(const char *const *tag_raw, size_t ntag_raw, char ***out_tags, size_t *out_ntags,
                   const char **err)
{
    size_t t = 0;
    char **tags = NULL;

    *out_tags = NULL;
    *out_ntags = 0U;
    *err = NULL;
    if (ntag_raw == 0U) {
        return 0;
    }

    tags = (char **)calloc(ntag_raw, sizeof(*tags));
    if (tags == NULL) {
        *err = "out of memory";
        return -1;
    }
    for (t = 0; t < ntag_raw; t++) {
        char buf[REMEMBER_TOKEN_MAX + 1];
        NormStatus ns = normalize_tag(tag_raw[t], buf, sizeof(buf));
        if (ns != NORM_OK) {
            size_t j = 0;
            for (j = 0; j < t; j++) {
                free(tags[j]);
            }
            free((void *)tags);
            *err = norm_token_message(ns, "tag");
            return -1;
        }
        tags[t] = dup_cstr(buf);
        if (tags[t] == NULL) {
            size_t j = 0;
            for (j = 0; j < t; j++) {
                free(tags[j]);
            }
            free((void *)tags);
            *err = "out of memory";
            return -1;
        }
    }
    *out_tags = tags;
    *out_ntags = ntag_raw;
    return 0;
}

void free_tag_list(char **tags, size_t ntags)
{
    size_t t = 0;
    if (tags == NULL) {
        return;
    }
    for (t = 0; t < ntags; t++) {
        free(tags[t]);
    }
    free((void *)tags);
}

int cmd_bin_take_flag(const char *arg, CmdBinOpts *opts)
{
    if (arg == NULL || opts == NULL) {
        return 0;
    }
    if (strcmp(arg, "--trash") == 0) {
        opts->trash = true;
        return 1;
    }
    if (strcmp(arg, "--expired") == 0) {
        opts->expired = true;
        return 1;
    }
    if (strcmp(arg, "--deleted") == 0) {
        opts->deleted = true;
        return 1;
    }
    return 0;
}

int cmd_bin_resolve(const CmdBinOpts *opts, StoreBin *out)
{
    bool want_deleted = false;
    bool want_expired = false;

    if (opts == NULL || out == NULL) {
        err_msg(DIAG_INTERNAL, "internal error");
        return -1;
    }
    if (opts->trash) {
        static const DiagDetailField detail[] = {
            {.name = "flag", .value = "--trash"},
            {.name = "use", .value = "--expired"},
        };

        (void)diag_warning_split_detail(
            DIAG_WARN_FLAG_MEANING_CHANGED,
            (DiagSplit){.message = "--trash now means the Trash (deleted memories).",
                        .fix = "For expired memories, use --expired."},
            detail, sizeof detail / sizeof detail[0]);
    }
    if (opts->deleted) {
        want_deleted = true;
    }
    if (opts->trash) {
        want_deleted = true;
    }
    if (opts->expired) {
        want_expired = true;
    }
    if (want_expired && want_deleted) {
        /* Name --trash when they passed it. --expired with --deleted keeps its sentence. */
        const char *mix = "cannot combine --expired and --deleted";

        if (opts->trash) {
            mix = "cannot combine --expired and --trash";
        }
        err_msg(DIAG_USAGE, mix);
        return -1;
    }
    if (want_deleted) {
        *out = STORE_BIN_DELETED;
    } else if (want_expired) {
        *out = STORE_BIN_EXPIRED;
    } else {
        *out = STORE_BIN_LIVE;
    }
    return 0;
}

void cmd_neighbors_drop_deleted(StoreNeighbor *rows, size_t *n, const char *now)
{
    size_t i = 0;
    size_t w = 0;

    if (rows == NULL || n == NULL || now == NULL) {
        return;
    }
    for (i = 0; i < *n; i++) {
        if (store_bin_of(rows[i].neighbor_deleted_at, rows[i].neighbor_expires_at, now) ==
            STORE_BIN_DELETED) {
            store_neighbor_free(&rows[i]);
            continue;
        }
        if (w != i) {
            rows[w] = rows[i];
            memset(&rows[i], 0, sizeof(rows[i]));
        }
        w++;
    }
    *n = w;
}

int store_status_to_exit(const Store *s, StoreStatus st)
{
    if (st == STORE_ERR_NOT_FOUND) {
        err_store(s, st);
        return REMEMBER_NOT_FOUND;
    }
    if (st == STORE_ERR_EXPIRED || st == STORE_ERR_NOT_EXPIRED || st == STORE_ERR_DELETED ||
        st == STORE_ERR_NOT_DELETED) {
        err_store(s, st);
        return REMEMBER_WRONG_BIN;
    }
    if (st != STORE_OK) {
        err_store(s, st);
        return REMEMBER_ERR;
    }
    return REMEMBER_OK;
}

int exit_wrong_list(StoreStatus st, const char *label)
{
    char *message = NULL;
    char *fix = NULL;
    int rc = REMEMBER_WRONG_BIN;

    if (label == NULL ||
        (st != STORE_ERR_DELETED && st != STORE_ERR_EXPIRED && st != STORE_ERR_NOT_DELETED)) {
        err_msg(DIAG_INTERNAL, "internal error");
        return REMEMBER_ERR;
    }
    if (st == STORE_ERR_NOT_DELETED) {
        /* The C-01 wrong_bin row: purge of a row that is neither deleted nor expired. */
        message = fmt_alloc("\"%s\" isn't deleted, so it can't be purged.", label);
        fix = fmt_alloc("Run 'remember delete %s' first.", label);
    } else if (st == STORE_ERR_DELETED) {
        message = fmt_alloc("\"%s\" is in the Trash.", label);
    } else {
        message = fmt_alloc("\"%s\" has expired.", label);
    }
    if (message == NULL || (st == STORE_ERR_NOT_DELETED && fix == NULL)) {
        free(message);
        free(fix);
        err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
        return REMEMBER_ERR;
    }
    if (diag_error_split(
            DIAG_WRONG_BIN,
            (DiagSplit){.message = message, .fix = fix != NULL ? fix : wrong_bin_fix(st)}) != 0) {
        rc = REMEMBER_ERR;
    }
    free(message);
    free(fix);
    return rc;
}

int load_body(const char *body_raw, int dash_is_stdin, char **out_body, size_t *out_len,
              const char **err)
{
    char *stdin_body = NULL;
    size_t stdin_len = 0U;
    NormStatus ns = NORM_OK;

    *out_body = NULL;
    *out_len = 0U;
    *err = NULL;

    if (body_raw == NULL) {
        *err = "missing body";
        return -1;
    }
    if (dash_is_stdin != 0 && strcmp(body_raw, "-") == 0) {
        /* Read with a generous hard cap; body_trim_copy enforces the real
           post-trim 64 KiB limit, so stdin and argv reject identically. */
        int rr = util_read_stdin(&stdin_body, &stdin_len, REMEMBER_STDIN_MAX);
        if (rr == -2) {
            *err = "stdin input too large";
            return -1;
        }
        if (rr != 0 || stdin_body == NULL) {
            *err = "failed to read body from stdin";
            return -1;
        }
        ns = body_trim_copy(stdin_body, stdin_len, out_body, out_len);
        free(stdin_body);
    } else {
        ns = body_trim_copy(body_raw, strlen(body_raw), out_body, out_len);
    }
    if (ns != NORM_OK) {
        *err = norm_body_message(ns);
        return -1;
    }
    return 0;
}

static int digit(char c)
{
    return c >= '0' && c <= '9';
}

/* A broken-down civil UTC time. Passed by value so the six int components
   cannot be transposed at a call site. */
typedef struct {
    int year;
    int month;
    int day;
    int hour;
    int min;
    int sec;
} CivilTime;

/* Civil to Unix days (Howard Hinnant). Uses only the date fields of t. */
static long long days_from_civil(CivilTime t)
{
    int era = 0;
    unsigned yoe = 0;
    unsigned doy = 0;
    unsigned doe = 0;
    const int m = t.month;
    const int d = t.day;
    int yy = t.year;

    yy -= (m <= 2) ? 1 : 0;
    era = (yy >= 0 ? yy : (yy - (YEARS_PER_ERA - 1))) / YEARS_PER_ERA;
    yoe = (unsigned)(yy - (era * YEARS_PER_ERA));
    doy = ((((DOY_NUMERATOR_MUL * (unsigned)(m + ((m > 2) ? -3 : MONTH_JANFEB_OFFSET))) + 2U) /
            DOY_DENOMINATOR) +
           ((unsigned)d - 1U));
    doe = (((yoe * DAYS_PER_COMMON_YEAR) + (yoe / 4U)) - (yoe / YEARS_PER_CENTURY)) + doy;
    return (((long long)era * DAYS_PER_ERA) + (long long)doe) - DAYS_CIVIL_EPOCH;
}

static int unix_from_civil(CivilTime t, long long *out)
{
    long long days = 0;
    long long sec = 0;
    const int h = t.hour;
    const int mi = t.min;
    const int se = t.sec;

    days = days_from_civil(t);
    if (days > LLONG_MAX / SECS_PER_DAY || days < LLONG_MIN / SECS_PER_DAY) {
        return -1;
    }
    sec = days * SECS_PER_DAY;
    if (h < 0 || h > HOUR_MAX || mi < 0 || mi > MINUTE_MAX || se < 0 || se > SECOND_MAX) {
        return -1;
    }
    sec += ((long long)h * SECS_PER_HOUR) + ((long long)mi * SECS_PER_MIN) + (long long)se;
    *out = sec;
    return 0;
}

static int format_iso_mmmz(int y, int mo, int d, int h, int mi, int se, int ms, char *out,
                           size_t outlen)
{
    int n = 0;

    if (out == NULL || outlen < ISO_BUFSIZE) {
        return -1;
    }
    if (y < 1 || y > YEAR_MAX) {
        return -1;
    }
    n = snprintf(out, outlen, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ", y, mo, d, h, mi, se, ms);
    if (n != ISO_LEN) {
        return -1;
    }
    return 0;
}

static int parse_n_digits(const char *s, size_t n, int *out)
{
    size_t i = 0;
    int v = 0;

    for (i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = (v * DECIMAL_BASE) + (int)(s[i] - '0');
    }
    *out = v;
    return 0;
}

static int parse_iso_mmmz(const char *s, int *y, int *mo, int *d, int *h, int *mi, int *se, int *ms)
{
    if (s == NULL || strlen(s) != (size_t)ISO_LEN) {
        return -1;
    }
    if (s[4] != '-' || s[ISO_SEP_MONTH_DAY] != '-' || s[ISO_SEP_DATE_TIME] != 'T' ||
        s[ISO_SEP_HOUR_MIN] != ':' || s[ISO_SEP_MIN_SEC] != ':' || s[ISO_OFF_DOT] != '.' ||
        s[ISO_OFF_Z] != 'Z') {
        return -1;
    }
    if (parse_n_digits(s, 4U, y) != 0 || parse_n_digits(s + ISO_OFF_MONTH, 2U, mo) != 0 ||
        parse_n_digits(s + ISO_OFF_DAY, 2U, d) != 0 ||
        parse_n_digits(s + ISO_OFF_HOUR, 2U, h) != 0 ||
        parse_n_digits(s + ISO_OFF_MIN, 2U, mi) != 0 ||
        parse_n_digits(s + ISO_OFF_SEC, 2U, se) != 0 ||
        parse_n_digits(s + ISO_OFF_FRAC, 3U, ms) != 0) {
        return -1;
    }
    return 0;
}

/* A point in time as whole seconds since the Unix epoch plus a millisecond
   remainder. Named so the two convertible components cannot be transposed. */
typedef struct {
    long long unix_sec;
    int ms;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} Instant;

static int unix_to_iso_ms(Instant at, char *out, size_t outlen)
{
    time_t tt = 0;
    struct tm tm;

    if (at.ms < 0 || at.ms > MS_MAX) {
        return -1;
    }
    tt = (time_t)at.unix_sec;
    if ((long long)tt != at.unix_sec) {
        return -1;
    }
    /* gmtime_r: reentrant; gmtime uses a shared static buffer (concurrency-mt-unsafe). */
    if (gmtime_r(&tt, &tm) == NULL) {
        return -1;
    }
    return format_iso_mmmz(tm.tm_year + TM_YEAR_BASE, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour,
                           tm.tm_min, tm.tm_sec, at.ms, out, outlen);
}

static int match_mask(const char *s, const char *mask)
{
    size_t i = 0;

    for (i = 0; mask[i] != '\0'; i++) {
        if (mask[i] == 'd') {
            if (!digit(s[i])) {
                return 0;
            }
        } else if (s[i] != mask[i]) {
            return 0;
        }
    }
    return s[i] == '\0';
}

static int match_mask_n(const char *s, const char *mask, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (mask[i] == '\0') {
            return 0;
        }
        if (mask[i] == 'd') {
            if (!digit(s[i])) {
                return 0;
            }
        } else if (s[i] != mask[i]) {
            return 0;
        }
    }
    return 1;
}

static int parse_ttl_to_expires(const char *token, const char *now, char *out, size_t outlen,
                                const char **err)
{
    const char *p = NULL;
    unsigned long long n = 0ULL;
    unsigned long long mul = 0;
    long long add_sec = 0;
    long long unix_sec = 0;
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int se = 0;
    int ms = 0;

    *err = "invalid --ttl";
    if (token == NULL || now == NULL || out == NULL) {
        return -1;
    }
    p = token;
    if (*p < '1' || *p > '9') {
        return -1;
    }
    while (*p >= '0' && *p <= '9') {
        if (n > (ULLONG_MAX - (unsigned long long)(*p - '0')) / DECIMAL_BASE) {
            *err = "invalid --ttl";
            return -1;
        }
        n = (n * DECIMAL_BASE) + (unsigned long long)(*p - '0');
        p++;
    }
    if (*p == '\0' || p[1] != '\0') {
        return -1;
    }
    switch (*p) {
    case 'm':
        mul = SECS_PER_MIN;
        break;
    case 'h':
        mul = SECS_PER_HOUR;
        break;
    case 'd':
        mul = SECS_PER_DAY;
        break;
    case 'w':
        mul = SECS_PER_WEEK;
        break;
    default:
        return -1;
    }
    if (n > ULLONG_MAX / mul) {
        return -1;
    }
    n *= mul;
    if (n > (unsigned long long)LLONG_MAX) {
        return -1;
    }
    add_sec = (long long)n;
    if (parse_iso_mmmz(now, &y, &mo, &d, &h, &mi, &se, &ms) != 0) {
        *err = "internal error";
        return -1;
    }
    if (unix_from_civil(
            (CivilTime){.year = y, .month = mo, .day = d, .hour = h, .min = mi, .sec = se},
            &unix_sec) != 0) {
        return -1;
    }
    if (add_sec > 0 && unix_sec > LLONG_MAX - add_sec) {
        return -1;
    }
    unix_sec += add_sec;
    if (unix_to_iso_ms((Instant){.unix_sec = unix_sec, .ms = ms}, out, outlen) != 0) {
        return -1;
    }
    return 0;
}

static int expires_date_only(const char *token, char *out, size_t outlen)
{
    int y = 0;
    int mo = 0;
    int d = 0;
    struct tm t;
    time_t sec = 0;
    struct tm utc;

    if (strlen(token) != (size_t)ISO_DATE_LEN || !match_mask(token, "dddd-dd-dd")) {
        return -1;
    }
    if (parse_n_digits(token, 4U, &y) != 0 || parse_n_digits(token + ISO_OFF_MONTH, 2U, &mo) != 0 ||
        parse_n_digits(token + ISO_OFF_DAY, 2U, &d) != 0) {
        return -1;
    }
    memset(&t, 0, sizeof(t));
    t.tm_year = y - TM_YEAR_BASE;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = HOUR_MAX;
    t.tm_min = MINUTE_MAX;
    t.tm_sec = SECOND_MAX;
    t.tm_isdst = -1;
    sec = mktime(&t);
    if (sec == (time_t)-1) {
        return -1;
    }
    /* gmtime_r: reentrant; gmtime uses a shared static buffer (concurrency-mt-unsafe). */
    if (gmtime_r(&sec, &utc) == NULL) {
        return -1;
    }
    return format_iso_mmmz(utc.tm_year + TM_YEAR_BASE, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                           utc.tm_min, utc.tm_sec, MS_MAX, out, outlen);
}

static int expires_utc_z(const char *token, char *out, size_t outlen)
{
    size_t n = strlen(token);
    char canon[ISO_BUFSIZE];
    int y = 0;
    int mo = 0;
    int d = 0;
    int h = 0;
    int mi = 0;
    int se = 0;
    int ms = 0;

    if (n < (size_t)ISO_MINZ_LEN || token[n - 1U] != 'Z') {
        return -1;
    }
    if (!match_mask_n(token, "dddd-dd-ddTdd:dd:dd", (size_t)ISO_SECONDS_LEN)) {
        return -1;
    }
    if (n == (size_t)ISO_MINZ_LEN && token[ISO_OFF_DOT] == 'Z') {
        memcpy(canon, token, (size_t)ISO_SECONDS_LEN);
        memcpy(canon + ISO_OFF_DOT, ".000Z", sizeof(".000Z"));
    } else if (n >= (size_t)ISO_FRACZ_MIN_LEN && token[ISO_OFF_DOT] == '.') {
        size_t i = 0;
        size_t frac_n = n - (size_t)(ISO_OFF_FRAC + 1); /* frac digits; n>=22 => frac_n>=1 */
        for (i = (size_t)ISO_OFF_FRAC; i < n - 1U; i++) {
            if (!digit(token[i])) {
                return -1;
            }
        }
        memcpy(canon, token, (size_t)ISO_OFF_FRAC); /* through the dot */
        if (frac_n >= 3U) {
            memcpy(canon + ISO_OFF_FRAC, token + ISO_OFF_FRAC, 3U);
        } else {
            memcpy(canon + ISO_OFF_FRAC, token + ISO_OFF_FRAC, frac_n);
            memset(canon + (size_t)ISO_OFF_FRAC + frac_n, '0', 3U - frac_n);
        }
        canon[ISO_OFF_Z] = 'Z';
        canon[ISO_LEN] = '\0';
    } else {
        return -1;
    }
    if (parse_iso_mmmz(canon, &y, &mo, &d, &h, &mi, &se, &ms) != 0) {
        return -1;
    }
    if (outlen < (size_t)ISO_BUFSIZE) {
        return -1;
    }
    memcpy(out, canon, (size_t)ISO_BUFSIZE);
    return 0;
}

static int parse_expires_to_iso(const char *token, char *out, size_t outlen, const char **err)
{
    *err = "invalid --expires";
    if (token == NULL || out == NULL) {
        return -1;
    }
    if (strlen(token) == (size_t)ISO_DATE_LEN) {
        if (expires_date_only(token, out, outlen) != 0) {
            return -1;
        }
        return 0;
    }
    if (expires_utc_z(token, out, outlen) != 0) {
        return -1;
    }
    return 0;
}

static int is_leap_year(int year)
{
    if (year % YEARS_PER_ERA == 0) {
        return 1;
    }
    if (year % YEARS_PER_CENTURY == 0) {
        return 0;
    }
    return (year % YEARS_PER_LEAP == 0) ? 1 : 0;
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h) */
int days_in_month(int year, int month)
{
    static const int k_days[MONTH_MAX + 1] = {0,
                                              DAY_MAX_LONG,
                                              DAY_MAX_FEB,
                                              DAY_MAX_LONG,
                                              DAY_MAX_SHORT,
                                              DAY_MAX_LONG,
                                              DAY_MAX_SHORT,
                                              DAY_MAX_LONG,
                                              DAY_MAX_LONG,
                                              DAY_MAX_SHORT,
                                              DAY_MAX_LONG,
                                              DAY_MAX_SHORT,
                                              DAY_MAX_LONG};
    if (month < 1 || month > MONTH_MAX) {
        return 0;
    }
    if (month == MONTH_FEB && is_leap_year(year) != 0) {
        return DAY_MAX_LEAP;
    }
    return k_days[month];
}

/* 0 when the civil fields are a real clock time. Seconds stop at 59. */
static int civil_fields_ok(CivilTime when)
{
    if (when.year < 1 || when.year > YEAR_MAX || when.month < 1 || when.month > MONTH_MAX) {
        return -1;
    }
    if (when.day < 1 || when.day > days_in_month(when.year, when.month)) {
        return -1;
    }
    if (when.hour < 0 || when.hour > HOUR_MAX || when.min < 0 || when.min > MINUTE_MAX ||
        when.sec < 0 || when.sec > SECOND_MAX) {
        return -1;
    }
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (commands_common.h); used by tests */
int parse_filter_ts(const char *in, char out[ISO_TS_BUFSIZE])
{
    char canon[ISO_BUFSIZE];
    int year = 0;
    int month = 0;
    int day = 0;
    int hour = 0;
    int min = 0;
    int sec = 0;
    int ms = 0;

    if (in == NULL || out == NULL) {
        return -1;
    }
    /* E5.2c: whole seconds are the same instant with .000. */
    if (match_mask(in, "dddd-dd-ddTdd:dd:ddZ")) {
        (void)snprintf(canon, sizeof(canon), "%.19s.000Z", in);
        in = canon;
    }
    if (match_mask(in, "dddd-dd-ddTdd:dd:dd.dddZ")) {
        if (parse_iso_mmmz(in, &year, &month, &day, &hour, &min, &sec, &ms) != 0 ||
            civil_fields_ok((CivilTime){
                .year = year, .month = month, .day = day, .hour = hour, .min = min, .sec = sec}) !=
                0) {
            return -1;
        }
        memcpy(out, in, (size_t)ISO_BUFSIZE);
        return 0;
    }
    if (match_mask(in, "dddd-dd-dd")) {
        struct tm local;
        struct tm utc;
        time_t unix_sec = 0;

        /* decision:plan17-date-floor-1900: macOS mktime fails below 1900. */
        if (parse_n_digits(in, 4U, &year) != 0 || year < TM_YEAR_BASE ||
            parse_n_digits(in + ISO_OFF_MONTH, 2U, &month) != 0 ||
            parse_n_digits(in + ISO_OFF_DAY, 2U, &day) != 0 ||
            civil_fields_ok((CivilTime){
                .year = year, .month = month, .day = day, .hour = 0, .min = 0, .sec = 0}) != 0) {
            return -1;
        }
        memset(&local, 0, sizeof(local));
        local.tm_year = year - TM_YEAR_BASE;
        local.tm_mon = month - 1;
        local.tm_mday = day;
        local.tm_isdst = -1;
        local.tm_wday = -1;
        unix_sec = mktime(&local);
        /* (time_t)-1 is also a real instant, and macOS sets no errno on failure.
           A successful mktime always writes tm_wday. */
        if (local.tm_wday < 0 || gmtime_r(&unix_sec, &utc) == NULL) {
            return -1;
        }
        /* A DST gap moves a missing midnight to the day's first instant (01:00 in
           Havana on 2026-03-08); that is the local start. A day the zone skipped
           lands on another date. Refuse that. */
        if (local.tm_year != year - TM_YEAR_BASE || local.tm_mon != month - 1 ||
            local.tm_mday != day) {
            return -1;
        }
        return format_iso_mmmz(utc.tm_year + TM_YEAR_BASE, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour,
                               utc.tm_min, utc.tm_sec, 0, out, ISO_TS_BUFSIZE);
    }
    return -1;
}

ExpiryResult resolve_expiry_flags(ExpiryFlags flags, const char *now, char *out, size_t outlen)
{
    const char *err = NULL;

    if (flags.ttl_raw != NULL && flags.expires_raw != NULL) {
        return (ExpiryResult){
            .rc = -1, .expires = NULL, .err = "cannot combine --ttl and --expires"};
    }
    if (flags.ttl_raw != NULL) {
        if (parse_ttl_to_expires(flags.ttl_raw, now, out, outlen, &err) != 0) {
            return (ExpiryResult){.rc = -1, .expires = NULL, .err = err};
        }
        return (ExpiryResult){.rc = 0, .expires = out, .err = NULL};
    }
    if (flags.expires_raw != NULL) {
        if (parse_expires_to_iso(flags.expires_raw, out, outlen, &err) != 0) {
            return (ExpiryResult){.rc = -1, .expires = NULL, .err = err};
        }
        return (ExpiryResult){.rc = 0, .expires = out, .err = NULL};
    }
    return (ExpiryResult){.rc = 0, .expires = NULL, .err = NULL};
}

bool cmd_is_hooks_flag(const char *arg)
{
    if (strcmp(arg, "--hooks") == 0 || strcmp(arg, "--no-hooks") == 0) {
        return true;
    }
    return false;
}

bool cmd_take_hooks_flag(const char *arg, CmdHooks *hooks)
{
    if (strcmp(arg, "--hooks") == 0) {
        hooks->on = true;
        return true;
    }
    if (strcmp(arg, "--no-hooks") == 0) {
        hooks->off = true;
        return true;
    }
    return false;
}

int cmd_apply_hooks(Store *s, const CmdHooks *hooks)
{
    if (hooks->on && hooks->off) {
        /* A draft for Story Weaver (decision:open-2026-11-18-plan31-hooks-flags-together-copy). */
        err_msg(DIAG_USAGE, "--hooks and --no-hooks can't be used together");
        return -1;
    }
    if (hooks->on) {
        store_set_event_hooks(s, STORE_HOOKS_ON);
    } else if (hooks->off) {
        store_set_event_hooks(s, STORE_HOOKS_OFF);
    }
    return 0;
}

int cmd_take_write_flag(const char *arg, int *i, int rest_argc, const char **rest_argv,
                        CmdActorFlags *out, const char **err)
{
    const char *missing = NULL;
    const char **slot = NULL;
    TakeValue taken;

    if (cmd_take_hooks_flag(arg, &out->hooks)) {
        return 1;
    }
    if (strcmp(arg, "--as") == 0) {
        missing = "missing value for --as";
        slot = &out->kind;
    } else if (strcmp(arg, "--actor") == 0) {
        missing = "missing value for --actor";
        slot = &out->id;
    } else {
        return 0;
    }
    taken = take_value(i, rest_argc, rest_argv, missing);
    if (taken.rc != 0) {
        *err = taken.err;
        return -1;
    }
    *slot = taken.value;
    return 1;
}

int cmd_actor_json(const CmdActorFlags *flags, char out[ACTOR_JSON_CAP])
{
    ActorStatus st =
        actor_from_cli((Actor){.kind = flags->kind, .id = flags->id}, out, (size_t)ACTOR_JSON_CAP);

    if (st == ACTOR_OK) {
        return 0;
    }
    if (st == ACTOR_HOOK) {
        /* C-42-style draft for copy (decision:plan21-hook-actor-draft). */
        (void)diag_error_split(
            DIAG_INVALID_ARGUMENT,
            (DiagSplit){.message = "--as and --actor can't be used inside a hook.",
                        .fix = "Remove --as and --actor. remember stamps hook writes itself."});
        return -1;
    }
    if (st == ACTOR_BAD_ID) {
        err_msg(DIAG_USAGE, "invalid --actor (1 to 64 of A-Za-z0-9_./:-)");
        return -1;
    }
    err_msg(DIAG_USAGE, "invalid --as (use human, agent, tool, or share)");
    return -1;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) — flag name, then the kind token
int cmd_reject_filter_kind(const char *flag, const char *kind)
{
    if (kind == NULL || actor_kind_is_stored(kind)) {
        return 0;
    }
    err_fmt(DIAG_USAGE, "invalid %s (use human, agent, tool, share, or import)", flag);
    return -1;
}

/* Opaque cursors (plan 21 list, plan 20 settings). Alphabet offsets and the
   6-bit shifts are the base64url layout. */
enum { B64_DECODE_MAX = 65536 };

// NOLINTBEGIN(hicpp-signed-bitwise,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
static int b64_digit(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 26;
    }
    if (c >= '0' && c <= '9') {
        return (int)(c - '0') + 52;
    }
    if (c == '-') {
        return 62;
    }
    if (c == '_') {
        return 63;
    }
    return -1;
}

char *base64url_encode(const unsigned char *raw, size_t len)
{
    static const char k_alpha[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    char *out = (char *)malloc((4U * ((len + 2U) / 3U)) + 1U);
    size_t i = 0U;
    size_t j = 0U;

    if (out == NULL) {
        return NULL;
    }
    for (i = 0U; i < len; i += 3U) {
        size_t left = len - i;
        unsigned n = (unsigned)raw[i] << 16;

        if (left > 1U) {
            n |= (unsigned)raw[i + 1U] << 8;
        }
        if (left > 2U) {
            n |= (unsigned)raw[i + 2U];
        }
        out[j++] = k_alpha[(n >> 18) & 63U];
        out[j++] = k_alpha[(n >> 12) & 63U];
        if (left > 1U) {
            out[j++] = k_alpha[(n >> 6) & 63U];
        }
        if (left > 2U) {
            out[j++] = k_alpha[n & 63U];
        }
    }
    out[j] = '\0';
    return out;
}

/* Rejects any byte outside the alphabet (padding too). A short last group is
   taken as is: a cursor reader re-encodes and accepts only the same bytes, so
   a stray length or non-zero unused bits fail there. */
int base64url_decode(const char *text, unsigned char **out, size_t *out_len)
{
    size_t n = strlen(text);
    size_t i = 0U;
    size_t j = 0U;
    unsigned char *buf = NULL;

    if (n == 0U || ((n / 4U) + 1U) * 3U > (size_t)B64_DECODE_MAX) {
        return -2;
    }
    buf = (unsigned char *)malloc((((n / 4U) + 1U) * 3U) + 1U);
    if (buf == NULL) {
        return -1;
    }
    for (i = 0U; i < n; i += 4U) {
        size_t chars = (n - i < 4U) ? n - i : 4U;
        unsigned value = 0U;
        size_t k = 0U;

        for (k = 0U; k < 4U; k++) {
            int sextet = 0;

            if (k < chars) {
                sextet = b64_digit((unsigned char)text[i + k]);
            }
            if (sextet < 0) {
                free(buf);
                return -2;
            }
            value = (value << 6) | (unsigned)sextet;
        }
        buf[j++] = (unsigned char)((value >> 16) & 0xFFU);
        if (chars > 2U) {
            buf[j++] = (unsigned char)((value >> 8) & 0xFFU);
        }
        if (chars > 3U) {
            buf[j++] = (unsigned char)(value & 0xFFU);
        }
    }
    buf[j] = 0U;
    *out = buf;
    *out_len = j;
    return 0;
}
// NOLINTEND(hicpp-signed-bitwise,cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers)
