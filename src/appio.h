#ifndef REMEMBER_APPIO_H
#define REMEMBER_APPIO_H

#include "cli.h"
#include "remember.h"
#include "remember_env.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/*
 * Per-thread output/error streams and environment for the engine pipeline.
 *
 * They default to stdout/stderr; remember_run and remember_call swap them so an in-process caller
 * (the native GUI, a host linking the library) can capture the exact same bytes the CLI would
 * print. Every piece of state below is thread-local, so two handles on two threads run side by
 * side (decision:2026-11-22-plan29-stop-and-ask, THREADS).
 */

/* Current output stream (never NULL — falls back to stdout). */
FILE *app_out(void);

/* Current error stream (never NULL — falls back to stderr). */
FILE *app_err(void);

/* File descriptor of the error stream, or -1. For a child to inherit. */
int app_err_fileno(void);

/* Output/error stream pair. Passed by value so callers name each end and cannot
   transpose the two FILE* arguments. */
typedef struct {
    FILE *out;
    FILE *err;
} AppStreams;

/* Swap the streams. NULL fields restore the stdout/stderr default. */
void app_set_streams(AppStreams streams);

/* The environment this thread's run reads its paths from (util_resolve_*). The caller owns env
   and keeps it alive until it sets NULL. NULL means no environment: every path is unset. */
void app_set_env(const EngineEnv *env);
const EngineEnv *app_env(void);

/*
 * What one remember_call hands the pipeline beside its argv (remember_api.c fills it, the
 * pipeline reads it). Thread-local like the env. NULL: a CLI run, which has none of it.
 */
typedef struct AppCall {
    /* The reply type's <noun>.<verb> when the call is not the verb its CLI command names (a
       plugin.enable request runs a settings set); NULL: the CLI's own. */
    const char *reply_type;
    /* Members the request carried that no CLI option has: each is one unknown_field warning
       (X1-7 B). */
    const char *const *unknown;
    size_t nunknown;
    /* The host's progress callback, called with its context, "commit" and the commits so far
       just before a write transaction commits. A non-zero return rolls the transaction back. */
    remember_progress_fn progress;
    void *progress_ctx;
    uint64_t commits;
    /* The bins a list or a search covers when the request named more than one; bit i is
       StoreBin i. 0: the one bin the argv names. */
    unsigned bin_mask;
    /* Set when progress asked to cancel. */
    bool cancelled;
    /* conflict accept: local and incoming mean the version this device authored and the other
       (X1-12 C), not the stored labels. */
    bool keep_by_authorship;
    char pad_[2]; /* explicit tail padding (kept -Wpadded-clean) */
} AppCall;

void app_set_call(AppCall *call);
AppCall *app_call(void);

/* How this process presents progress, prompts, and color. One struct so the
   two switches cannot be swapped at the call. The next remember_run replaces it. */
typedef struct {
    CliColor color;
    bool quiet;
    bool json;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[2]; /* explicit tail padding (kept -Wpadded-clean) */
} AppPresentation;

/* All of this thread's pipeline state (the streams, the env, the call, the list page, the document
   flag, the presentation). app_state_save moves it here and leaves the thread's defaults;
   app_state_restore frees what ran since and puts it back. A call a host callback makes on the
   thread of a running call runs between the two (remember_api.c), so the running call keeps its
   own. */
typedef struct {
    FILE *out;
    FILE *err;
    const EngineEnv *env;
    AppCall *call;
    char *next_cursor;
    long long progress_last_ms;
    AppPresentation mode;
    bool page_active;
    bool document;
    bool progress_seen;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[5]; /* explicit tail padding (kept -Wpadded-clean) */
} AppSaved;

void app_state_save(AppSaved *saved);
void app_state_restore(const AppSaved *saved);

/* Store the mode and restart the progress clock. */
void app_set_presentation(AppPresentation presentation);

/* never is off. always is on, even when stream is NULL or not a terminal.
   auto is on only for a terminal, when NO_COLOR is unset and TERM is not "dumb".
   An empty NO_COLOR is set. */
bool app_use_color(FILE *stream);

/* One whole progress line on the error stream, plus a newline. Only when that
   stream is a terminal, at most once per 1000 ms, with no spinner. quiet and
   --json write nothing. now_ms is the caller's clock. Never touches stdout. */
void app_progress(const char *line, long long now_ms);

/* Write text on the error stream and a newline: newlines inside text stay, every other control
   byte is masked (output_text_human). 0, or -1 when the write fails. */
int app_err_block(const char *text);

/* Write prompt on the error stream, then read one typed line from in.
   The terminal echoes the typed characters; this does not hide them or write
   them again. Returns 0 and drops the trailing newline, or -1. */
int app_prompt_line(FILE *in, const char *prompt, char *buf, size_t cap);

/*
 * List paging for the JSON envelope. The command sets the slot; remember_run
 * takes it. A set slot with a NULL cursor is the last page (JSON null).
 * An unset slot omits next_cursor and has_more. The cursor string is copied.
 */
void app_clear_list_page(void);
/* A command whose output is a document (settings export), not a message. Under
   --json the buffered bytes are written as they are on success (JSON-STYLE §1.7b). */
void app_mark_document(void);
bool app_take_document(void);
int app_set_list_page(const char *next_cursor);
bool app_take_list_page(char **out_cursor);

#endif /* REMEMBER_APPIO_H */
