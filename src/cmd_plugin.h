#ifndef REMEMBER_CMD_PLUGIN_H
#define REMEMBER_CMD_PLUGIN_H

#include "remember.h"

#include <stddef.h>

/* The plugin search path (plan 34). Writes the non-empty directories into out, in order:
   the daemon's plugin dir when it is set (plan 40; NULL here), then plugins_dir.
   Returns how many were written. */
size_t plugin_search_dirs(const char *daemon_dir, const char *plugins_dir, const char **out,
                          size_t cap);

/* Append one JSON line to <brain>.d/hooks.log (mode 0600). Rotates at 5 MB, keeps 3 files,
   and drops lines older than 30 days. 0, or -1. */
int plugin_hooks_log_append(const char *brain_path, const char *line);

/* The host confirm cmd_plugin uses. NULL restores the terminal rule. The pointer is not copied
   for longer than the call: it is read when the command runs. */
void cmd_plugin_set_host(const RememberEnv *env);

/* The install folder. RememberEnv.plugins_dir when that is set, otherwise <data dir>/plugins.
   0 and out is filled. 1 when there is no data dir and no override (out unchanged). -1 on error
   (a message was printed). */
int plugin_resolve_plugins_dir(char *out, size_t cap);

/* -1: ask isatty. 0 or 1: force the --dev terminal check (tests). */
void cmd_plugin_set_terminal(int force);

/* The value last given to cmd_plugin_set_terminal on this thread (-1: ask isatty). */
int cmd_plugin_terminal(void);

/* How many extra times `plugin log --follow` waits for more input before it stops.
   -1 is the real wait on stdin. A test sets 1 so the follow loop runs once more. */
void plugin_log_set_follow_rounds(int rounds);

/* 1: stdin is still open and idle, so follow should keep going. 0: stop.
   ms is the poll budget. */
int plugin_log_stdin_wait(int ms);

/* The host env the command is using, or NULL. */
const RememberEnv *cmd_plugin_host(void);

/* Plan 35 writes the halt file plan 34 reads. 0, or -1. */
int plugin_loop_halt_add(const char *brain, const char *name, const char *event_id);
int plugin_loop_halt_clear_name(const char *brain, const char *name);
int plugin_loop_halt_clear_event(const char *brain, const char *event_id);
void plugin_loop_halt_warn(const char *brain);

/* disabled_reason untrusted in <brain>.d/plugins/<name>/index.json (H-9.5). */
int plugin_index_set_untrusted(const char *brain, const char *name);
/* Set an "untrusted" disabled_reason to null: the trust check passes again. Any other reason
   stays. 0, or -1 when index.json could not be read or written. */
int plugin_index_clear_untrusted(const char *brain, const char *name);

#ifdef REMEMBER_TEST_HOOKS
/* Test-only: the clock read after n more succeed fails (0 = the next one); -1 turns it off. */
void cmd_plugin_test_fail_clock_after(int n);
#endif

#endif /* REMEMBER_CMD_PLUGIN_H */
