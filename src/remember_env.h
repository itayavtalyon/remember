#ifndef REMEMBER_ENV_H
#define REMEMBER_ENV_H

/*
 * The engine's view of its environment (decision:remember-env, decision:library-handle-api).
 * include/remember.h holds the public RememberEnv and its callback types; this header adds
 * what only the engine sees. The engine reads no HOME and no XDG_*: the CLI fills an EngineEnv
 * from the process (cli_env.c), a handle fills one from the caller's RememberEnv
 * (remember_api.c), and every path comes from there.
 */

#include "remember.h"

#include <stdbool.h>
#include <stddef.h>

#ifndef REMEMBER_PATH_MAX
#define REMEMBER_PATH_MAX 4096
#endif

/* A RememberEnv whose strings the engine owns. pub's string members are NULL or point into
   the buffers below, so a filled struct is never copied by value. */
typedef struct EngineEnv {
    RememberEnv pub;
    char data_dir[REMEMBER_PATH_MAX];
    char user_db_path[REMEMBER_PATH_MAX];
    char runtime_dir[REMEMBER_PATH_MAX];
    char plugins_dir[REMEMBER_PATH_MAX];
    /* CLI only (the engine never reads these for a handle): $HOME, which default-db,
       remember.db and the ~ of an event's brain path need (decision:2026-11-11-default-db-home),
       and REMEMBER_DB. NULL when unset. */
    char home[REMEMBER_PATH_MAX];
    char remember_db[REMEMBER_PATH_MAX];
    const char *home_dir;
    const char *remember_db_env;
    /* A path the process env gave was too long for its buffer: the resolvers say so, not
       "HOME is not set". */
    bool too_long;
    /* NOLINTNEXTLINE(readability-magic-numbers,cppcoreguidelines-avoid-magic-numbers) */
    char pad_[7]; /* explicit tail padding (kept -Wpadded-clean) */
} EngineEnv;

/* Empty the struct: every path unset. */
void engine_env_init(EngineEnv *env);

/* Copy src into the named buffer of env and point pub's member at it. false when src does not
   fit. */
typedef enum {
    ENGINE_ENV_DATA_DIR,
    ENGINE_ENV_USER_DB,
    ENGINE_ENV_RUNTIME_DIR,
    ENGINE_ENV_PLUGINS_DIR,
    ENGINE_ENV_HOME,
    ENGINE_ENV_REMEMBER_DB
} EngineEnvField;

bool engine_env_put(EngineEnv *env, EngineEnvField field, const char *src);

/* user.db and plugins/ default to the data dir when the caller gave none. false when a default
   does not fit. */
bool engine_env_fill_defaults(EngineEnv *env);

/* The host's confirm callback, or false: a NULL callback never counts as a confirmation
   (decision:g2-13). */
bool env_confirm(const RememberEnv *env, const char *kind, const char *name, const char *body);

#endif /* REMEMBER_ENV_H */
