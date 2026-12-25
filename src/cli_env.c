#include "cli_env.h"

#include "remember.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

/* Empty counts as unset. Single-threaded CLI; getenv has no portable thread-safe variant in
   C11/POSIX. */
static const char *env_nonempty(const char *name)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) -- called by the CLI before any handle thread exists
    const char *value = getenv(name);

    return value != NULL && value[0] != '\0' ? value : NULL;
}

/* base + leaf into the data dir slot. */
static bool put_joined(EngineEnv *env, EngineEnvField field, const char *base, const char *leaf)
{
    char path[REMEMBER_PATH_MAX];

    if ((size_t)snprintf(path, sizeof(path), "%s%s", base, leaf) >= sizeof(path)) {
        return false;
    }
    return engine_env_put(env, field, path);
}

/* Each variable that is set goes in its slot; one that does not fit sets too_long. */
static void put_optional(EngineEnv *env, EngineEnvField field, const char *value)
{
    if (value != NULL && !engine_env_put(env, field, value)) {
        env->too_long = true;
    }
}

int cli_env_from_process(EngineEnv *out, char *err, size_t errlen)
{
    const char *xdg = env_nonempty("XDG_DATA_HOME");
    const char *home = env_nonempty("HOME");
    const char *user_db = env_nonempty("REMEMBER_USER_DB");
    bool fits = true;

    engine_env_init(out);
    out->pub.struct_size = (uint32_t)sizeof(RememberEnv);
    put_optional(out, ENGINE_ENV_HOME, home);
    put_optional(out, ENGINE_ENV_REMEMBER_DB, env_nonempty("REMEMBER_DB"));
    put_optional(out, ENGINE_ENV_RUNTIME_DIR, env_nonempty("XDG_RUNTIME_DIR"));
    put_optional(out, ENGINE_ENV_USER_DB, user_db);
    if (xdg != NULL) {
        fits = put_joined(out, ENGINE_ENV_DATA_DIR, xdg, "/remember");
    } else if (home != NULL) {
        fits = put_joined(out, ENGINE_ENV_DATA_DIR, home, "/.remember");
    }
    if (!engine_env_fill_defaults(out)) {
        fits = false;
    }
    if (!fits || out->too_long) {
        out->too_long = true;
        (void)snprintf(err, errlen, "database path is too long");
        return -1;
    }
    return 0;
}
