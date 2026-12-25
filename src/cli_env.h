#ifndef REMEMBER_CLI_ENV_H
#define REMEMBER_CLI_ENV_H

#include "remember_env.h"

#include <stddef.h>

/*
 * The CLI's environment (decision:g-01, decision:2026-11-11-default-db-home): the one file that
 * reads HOME, XDG_DATA_HOME and XDG_RUNTIME_DIR. data_dir is $XDG_DATA_HOME/remember when that
 * is set and not empty, else $HOME/.remember; with neither it stays unset. user.db is
 * REMEMBER_USER_DB, else <data_dir>/user.db. plugins_dir is <data_dir>/plugins. REMEMBER_DB and
 * HOME go in the CLI-only fields. An empty variable counts as unset.
 * 0, or -1 with err when a path was too long for its buffer (the env is then usable, and the
 * resolvers say so).
 */
int cli_env_from_process(EngineEnv *out, char *err, size_t errlen);

#endif /* REMEMBER_CLI_ENV_H */
