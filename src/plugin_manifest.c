#include "plugin_manifest.h"

#include "jsonread.h"
#include "normalize.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef REMEMBER_TEST_HOOKS
#include "test_alloc.h" // IWYU pragma: keep
#endif

#ifndef REMEMBER_VERSION
#define REMEMBER_VERSION "0.2.0"
#endif

enum {
    PROTOCOL_SUPPORTED = 1,
    MANIFEST_VERSION = 1,
    BUDGET_CAP_MS = 30000,
    GRACE_MIN_MS = 1,
    GRACE_DEFAULT_MS = 10000,
    BUDGET_DEFAULT_MS = 800,
    PRIORITY_DEFAULT = 500,
    PRIORITY_MAX = 1000,
    TIMEOUT_DEFAULT_MS = 60000,
    DATA_VERSION_DEFAULT = 1,
    BATCH_ENTRIES_DEFAULT = 100,
    BATCH_ENTRIES_MAX = 100,
    BATCH_BYTES_MAX = 4 * 1024 * 1024,
    PLUGIN_GEN_MAX = 64,
    HYPHEN = '-'
};

static const char k_enabled_description[] = "Whether this plugin runs.";

static const char *const k_root_known[] = {
    "format",       "version",      "name",     "plugin_version", "protocol", "description",
    "data_version", "idle_timeout", "backfill", "actions",        "filters",  "settings"};

static const char *const k_action_known[] = {"name", "events",      "filter",
                                             "run",  "permissions", "working_directory"};

static const char *const k_filter_known[] = {
    "name", "point", "priority", "budget", "cold_start_grace", "run", "permissions"};

static const char *const k_run_known[] = {"process", "command", "timeout"};

static const char *const k_perm_known[] = {"needs"};

static const char *const k_filter_block_known[] = {"tags", "created_by",    "updated_by",
                                                   "bins", "not_caused_by", "origins"};

static const char *const k_tags_known[] = {"any", "all", "match_before"};

static const char *const k_backfill_known[] = {"enabled", "max_batch_entries", "max_batch_size"};

static const char *const k_setting_known[] = {"key",     "description", "type",
                                              "default", "range",       "scope"};

static const char *const k_events[] = {"memory.created",  "memory.updated", "memory.deleted",
                                       "memory.restored", "memory.purged",  "memory.expired",
                                       "memory.*"};

static const char *const k_origins[] = {"local", "sync", "import"};

static const char *const k_points[] = {"search.query", "search.results"};

static const char *const k_setting_types[] = {"boolean", "integer", "enum",       "duration",
                                              "size",    "string",  "string_list"};

static const char *const k_memory_fields[] = {
    "key",        "body",       "tags",       "bin",        "created_at", "updated_at",
    "expires_at", "deleted_at", "change_seq", "created_by", "updated_by", "links"};

typedef struct GenSlot {
    SettingSpec spec;
    char key[SETTING_KEY_MAX + 1];
    char default_text[PLUGIN_DEFAULT_CAP];
    char description[PLUGIN_TEXT_CAP + 1];
    char value_text[PLUGIN_VALUES_MAX][PLUGIN_VALUE_CAP];
    char pad_values_[6];
    const char *value_ptr[PLUGIN_VALUES_MAX];
    bool has_default;
    char pad_[7];
} GenSlot;

static GenSlot g_slots[PLUGIN_GEN_MAX];
static size_t g_slot_count;
static unsigned g_generation;
static bool g_builtin;

static bool name_list_has(const char *const *names, size_t count, const char *text)
{
    size_t i = 0;

    for (i = 0; i < count; i++) {
        if (strcmp(names[i], text) == 0) {
            return true;
        }
    }
    return false;
}

/* cppcheck-suppress staticFunction ; public API */
bool plugin_name_ok(const char *text)
{
    size_t i = 0;
    size_t n = 0;

    if (text == NULL || text[0] < 'a' || text[0] > 'z') {
        return false;
    }
    n = strlen(text);
    if (n > (size_t)PLUGIN_NAME_CAP) {
        return false;
    }
    for (i = 1; i < n; i++) {
        char ch = text[i];

        if ((ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_') {
            continue;
        }
        return false;
    }
    return true;
}

static bool text_has_hyphen(const char *text)
{
    return text != NULL && strchr(text, HYPHEN) != NULL;
}

static void underscore_copy(const char *src, char *dst, size_t cap)
{
    size_t i = 0;

    if (dst == NULL || cap == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    for (i = 0; src[i] != '\0' && i + 1U < cap; i++) {
        dst[i] = (src[i] == HYPHEN) ? '_' : src[i];
    }
    dst[i] = '\0';
}

static const JsonValue *member_value(const JsonValue *obj, const char *key, bool *repeated)
{
    size_t i = 0;
    const JsonValue *found = NULL;

    if (repeated != NULL) {
        *repeated = false;
    }
    if (obj == NULL || obj->type != JSON_OBJECT) {
        return NULL;
    }
    for (i = 0; i < obj->u.object.n; i++) {
        if (strcmp(obj->u.object.members[i].key, key) != 0) {
            continue;
        }
        if (found != NULL && repeated != NULL) {
            *repeated = true;
        }
        if (found == NULL) {
            found = obj->u.object.members[i].value;
        }
    }
    return found;
}

static bool add_error(PluginManifest *man, const char *code, const char *path, const char *rule,
                      const char *message, const char *fix)
{
    PluginError *err = NULL;

    if (man->nerrors >= (size_t)PLUGIN_ERRORS_MAX) {
        return false;
    }
    err = &man->errors[man->nerrors];
    man->nerrors += 1U;
    snprintf(err->code, sizeof(err->code), "%s", code);
    snprintf(err->path, sizeof(err->path), "%s", path);
    snprintf(err->rule, sizeof(err->rule), "%s", rule);
    snprintf(err->message, sizeof(err->message), "%s", message);
    snprintf(err->fix, sizeof(err->fix), "%s", fix);
    return true;
}

static bool add_need_error(PluginManifest *man, const char *path, const char *item)
{
    char message[PLUGIN_ISSUE_CAP];

    snprintf(message, sizeof(message), "plugin.json %s: \"%s\" isn't a need.", path, item);
    return add_error(man, "plugin_manifest_invalid", path, "R2.16", message,
                     "Ask for a memory field or a remember.* setting.");
}

static void add_unknown(PluginManifest *man, const char *path, const char *field)
{
    PluginUnknown *warn = NULL;

    if (man->nwarnings >= (size_t)PLUGIN_WARNS_MAX) {
        return;
    }
    warn = &man->warnings[man->nwarnings];
    man->nwarnings += 1U;
    snprintf(warn->path, sizeof(warn->path), "%s", path);
    snprintf(warn->field, sizeof(warn->field), "%s", field);
}

static void hyphen_error(PluginManifest *man, const char *path, const char *bad)
{
    char message[PLUGIN_ISSUE_CAP];
    char fix[PLUGIN_ISSUE_CAP];
    char folded[PLUGIN_NAME_CAP + 1];

    underscore_copy(bad, folded, sizeof(folded));
    snprintf(message, sizeof(message), "\"%s\" in plugin.json can't contain \"-\".", bad);
    snprintf(fix, sizeof(fix), "Use \"%s\".", folded);
    (void)add_error(man, "plugin_manifest_invalid", path, "R2.22", message, fix);
}

static bool json_string(const JsonValue *value, char *dst, size_t cap)
{
    if (value == NULL || value->type != JSON_STRING || value->u.string.bytes == NULL) {
        return false;
    }
    if (value->u.string.len >= cap) {
        return false;
    }
    memcpy(dst, value->u.string.bytes, value->u.string.len);
    dst[value->u.string.len] = '\0';
    return true;
}

static bool json_whole(const JsonValue *value, long long *out)
{
    if (value == NULL || value->type != JSON_NUMBER || value->u.number.bytes == NULL) {
        return false;
    }
    return setting_integer(value->u.number.bytes, out);
}

static bool duration_ms(const char *text, long long *ms)
{
    char canon[NORM_MEASURE_CANON_CAP];

    return norm_duration_canonical(text, ms, canon, sizeof(canon));
}

static bool size_bytes(const char *text, long long *bytes)
{
    char canon[NORM_MEASURE_CANON_CAP];

    return norm_size_canonical(text, bytes, canon, sizeof(canon));
}

static size_t code_points(const char *text)
{
    const unsigned char *p = (const unsigned char *)text;
    size_t count = 0;

    while (*p != 0U) {
        if (*p < 0x80U) {
            p += 1;
        } else if ((*p & 0xE0U) == 0xC0U) {
            p += 2;
        } else if ((*p & 0xF0U) == 0xE0U) {
            p += 3;
        } else {
            p += 4;
        }
        count++;
    }
    return count;
}

static void note_unknown_members(PluginManifest *man, const JsonValue *obj, const char *path,
                                 const char *const *known, size_t nknown, bool closed)
{
    size_t i = 0;

    if (obj == NULL || obj->type != JSON_OBJECT) {
        return;
    }
    for (i = 0; i < obj->u.object.n; i++) {
        const char *key = obj->u.object.members[i].key;
        char child[PLUGIN_PATH_CAP];
        char message[PLUGIN_ISSUE_CAP];
        char fix[PLUGIN_ISSUE_CAP];

        if (name_list_has(known, nknown, key)) {
            continue;
        }
        snprintf(child, sizeof(child), "%s/%s", path, key);
        if (!closed) {
            add_unknown(man, path, key);
            continue;
        }
        snprintf(message, sizeof(message), "plugin.json %s: unknown field \"%s\".", child, key);
        snprintf(fix, sizeof(fix), "Remove \"%s\".", key);
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.5", message, fix);
    }
}

static bool take_string_member(PluginManifest *man, const JsonValue *obj, const char *path,
                               const char *key, char *dst, size_t cap, bool required,
                               const char *rule, bool *present)
{
    bool repeated = false;
    const JsonValue *value = member_value(obj, key, &repeated);
    char child[PLUGIN_PATH_CAP];
    char message[PLUGIN_ISSUE_CAP];

    *present = false;
    snprintf(child, sizeof(child), "%s/%s", path, key);
    if (repeated) {
        snprintf(message, sizeof(message), "plugin.json %s: \"%s\" is repeated.", child, key);
        (void)add_error(man, "plugin_manifest_invalid", child, rule, message, "Keep one.");
        return false;
    }
    if (value == NULL) {
        if (required) {
            snprintf(message, sizeof(message), "plugin.json %s: \"%s\" is required.", child, key);
            (void)add_error(man, "plugin_manifest_invalid", child, rule, message, "Add it.");
        }
        return !required;
    }
    if (!json_string(value, dst, cap)) {
        snprintf(message, sizeof(message), "plugin.json %s: \"%s\" has the wrong type.", child,
                 key);
        (void)add_error(man, "plugin_manifest_invalid", child, rule, message, "Use a string.");
        return false;
    }
    *present = true;
    return true;
}

static void parse_name(PluginManifest *man, const char *path, const char *key, const char *text,
                       char *dst, size_t cap)
{
    char child[PLUGIN_PATH_CAP];
    char message[PLUGIN_ISSUE_CAP];

    snprintf(child, sizeof(child), "%s/%s", path, key);
    if (text_has_hyphen(text)) {
        hyphen_error(man, child, text);
        return;
    }
    if (!plugin_name_ok(text) || strlen(text) >= cap) {
        snprintf(message, sizeof(message), "plugin.json %s: \"%s\" isn't a valid name.", child,
                 text);
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.22", message,
                        "Use a lowercase letter, then letters, digits, or \"_\".");
        return;
    }
    snprintf(dst, cap, "%s", text);
}

static bool semver_ok(const char *text)
{
    size_t i = 0;
    int dots = 0;
    bool digit = false;

    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return false;
    }
    for (i = 0; text[i] != '\0'; i++) {
        char ch = text[i];

        if (ch == '.' && dots < 2) {
            if (!digit) {
                return false;
            }
            dots++;
            digit = false;
            continue;
        }
        if (dots == 2 && (ch == '-' || ch == '+')) {
            return text[i + 1] != '\0';
        }
        if (ch < '0' || ch > '9') {
            return false;
        }
        digit = true;
    }
    return dots == 2 && digit;
}

static void parse_string_array(PluginManifest *man, const JsonValue *value, const char *path,
                               char *rows, size_t row_cap, size_t max_rows, size_t *count,
                               const char *const *allowed, size_t nallowed)
{
    size_t i = 0;

    *count = 0;
    if (value == NULL || value->type != JSON_ARRAY || value->u.array.n == 0U) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json needs a non-empty list there.", "Give one or more strings.");
        return;
    }
    if (value->u.array.n > max_rows) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json has more items than remember can hold.", "Use fewer.");
        return;
    }
    for (i = 0; i < value->u.array.n; i++) {
        char *dst = rows + (i * row_cap);
        char message[PLUGIN_ISSUE_CAP];

        if (!json_string(value->u.array.items[i], dst, row_cap)) {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                            "plugin.json needs strings in that list.", "Use strings.");
            return;
        }
        if (allowed != NULL && !name_list_has(allowed, nallowed, dst)) {
            snprintf(message, sizeof(message), "plugin.json %s: \"%s\" isn't allowed.", path, dst);
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.16", message,
                            "Use one of the names the protocol lists.");
            return;
        }
        *count += 1U;
    }
}

static void parse_needs_item(PluginManifest *man, const char *path, const char *item, char *dst,
                             size_t cap)
{
    if (name_list_has(k_memory_fields, sizeof(k_memory_fields) / sizeof(k_memory_fields[0]),
                      item)) {
        snprintf(dst, cap, "%s", item);
        return;
    }
    if (strncmp(item, "remember.", 9) == 0 && strlen(item) < cap) {
        snprintf(dst, cap, "%s", item);
        return;
    }
    (void)add_need_error(man, path, item);
}

static void parse_permissions(PluginManifest *man, const JsonValue *value, const char *path,
                              PluginEntry *entry)
{
    bool repeated = false;
    const JsonValue *needs = NULL;
    char child[PLUGIN_PATH_CAP];
    size_t i = 0;

    if (value == NULL) {
        return;
    }
    if (value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json permissions must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, path, k_perm_known,
                         sizeof(k_perm_known) / sizeof(k_perm_known[0]), true);
    needs = member_value(value, "needs", &repeated);
    if (needs == NULL) {
        return;
    }
    snprintf(child, sizeof(child), "%s/needs", path);
    if (repeated || needs->type != JSON_ARRAY) {
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.16",
                        "plugin.json needs a list of needs.", "Use a list of strings.");
        return;
    }
    if (needs->u.array.n > (size_t)PLUGIN_NEEDS_MAX) {
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.16",
                        "plugin.json has more needs than remember can hold.", "Ask for fewer.");
        return;
    }
    for (i = 0; i < needs->u.array.n; i++) {
        char item[PLUGIN_NEED_CAP];

        if (!json_string(needs->u.array.items[i], item, sizeof(item))) {
            (void)add_error(man, "plugin_manifest_invalid", child, "R2.16",
                            "plugin.json needs strings in needs.", "Use strings.");
            return;
        }
        parse_needs_item(man, child, item, entry->needs[entry->nneeds], PLUGIN_NEED_CAP);
        if (man->nerrors > 0U && strcmp(man->errors[man->nerrors - 1U].path, child) == 0) {
            return;
        }
        entry->nneeds += 1U;
    }
}

static void parse_command(PluginManifest *man, const JsonValue *value, const char *path,
                          PluginRun *run)
{
    size_t i = 0;

    if (value == NULL || value->type != JSON_ARRAY || value->u.array.n == 0U) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.8",
                        "plugin.json command must be a non-empty list of strings.",
                        "Give the program, then its arguments.");
        return;
    }
    if (value->u.array.n > (size_t)PLUGIN_ARGS_MAX) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.8",
                        "plugin.json command has more arguments than remember can hold.",
                        "Use fewer arguments.");
        return;
    }
    for (i = 0; i < value->u.array.n; i++) {
        if (!json_string(value->u.array.items[i], run->argv[i], PLUGIN_ARG_CAP) ||
            run->argv[i][0] == '\0') {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.8",
                            "plugin.json command items must be non-empty strings.",
                            "Use a non-empty string.");
            return;
        }
    }
    run->argc = value->u.array.n;
}

static void parse_run(PluginManifest *man, const JsonValue *value, const char *path, PluginRun *run,
                      bool filter)
{
    bool repeated = false;
    const JsonValue *process = NULL;
    const JsonValue *command = NULL;
    const JsonValue *timeout = NULL;
    char child[PLUGIN_PATH_CAP];
    char process_text[16];

    if (value == NULL || value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json run must be an object.", "Use an object with command.");
        return;
    }
    note_unknown_members(man, value, path, k_run_known,
                         sizeof(k_run_known) / sizeof(k_run_known[0]), true);
    command = member_value(value, "command", &repeated);
    snprintf(child, sizeof(child), "%s/command", path);
    if (repeated) {
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.8",
                        "plugin.json command is repeated.", "Keep one.");
        return;
    }
    parse_command(man, command, child, run);
    process = member_value(value, "process", &repeated);
    if (filter) {
        if (process == NULL || process->type != JSON_STRING ||
            !json_string(process, process_text, sizeof(process_text)) ||
            strcmp(process_text, "persistent") != 0) {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.9",
                            "plugin.json a filter must set process to \"persistent\".",
                            "Set \"process\" to \"persistent\".");
            return;
        }
        run->persistent = true;
    } else if (process == NULL) {
        run->persistent = false;
    } else if (!json_string(process, process_text, sizeof(process_text)) ||
               (strcmp(process_text, "once") != 0 && strcmp(process_text, "persistent") != 0)) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.9",
                        "plugin.json process must be \"once\" or \"persistent\".",
                        "Use \"once\" or \"persistent\".");
        return;
    } else {
        run->persistent = strcmp(process_text, "persistent") == 0;
    }
    timeout = member_value(value, "timeout", &repeated);
    if (timeout == NULL) {
        run->timeout_ms = TIMEOUT_DEFAULT_MS;
        run->has_timeout = false;
        return;
    }
    if (timeout->type != JSON_STRING || !json_string(timeout, process_text, sizeof(process_text)) ||
        !duration_ms(process_text, &run->timeout_ms)) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json timeout must be a duration.", "Use a duration like 60s.");
        return;
    }
    run->has_timeout = true;
}

static void parse_filter_block(PluginManifest *man, const JsonValue *value, const char *path,
                               PluginEntry *entry)
{
    bool repeated = false;
    const JsonValue *tags = NULL;
    const JsonValue *origins = NULL;
    char child[PLUGIN_PATH_CAP];

    if (value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.21",
                        "plugin.json filter must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, path, k_filter_block_known,
                         sizeof(k_filter_block_known) / sizeof(k_filter_block_known[0]), true);
    tags = member_value(value, "tags", &repeated);
    if (tags != NULL && tags->type == JSON_OBJECT) {
        const JsonValue *any = NULL;
        const JsonValue *all = NULL;
        const JsonValue *before = NULL;

        snprintf(child, sizeof(child), "%s/tags", path);
        note_unknown_members(man, tags, child, k_tags_known,
                             sizeof(k_tags_known) / sizeof(k_tags_known[0]), true);
        any = member_value(tags, "any", &repeated);
        if (any != NULL) {
            snprintf(child, sizeof(child), "%s/tags/any", path);
            parse_string_array(man, any, child, &entry->tags_any[0][0], PLUGIN_TAG_CAP,
                               PLUGIN_TAGS_MAX, &entry->n_tags_any, NULL, 0U);
        }
        all = member_value(tags, "all", &repeated);
        if (all != NULL) {
            snprintf(child, sizeof(child), "%s/tags/all", path);
            parse_string_array(man, all, child, &entry->tags_all[0][0], PLUGIN_TAG_CAP,
                               PLUGIN_TAGS_MAX, &entry->n_tags_all, NULL, 0U);
        }
        before = member_value(tags, "match_before", &repeated);
        if (before != NULL && before->type == JSON_BOOL) {
            entry->has_match_before = true;
            entry->match_before = before->u.boolean;
        } else if (before != NULL) {
            (void)add_error(man, "plugin_manifest_invalid", child, "R2.21",
                            "plugin.json match_before must be true or false.", "Use a boolean.");
        }
    }
    origins = member_value(value, "origins", &repeated);
    snprintf(child, sizeof(child), "%s/origins", path);
    if (origins != NULL) {
        parse_string_array(man, origins, child, &entry->origins[0][0], PLUGIN_ORIGIN_CAP,
                           PLUGIN_ORIGINS_MAX, &entry->n_origins, k_origins,
                           sizeof(k_origins) / sizeof(k_origins[0]));
        entry->origins_set = entry->n_origins > 0U;
    }
    if (!entry->origins_set) {
        snprintf(entry->origins[0], PLUGIN_ORIGIN_CAP, "%s", "local");
        entry->n_origins = 1U;
    }
}

static void finish_events(PluginManifest *man, const char *path, PluginEntry *entry)
{
    size_t i = 0;
    bool star = false;

    for (i = 0; i < entry->nevents; i++) {
        if (strcmp(entry->events[i], "memory.*") == 0) {
            star = true;
        }
    }
    entry->all_events = star;
    if (star && entry->nevents != 1U) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.21",
                        "plugin.json memory.* must be the only event.", "Use memory.* alone.");
    }
}

static void parse_action(PluginManifest *man, const JsonValue *value, const char *path,
                         PluginEntry *entry)
{
    bool present = false;
    bool repeated = false;
    char text[PLUGIN_ARG_CAP];
    const JsonValue *events = NULL;
    const JsonValue *filter = NULL;
    const JsonValue *run = NULL;
    const JsonValue *perms = NULL;
    char child[PLUGIN_PATH_CAP];

    memset(entry, 0, sizeof(*entry));
    if (value == NULL || value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json an action must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, path, k_action_known,
                         sizeof(k_action_known) / sizeof(k_action_known[0]), false);
    if (!take_string_member(man, value, path, "name", text, sizeof(text), true, "R2.22",
                            &present)) {
        return;
    }
    parse_name(man, path, "name", text, entry->name, sizeof(entry->name));
    events = member_value(value, "events", &repeated);
    snprintf(child, sizeof(child), "%s/events", path);
    parse_string_array(man, events, child, &entry->events[0][0], PLUGIN_EVENT_CAP,
                       PLUGIN_EVENTS_MAX, &entry->nevents, k_events,
                       sizeof(k_events) / sizeof(k_events[0]));
    finish_events(man, child, entry);
    if (take_string_member(man, value, path, "working_directory", entry->working_directory,
                           sizeof(entry->working_directory), false, "R2.5", &present) &&
        present) {
        entry->has_working_directory = true;
    }
    filter = member_value(value, "filter", &repeated);
    if (filter != NULL) {
        snprintf(child, sizeof(child), "%s/filter", path);
        parse_filter_block(man, filter, child, entry);
    } else {
        snprintf(entry->origins[0], PLUGIN_ORIGIN_CAP, "%s", "local");
        entry->n_origins = 1U;
    }
    run = member_value(value, "run", &repeated);
    snprintf(child, sizeof(child), "%s/run", path);
    parse_run(man, run, child, &entry->run, false);
    perms = member_value(value, "permissions", &repeated);
    snprintf(child, sizeof(child), "%s/permissions", path);
    parse_permissions(man, perms, child, entry);
}

static bool ranged_duration(PluginManifest *man, const JsonValue *value, const char *path,
                            long long *ms, long long fallback, long long min_ms, long long max_ms)
{
    char text[NORM_MEASURE_CANON_CAP];

    if (value == NULL) {
        *ms = fallback;
        return true;
    }
    if (!json_string(value, text, sizeof(text)) || !duration_ms(text, ms) || *ms < min_ms ||
        *ms > max_ms) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.13",
                        "plugin.json that duration must be from 1ms to 30s.",
                        "Use a duration from 1ms to 30s.");
        return false;
    }
    return true;
}

static void parse_filter(PluginManifest *man, const JsonValue *value, const char *path,
                         PluginEntry *entry)
{
    bool present = false;
    bool repeated = false;
    char text[PLUGIN_ARG_CAP];
    const JsonValue *point = NULL;
    const JsonValue *priority = NULL;
    const JsonValue *budget = NULL;
    const JsonValue *grace = NULL;
    const JsonValue *run = NULL;
    const JsonValue *perms = NULL;
    char child[PLUGIN_PATH_CAP];
    long long number = 0;

    memset(entry, 0, sizeof(*entry));
    entry->is_filter = true;
    entry->priority = PRIORITY_DEFAULT;
    if (value == NULL || value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json a filter must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, path, k_filter_known,
                         sizeof(k_filter_known) / sizeof(k_filter_known[0]), false);
    if (!take_string_member(man, value, path, "name", text, sizeof(text), true, "R2.22",
                            &present)) {
        return;
    }
    parse_name(man, path, "name", text, entry->name, sizeof(entry->name));
    point = member_value(value, "point", &repeated);
    snprintf(child, sizeof(child), "%s/point", path);
    if (!json_string(point, entry->point, sizeof(entry->point)) ||
        !name_list_has(k_points, sizeof(k_points) / sizeof(k_points[0]), entry->point)) {
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.5",
                        "plugin.json point must be search.query or search.results.",
                        "Use search.query or search.results.");
    }
    priority = member_value(value, "priority", &repeated);
    if (priority != NULL) {
        if (!json_whole(priority, &number) || number < 0 || number > PRIORITY_MAX) {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                            "plugin.json priority must be a whole number from 0 to 1000.",
                            "Use a whole number from 0 to 1000.");
        } else {
            entry->priority = (int)number;
        }
    }
    budget = member_value(value, "budget", &repeated);
    snprintf(child, sizeof(child), "%s/budget", path);
    (void)ranged_duration(man, budget, child, &entry->budget_ms, BUDGET_DEFAULT_MS, GRACE_MIN_MS,
                          BUDGET_CAP_MS);
    grace = member_value(value, "cold_start_grace", &repeated);
    snprintf(child, sizeof(child), "%s/cold_start_grace", path);
    (void)ranged_duration(man, grace, child, &entry->grace_ms, GRACE_DEFAULT_MS, GRACE_MIN_MS,
                          BUDGET_CAP_MS);
    run = member_value(value, "run", &repeated);
    snprintf(child, sizeof(child), "%s/run", path);
    parse_run(man, run, child, &entry->run, true);
    perms = member_value(value, "permissions", &repeated);
    snprintf(child, sizeof(child), "%s/permissions", path);
    parse_permissions(man, perms, child, entry);
}

static SettingType setting_type_of(const char *text)
{
    if (strcmp(text, "boolean") == 0) {
        return SETTING_BOOLEAN;
    }
    if (strcmp(text, "integer") == 0) {
        return SETTING_INTEGER;
    }
    if (strcmp(text, "enum") == 0) {
        return SETTING_ENUM;
    }
    if (strcmp(text, "duration") == 0) {
        return SETTING_DURATION;
    }
    if (strcmp(text, "size") == 0) {
        return SETTING_SIZE;
    }
    if (strcmp(text, "string") == 0) {
        return SETTING_TEXT;
    }
    return SETTING_TEXT_LIST;
}

static bool default_matches(SettingType type, const JsonValue *value, PluginSettingDecl *decl)
{
    char text[PLUGIN_DEFAULT_CAP];
    long long number = 0;

    if (type == SETTING_BOOLEAN) {
        if (value->type != JSON_BOOL) {
            return false;
        }
        snprintf(decl->default_text, sizeof(decl->default_text), "%s",
                 value->u.boolean ? "true" : "false");
        return true;
    }
    if (type == SETTING_INTEGER) {
        if (!json_whole(value, &number)) {
            return false;
        }
        snprintf(decl->default_text, sizeof(decl->default_text), "%lld", number);
        return true;
    }
    if (type == SETTING_DURATION) {
        long long ms = 0;

        return json_string(value, text, sizeof(text)) && duration_ms(text, &ms) &&
               snprintf(decl->default_text, sizeof(decl->default_text), "%s", text) > 0;
    }
    if (type == SETTING_SIZE) {
        long long bytes = 0;

        return json_string(value, text, sizeof(text)) && size_bytes(text, &bytes) &&
               snprintf(decl->default_text, sizeof(decl->default_text), "%s", text) > 0;
    }
    if (type == SETTING_TEXT || type == SETTING_ENUM) {
        return json_string(value, decl->default_text, sizeof(decl->default_text));
    }
    if (value->type != JSON_ARRAY) {
        return false;
    }
    /* string_list defaults are stored as JSON text by the caller of this check
       only when the array is empty or strings. A non-empty list is built below. */
    return value->u.array.n == 0U &&
           snprintf(decl->default_text, sizeof(decl->default_text), "%s", "[]") > 0;
}

static bool default_in_values(const PluginSettingDecl *decl)
{
    size_t i = 0;

    for (i = 0; i < decl->nvalues; i++) {
        if (strcmp(decl->values[i], decl->default_text) == 0) {
            return true;
        }
    }
    return false;
}

static void parse_setting_range(PluginManifest *man, const JsonValue *value, const char *path,
                                PluginSettingDecl *decl)
{
    bool repeated = false;
    char child[PLUGIN_PATH_CAP];

    if (decl->type == SETTING_ENUM && (value == NULL || value->type != JSON_OBJECT)) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                        "plugin.json an enum needs range.values.", "List the values.");
        return;
    }
    if (value == NULL) {
        return;
    }
    if (value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                        "plugin.json range must be an object.", "Use an object.");
        return;
    }
    snprintf(child, sizeof(child), "%s/range", path);
    if (decl->type == SETTING_ENUM) {
        parse_string_array(man, member_value(value, "values", &repeated), child, decl->values[0],
                           PLUGIN_VALUE_CAP, PLUGIN_VALUES_MAX, &decl->nvalues, NULL, 0U);
        if (decl->nvalues > 0U && !default_in_values(decl)) {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                            "plugin.json the enum default is not one of range.values.",
                            "Use one of the listed values.");
        }
        return;
    }
    if (decl->type == SETTING_INTEGER || decl->type == SETTING_DURATION ||
        decl->type == SETTING_SIZE) {
        const JsonValue *minv = member_value(value, "min", &repeated);
        const JsonValue *maxv = member_value(value, "max", &repeated);
        long long min_n = 0;
        long long max_n = 0;
        char text[PLUGIN_VALUE_CAP];

        if (decl->type == SETTING_INTEGER) {
            if (!json_whole(minv, &min_n) || !json_whole(maxv, &max_n)) {
                (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                                "plugin.json an integer range needs min and max.",
                                "Give min and max.");
                return;
            }
        } else if (decl->type == SETTING_DURATION) {
            if (!json_string(minv, text, sizeof(text)) || !duration_ms(text, &min_n) ||
                !json_string(maxv, text, sizeof(text)) || !duration_ms(text, &max_n)) {
                (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                                "plugin.json a duration range needs min and max.",
                                "Give min and max.");
                return;
            }
        } else if (!json_string(minv, text, sizeof(text)) || !size_bytes(text, &min_n) ||
                   !json_string(maxv, text, sizeof(text)) || !size_bytes(text, &max_n)) {
            (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                            "plugin.json a size range needs min and max.", "Give min and max.");
            return;
        }
        if (min_n > max_n) {
            (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                            "plugin.json range min is above max.", "Put min at or below max.");
            return;
        }
        decl->min_value = min_n;
        decl->max_value = max_n;
        decl->has_range = true;
        if (decl->type == SETTING_INTEGER) {
            char *end = NULL;
            long long def = strtoll(decl->default_text, &end, 10);

            if (end == decl->default_text || (end != NULL && *end != '\0') || def < min_n ||
                def > max_n) {
                (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                                "plugin.json the default is outside the range.",
                                "Use a default inside min and max.");
            }
        } else if (decl->type == SETTING_DURATION) {
            long long def = 0;

            if (!duration_ms(decl->default_text, &def) || def < min_n || def > max_n) {
                (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                                "plugin.json the default is outside the range.",
                                "Use a default inside min and max.");
            }
        } else {
            long long def = 0;

            if (!size_bytes(decl->default_text, &def) || def < min_n || def > max_n) {
                (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                                "plugin.json the default is outside the range.",
                                "Use a default inside min and max.");
            }
        }
        return;
    }
    if (decl->type == SETTING_TEXT_LIST) {
        const JsonValue *cap = member_value(value, "max_items", &repeated);
        long long items = 0;

        if (!json_whole(cap, &items) || items < 1 || items > 1000) {
            (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                            "plugin.json a string_list range needs max_items.", "Give max_items.");
            return;
        }
        decl->max_items = (int)items;
    }
}

static void parse_setting(PluginManifest *man, const JsonValue *value, const char *path,
                          PluginSettingDecl *decl)
{
    bool present = false;
    bool repeated = false;
    char text[PLUGIN_TEXT_CAP + 1];
    const JsonValue *type_value = NULL;
    const JsonValue *default_value = NULL;
    const JsonValue *range = NULL;
    const JsonValue *scope = NULL;
    char child[PLUGIN_PATH_CAP];

    memset(decl, 0, sizeof(*decl));
    decl->allow_user = true;
    if (value == NULL || value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                        "plugin.json a setting must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, path, k_setting_known,
                         sizeof(k_setting_known) / sizeof(k_setting_known[0]), false);
    if (!take_string_member(man, value, path, "key", text, sizeof(text), true, "R2.11", &present)) {
        return;
    }
    if (strcmp(text, "enabled") == 0) {
        char message[PLUGIN_ISSUE_CAP];

        snprintf(message, sizeof(message),
                 "\"%s\" declares a setting named \"enabled\", and that name is reserved.",
                 man->name[0] == '\0' ? "plugin" : man->name);
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11", message,
                        "Rename that setting in plugin.json.");
        return;
    }
    parse_name(man, path, "key", text, decl->key, sizeof(decl->key));
    if (!take_string_member(man, value, path, "description", decl->description,
                            sizeof(decl->description), true, "R2.11", &present)) {
        return;
    }
    if (code_points(decl->description) > (size_t)PLUGIN_TEXT_CAP) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json description is too long.", "Use at most 200 characters.");
    }
    type_value = member_value(value, "type", &repeated);
    snprintf(child, sizeof(child), "%s/type", path);
    if (!json_string(type_value, text, sizeof(text)) ||
        !name_list_has(k_setting_types, sizeof(k_setting_types) / sizeof(k_setting_types[0]),
                       text)) {
        (void)add_error(man, "plugin_manifest_invalid", child, "R2.11",
                        "plugin.json type must be a setting type.", "Use a setting type.");
        return;
    }
    decl->type = setting_type_of(text);
    default_value = member_value(value, "default", &repeated);
    if (default_value == NULL || !default_matches(decl->type, default_value, decl)) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                        "plugin.json default does not match the setting type.",
                        "Use a default of that type.");
        return;
    }
    decl->has_default = true;
    if (decl->type == SETTING_TEXT_LIST && default_value->type == JSON_ARRAY &&
        default_value->u.array.n > 0U) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.11",
                        "plugin.json a string_list default must be an empty list here.",
                        "Use an empty list, or set the value later.");
    }
    range = member_value(value, "range", &repeated);
    parse_setting_range(man, range, path, decl);
    scope = member_value(value, "scope", &repeated);
    if (scope == NULL) {
        return;
    }
    if (!json_string(scope, text, sizeof(text))) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.12",
                        "plugin.json scope must be user, brain, or both.",
                        "Use user, brain, or both.");
        return;
    }
    if (strcmp(text, "user") == 0) {
        decl->allow_user = true;
        decl->allow_brain = false;
    } else if (strcmp(text, "brain") == 0) {
        decl->allow_user = false;
        decl->allow_brain = true;
    } else if (strcmp(text, "both") == 0) {
        decl->allow_user = true;
        decl->allow_brain = true;
    } else {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.12",
                        "plugin.json scope must be user, brain, or both.",
                        "Use user, brain, or both.");
    }
    (void)range;
}

static void parse_entry_list(PluginManifest *man, const JsonValue *value, const char *path,
                             bool filter)
{
    size_t i = 0;

    if (value == NULL) {
        return;
    }
    if (value->type != JSON_ARRAY || value->u.array.n == 0U) {
        (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                        "plugin.json that list must contain one entry.", "Add an entry.");
        return;
    }
    for (i = 0; i < value->u.array.n; i++) {
        char child[PLUGIN_PATH_CAP];

        if (man->nentries >= (size_t)PLUGIN_ENTRIES_MAX) {
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.5",
                            "plugin.json has more entries than remember can hold.", "Use fewer.");
            return;
        }
        snprintf(child, sizeof(child), "%s/%zu", path, i);
        if (filter) {
            parse_filter(man, value->u.array.items[i], child, &man->entries[man->nentries]);
        } else {
            parse_action(man, value->u.array.items[i], child, &man->entries[man->nentries]);
        }
        man->nentries += 1U;
    }
}

static bool commands_equal(const PluginRun *left, const PluginRun *right)
{
    size_t i = 0;

    if (left->argc != right->argc) {
        return false;
    }
    for (i = 0; i < left->argc; i++) {
        if (strcmp(left->argv[i], right->argv[i]) != 0) {
            return false;
        }
    }
    return true;
}

static void check_persistent_command(PluginManifest *man)
{
    const PluginRun *first = NULL;
    size_t i = 0;
    bool any_persistent = false;

    for (i = 0; i < man->nentries; i++) {
        if (!man->entries[i].run.persistent) {
            continue;
        }
        any_persistent = true;
        if (first == NULL) {
            first = &man->entries[i].run;
            continue;
        }
        if (!commands_equal(first, &man->entries[i].run)) {
            (void)add_error(man, "plugin_manifest_invalid", "/run/command", "R2.10",
                            "plugin.json persistent entries must use the same command.",
                            "Use one command for every persistent entry.");
            break;
        }
    }
    if (man->backfill && !any_persistent) {
        (void)add_error(man, "plugin_manifest_invalid", "/backfill", "R2.17",
                        "plugin.json backfill needs a persistent entry.",
                        "Add a persistent action or filter.");
    }
}

static void parse_backfill(PluginManifest *man, const JsonValue *value)
{
    bool repeated = false;
    const JsonValue *enabled = NULL;
    const JsonValue *entries = NULL;
    const JsonValue *size_value = NULL;
    long long number = 0;
    char text[NORM_MEASURE_CANON_CAP];

    if (value == NULL) {
        man->max_batch_entries = BATCH_ENTRIES_DEFAULT;
        man->max_batch_bytes = BATCH_BYTES_MAX;
        return;
    }
    if (value->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", "/backfill", "R2.17",
                        "plugin.json backfill must be an object.", "Use an object.");
        return;
    }
    note_unknown_members(man, value, "/backfill", k_backfill_known,
                         sizeof(k_backfill_known) / sizeof(k_backfill_known[0]), false);
    enabled = member_value(value, "enabled", &repeated);
    if (enabled == NULL || enabled->type != JSON_BOOL) {
        (void)add_error(man, "plugin_manifest_invalid", "/backfill/enabled", "R2.17",
                        "plugin.json backfill.enabled must be true or false.", "Use a boolean.");
        return;
    }
    man->backfill = enabled->u.boolean;
    entries = member_value(value, "max_batch_entries", &repeated);
    man->max_batch_entries = BATCH_ENTRIES_DEFAULT;
    if (entries != NULL) {
        if (!json_whole(entries, &number) || number < 1 || number > BATCH_ENTRIES_MAX) {
            (void)add_error(man, "plugin_manifest_invalid", "/backfill/max_batch_entries", "R2.18",
                            "plugin.json max_batch_entries must be from 1 to 100.",
                            "Use a whole number from 1 to 100.");
        } else {
            man->max_batch_entries = (int)number;
        }
    }
    size_value = member_value(value, "max_batch_size", &repeated);
    man->max_batch_bytes = BATCH_BYTES_MAX;
    if (size_value != NULL) {
        long long bytes = 0;

        if (!json_string(size_value, text, sizeof(text)) || !size_bytes(text, &bytes) ||
            bytes < 1 || bytes > BATCH_BYTES_MAX) {
            (void)add_error(man, "plugin_manifest_invalid", "/backfill/max_batch_size", "R2.18",
                            "plugin.json max_batch_size must be at most 4MiB.",
                            "Use a size up to 4MiB.");
        } else {
            man->max_batch_bytes = bytes;
        }
    }
}

static void parse_root_identity(PluginManifest *man, const JsonValue *root)
{
    bool present = false;
    bool repeated = false;
    const JsonValue *format = member_value(root, "format", &repeated);
    const JsonValue *version = member_value(root, "version", &repeated);
    const JsonValue *protocol = member_value(root, "protocol", &repeated);
    const JsonValue *data_version = member_value(root, "data_version", &repeated);
    const JsonValue *idle = member_value(root, "idle_timeout", &repeated);
    char text[PLUGIN_VER_CAP];
    long long number = 0;
    char message[PLUGIN_ISSUE_CAP];

    if (format == NULL || format->type != JSON_STRING || !json_string(format, text, sizeof(text)) ||
        strcmp(text, "remember-plugin") != 0) {
        (void)add_error(man, "plugin_manifest_invalid", "/format", "R2.2",
                        "plugin.json format must be \"remember-plugin\".",
                        "Set \"format\" to \"remember-plugin\".");
    }
    if (!json_whole(version, &number) || number != MANIFEST_VERSION) {
        snprintf(message, sizeof(message),
                 "plugin.json /version: manifest version %s isn't supported by remember %s "
                 "(supports 1).",
                 (version != NULL && version->type == JSON_NUMBER) ? version->u.number.bytes : "?",
                 REMEMBER_VERSION);
        (void)add_error(man, "plugin_protocol_unsupported", "/version", "R2.4", message,
                        "Upgrade remember, or use a plugin build for protocol 1.");
    }
    if (!json_whole(protocol, &number) || number != PROTOCOL_SUPPORTED) {
        snprintf(message, sizeof(message),
                 "plugin.json /protocol: protocol %s isn't supported by remember %s (supports 1).",
                 (protocol != NULL && protocol->type == JSON_NUMBER) ? protocol->u.number.bytes
                                                                     : "?",
                 REMEMBER_VERSION);
        (void)add_error(man, "plugin_protocol_unsupported", "/protocol", "R2.4", message,
                        "Upgrade remember, or use a plugin build for protocol 1.");
    }
    if (!take_string_member(man, root, "", "name", text, sizeof(text), true, "R2.22", &present)) {
        return;
    }
    parse_name(man, "", "name", text, man->name, sizeof(man->name));
    if (!take_string_member(man, root, "", "plugin_version", man->plugin_version,
                            sizeof(man->plugin_version), true, "R2.2", &present)) {
        return;
    }
    if (!semver_ok(man->plugin_version)) {
        (void)add_error(man, "plugin_manifest_invalid", "/plugin_version", "R2.2",
                        "plugin.json plugin_version must be a SemVer.",
                        "Use a version like 1.0.0.");
    }
    if (take_string_member(man, root, "", "description", man->description, sizeof(man->description),
                           false, "R2.5", &present) &&
        present) {
        man->has_description = true;
        if (code_points(man->description) > (size_t)PLUGIN_TEXT_CAP) {
            (void)add_error(man, "plugin_manifest_invalid", "/description", "R2.5",
                            "plugin.json description is too long.", "Use at most 200 characters.");
        }
    }
    man->data_version = DATA_VERSION_DEFAULT;
    if (data_version != NULL) {
        if (!json_whole(data_version, &number) || number < 1) {
            (void)add_error(man, "plugin_manifest_invalid", "/data_version", "R2.14",
                            "plugin.json data_version must be a whole number from 1.",
                            "Use a whole number from 1.");
        } else {
            man->data_version = (int)number;
        }
    }
    if (idle != NULL) {
        if (!json_string(idle, text, sizeof(text)) || !duration_ms(text, &man->idle_timeout_ms)) {
            (void)add_error(man, "plugin_manifest_invalid", "/idle_timeout", "R2.20",
                            "plugin.json idle_timeout must be a duration.", "Use a duration.");
        } else {
            man->has_idle_timeout = true;
        }
    }
}

static void reject_closed_root(PluginManifest *man, const JsonValue *root)
{
    size_t i = 0;

    for (i = 0; i < root->u.object.n; i++) {
        const char *key = root->u.object.members[i].key;

        if (strcmp(key, "run") == 0 || strcmp(key, "permissions") == 0 ||
            strcmp(key, "filter") == 0) {
            char path[PLUGIN_PATH_CAP];
            char message[PLUGIN_ISSUE_CAP];

            snprintf(path, sizeof(path), "/%s", key);
            snprintf(message, sizeof(message), "plugin.json %s: \"%s\" isn't a manifest field.",
                     path, key);
            (void)add_error(man, "plugin_manifest_invalid", path, "R2.5", message,
                            "Put entries in actions or filters.");
        }
    }
}

static PluginParseStatus status_of(const PluginManifest *man)
{
    size_t i = 0;

    for (i = 0; i < man->nerrors; i++) {
        if (strcmp(man->errors[i].code, "plugin_protocol_unsupported") == 0) {
            return PLUGIN_PARSE_UNSUPPORTED;
        }
    }
    if (man->nerrors > 0U) {
        return PLUGIN_PARSE_INVALID;
    }
    return PLUGIN_PARSE_OK;
}

/* cppcheck-suppress staticFunction ; public API */
PluginParseStatus plugin_manifest_parse(const char *text, size_t len, PluginManifest **out)
{
    JsonValue *root = NULL;
    JsonReadStatus read = JSONREAD_OK;
    PluginManifest *man = NULL;
    bool repeated = false;
    const JsonValue *actions = NULL;
    const JsonValue *filters = NULL;
    const JsonValue *settings = NULL;
    const JsonValue *backfill = NULL;

    if (out == NULL) {
        return PLUGIN_PARSE_SYNTAX;
    }
    *out = NULL;
    man = (PluginManifest *)calloc(1, sizeof(*man));
    if (man == NULL) {
        return PLUGIN_PARSE_OOM;
    }
    if (text == NULL) {
        (void)add_error(man, "plugin_manifest_invalid", "", "R2.2", "plugin.json isn't valid JSON.",
                        "Fix the JSON in plugin.json.");
        *out = man;
        return PLUGIN_PARSE_SYNTAX;
    }
    read = jsonread_parse(text, len, &root);
    if (read == JSONREAD_ERR_OOM) {
        free(man);
        return PLUGIN_PARSE_OOM;
    }
    if (read != JSONREAD_OK || root == NULL || root->type != JSON_OBJECT) {
        (void)add_error(man, "plugin_manifest_invalid", "", "R2.2", "plugin.json isn't valid JSON.",
                        "Fix the JSON in plugin.json.");
        jsonread_free(root);
        *out = man;
        return PLUGIN_PARSE_SYNTAX;
    }
    reject_closed_root(man, root);
    note_unknown_members(man, root, "", k_root_known,
                         sizeof(k_root_known) / sizeof(k_root_known[0]), false);
    parse_root_identity(man, root);
    backfill = member_value(root, "backfill", &repeated);
    parse_backfill(man, backfill);
    actions = member_value(root, "actions", &repeated);
    filters = member_value(root, "filters", &repeated);
    if (actions == NULL && filters == NULL) {
        (void)add_error(man, "plugin_manifest_invalid", "", "R2.5",
                        "plugin.json needs actions or filters.", "Add an action or a filter.");
    }
    parse_entry_list(man, actions, "/actions", false);
    parse_entry_list(man, filters, "/filters", true);
    settings = member_value(root, "settings", &repeated);
    if (settings != NULL && settings->type == JSON_ARRAY) {
        size_t i = 0;

        for (i = 0; i < settings->u.array.n && man->nsettings < (size_t)PLUGIN_SETTINGS_MAX; i++) {
            char child[PLUGIN_PATH_CAP];

            snprintf(child, sizeof(child), "/settings/%zu", i);
            parse_setting(man, settings->u.array.items[i], child, &man->settings[man->nsettings]);
            man->nsettings += 1U;
        }
        if (i < settings->u.array.n) {
            (void)add_error(man, "plugin_manifest_invalid", "/settings", "R2.11",
                            "plugin.json has more settings than remember can hold.", "Use fewer.");
        }
    } else if (settings != NULL) {
        (void)add_error(man, "plugin_manifest_invalid", "/settings", "R2.11",
                        "plugin.json settings must be a list.", "Use a list.");
    }
    check_persistent_command(man);
    jsonread_free(root);
    *out = man;
    return status_of(man);
}

/* cppcheck-suppress staticFunction ; public API */
void plugin_manifest_free(PluginManifest *manifest)
{
    free(manifest);
}

static void rebind_slot(GenSlot *slot)
{
    size_t i = 0;

    slot->spec.key = slot->key;
    slot->spec.default_text = slot->has_default ? slot->default_text : NULL;
    slot->spec.description = slot->description;
    slot->spec.related = NULL;
    slot->spec.values = NULL;
    slot->spec.nvalues = 0U;
    for (i = 0; i < (size_t)PLUGIN_VALUES_MAX && slot->value_text[i][0] != '\0'; i++) {
        slot->value_ptr[i] = slot->value_text[i];
    }
    if (i > 0U) {
        slot->spec.values = slot->value_ptr;
        slot->spec.nvalues = i;
    }
}

static void ensure_builtin(void)
{
    GenSlot *slot = NULL;

    if (g_builtin) {
        return;
    }
    g_builtin = true;
    slot = &g_slots[g_slot_count];
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->key, sizeof(slot->key), "%s", "plugin.hybrid.enabled");
    snprintf(slot->default_text, sizeof(slot->default_text), "%s", "false");
    snprintf(slot->description, sizeof(slot->description), "%s", k_enabled_description);
    slot->has_default = true;
    slot->spec.type = SETTING_BOOLEAN;
    slot->spec.allow_user = true;
    slot->spec.allow_brain = true;
    rebind_slot(slot);
    g_slot_count += 1U;
    g_generation += 1U;
}

/* cppcheck-suppress staticFunction ; public API */
void plugin_registry_reset(void)
{
    g_slot_count = 0U;
    g_builtin = false;
    g_generation += 1U;
    ensure_builtin();
}

/* cppcheck-suppress staticFunction ; public API */
unsigned plugin_registry_generation(void)
{
    ensure_builtin();
    return g_generation;
}

/* cppcheck-suppress staticFunction ; public API */
size_t plugin_generated_count(void)
{
    ensure_builtin();
    return g_slot_count;
}

/* cppcheck-suppress staticFunction ; public API */
const SettingSpec *plugin_generated_at(size_t index)
{
    ensure_builtin();
    if (index >= g_slot_count) {
        return NULL;
    }
    return &g_slots[index].spec;
}

/* cppcheck-suppress staticFunction ; public API */
bool plugin_name_installed(const char *name)
{
    char key[SETTING_KEY_MAX + 1];
    size_t i = 0;

    ensure_builtin();
    if (!plugin_name_ok(name)) {
        return false;
    }
    snprintf(key, sizeof(key), "plugin.%s.enabled", name);
    for (i = 0; i < g_slot_count; i++) {
        if (strcmp(g_slots[i].key, key) == 0) {
            return true;
        }
    }
    return false;
}

static void drop_plugin_keys(const char *name)
{
    char prefix[SETTING_KEY_MAX + 1];
    size_t i = 0;
    size_t prefix_len = 0;

    snprintf(prefix, sizeof(prefix), "plugin.%s.", name);
    prefix_len = strlen(prefix);
    while (i < g_slot_count) {
        if (strncmp(g_slots[i].key, prefix, prefix_len) == 0) {
            if (i + 1U < g_slot_count) {
                g_slots[i] = g_slots[g_slot_count - 1U];
                rebind_slot(&g_slots[i]);
            }
            g_slot_count -= 1U;
            continue;
        }
        i++;
    }
}

static bool fill_enabled(GenSlot *slot, const char *name)
{
    memset(slot, 0, sizeof(*slot));
    if (snprintf(slot->key, sizeof(slot->key), "plugin.%s.enabled", name) >=
        (int)sizeof(slot->key)) {
        return false;
    }
    snprintf(slot->default_text, sizeof(slot->default_text), "%s", "false");
    snprintf(slot->description, sizeof(slot->description), "%s", k_enabled_description);
    slot->has_default = true;
    slot->spec.type = SETTING_BOOLEAN;
    slot->spec.allow_user = true;
    slot->spec.allow_brain = true;
    rebind_slot(slot);
    return true;
}

static bool fill_decl(GenSlot *slot, const char *plugin, const PluginSettingDecl *decl)
{
    size_t i = 0;

    memset(slot, 0, sizeof(*slot));
    if (snprintf(slot->key, sizeof(slot->key), "plugin.%s.%s", plugin, decl->key) >=
        (int)sizeof(slot->key)) {
        return false;
    }
    snprintf(slot->description, sizeof(slot->description), "%s", decl->description);
    if (decl->has_default) {
        snprintf(slot->default_text, sizeof(slot->default_text), "%s", decl->default_text);
        slot->has_default = true;
    }
    slot->spec.type = decl->type;
    slot->spec.allow_user = decl->allow_user;
    slot->spec.allow_brain = decl->allow_brain;
    slot->spec.min_value = decl->min_value;
    slot->spec.max_value = decl->max_value;
    slot->spec.max_items = decl->max_items;
    for (i = 0; i < decl->nvalues && i < (size_t)PLUGIN_VALUES_MAX; i++) {
        snprintf(slot->value_text[i], PLUGIN_VALUE_CAP, "%s", decl->values[i]);
    }
    rebind_slot(slot);
    return true;
}

/* cppcheck-suppress staticFunction ; public API */
bool plugin_registry_add(const PluginManifest *manifest)
{
    size_t need = 0;
    size_t i = 0;

    ensure_builtin();
    if (manifest == NULL || manifest->nerrors > 0U || !plugin_name_ok(manifest->name)) {
        return false;
    }
    if (strcmp(manifest->name, "hybrid") == 0) {
        return false;
    }
    need = 1U + manifest->nsettings;
    drop_plugin_keys(manifest->name);
    if (g_slot_count + need > (size_t)PLUGIN_GEN_MAX) {
        return false;
    }
    if (!fill_enabled(&g_slots[g_slot_count], manifest->name)) {
        return false;
    }
    g_slot_count += 1U;
    for (i = 0; i < manifest->nsettings; i++) {
        if (!fill_decl(&g_slots[g_slot_count], manifest->name, &manifest->settings[i])) {
            return false;
        }
        g_slot_count += 1U;
    }
    g_generation += 1U;
    return true;
}
