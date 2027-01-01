#ifndef REMEMBER_DISPATCH_H
#define REMEMBER_DISPATCH_H

#include "store.h"

#include <stdbool.h>
#include <stddef.h> // IWYU pragma: keep
#include <sys/types.h>

/*
 * Delivery (plan 35). The user command preflights and then either calls the
 * host dispatch callback or, in the CLI, double-forks `remember dispatch`.
 * remember_run never forks: a host with a NULL callback leaves the rows.
 */

void dispatch_set_cli(bool enabled);
void dispatch_set_argv0(const char *argv0);

/* One once-process. argv and envp are NULL-terminated. The real starter is
   dispatch_execute; tests replace it. start returns 0. *done is true when the
   process has already finished (the fake, and a start that waited). poll
   returns 1 when finished, 0 when not. */
typedef struct DispatchJob {
    char **argv;
    char **envp;
    char *stdin_text;
    char *cwd;
    char *stderr_path;
    int timeout_ms;
    int exit_code;
    int signal_no;
    bool timed_out;
    bool done;
    char pad_[10]; /* NOLINT(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) */
} DispatchJob;

typedef int (*DispatchStartFn)(DispatchJob *job, int *handle, void *ctx);
typedef int (*DispatchPollFn)(int handle, DispatchJob *job, void *ctx);

void dispatch_set_spawn(DispatchStartFn start, DispatchPollFn poll, void *ctx);
void dispatch_set_clock(long long (*now_fn)(void *ctx),
                        void (*sleep_fn)(void *ctx, long long unix_s), void *ctx);
void dispatch_set_kill(int (*fn)(pid_t pid, int sig));

/* The next drain records this many starts and then returns without writing
   the result, as if the dispatcher were killed. 0 disables. */
void dispatch_set_abandon_after(int n);

/* Force the detached start to fail, so the command warns plugin_dispatch_failed. */
void dispatch_set_detach_fails(bool fail);

/* Pretend the OS cannot say where this binary is, so the detached start uses argv[0] alone. */
void dispatch_set_exe_lookup_fails(bool fail);

size_t dispatch_real_forks(void);
void dispatch_reset_forks(void);

/* Advisory lock <brain>.d/outbox.lock. 0 and *fd is the descriptor to close.
   -1 on I/O, -2 when timeout_ms passes with the lock held. */
int dispatch_lock(const char *brain_path, int timeout_ms, int *fd);
void dispatch_unlock(int fd);

/* The real fork/exec. 0 when the job finished (*job has the result). -1 when
   the process could not start. */
int dispatch_execute(DispatchJob *job);

/* Preflight pending once-actions, then the host callback or a detached
   dispatcher. 0, or -1 when the detached start failed (the warning is printed). */
int dispatch_after_write(Store *store);

/* Drain one brain. `remember dispatch` and the detached child. */
int dispatch_run(Store *store);
/* The last dispatch_run on this thread ended because the brain file was deleted or replaced: the
   open store is no longer the brain at that path, so nothing more may be delivered from it. */
bool dispatch_brain_gone(void);

/* `plugin rerun`. 0, or REMEMBER_ERR when nothing can be rerun. */
int dispatch_rerun(Store *store, const char *name, const char *event_id);

/* `remember dispatch`. */
int cmd_dispatch(Store *store, bool json, int argc, const char **argv);

#ifdef REMEMBER_TEST_HOOKS
/* Test-only: format one UTC stamp into out. A short buffer is emptied. */
void dispatch_test_format_stamp(long long unix_s, char *out, size_t cap);
#endif

#endif /* REMEMBER_DISPATCH_H */
