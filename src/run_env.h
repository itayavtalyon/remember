#ifndef REMEMBER_RUN_ENV_H
#define REMEMBER_RUN_ENV_H

#include "plugin_manifest.h"
#include "store.h"

#include <stdbool.h>

/*
 * The environment and stdin of one once-run (plan 35, H-5.2, R3.6, R3.10).
 * argv is the manifest command. env is only the REMEMBER_* variables below,
 * the variables that name the data dir and user.db, plus PATH when the process
 * has one, so a command can be found. Neither carries body or tag text: those
 * stay in the event on stdin.
 */

typedef struct {
    const char *hook_name; /* plugin/<name>/<entry> */
    const char *run_id;
    const char *chain_json; /* compact JSON array; NULL is [] */
    const char *cause_hook;
    const char *cause_run_id;
    const char *cause_event_id;
    const char *event; /* memory.created, ... */
    const char *event_id;
    const char *memory_id;
    const char *key; /* NULL when the memory has no key */
    const char *db_path;
    const char *home;          /* HOME; NULL when the command has none */
    const char *xdg_data_home; /* XDG_DATA_HOME; NULL when the data dir is under home */
    const char *user_db;       /* REMEMBER_USER_DB; NULL: not set */
    const char *plugin;
    const char *plugin_version;
    const char *entry; /* action name */
    const char *data_dir;
    const char *payload; /* plan 31 data object */
    const PluginEntry *action;
    Store *store;
    long long depth;
    bool reset_chain; /* plugin rerun: depth 1 and an empty chain */
    char pad_[7];     /* NOLINT(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers) */
} RunEnvIn;

typedef struct {
    char **envp; /* NULL-terminated */
    char *stdin_json;
} RunEnv;

/* 0, or -1. *out is empty on failure. */
int run_env_make(const RunEnvIn *in, RunEnv *out);
void run_env_free(RunEnv *env);

#endif /* REMEMBER_RUN_ENV_H */
