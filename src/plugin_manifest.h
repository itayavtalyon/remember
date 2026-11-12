#ifndef REMEMBER_PLUGIN_MANIFEST_H
#define REMEMBER_PLUGIN_MANIFEST_H

#include "settings.h"

#include <stdbool.h>
#include <stddef.h>

/* plugin.json (PP R2). Names are ^[a-z][a-z0-9_]{0,39}$. A hyphen is
   plugin_manifest_invalid and prints C-36. The registry rows for an
   installed manifest are plan 25, not plan 20 (ST-5.7, ST-5.9). */

enum {
    PLUGIN_NAME_CAP = 40,
    PLUGIN_TEXT_CAP = 200,
    PLUGIN_VER_CAP = 64,
    PLUGIN_ARG_CAP = 256,
    PLUGIN_ARGS_MAX = 8,
    PLUGIN_NEEDS_MAX = 16,
    PLUGIN_NEED_CAP = 96,
    PLUGIN_EVENTS_MAX = 8,
    PLUGIN_EVENT_CAP = 32,
    PLUGIN_ENTRIES_MAX = 16,
    PLUGIN_SETTINGS_MAX = 16,
    PLUGIN_ISSUE_CAP = 240,
    PLUGIN_PATH_CAP = 80,
    PLUGIN_VALUES_MAX = 8,
    PLUGIN_VALUE_CAP = 64,
    PLUGIN_TAGS_MAX = 8,
    PLUGIN_TAG_CAP = 64,
    PLUGIN_ACTORS_MAX = 5,
    PLUGIN_ACTOR_CAP = 16,
    PLUGIN_BINS_MAX = 3,
    PLUGIN_BIN_CAP = 16,
    PLUGIN_CAUSE_MAX = 8,
    PLUGIN_CAUSE_CAP = 80,
    PLUGIN_ORIGINS_MAX = 3,
    PLUGIN_ORIGIN_CAP = 8,
    PLUGIN_POINT_CAP = 32,
    PLUGIN_DEFAULT_CAP = 512
};

typedef enum PluginParseStatus {
    PLUGIN_PARSE_OK = 0,
    PLUGIN_PARSE_INVALID,     /* plugin_manifest_invalid */
    PLUGIN_PARSE_UNSUPPORTED, /* plugin_protocol_unsupported */
    PLUGIN_PARSE_SYNTAX,
    PLUGIN_PARSE_OOM
} PluginParseStatus;

/* Heap strings sized to what they hold: a hostile key or value is echoed
   whole, never cut (standard:c). code and rule point at literals. */
typedef struct PluginError {
    const char *code;
    const char *rule;
    char *path;
    char *message;
    char *fix;
} PluginError;

/* An unknown field on an open object (R2.6). plugin add prints C-35.
   path is the JSON Pointer of the object that holds the field. */
typedef struct PluginUnknown {
    char *path;
    char *field;
} PluginUnknown;

typedef struct PluginRun {
    char argv[PLUGIN_ARGS_MAX][PLUGIN_ARG_CAP];
    size_t argc;
    long long timeout_ms;
    bool persistent;
    bool has_timeout;
    char pad_[6];
} PluginRun;

typedef struct PluginEntry {
    PluginRun run;
    long long budget_ms;
    long long grace_ms;
    size_t nevents;
    size_t nneeds;
    size_t n_tags_any;
    size_t n_tags_all;
    size_t n_created_by;
    size_t n_updated_by;
    size_t n_bins;
    size_t n_not_caused_by;
    size_t n_origins;
    int priority;
    bool is_filter;
    bool all_events;
    bool has_match_before;
    bool match_before;
    bool origins_set;
    char pad_[3];
    char name[PLUGIN_NAME_CAP + 1];
    char events[PLUGIN_EVENTS_MAX][PLUGIN_EVENT_CAP];
    char point[PLUGIN_POINT_CAP];
    char needs[PLUGIN_NEEDS_MAX][PLUGIN_NEED_CAP];
    char tags_any[PLUGIN_TAGS_MAX][PLUGIN_TAG_CAP];
    char tags_all[PLUGIN_TAGS_MAX][PLUGIN_TAG_CAP];
    char created_by[PLUGIN_ACTORS_MAX][PLUGIN_ACTOR_CAP];
    char updated_by[PLUGIN_ACTORS_MAX][PLUGIN_ACTOR_CAP];
    char bins[PLUGIN_BINS_MAX][PLUGIN_BIN_CAP];
    char not_caused_by[PLUGIN_CAUSE_MAX][PLUGIN_CAUSE_CAP];
    char origins[PLUGIN_ORIGINS_MAX][PLUGIN_ORIGIN_CAP];
    char tail_[3];
} PluginEntry;

typedef struct PluginSettingDecl {
    long long min_value;
    long long max_value;
    size_t nvalues;
    int max_items;
    SettingType type;
    bool has_default;
    bool has_range;
    bool allow_user;
    bool allow_brain;
    char pad_[4];
    char key[PLUGIN_NAME_CAP + 1];
    char description[PLUGIN_TEXT_CAP + 1];
    char default_text[PLUGIN_DEFAULT_CAP];
    char values[PLUGIN_VALUES_MAX][PLUGIN_VALUE_CAP];
    char tail_[6];
} PluginSettingDecl;

typedef struct PluginManifest {
    PluginEntry entries[PLUGIN_ENTRIES_MAX];
    PluginSettingDecl settings[PLUGIN_SETTINGS_MAX];
    PluginError *errors;     /* every error, in document order (R2.5a) */
    PluginUnknown *warnings; /* every unknown field on an open object */
    size_t nentries;
    size_t nsettings;
    size_t nerrors;
    size_t nwarnings;
    size_t errors_cap;
    size_t warnings_cap;
    long long idle_timeout_ms;
    long long max_batch_bytes;
    int data_version;
    int max_batch_entries;
    bool has_idle_timeout;
    bool backfill;
    bool has_description;
    bool oom;
    char pad_[4];
    char name[PLUGIN_NAME_CAP + 1];
    char plugin_version[PLUGIN_VER_CAP];
    char description[PLUGIN_TEXT_CAP + 1];
    char tail_[6];
} PluginManifest;

/* *out is a heap manifest the caller frees, including when the status is
   not OK. *out is NULL only on PLUGIN_PARSE_OOM. text is one JSON value. */
PluginParseStatus plugin_manifest_parse(const char *text, size_t len, PluginManifest **out);

void plugin_manifest_free(PluginManifest *manifest);

/* True when every character matches the settings segment (ST-1.1). */
bool plugin_name_ok(const char *text);

/* Built-in hybrid plus manifests passed to plugin_registry_add. */
void plugin_registry_reset(void);
unsigned plugin_registry_generation(void);
size_t plugin_generated_count(void);
const SettingSpec *plugin_generated_at(size_t index);
bool plugin_name_installed(const char *name);

/* Copies enabled and each settings item into the registry. False when the
   manifest has errors, the name is the built-in hybrid, or the table is full.
   A second add of the same name replaces that plugin's keys. */
bool plugin_registry_add(const PluginManifest *manifest);

#endif /* REMEMBER_PLUGIN_MANIFEST_H */
