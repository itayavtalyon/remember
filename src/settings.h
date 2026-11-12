#ifndef REMEMBER_SETTINGS_H
#define REMEMBER_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>

/* A full key is at most 96 characters (007). */
enum { SETTING_KEY_MAX = 96 };

typedef enum SettingType {
    SETTING_INTEGER = 0,
    SETTING_DURATION,
    SETTING_STRING,      /* credential helper id */
    SETTING_STRING_LIST, /* bucket prefixes */
    SETTING_BOOLEAN,
    SETTING_ENUM,
    SETTING_SIZE,
    SETTING_TEXT,      /* a plugin string setting */
    SETTING_TEXT_LIST  /* a plugin string_list setting */
} SettingType;

/* One registry row. min/max are milliseconds for a duration, bytes for a
   size, and the integer itself for an integer. Both 0 means the type has
   no numeric range. default_text is NULL when the row has no single stored
   default. Prefixes still resolve to project: and status: with no row
   written until set. values is NULL when the type is not an enum.
   max_items 0 means a list has no count cap beyond the value-size cap. */
typedef struct SettingSpec {
    const char *key;
    const char *default_text;
    /* The explain line (C-13, decision:plan20-explain-description-drafts). */
    const char *description;
    /* One related key or NULL (decision:plan20-empty-list-related). */
    const char *related;
    const char *const *values;
    long long min_value;
    long long max_value;
    size_t nvalues;
    int max_items;
    SettingType type;
    bool allow_brain;
    bool allow_user;
    char pad_[6]; /* explicit tail padding (kept -Wpadded-clean) */
} SettingSpec;

/* Rewrite '-' to '_' and require namespace '.' segment { '.' segment }
   with 1 to 3 segments after the namespace. Each segment is
   [a-z][a-z0-9_]{0,39}. False clears out when out_cap > 0. */
bool setting_key_fold(const char *src, char *out, size_t out_cap);

/* ^(0|[1-9][0-9]*)$ and the value fits in long long. */
bool setting_integer(const char *src, long long *out);

const SettingSpec *setting_registry(size_t *count);

/* Fold, then the registry row. NULL when the text is not one of those keys. */
const SettingSpec *setting_by_key(const char *typed);

/* Inner bytes of a JSON string with no escapes and no controls.
   False when text is not that shape or does not fit inner_cap. */
bool setting_quoted_plain(const char *text, char *inner, size_t inner_cap);

/* Stored JSON is at most 16 KiB (007 ST-4.4). CAP is that plus a NUL and
   enough bytes for the buffer to stay 4-byte aligned. */
enum {
    SETTING_VALUE_MAX = 16384,
    SETTING_VALUE_CAP = 16388,
    SETTING_ROW_QUOTA = 256,
    SETTING_HISTORY_KEEP = 50,
    /* One canonical actor (ACTOR_JSON_CAP) and one 24-character UTC stamp. */
    SETTING_ACTOR_CAP = 96,
    SETTING_AT_CAP = 32
};

typedef enum SettingStatus {
    SETTING_OK = 0,
    SETTING_ERR_UNKNOWN, /* setting_unknown */
    SETTING_ERR_INVALID, /* setting_invalid_value */
    SETTING_ERR_RANGE,   /* setting_out_of_range */
    SETTING_ERR_SCOPE,   /* setting_scope_mismatch */
    SETTING_ERR_QUOTA,   /* quota_exceeded */
    SETTING_ERR_STORE,   /* brain or user.db failure; err holds that sentence */
    SETTING_ERR_DOCUMENT /* import_parse: the file is not a settings document */
} SettingStatus;

typedef enum SettingLayer {
    SETTING_LAYER_AUTO = 0, /* user, unless the key allows only the brain */
    SETTING_LAYER_USER,
    SETTING_LAYER_BRAIN
} SettingLayer;

typedef enum SettingFrom {
    SETTING_FROM_DEFAULT = 0,
    SETTING_FROM_USER,
    SETTING_FROM_BRAIN,
    SETTING_FROM_FLAG
} SettingFrom;

/* One set. items are the typed values, one per string_list element.
   updated_by NULL stores {"kind":"human","id":null}. */
typedef struct {
    const char *key;
    const char *const *items;
    const char *updated_by;
    size_t nitems;
    SettingLayer layer;
    char pad_[4];
} SettingWrite;

typedef struct {
    SettingStatus status;
    SettingLayer layer;
    bool changed;
    char pad_[3];
} SettingWriteResult;

/* value is the effective JSON. user_live and brain_live mean a stored row's
   value fit. A tombstone is not live. A live row in a layer the key does not
   allow still has its value here; setting_pick ignores that layer. Stamps are
   empty unless that layer is live. */
typedef struct {
    char value[SETTING_VALUE_CAP];
    char user_value[SETTING_VALUE_CAP];
    char brain_value[SETTING_VALUE_CAP];
    char user_by[SETTING_ACTOR_CAP];
    char brain_by[SETTING_ACTOR_CAP];
    char user_at[SETTING_AT_CAP];
    char brain_at[SETTING_AT_CAP];
    SettingStatus status;
    SettingFrom from;
    bool user_live;
    bool brain_live;
    char pad_[2];
} SettingRead;

/* Local calendar fields for "21 Oct at 10:04". month is 1..12. utc_suffix
   appends " UTC" when the zone could not be read (ST-7.16). */
typedef struct {
    int year;
    int month;
    int day;
    int hour;
    int minute;
    int year_now;
    bool utc_suffix;
    char pad_[3];
} SettingWhen;

/* Locked error code, or "" when the status has no settings code. */
const char *setting_status_code(SettingStatus st);

/* [a-z][a-z0-9_-]{0,39}. The credential helper id grammar (G2-01). */
bool helper_id_ok(const char *src);

/* Fold the key and choose the layer a set or reset writes. */
SettingStatus setting_choose_layer(const char *key, SettingLayer requested,
                                   const SettingSpec **spec_out, SettingLayer *layer_out, char *err,
                                   size_t errlen);

/* Fold the key, check the layer, and write the canonical JSON value.
   Refusals leave err empty; only a store failure writes it. */
SettingStatus setting_prepare(const char *key, const char *const *items, size_t nitems,
                              SettingLayer requested, char *json, size_t json_cap,
                              const SettingSpec **spec_out, SettingLayer *layer_out, char *err,
                              size_t errlen);

/* SETTING_ERR_INVALID when a bucket prefix item is refused: *item is its
   index, and *other the earlier item it repeats, or SIZE_MAX when the item
   isn't a prefix at all. The caller words the sentence from its own items. */
SettingStatus setting_prefix_issue(const char *const *items, size_t nitems, size_t *item,
                                   size_t *other);

/* Last layer with a value wins. A NULL layer pointer, or a layer the key
   does not allow, is no row. Copies the winning JSON into out. An unset key
   with no default leaves out empty. */
SettingFrom setting_pick(const SettingSpec *spec, const char *user_json, const char *brain_json,
                         const char *flag_json, char *out, size_t out_cap);

/* Canonical JSON of the compiled default. False leaves out empty. */
bool setting_default_json(const SettingSpec *spec, char *out, size_t cap);

/* "21 Oct at 10:04", with the year when it is not year_now, and " UTC" when
   utc_suffix is set. False when the fields are not a date or buf is short. */
bool setting_format_when(SettingWhen when, char *buf, size_t cap);

/* The one full key ST-1.5 would name, or NULL when there is not exactly one.
   Two or three candidates have no approved sentence. */
const char *setting_suggestion(const char *typed);

#endif /* REMEMBER_SETTINGS_H */
