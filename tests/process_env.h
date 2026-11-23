#ifndef REMEMBER_TESTS_PROCESS_ENV_H
#define REMEMBER_TESTS_PROCESS_ENV_H

/*
 * The path resolvers of util.h, called the way the CLI calls them: against an EngineEnv read from
 * this process's HOME, XDG_DATA_HOME, REMEMBER_DB and REMEMBER_USER_DB right now. The tests that
 * set those variables and then ask what the CLI would resolve use these.
 */

#include "appio.h"
#include "cli_env.h"
#include "util.h"

#include <stddef.h>

enum { PROCESS_ENV_ERR_CAP = 64 };

static inline int process_resolve_db_path(const char *cli_db, char *buf, size_t buflen, char *err,
                                          size_t errlen)
{
    EngineEnv env;
    char ignored[PROCESS_ENV_ERR_CAP];

    (void)cli_env_from_process(&env, ignored, sizeof(ignored));
    return util_resolve_db_path(&env, cli_db, buf, buflen, err, errlen);
}

static inline int process_resolve_user_db_path(char *buf, size_t buflen, char *err, size_t errlen)
{
    EngineEnv env;
    char ignored[PROCESS_ENV_ERR_CAP];

    (void)cli_env_from_process(&env, ignored, sizeof(ignored));
    return util_resolve_user_db_path(&env, buf, buflen, err, errlen);
}

static inline int process_resolve_data_dir(char *buf, size_t buflen, char *err, size_t errlen)
{
    EngineEnv env;
    char ignored[PROCESS_ENV_ERR_CAP];

    (void)cli_env_from_process(&env, ignored, sizeof(ignored));
    return util_resolve_data_dir(&env, buf, buflen, err, errlen);
}

/* Make this process's environment the one the engine reads on this thread, for a test that calls an
   engine function directly (remember_run and remember_call set their own). env must stay alive
   until process_env_leave. */
static inline void process_env_enter(EngineEnv *env)
{
    char ignored[PROCESS_ENV_ERR_CAP];

    (void)cli_env_from_process(env, ignored, sizeof(ignored));
    app_set_env(env);
}

static inline void process_env_leave(void)
{
    app_set_env(NULL);
}

#endif /* REMEMBER_TESTS_PROCESS_ENV_H */
