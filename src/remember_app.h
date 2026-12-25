#ifndef REMEMBER_APP_H
#define REMEMBER_APP_H

#include "appio.h"
#include "cli.h"
#include "diag.h"

#include <stdio.h>

/*
 * Run one remember invocation in-process — the CLI pipeline without process
 * main() (parse -> dispatch -> command -> output). This is the one symbol the
 * native GUI links so it reuses the exact CLI behavior and byte-identical JSON
 * instead of spawning the process.
 *
 * argv follows the CLI convention: argv[0] is the program name (ignored) and the
 * real arguments start at argv[1] — e.g. {"remember", "--db", PATH, "--json",
 * "add", "body"}. Normal output goes to `out`, diagnostics to `err`; both must
 * be non-NULL. Returns the stable exit code (0 ok / 1 usage|error / 2 not found)
 * and restores the default stdout/stderr streams before returning. `out` is
 * flushed before returning: when that flush fails, or `out` has its error flag
 * set, a command that succeeded returns 1 with `failed to write output`. So pass
 * an `out` whose error flag is clear.
 */
int remember_run(int argc, char *const *argv, FILE *out, FILE *err);

/*
 * How a command meets a brain from a newer remember (plan 27b). The one table of
 * the read-or-write class of every command: a read works and warns, a write is
 * refused with schema_too_new. UNLISTED is a command the table forgot; a test
 * fails on it. NO_STORE never opens a brain. rest is the command's own arguments
 * (settings reads its verb).
 */
typedef enum {
    APP_CMD_UNLISTED = 0,
    APP_CMD_NO_STORE,
    APP_CMD_READ,
    APP_CMD_WRITE
} AppCommandClass;

AppCommandClass app_command_class(CliCommand command, int rest_argc, const char *const *rest_argv);

/*
 * Engine-private: run args (already parsed, or built by hand) the way remember_run runs them, and
 * return the same exit code. The caller owns args and has set the thread's EngineEnv
 * (app_set_env). The handle API builds its CliArgs from a request instead of from argv.
 */
int app_run_parsed(const CliArgs *args, FILE *out, FILE *err);

/*
 * Engine-private: the one-line failure envelope of a handle call that never became a command
 * (a bad open, an unknown request type): {format, version, type "<noun_verb>.result", error}
 * and a newline, as diag_error_fix writes the error. fix NULL takes the catalog sentence.
 * Heap, or NULL when out of memory.
 */
char *app_failure_reply(const char *noun_verb, DiagCode code, const char *message, const char *fix);

/*
 * Engine-private: the envelope of a handle call that answers without running a command (the
 * plugin.warm request): {format, version, type "<noun_verb>.result", data, warnings} and a
 * newline. data is the JSON text of the data object. call (may be NULL) names the request's
 * unknown members, one warning each. Heap, or NULL when out of memory.
 */
char *app_data_reply(const char *noun_verb, const char *data, const AppCall *call);

/*
 * Engine-private: open the brain at path without creating it, the way a --no-create command
 * does, and close it. 0 when it opened. 1 when it did not: *failure is then the brain.open.result
 * envelope of the same error the CLI prints (heap; NULL when out of memory).
 */
int app_probe_brain(const char *path, int busy_timeout_ms, char **failure);

/* CLI entrypoint convenience: remember_run against stdout/stderr. */
int remember_main(int argc, char *const *argv);

#endif /* REMEMBER_APP_H */
