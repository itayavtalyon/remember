#include "preflight.h"

#include "appio.h"
#include "cmd_plugin.h"
#include "fileio.h"
#include "jsonread.h"
#include "plugin_trust.h"
#include "remember_env.h"
#include "util.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// NOLINTBEGIN(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,misc-include-cleaner,readability-implicit-bool-conversion)

enum { TRUST_READ_MAX = 1048576 };

static const JsonValue *member(const JsonValue *obj, const char *key)
{
    size_t i = 0;

    if (obj == NULL || obj->type != JSON_OBJECT) {
        return NULL;
    }
    for (i = 0; i < obj->u.object.n; i++) {
        if (strcmp(obj->u.object.members[i].key, key) == 0) {
            return obj->u.object.members[i].value;
        }
    }
    return NULL;
}

static const char *str_member(const JsonValue *obj, const char *key)
{
    const JsonValue *value = member(obj, key);

    if (value == NULL || value->type != JSON_STRING) {
        return NULL;
    }
    return value->u.string.bytes;
}

/* dev installs live at the trust record's path (plan 34). kind selects the C-20 word. */
static void trust_place(const char *data_dir, const char *name, bool *dev, char *path, size_t cap,
                        PreflightPlugin *out)
{
    char *file = plugin_trust_file_path(data_dir);
    char *bytes = NULL;
    size_t len = 0;
    int err = 0;
    JsonValue *root = NULL;
    const JsonValue *entries = NULL;
    size_t i = 0;

    *dev = false;
    path[0] = '\0';
    if (file == NULL) {
        return;
    }
    if (fileio_read_regular(file, (size_t)TRUST_READ_MAX, &bytes, &len, &err) != 0) {
        free(file);
        return;
    }
    free(file);
    if (jsonread_parse(bytes, len, &root) != JSONREAD_OK) {
        jsonread_free(root);
        free(bytes);
        return;
    }
    free(bytes);
    entries = member(root, "entries");
    if (entries == NULL || entries->type != JSON_ARRAY) {
        jsonread_free(root);
        return;
    }
    for (i = 0; i < entries->u.array.n; i++) {
        const JsonValue *row = entries->u.array.items[i];
        const char *row_name = str_member(row, "name");
        const char *kind = str_member(row, "kind");
        const char *row_path = str_member(row, "path");
        const JsonValue *dev_value = member(row, "dev");

        if (row_name == NULL || strcmp(row_name, name) != 0) {
            continue;
        }
        out->absent = false;
        if (kind != NULL && strcmp(kind, "hook") == 0) {
            out->word = "hook";
        }
        *dev = dev_value != NULL && dev_value->type == JSON_BOOL && dev_value->u.boolean;
        if (row_path != NULL && strlen(row_path) < cap) {
            (void)snprintf(path, cap, "%s", row_path);
        }
        break;
    }
    jsonread_free(root);
}

int preflight_open(const char *name, PreflightPlugin *out)
{
    char data[REMEMBER_PATH_MAX];
    char plugins[REMEMBER_PATH_MAX];
    char folder[REMEMBER_PATH_MAX];
    char dev_path[REMEMBER_PATH_MAX];
    char err[64];
    char *text = NULL;
    size_t len = 0;
    int sys = 0;
    bool dev = false;

    memset(out, 0, sizeof(*out));
    out->word = "plugin";
    out->absent = true; /* until trust.json or plugin.json shows it */
    if (name == NULL || name[0] == '\0') {
        return -1;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return -1;
    }
    if (plugin_resolve_plugins_dir(plugins, sizeof(plugins)) != 0) {
        return -1;
    }
    trust_place(data, name, &dev, dev_path, sizeof(dev_path), out);
    /* A dev install's folder is the trust record's path. The ordinary install
       is <plugins>/<name>. One snprintf so both shapes share the line. */
    if (snprintf(folder, sizeof(folder), "%s%s%s",
                 (dev && dev_path[0] != '\0') ? dev_path : plugins,
                 (dev && dev_path[0] != '\0') ? "" : "/",
                 (dev && dev_path[0] != '\0') ? "" : name) >= (int)sizeof(folder)) {
        return -1;
    }
    out->folder = strdup(folder);
    out->name = strdup(name);
    if (out->folder == NULL || out->name == NULL) {
        preflight_close(out);
        return -1;
    }
    if (snprintf(dev_path, sizeof(dev_path), "%s/plugin.json", folder) >= (int)sizeof(dev_path)) {
        preflight_close(out);
        return -1;
    }
    if (fileio_read_regular(dev_path, (size_t)65536, &text, &len, &sys) != 0) {
        return 0; /* missing install: the command check reports it */
    }
    out->absent = false;
    out->text = text;
    out->text_len = len;
    if (plugin_manifest_parse(text, len, &out->manifest) == PLUGIN_PARSE_OOM) {
        preflight_close(out);
        return -1;
    }
    return 0;
}

void preflight_close(PreflightPlugin *plugin)
{
    if (plugin == NULL) {
        return;
    }
    plugin_manifest_free(plugin->manifest);
    free(plugin->folder);
    free(plugin->name);
    free(plugin->text);
    memset(plugin, 0, sizeof(*plugin));
}

const PluginEntry *preflight_action(const PreflightPlugin *plugin, const char *entry)
{
    size_t i = 0;

    if (plugin == NULL || plugin->manifest == NULL || entry == NULL) {
        return NULL;
    }
    for (i = 0; i < plugin->manifest->nentries; i++) {
        const PluginEntry *item = &plugin->manifest->entries[i];

        if (!item->is_filter && strcmp(item->name, entry) == 0) {
            return item;
        }
    }
    return NULL;
}

static int command_path(const char *folder, const char *argv0, char *out, size_t cap)
{
    if (argv0 == NULL || argv0[0] == '\0') {
        return -1;
    }
    if (argv0[0] == '/') {
        return snprintf(out, cap, "%s", argv0) < (int)cap ? 0 : -1;
    }
    if (folder == NULL) {
        return -1;
    }
    return snprintf(out, cap, "%s/%s", folder, argv0) < (int)cap ? 0 : -1;
}

/* Is the code in the folder what the user allowed? The hash covers the plugin.json bytes that
   plugin->manifest was parsed from: a file swapped after that parse cannot vouch for the argv
   that is about to run (specs/PLUGIN-TRUST.md). */
static PluginTrustStatus trust_of(const PreflightPlugin *plugin, const char *data)
{
    const PluginTrustKind kind =
        strcmp(plugin->word, "hook") == 0 ? PLUGIN_TRUST_KIND_HOOK : PLUGIN_TRUST_KIND_PLUGIN;
    PluginTrustInstalled now;
    PluginTrustStatus st = plugin_trust_load_folder(plugin->folder, plugin->name, kind,
                                                    getenv("PATH"), // NOLINT(concurrency-mt-unsafe)
                                                    &now);

    if (st == PLUGIN_TRUST_OK) {
        const bool same = now.subject.manifest_len == plugin->text_len &&
                          memcmp(now.subject.manifest, plugin->text, plugin->text_len) == 0;

        st = same ? plugin_trust_check(data, &now.subject) : PLUGIN_TRUST_UNTRUSTED;
    }
    plugin_trust_installed_free(&now);
    return st;
}

PreflightStatus preflight_command(const PreflightPlugin *plugin, const PluginEntry *entry,
                                  char *path, size_t cap)
{
    struct stat st;
    char data[REMEMBER_PATH_MAX];
    char err[64];
    PluginTrustStatus trust = PLUGIN_TRUST_OK;

    if (path != NULL && cap > 0U) {
        path[0] = '\0';
    }
    if (plugin == NULL || plugin->manifest == NULL || entry == NULL || entry->run.argc == 0U ||
        path == NULL) {
        return PREFLIGHT_MISSING; // coverage: ignore - callers pass an action of this manifest
    }
    if (command_path(plugin->folder, entry->run.argv[0], path, cap) != 0) {
        return PREFLIGHT_ERROR; // coverage: ignore - a path past PATH_MAX, refused at the install
    }
    if (stat(path, &st) != 0) {
        return PREFLIGHT_MISSING;
    }
    if (!S_ISREG(st.st_mode) || access(path, X_OK) != 0) {
        return PREFLIGHT_NOT_EXEC;
    }
    err[0] = '\0';
    if (util_resolve_data_dir(app_env(), data, sizeof(data), err, sizeof(err)) != 0) {
        return PREFLIGHT_ERROR; // coverage: ignore - preflight_open resolved it already
    }
    /* The trust record of the plugin that this folder is installed as. The name in plugin.json is
       part of what is checked: another trusted plugin's name there must not vouch for this code. */
    if (strcmp(plugin->manifest->name, plugin->name) != 0) {
        return PREFLIGHT_UNTRUSTED;
    }
    trust = trust_of(plugin, data);
    if (trust == PLUGIN_TRUST_OK) {
        return PREFLIGHT_OK;
    }
    if (trust == PLUGIN_TRUST_OOM) {
        return PREFLIGHT_ERROR; // coverage: ignore - OOM
    }
    /* A folder that cannot be hashed any more counts too: it could when the user allowed it. */
    return PREFLIGHT_UNTRUSTED;
}
// NOLINTEND(cppcoreguidelines-avoid-magic-numbers,readability-magic-numbers,readability-identifier-length,bugprone-easily-swappable-parameters,concurrency-mt-unsafe,bugprone-multi-level-implicit-pointer-conversion,misc-include-cleaner,readability-implicit-bool-conversion)
