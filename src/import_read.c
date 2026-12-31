#include "import_read.h"
#include "import_reader.h"

#include "fileio.h"
#include "import_validate.h"
#include "jsonread.h"
#include "normalize.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "test_alloc.h" /* IWYU pragma: keep */

enum { DECIMAL_BASE = 10, IMPORT_FIRST_CAP = 32 };

char *import_dup_bytes(const char *s, size_t n)
{
    char *out = (char *)malloc(n + 1U);

    if (out == NULL) {
        return NULL;
    }
    memcpy(out, s, n);
    out[n] = '\0';
    return out;
}

static char *dup_cstr(const char *s)
{
    if (s == NULL) {
        return NULL;
    }
    return import_dup_bytes(s, strlen(s));
}

const char *import_basename_of(const char *path)
{
    const char *slash = NULL;
    const char *p = path;

    if (path == NULL) {
        return "";
    }
    for (; *p != '\0'; p++) {
        if (*p == '/') {
            slash = p;
        }
    }
    return (slash != NULL) ? (slash + 1) : path;
}

void *import_regrow(void *old, ImportRegrow bytes)
{
    void *out = malloc((bytes.want > 0U) ? bytes.want : 1U);

    if (out == NULL) {
        return NULL;
    }
    if (bytes.have > 0U) {
        (void)memcpy(out, old, (bytes.have < bytes.want) ? bytes.have : bytes.want);
    }
    free(old);
    return out;
}

bool import_entries_grow(ImportDoc *doc, size_t *cap)
{
    ImportMemory *grown = NULL;
    size_t next = 0;

    if (doc->nentries < *cap) {
        return true;
    }
    next = (*cap == 0U) ? (size_t)IMPORT_FIRST_CAP : *cap * 2U;
    grown = (ImportMemory *)import_regrow(
        (void *)doc->entries,
        (ImportRegrow){doc->nentries * sizeof(*grown), next * sizeof(*grown)});
    if (grown == NULL) {
        return false;
    }
    doc->entries = grown;
    *cap = next;
    return true;
}

char *import_source_name(const char *path)
{
    size_t end = strlen(path);
    size_t start = 0;

    while (end > 1U && path[end - 1U] == '/') {
        end--;
    }
    for (start = end; start > 0U && path[start - 1U] != '/'; start--) {
    }
    return import_dup_bytes(path + start, end - start);
}

static bool name_in(const char *key, const char *const *names)
{
    for (; *names != NULL; names++) {
        if (strcmp(key, *names) == 0) {
            return true;
        }
    }
    return false;
}

static bool known_export_root(const char *key)
{
    static const char *const names[] = {"format", "version",  "brain_id", "exported_at",
                                        "engine", "schema",   "bins",     "entries",
                                        "links",  "settings", NULL};
    return name_in(key, names);
}

static bool known_entry_field(const char *key)
{
    static const char *const names[] = {"id",         "key",        "body",       "tags",
                                        "created_by", "updated_by", "created_at", "updated_at",
                                        "expires_at", "deleted_at", "bin",        "version_vector",
                                        NULL};
    return name_in(key, names);
}

static bool known_link_field(const char *key)
{
    static const char *const names[] = {"from",       "to",         "kind", "created_at",
                                        "updated_at", "deleted_at", "id",   "version_vector",
                                        NULL};
    return name_in(key, names);
}

static char *first_unknown_in_object(const JsonValue *obj, bool (*known)(const char *))
{
    size_t i = 0;

    if (obj == NULL || obj->type != JSON_OBJECT || known == NULL) {
        return NULL;
    }
    for (i = 0; i < obj->u.object.n; i++) {
        const char *key = obj->u.object.members[i].key;

        if (key != NULL && !known(key)) {
            return dup_cstr(key);
        }
    }
    return NULL;
}

static void free_tags(char **tags, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        free(tags[i]);
    }
    free((void *)tags);
}

static void memory_free(ImportMemory *m)
{
    if (m == NULL) {
        return;
    }
    free(m->id);
    free(m->key);
    free(m->body);
    free_tags(m->tags, m->ntags);
    free(m->created_by);
    free(m->created_at);
    free(m->updated_at);
    free(m->expires_at);
    free(m->deleted_at);
    free(m->version_vector);
    free(m->file);
    memset(m, 0, sizeof(*m));
}

static void link_free(ImportLink *l)
{
    if (l == NULL) {
        return;
    }
    free(l->from);
    free(l->to);
    free(l->kind);
    free(l->created_at);
    free(l->updated_at);
    free(l->deleted_at);
    free(l->file);
    memset(l, 0, sizeof(*l));
}

void import_doc_free(ImportDoc *doc)
{
    size_t i = 0;

    if (doc == NULL) {
        return;
    }
    free(doc->brain_id);
    for (i = 0; i < doc->nentries; i++) {
        memory_free(&doc->entries[i]);
    }
    free(doc->entries);
    for (i = 0; i < doc->nlinks; i++) {
        link_free(&doc->links[i]);
    }
    free(doc->links);
    for (i = 0; i < doc->nskipped; i++) {
        free(doc->skipped[i].name);
    }
    free(doc->skipped);
    free(doc->settings_doc);
    free(doc->unknown_field);
    free(doc->parse_message);
    free(doc->parse_fix);
    free(doc->io_path);
    free(doc->settings_path);
    memset(doc, 0, sizeof(*doc));
}

static char *msg_not_export(const char *base)
{
    return str_fmt("\"%s\" isn't a remember export.", base);
}

static char *msg_version_too_new(const char *base, long long ver)
{
    return str_fmt("\"%s\" is remember-export version %lld; this remember reads version 1.", base,
                   ver);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the message, then its fix
static void set_parse(ImportDoc *doc, char *message, char *fix)
{
    free(doc->parse_message);
    free(doc->parse_fix);
    doc->parse_message = message;
    doc->parse_fix = fix;
}

static char *json_string_dup(const JsonValue *v)
{
    if (v == NULL || v->type != JSON_STRING || v->u.string.bytes == NULL) {
        return NULL;
    }
    return import_dup_bytes(v->u.string.bytes, v->u.string.len);
}

typedef enum { FIELD_OK, FIELD_BAD, FIELD_OOM } FieldStatus;

/* An optional string member: absent or null leaves *out NULL. */
static FieldStatus optional_string(const JsonValue *v, char **out)
{
    *out = NULL;
    if (v == NULL || v->type == JSON_NULL) {
        return FIELD_OK;
    }
    if (v->type != JSON_STRING) {
        return FIELD_BAD;
    }
    *out = json_string_dup(v);
    return (*out == NULL) ? FIELD_OOM : FIELD_OK;
}

/* Compact actor JSON from a {kind,id} object. NULL if absent; *invalid when
   the shape is wrong (or out of memory: a bad record either way). */
static char *actor_from_value(const JsonValue *v, bool *invalid)
{
    char buf[ACTOR_JSON_CAP];
    char *kind = NULL;
    char *id = NULL;
    char *out = NULL;

    *invalid = false;
    if (v == NULL || v->type == JSON_NULL) {
        return NULL;
    }
    if (v->type == JSON_OBJECT && optional_string(jsonread_member(v, "kind"), &kind) == FIELD_OK &&
        kind != NULL && optional_string(jsonread_member(v, "id"), &id) == FIELD_OK &&
        actor_json((Actor){.kind = kind, .id = id}, buf, sizeof(buf)) == ACTOR_OK) {
        out = dup_cstr(buf);
    }
    free(kind);
    free(id);
    if (out == NULL) {
        *invalid = true;
    }
    return out;
}

/* Compact VV object text; NULL if absent. Sets *invalid on bad shape. */
static char *vv_from_value(const JsonValue *v, bool *invalid)
{
    char buf[REMEMBER_VV_TEXT_MAX];
    size_t n = 1;
    size_t i = 0;

    *invalid = true;
    if (v == NULL || v->type == JSON_NULL) {
        *invalid = false;
        return NULL;
    }
    if (v->type != JSON_OBJECT) {
        return NULL;
    }
    buf[0] = '{';
    for (i = 0; i < v->u.object.n; i++) {
        const JsonMember *m = &v->u.object.members[i];
        char id_buf[IMPORT_UUID_BUF];
        int wrote = 0;

        /* A counter is a JSON integer greater than 0 (plan 23); the canonical
           check in validate rejects fractions, exponents and signs. */
        if (m->key == NULL || !import_uuid_normalize(m->key, id_buf) || m->value == NULL ||
            m->value->type != JSON_NUMBER || strcmp(m->value->u.number.bytes, "0") == 0) {
            return NULL;
        }
        wrote = snprintf(buf + n, sizeof(buf) - n, "%s\"%s\":%s", (i > 0U) ? "," : "", id_buf,
                         m->value->u.number.bytes);
        if (wrote < 0 || (size_t)wrote >= sizeof(buf) - n) {
            return NULL; /* wider than any merge can hold: a bad record (settings A4 rule) */
        }
        n += (size_t)wrote;
    }
    if (n + 1U >= sizeof(buf)) {
        return NULL;
    }
    buf[n++] = '}';
    buf[n] = '\0';
    {
        char *out = import_dup_bytes(buf, n);

        *invalid = (out == NULL); /* out of memory: a bad record, as before */
        return out;
    }
}

/* Tags as an array of strings. false with *invalid on a wrong shape (or out of
   memory: a bad record either way). */
static bool tags_from_value(const JsonValue *v, char ***out_tags, size_t *out_n, bool *invalid)
{
    size_t n = 0;
    char **tags = NULL;

    *out_tags = NULL;
    *out_n = 0;
    *invalid = true;
    if (v == NULL || v->type == JSON_NULL) {
        *invalid = false;
        return true;
    }
    if (v->type != JSON_ARRAY) {
        return false;
    }
    n = v->u.array.n;
    tags = (char **)calloc((n > 0U) ? n : 1U, sizeof(char *));
    if (tags == NULL) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        tags[i] = json_string_dup(v->u.array.items[i]);
        if (tags[i] == NULL) {
            free_tags(tags, i);
            return false;
        }
    }
    *out_tags = tags;
    *out_n = n;
    *invalid = false;
    return true;
}

static bool array_or_absent(const JsonValue *v)
{
    if (v == NULL || v->type == JSON_NULL || v->type == JSON_ARRAY) {
        return true;
    }
    return false;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) qsort's signature
static int cmp_member_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

/* P8: a member name twice in one entry or link. Sorted, so a hostile object
   with many members costs O(n log n). -1 out of memory. */
static int has_duplicate_member(const JsonValue *obj)
{
    size_t n = obj->u.object.n;
    const char **names = NULL;
    size_t i = 0;
    int dup = 0;

    if (n < 2U) {
        return 0;
    }
    names = (const char **)calloc(n, sizeof(*names));
    if (names == NULL) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        names[i] = obj->u.object.members[i].key;
    }
    qsort((void *)names, n, sizeof(*names), cmp_member_name);
    for (i = 1; i < n && dup == 0; i++) {
        dup = strcmp(names[i - 1U], names[i]) == 0;
    }
    free((void *)names);
    return dup;
}

/* Set out bad with "duplicate field" when obj repeats a member. false out of memory. */
static bool check_duplicate_member(const JsonValue *obj, bool *bad, const char **bad_message)
{
    int dup = has_duplicate_member(obj);

    if (dup < 0) {
        return false;
    }
    if (dup > 0) {
        *bad = true;
        *bad_message = "duplicate field";
    }
    return true;
}

/* Mark a memory bad, naming the field at fault; true so callers can return it. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the message, then the field
static bool memory_bad(ImportMemory *out, const char *message, ImportField field)
{
    out->bad = true;
    out->bad_message = message;
    out->bad_field = field;
    return true;
}

/* id, key and body. false out of memory; a wrong type marks out bad. */
static bool memory_strings(const JsonValue *const f[IF_COUNT], ImportMemory *out)
{
    FieldStatus st = optional_string(f[IF_ID], &out->id);

    if (st == FIELD_BAD) {
        return memory_bad(out, "id is not a UUID", IF_ID);
    }
    if (st == FIELD_OK) {
        st = optional_string(f[IF_KEY], &out->key);
        if (st == FIELD_BAD) {
            return memory_bad(out, "invalid key or tag", IF_KEY);
        }
    }
    if (st == FIELD_OK) {
        st = optional_string(f[IF_BODY], &out->body);
        if (st == FIELD_BAD) {
            return memory_bad(out, "body is missing", IF_BODY);
        }
    }
    return st == FIELD_OK;
}

/* tags, created_by, the timestamps and the version vector. */
static bool memory_rest(const JsonValue *const f[IF_COUNT], ImportMemory *out)
{
    bool invalid = false;
    FieldStatus st = FIELD_OK;

    if (!tags_from_value(f[IF_TAGS], &out->tags, &out->ntags, &invalid)) {
        if (invalid) {
            return memory_bad(out, "invalid key or tag", IF_TAGS);
        }
        return false;
    }
    out->created_by = actor_from_value(f[IF_CREATED_BY], &invalid);
    if (invalid) {
        return memory_bad(out, "invalid actor", IF_CREATED_BY);
    }
    st = optional_string(f[IF_CREATED_AT], &out->created_at);
    if (st == FIELD_BAD) {
        return memory_bad(out, "invalid timestamp", IF_CREATED_AT);
    }
    if (st == FIELD_OK) {
        st = optional_string(f[IF_UPDATED_AT], &out->updated_at);
        if (st == FIELD_BAD) {
            return memory_bad(out, "invalid timestamp", IF_UPDATED_AT);
        }
    }
    if (st == FIELD_OK) {
        st = optional_string(f[IF_EXPIRES_AT], &out->expires_at);
        if (st == FIELD_BAD) {
            return memory_bad(out, "invalid timestamp", IF_EXPIRES_AT);
        }
    }
    if (st == FIELD_OK) {
        st = optional_string(f[IF_DELETED_AT], &out->deleted_at);
        if (st == FIELD_BAD) {
            return memory_bad(out, "invalid timestamp", IF_DELETED_AT);
        }
    }
    if (st == FIELD_OOM) {
        return false;
    }
    out->version_vector = vv_from_value(f[IF_VERSION_VECTOR], &invalid);
    if (invalid) {
        return memory_bad(out, "invalid version_vector", IF_VERSION_VECTOR);
    }
    return true;
}

bool import_memory_from_fields(const JsonValue *const f[IF_COUNT], ImportMemory *out)
{
    if (!memory_strings(f, out)) {
        return false;
    }
    if (out->bad) {
        return true;
    }
    return memory_rest(f, out);
}

static bool memory_from_object(const JsonValue *obj, const char *file, ImportMemory *out)
{
    static const char *const names[IF_COUNT] = {
        [IF_ID] = "id",
        [IF_KEY] = "key",
        [IF_BODY] = "body",
        [IF_TAGS] = "tags",
        [IF_CREATED_BY] = "created_by",
        [IF_CREATED_AT] = "created_at",
        [IF_UPDATED_AT] = "updated_at",
        [IF_EXPIRES_AT] = "expires_at",
        [IF_DELETED_AT] = "deleted_at",
        [IF_VERSION_VECTOR] = "version_vector",
    };
    const JsonValue *fields[IF_COUNT] = {NULL};
    size_t i = 0;

    memset(out, 0, sizeof(*out));
    out->line = (obj != NULL) ? obj->line : 1;
    out->file = dup_cstr(file);
    if (out->file == NULL) {
        return false;
    }
    if (obj == NULL || obj->type != JSON_OBJECT) {
        return memory_bad(out, "entry is not an object", IF_NONE);
    }
    if (!check_duplicate_member(obj, &out->bad, &out->bad_message)) {
        return false;
    }
    if (out->bad) {
        return true;
    }
    for (i = (size_t)IF_ID; i < (size_t)IF_COUNT; i++) {
        fields[i] = jsonread_member(obj, names[i]);
    }
    return import_memory_from_fields(fields, out);
}

static bool link_bad(ImportLink *out, const char *message)
{
    out->bad = true;
    out->bad_message = message;
    return true;
}

/* Whether text holds a JSON \u0000 escape (a backslash that is not itself escaped, then u0000),
   wherever the value stops being JSON: the record is bad (decision:2026-12-30-pr96-nul-makes-the-
   record-bad). Known fields are read by the JSON reader, which refuses the escape itself. */
bool import_has_nul_escape(const char *text, size_t len)
{
    static const char k_escape[] = "\\u0000";
    size_t i = 0;

    while (i < len) {
        if (text[i] == '\\') {
            if (i + sizeof k_escape - 1U <= len &&
                memcmp(text + i, k_escape, sizeof k_escape - 1U) == 0) {
                return true;
            }
            i += 2U; /* the backslash and what it escapes */
        } else {
            i++;
        }
    }
    return false;
}

static bool link_from_object(const JsonValue *obj, const char *file, ImportLink *out)
{
    FieldStatus st = FIELD_OK;
    const JsonValue *from = NULL;

    memset(out, 0, sizeof(*out));
    out->line = (obj != NULL) ? obj->line : 1;
    out->file = dup_cstr(file);
    if (out->file == NULL) {
        return false;
    }
    if (obj == NULL || obj->type != JSON_OBJECT) {
        return link_bad(out, "invalid link");
    }
    if (!check_duplicate_member(obj, &out->bad, &out->bad_message)) {
        return false;
    }
    if (out->bad) {
        return true;
    }
    from = jsonread_member(obj, "from");
    if (from != NULL && from->type == JSON_NULL) {
        /* decision:2026-12-30-pr96-null-link-from-is-invalid: a link needs both ends */
        return link_bad(out, "invalid link");
    }
    st = optional_string(from, &out->from);
    if (st == FIELD_OK) {
        st = optional_string(jsonread_member(obj, "to"), &out->to);
    }
    if (st == FIELD_OK) {
        st = optional_string(jsonread_member(obj, "kind"), &out->kind);
    }
    if (st == FIELD_BAD) {
        return link_bad(out, "invalid link");
    }
    if (st == FIELD_OK) {
        st = optional_string(jsonread_member(obj, "created_at"), &out->created_at);
    }
    if (st == FIELD_OK) {
        st = optional_string(jsonread_member(obj, "updated_at"), &out->updated_at);
    }
    if (st == FIELD_OK) {
        st = optional_string(jsonread_member(obj, "deleted_at"), &out->deleted_at);
    }
    if (st == FIELD_BAD) {
        return link_bad(out, "invalid timestamp");
    }
    return st == FIELD_OK;
}

bool import_links_append(ImportDoc *doc, const JsonValue *links, const ImportLinkSource *src)
{
    size_t n = 0;
    size_t i = 0;

    if (links == NULL || links->type != JSON_ARRAY || links->u.array.n == 0U) {
        return true;
    }
    n = links->u.array.n;
    if (doc->nlinks + n > doc->links_cap) {
        size_t next = (doc->links_cap == 0U) ? (size_t)IMPORT_FIRST_CAP : doc->links_cap;
        ImportLink *grown = NULL;

        while (next < doc->nlinks + n) {
            next *= 2U;
        }
        grown = (ImportLink *)import_regrow(
            (void *)doc->links,
            (ImportRegrow){doc->nlinks * sizeof(*grown), next * sizeof(*grown)});
        if (grown == NULL) {
            return false;
        }
        doc->links = grown;
        doc->links_cap = next;
    }
    for (i = 0; i < n; i++) {
        ImportLink *l = &doc->links[doc->nlinks];

        if (!link_from_object(links->u.array.items[i], src->file, l)) {
            link_free(l);
            return false;
        }
        doc->nlinks++;
        l->line = src->line;
        if (!l->bad) {
            /* Always the file's own id: a link object cannot name another memory as its source. */
            free(l->from);
            l->from = dup_cstr(src->from_id);
            if (src->from_id != NULL && l->from == NULL) {
                return false;
            }
        }
    }
    return true;
}

/* The read steps below return 1 to go on, 0 when doc->parse_message is set,
   and -1 out of memory. */

int import_not_export(ImportDoc *doc, const char *base)
{
    set_parse(doc, msg_not_export(base), NULL);
    return 0;
}

/* "format" and "version" (JE-4.1). */
static int read_version(const JsonValue *root, ImportDoc *doc, const char *base)
{
    const JsonValue *v = jsonread_member(root, "format");
    char *end = NULL;
    long long ver = 0;

    if (v == NULL || v->type != JSON_STRING || strcmp(v->u.string.bytes, "remember-export") != 0) {
        return import_not_export(doc, base);
    }
    v = jsonread_member(root, "version");
    if (v == NULL || v->type != JSON_NUMBER) {
        return import_not_export(doc, base);
    }
    ver = strtoll(v->u.number.bytes, &end, DECIMAL_BASE);
    if (end == v->u.number.bytes || *end != '\0') {
        return import_not_export(doc, base);
    }
    doc->version = ver;
    if (ver > 1) {
        doc->version_too_new = true;
        set_parse(doc, msg_version_too_new(base, ver),
                  dup_cstr("Update remember, then try again."));
        return 0;
    }
    if (ver != 1) {
        return import_not_export(doc, base);
    }
    return 1;
}

/* Root checks: shape, version, settings bytes, entries and links shape, brain_id. */
static int read_root(const JsonValue *root, const char *bytes, ImportDoc *doc, const char *base)
{
    const JsonValue *v = NULL;
    char id_buf[IMPORT_UUID_BUF];
    int rc =
        (root->type == JSON_OBJECT) ? read_version(root, doc, base) : import_not_export(doc, base);

    if (rc != 1) {
        return rc;
    }
    v = jsonread_member(root, "settings");
    if (v != NULL && v->type != JSON_OBJECT) {
        /* A present settings member that is not a settings document (ST-8.3a). */
        set_parse(doc, dup_cstr("\"settings\" isn't a settings document."),
                  dup_cstr("Fix the settings object, then try again."));
        return 0;
    }
    if (v != NULL) {
        /* The root member's own bytes, never a same-named member deeper in the file. */
        doc->settings_doc = import_dup_bytes(bytes + v->src_at, v->src_len);
        if (doc->settings_doc == NULL) {
            return -1;
        }
        doc->settings_len = v->src_len;
    }
    /* A wrong root shape is not a remember export
       (decision:plan23-review-g4-shape-is-import-parse). Null means absent (D31). */
    if (!array_or_absent(jsonread_member(root, "entries")) ||
        !array_or_absent(jsonread_member(root, "links"))) {
        return import_not_export(doc, base);
    }
    v = jsonread_member(root, "brain_id");
    if (v == NULL || v->type == JSON_NULL) {
        return 1;
    }
    if (v->type != JSON_STRING || !import_uuid_normalize(v->u.string.bytes, id_buf)) {
        return import_not_export(doc, base);
    }
    doc->brain_id = dup_cstr(id_buf);
    return (doc->brain_id != NULL) ? 1 : -1;
}

/* The entries and links arrays into doc. */
static int read_records(const JsonValue *root, ImportDoc *doc, const char *base)
{
    const JsonValue *v = jsonread_member(root, "entries");

    if (v != NULL && v->type == JSON_ARRAY && v->u.array.n > 0U) {
        doc->entries = (ImportMemory *)calloc(v->u.array.n, sizeof(ImportMemory));
        if (doc->entries == NULL) {
            return -1;
        }
        doc->nentries = v->u.array.n;
        for (size_t i = 0; i < v->u.array.n; i++) {
            if (!memory_from_object(v->u.array.items[i], base, &doc->entries[i])) {
                return -1;
            }
        }
    }
    v = jsonread_member(root, "links");
    if (v != NULL && v->type == JSON_ARRAY && v->u.array.n > 0U) {
        doc->links = (ImportLink *)calloc(v->u.array.n, sizeof(ImportLink));
        if (doc->links == NULL) {
            return -1;
        }
        doc->nlinks = v->u.array.n;
        doc->links_cap = v->u.array.n;
        for (size_t i = 0; i < v->u.array.n; i++) {
            if (!link_from_object(v->u.array.items[i], base, &doc->links[i])) {
                return -1;
            }
        }
    }
    return 1;
}

/* The first unknown member in an array of objects, or NULL. */
static char *first_unknown_in_array(const JsonValue *arr, bool (*known)(const char *))
{
    size_t i = 0;
    char *name = NULL;

    if (arr == NULL || arr->type != JSON_ARRAY) {
        return NULL;
    }
    for (i = 0; i < arr->u.array.n && name == NULL; i++) {
        name = first_unknown_in_object(arr->u.array.items[i], known);
    }
    return name;
}

/* First unknown member wins (JE-4.1 / C-35); sync_id and source are unknown. */
static void find_unknown_field(const JsonValue *root, ImportDoc *doc)
{
    doc->unknown_field = first_unknown_in_object(root, known_export_root);
    if (doc->unknown_field == NULL) {
        doc->unknown_field =
            first_unknown_in_array(jsonread_member(root, "entries"), known_entry_field);
    }
    if (doc->unknown_field == NULL) {
        doc->unknown_field =
            first_unknown_in_array(jsonread_member(root, "links"), known_link_field);
    }
}

int import_read_json(const char *path, ImportDoc *doc, int *sys_errno)
{
    char *bytes = NULL;
    size_t len = 0;
    JsonValue *root = NULL;
    const char *base = NULL;
    JsonReadStatus jst = JSONREAD_OK;
    int rc = 1;

    if (doc == NULL || path == NULL || sys_errno == NULL) {
        return -1;
    }
    memset(doc, 0, sizeof(*doc));
    if (fileio_read_source(path, SIZE_MAX, &bytes, &len, sys_errno) != 0) {
        return -1;
    }
    *sys_errno = ENOMEM; /* every later -1 is out of memory */
    base = import_basename_of(path);
    jst = jsonread_parse(bytes, len, &root);
    if (jst != JSONREAD_OK) {
        free(bytes);
        if (jst == JSONREAD_ERR_OOM) {
            return -1;
        }
        (void)import_not_export(doc, base);
        return 0;
    }
    rc = read_root(root, bytes, doc, base);
    free(bytes);
    if (rc == 1) {
        rc = read_records(root, doc, base);
    }
    if (rc == 1) {
        find_unknown_field(root, doc);
        rc = (import_validate_memories(doc->entries, doc->nentries) == 0) ? 1 : -1;
    }
    jsonread_free(root);
    if (rc < 0) {
        import_doc_free(doc);
        return -1;
    }
    if (rc == 1) {
        import_validate_links(doc->links, doc->nlinks);
    }
    return 0;
}

/* ENAMETOOLONG proves nothing is there only when the last name part cannot exist (over NAME_MAX).
   A whole path too long to check is a failure (decision:2026-12-29-pr96-long-settings-path-error).
 */
static bool last_part_too_long(const char *path)
{
    const char *slash = strrchr(path, '/');

    return strlen((slash == NULL) ? path : slash + 1) > (size_t)NAME_MAX;
}

/* Whether path exists, for a reader that must tell "absent" from "cannot be checked" (decision:
   2026-12-28-pr96-import-spec-holes, 1A). 1 exists (*mode is its lstat mode, a symlink included),
   0 absent (fileio_errno_means_absent: nothing can be there, *mode 0), -1 cannot be checked:
   doc->io_path names it and *sys_errno says why.
 */
int import_path_state(const char *path, mode_t *mode, ImportDoc *doc, int *sys_errno)
{
    struct stat st;

    *mode = 0;
    if (lstat(path, &st) == 0) {
        *mode = st.st_mode;
        return 1;
    }
    if (fileio_errno_means_absent(errno) && (errno != ENAMETOOLONG || last_part_too_long(path))) {
        return 0; /* also a CSV name too long to have a settings file beside it */
    }
    *sys_errno = errno;
    doc->io_path = dup_cstr(path);
    if (doc->io_path == NULL) {
        *sys_errno = ENOMEM;
    }
    return -1;
}

int import_read_settings_file(const char *path, ImportDoc *doc, int *sys_errno)
{
    char *bytes = NULL;
    size_t len = 0;
    mode_t mode = 0;
    int state = import_path_state(path, &mode, doc, sys_errno);

    if (state <= 0) {
        return (state == 0) ? 1 : -1; /* absent: no settings row */
    }
    /* Checked on the open descriptor: a FIFO, a folder or a device is EINVAL, and one swapped in
       after the check above cannot hang the read (standard:c). */
    if (fileio_read_regular(path, SIZE_MAX, &bytes, &len, sys_errno) != 0) {
        doc->io_path = dup_cstr(path);
        if (doc->io_path == NULL) {
            *sys_errno = ENOMEM;
        }
        return -1;
    }
    doc->settings_path = dup_cstr(path);
    if (doc->settings_path == NULL) {
        free(bytes);
        *sys_errno = ENOMEM;
        return -1;
    }
    doc->settings_doc = bytes;
    doc->settings_len = len;
    return 1;
}
