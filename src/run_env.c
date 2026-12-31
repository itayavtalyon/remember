#include "run_env.h"

#include "appio.h"
#include "normalize.h"
#include "output.h"
#include "settings.h"
#include "util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,misc-include-cleaner,readability-implicit-bool-conversion,readability-function-cognitive-complexity)

enum { ENV_START = 16, KEY_START = 8 };

static char *kv(const char *key, const char *value)
{
    size_t n = strlen(key) + 1U + (value != NULL ? strlen(value) : 0U) + 1U;
    char *line = (char *)malloc(n);

    if (line == NULL) {
        return NULL;
    }
    (void)snprintf(line, n, "%s=%s", key, value != NULL ? value : "");
    return line;
}

static int env_put(RunEnv *out, size_t *n, size_t *cap, const char *key, const char *value)
{
    char *line = NULL;
    char **grown = NULL;

    if (value == NULL) {
        return 0;
    }
    if (*n + 1U >= *cap) {
        size_t ncap = *cap == 0U ? (size_t)ENV_START : *cap * 2U;

        grown = (char **)realloc((void *)out->envp, ncap * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        out->envp = grown;
        *cap = ncap;
    }
    line = kv(key, value);
    if (line == NULL) {
        return -1;
    }
    out->envp[(*n)++] = line;
    out->envp[*n] = NULL;
    return 0;
}

static int env_put_num(RunEnv *out, size_t *n, size_t *cap, const char *key, long long value)
{
    char buf[32];

    (void)snprintf(buf, sizeof(buf), "%lld", value);
    return env_put(out, n, cap, key, buf);
}

static int key_push(const char ***keys, size_t *n, size_t *cap, const char *key)
{
    size_t i = 0;
    const char **grown = NULL;

    for (i = 0; i < *n; i++) {
        if (strcmp((*keys)[i], key) == 0) {
            return 0;
        }
    }
    if (*n == *cap) {
        size_t ncap = *cap == 0U ? (size_t)KEY_START : *cap * 2U;

        grown = (const char **)realloc((void *)*keys, ncap * sizeof(*grown));
        if (grown == NULL) {
            return -1;
        }
        *keys = grown;
        *cap = ncap;
    }
    (*keys)[(*n)++] = key;
    return 0;
}

static int cmp_key(const void *a, const void *b)
{
    const char *const *left = (const char *const *)a;
    const char *const *right = (const char *const *)b;

    return strcmp(*left, *right);
}

/* plugin.<name>.* and each permissions.needs entry that is a setting (R3.10). */
static char *settings_json(const RunEnvIn *in)
{
    const SettingsRegistry *reg = in->store != NULL ? store_settings_registry(in->store) : NULL;
    const char **keys = NULL;
    size_t n = 0;
    size_t cap = 0;
    size_t i = 0;
    char *buf = NULL;
    size_t len = 0;
    FILE *fp = NULL;
    char userdb[REMEMBER_PATH_MAX];
    char err[64];
    const char *user_db = NULL;
    int rc = 0;
    size_t wrote = 0;

    if (reg != NULL && in->plugin != NULL) {
        size_t nreg = settings_registry_count(reg);
        char prefix[PLUGIN_NEED_CAP];

        (void)snprintf(prefix, sizeof(prefix), "plugin.%s.", in->plugin);
        for (i = 0; i < nreg; i++) {
            const SettingSpec *spec = settings_registry_at(reg, i);

            if (spec->key != NULL && strncmp(spec->key, prefix, strlen(prefix)) == 0 &&
                key_push(&keys, &n, &cap, spec->key) != 0) {
                free((void *)keys);
                return NULL;
            }
        }
        if (in->action != NULL) {
            for (i = 0; i < in->action->nneeds; i++) {
                const SettingSpec *spec = setting_by_key(reg, in->action->needs[i]);

                if (spec != NULL && key_push(&keys, &n, &cap, spec->key) != 0) {
                    free((void *)keys);
                    return NULL;
                }
            }
        }
    }
    if (n > 0U) {
        qsort((void *)keys, n, sizeof(*keys), cmp_key);
    }
    err[0] = '\0';
    if (util_resolve_user_db_path(app_env(), userdb, sizeof(userdb), err, sizeof(err)) == 0) {
        user_db = userdb;
    }
    fp = open_memstream(&buf, &len);
    if (fp == NULL) {
        free((void *)keys);
        return NULL;
    }
    if (fputc('[', fp) == EOF) {
        rc = -1; // coverage: ignore - open_memstream write failure
    }
    for (i = 0; rc == 0 && i < n; i++) {
        SettingRead read;
        const SettingSpec *spec = setting_by_key(reg, keys[i]);
        char plain[SETTING_VALUE_CAP];
        long long twin = 0;

        memset(&read, 0, sizeof(read));
        if (in->store == NULL ||
            store_setting_read(in->store, user_db, keys[i], NULL, &read, err, sizeof(err)) !=
                SETTING_OK ||
            read.value[0] == '\0') {
            continue;
        }
        if (wrote > 0U && fputc(',', fp) == EOF) {
            rc = -1; // coverage: ignore - open_memstream write failure
            break;
        }
        wrote++;
        if (fputs("{\"key\":", fp) < 0 || output_json_string(fp, keys[i]) != 0 ||
            fputs(",\"value\":", fp) < 0 || fputs(read.value, fp) < 0) {
            rc = -1; // coverage: ignore - open_memstream write failure
            break;
        }
        if (spec != NULL && (spec->type == SETTING_DURATION || spec->type == SETTING_SIZE) &&
            setting_text_unquote(read.value, plain, sizeof(plain))) {
            char canon[NORM_MEASURE_CANON_CAP];
            bool ok = spec->type == SETTING_DURATION
                          ? norm_duration_canonical(plain, &twin, canon, sizeof(canon))
                          : norm_size_canonical(plain, &twin, canon, sizeof(canon));

            if (ok &&
                fprintf(fp, ",\"%s\":%lld",
                        spec->type == SETTING_DURATION ? "value_ms" : "value_bytes", twin) < 0) {
                rc = -1; // coverage: ignore - open_memstream write failure
                break;
            }
        }
        if (fputc('}', fp) == EOF) {
            rc = -1; // coverage: ignore - open_memstream write failure
        }
    }
    if (rc == 0 && fputc(']', fp) == EOF) {
        rc = -1; // coverage: ignore - open_memstream write failure
    }
    if (fclose(fp) != 0 || rc != 0) {
        goto fail;
    }
    free((void *)keys);
    return buf;
fail:
    free(buf);
    free((void *)keys);
    return NULL;
}

enum { REQUEST_ID_CAP = 40 };

/* The message of a once-process: an envelope of type event and a newline (PLUGIN-PROTOCOL R1.3,
   R1.4, R3.1). */
static char *stdin_json(const RunEnvIn *in, const char *settings)
{
    const char *payload = in->payload != NULL ? in->payload : "{}";
    size_t n = strlen(payload);
    char request[REQUEST_ID_CAP];
    char *out = NULL;
    size_t olen = 0;
    FILE *fp = NULL;
    bool ok = false;

    while (n > 0U && (payload[n - 1U] == ' ' || payload[n - 1U] == '\n' ||
                      payload[n - 1U] == '\t' || payload[n - 1U] == '\r')) {
        n--;
    }
    if (n == 0U || payload[n - 1U] != '}') {
        return NULL;
    }
    if (store_mint_uuid(request, sizeof(request)) != 0) {
        return NULL;
    }
    fp = open_memstream(&out, &olen);
    if (fp == NULL) {
        return NULL;
    }
    /* The payload without its last brace, then the members that only this recipient has. */
    ok = fprintf(fp,
                 "{\"format\":\"remember-message\",\"version\":1,\"type\":\"event\","
                 "\"request_id\":\"%s\",\"data\":",
                 request) > 0 &&
         fwrite(payload, 1U, n - 1U, fp) == n - 1U &&
         fputs(n > 2U ? ",\"plugin\":{\"name\":" : "\"plugin\":{\"name\":", fp) >= 0 &&
         output_json_string(fp, in->plugin) == 0 && fputs(",\"plugin_version\":", fp) >= 0 &&
         output_json_string(fp, in->plugin_version != NULL ? in->plugin_version : "") == 0 &&
         fputs("},\"entry\":", fp) >= 0 && output_json_string(fp, in->entry) == 0 &&
         fputs(",\"data_dir\":", fp) >= 0 && output_json_string(fp, in->data_dir) == 0 &&
         fputs(",\"settings\":", fp) >= 0 && fputs(settings != NULL ? settings : "[]", fp) >= 0 &&
         fputs("}}\n", fp) >= 0;
    if (fclose(fp) != 0 || !ok) {
        free(out);
        return NULL;
    }
    return out;
}

int run_env_make(const RunEnvIn *in, RunEnv *out)
{
    size_t n = 0;
    size_t cap = 0;
    char *settings = NULL;
    const char *chain = NULL;
    const char *path = NULL;
    long long depth = 1;
    int rc = 0;

    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (in == NULL) {
        return -1;
    }
    chain = "[]";
    if (!in->reset_chain && in->chain_json != NULL && in->chain_json[0] != '\0') {
        chain = in->chain_json;
    }
    if (!in->reset_chain && in->depth > 0) {
        depth = in->depth;
    }
    settings = settings_json(in);
    if (settings == NULL) {
        return -1;
    }
    out->stdin_json = stdin_json(in, settings);
    free(settings);
    if (out->stdin_json == NULL) {
        return -1;
    }
    if (env_put(out, &n, &cap, "REMEMBER_HOOK_NAME", in->hook_name) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_HOOK_RUN_ID", in->run_id) != 0 ||
        env_put_num(out, &n, &cap, "REMEMBER_HOOK_DEPTH", depth) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_HOOK_CHAIN", chain) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_EVENT", in->event) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_EVENT_ID", in->event_id) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_ID", in->memory_id) != 0 ||
        env_put(out, &n, &cap, "REMEMBER_DB", in->db_path) != 0) {
        rc = -1; // coverage: ignore - OOM building the run environment
    }
    if (rc == 0 && !in->reset_chain) {
        if ((in->cause_hook != NULL && in->cause_hook[0] != '\0' &&
             env_put(out, &n, &cap, "REMEMBER_CAUSE_HOOK", in->cause_hook) != 0) ||
            (in->cause_run_id != NULL && in->cause_run_id[0] != '\0' &&
             env_put(out, &n, &cap, "REMEMBER_CAUSE_RUN_ID", in->cause_run_id) != 0) ||
            (in->cause_event_id != NULL && in->cause_event_id[0] != '\0' &&
             env_put(out, &n, &cap, "REMEMBER_CAUSE_EVENT_ID", in->cause_event_id) != 0)) {
            rc = -1; // coverage: ignore - OOM building the run environment
        }
    }
    if (rc == 0 && in->key != NULL && env_put(out, &n, &cap, "REMEMBER_KEY", in->key) != 0) {
        rc = -1; // coverage: ignore - OOM building the run environment
    }
    if (rc == 0 &&
        ((in->home != NULL && env_put(out, &n, &cap, "HOME", in->home) != 0) ||
         (in->xdg_data_home != NULL &&
          env_put(out, &n, &cap, "XDG_DATA_HOME", in->xdg_data_home) != 0) ||
         (in->user_db != NULL && env_put(out, &n, &cap, "REMEMBER_USER_DB", in->user_db) != 0))) {
        rc = -1; // coverage: ignore - OOM building the run environment
    }
    path = getenv("PATH"); // NOLINT(concurrency-mt-unsafe)
    if (rc == 0 && path != NULL && env_put(out, &n, &cap, "PATH", path) != 0) {
        rc = -1; // coverage: ignore - OOM building the run environment
    }
    if (rc != 0) {
        run_env_free(out);
        return -1;
    }
    return 0;
}

void run_env_free(RunEnv *env)
{
    if (env == NULL) {
        return;
    }
    if (env->envp != NULL) {
        size_t i = 0;

        for (i = 0; env->envp[i] != NULL; i++) {
            free(env->envp[i]);
        }
        free((void *)env->envp);
    }
    free(env->stdin_json);
    memset(env, 0, sizeof(*env));
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,misc-include-cleaner,readability-implicit-bool-conversion,readability-function-cognitive-complexity)
