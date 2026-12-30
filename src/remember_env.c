#include "remember_env.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

void engine_env_init(EngineEnv *env)
{
    memset(env, 0, sizeof(*env));
}

bool engine_env_put(EngineEnv *env, EngineEnvField field, const char *src)
{
    char *dst = NULL;
    const char **slot = NULL;
    size_t n = strlen(src);

    switch (field) {
    case ENGINE_ENV_DATA_DIR:
        dst = env->data_dir;
        slot = &env->pub.data_dir;
        break;
    case ENGINE_ENV_USER_DB:
        dst = env->user_db_path;
        slot = &env->pub.user_db_path;
        break;
    case ENGINE_ENV_RUNTIME_DIR:
        dst = env->runtime_dir;
        slot = &env->pub.runtime_dir;
        break;
    case ENGINE_ENV_PLUGINS_DIR:
        dst = env->plugins_dir;
        slot = &env->pub.plugins_dir;
        break;
    case ENGINE_ENV_HOME:
        dst = env->home;
        slot = &env->home_dir;
        break;
    case ENGINE_ENV_REMEMBER_DB:
    default:
        dst = env->remember_db;
        slot = &env->remember_db_env;
        break;
    }
    if (n >= REMEMBER_PATH_MAX) {
        return false;
    }
    memcpy(dst, src, n + 1U);
    *slot = dst;
    return true;
}

bool engine_env_fill_defaults(EngineEnv *env)
{
    char path[REMEMBER_PATH_MAX];

    if (env->pub.data_dir == NULL) {
        return true;
    }
    if (env->pub.user_db_path == NULL) {
        if ((size_t)snprintf(path, sizeof(path), "%s/user.db", env->pub.data_dir) >= sizeof(path) ||
            !engine_env_put(env, ENGINE_ENV_USER_DB, path)) {
            return false;
        }
    }
    if (env->pub.plugins_dir == NULL) {
        if ((size_t)snprintf(path, sizeof(path), "%s/plugins", env->pub.data_dir) >= sizeof(path) ||
            !engine_env_put(env, ENGINE_ENV_PLUGINS_DIR, path)) {
            return false;
        }
    }
    return true;
}

bool env_confirm(const RememberEnv *env, const char *kind, const char *name, const char *body)
{
    if (env == NULL || env->confirm == NULL) {
        return false;
    }
    return env->confirm(env->callback_ctx, kind, name, body);
}
