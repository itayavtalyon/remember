#include "brains.h"

#include "fileio.h"
#include "jsonread.h"
#include "output.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { BRAIN_LOCK_EXTRA = 6, BRAIN_LOCK_MODE = 0600 };

typedef struct BrainDoc {
    BrainRow *rows;
    size_t count;
    size_t cap;
} BrainDoc;

static void doc_clear(BrainDoc *doc)
{
    size_t i = 0;

    if (doc->rows == NULL) {
        return;
    }
    for (i = 0; i < doc->count; i++) {
        free(doc->rows[i].path);
        free(doc->rows[i].brain_id);
        free(doc->rows[i].added_at);
    }
    free(doc->rows);
    doc->rows = NULL;
    doc->count = 0U;
    doc->cap = 0U;
}

void brain_list_free(BrainList *list)
{
    BrainDoc doc;

    if (list == NULL) {
        return;
    }
    doc.rows = list->rows;
    doc.count = list->count;
    doc.cap = list->count;
    doc_clear(&doc);
    list->rows = NULL;
    list->count = 0U;
}

static char *dup_text(const char *text)
{
    size_t n = 0;
    char *out = NULL;

    if (text == NULL) {
        return NULL;
    }
    n = strlen(text);
    out = (char *)malloc(n + 1U);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, text, n + 1U);
    return out;
}

static const JsonValue *member(const JsonValue *obj, const char *key)
{
    size_t i = 0;

    for (i = 0; i < obj->u.object.n; i++) {
        if (strcmp(obj->u.object.members[i].key, key) == 0) {
            return obj->u.object.members[i].value;
        }
    }
    return NULL;
}

/* A string with an embedded NUL is refused: C would see only its prefix. */
static bool take_string(const JsonValue *obj, const char *key, char **out)
{
    const JsonValue *value = member(obj, key);

    if (value == NULL || value->type != JSON_STRING || value->u.string.bytes == NULL ||
        memchr(value->u.string.bytes, '\0', value->u.string.len) != NULL) {
        return false;
    }
    *out = dup_text(value->u.string.bytes);
    return *out != NULL;
}

static BrainListCode parse_doc(const char *text, size_t len, BrainDoc *doc)
{
    JsonValue *root = NULL;
    const JsonValue *format = NULL;
    const JsonValue *version = NULL;
    const JsonValue *brains = NULL;
    size_t i = 0;

    memset(doc, 0, sizeof(*doc));
    if (jsonread_parse(text, len, &root) != JSONREAD_OK || root == NULL ||
        root->type != JSON_OBJECT) {
        jsonread_free(root);
        return BRAIN_LIST_PARSE;
    }
    format = member(root, "format");
    version = member(root, "version");
    brains = member(root, "brains");
    if (format == NULL || format->type != JSON_STRING ||
        strcmp(format->u.string.bytes, "remember-brains") != 0 || version == NULL ||
        version->type != JSON_NUMBER || strcmp(version->u.number.bytes, "1") != 0 ||
        brains == NULL || brains->type != JSON_ARRAY) {
        jsonread_free(root);
        return BRAIN_LIST_PARSE;
    }
    if (brains->u.array.n > (size_t)BRAIN_LIST_MAX) {
        jsonread_free(root);
        return BRAIN_LIST_PARSE;
    }
    doc->rows =
        (BrainRow *)calloc(brains->u.array.n == 0U ? 1U : brains->u.array.n, sizeof(BrainRow));
    if (doc->rows == NULL) {
        jsonread_free(root);
        return BRAIN_LIST_IO;
    }
    doc->cap = brains->u.array.n == 0U ? 1U : brains->u.array.n;
    for (i = 0; i < brains->u.array.n; i++) {
        const JsonValue *row = brains->u.array.items[i];

        if (row == NULL || row->type != JSON_OBJECT ||
            !take_string(row, "path", &doc->rows[i].path) ||
            !take_string(row, "brain_id", &doc->rows[i].brain_id) ||
            !take_string(row, "added_at", &doc->rows[i].added_at)) {
            jsonread_free(root);
            doc_clear(doc);
            return BRAIN_LIST_PARSE;
        }
        doc->count += 1U;
    }
    jsonread_free(root);
    return BRAIN_LIST_UNCHANGED;
}

static int write_doc(FILE *out, const void *ctx)
{
    const BrainDoc *doc = (const BrainDoc *)ctx;
    size_t i = 0;

    if (fputs("{\"format\":\"remember-brains\",\"version\":1,\"brains\":[", out) < 0) {
        return -1;
    }
    for (i = 0; i < doc->count; i++) {
        if ((i > 0U && fputc(',', out) == EOF) || fputc('{', out) == EOF ||
            fputs("\"path\":", out) < 0 || output_json_string(out, doc->rows[i].path) != 0 ||
            fputs(",\"brain_id\":", out) < 0 ||
            output_json_string(out, doc->rows[i].brain_id) != 0 ||
            fputs(",\"added_at\":", out) < 0 ||
            output_json_string(out, doc->rows[i].added_at) != 0 || fputc('}', out) == EOF) {
            return -1;
        }
    }
    return fputs("]}\n", out) < 0 ? -1 : 0;
}

static BrainListCode load_file(const char *json_path, BrainDoc *doc, bool *existed)
{
    char *bytes = NULL;
    size_t len = 0;
    int sys_errno = 0;
    BrainListCode code = BRAIN_LIST_UNCHANGED;

    *existed = fileio_exists(json_path);
    if (!*existed) {
        memset(doc, 0, sizeof(*doc));
        doc->rows = (BrainRow *)calloc(1U, sizeof(BrainRow));
        if (doc->rows == NULL) {
            return BRAIN_LIST_IO;
        }
        doc->cap = 1U;
        return BRAIN_LIST_UNCHANGED;
    }
    if (fileio_read_all(json_path, &bytes, &len, &sys_errno) != 0) {
        return BRAIN_LIST_IO;
    }
    code = parse_doc(bytes, len, doc);
    free(bytes);
    return code;
}

static BrainListCode store_file(const char *json_path, const BrainDoc *doc)
{
    char *tmp = NULL;
    int sys_errno = 0;

    tmp = fileio_sibling_name(json_path, "brains", &sys_errno);
    if (tmp == NULL || fileio_write_new(tmp, write_doc, doc, &sys_errno) != 0 ||
        fileio_rename(tmp, json_path, &sys_errno) != 0) {
        if (tmp != NULL) {
            (void)unlink(tmp);
        }
        free(tmp);
        return BRAIN_LIST_IO;
    }
    free(tmp);
    return BRAIN_LIST_UNCHANGED;
}

static int lock_file(const char *json_path)
{
    size_t n = strlen(json_path);
    char *lock_path = (char *)malloc(n + (size_t)BRAIN_LOCK_EXTRA);
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int fd = -1;

    if (lock_path == NULL) {
        return -1;
    }
    memcpy(lock_path, json_path, n);
    memcpy(lock_path + n, ".lock", (size_t)BRAIN_LOCK_EXTRA);
    fd = open(lock_path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, BRAIN_LOCK_MODE);
    free(lock_path);
    /* POSIX record lock: advisory, and the OS drops it when the holder dies. */
    if (fd < 0 || fcntl(fd, F_SETLKW, &whole) != 0) {
        if (fd >= 0) {
            (void)close(fd);
        }
        return -1;
    }
    return fd;
}

static bool grow(BrainDoc *doc)
{
    BrainRow *next = NULL;
    size_t cap = doc->cap == 0U ? 1U : doc->cap * 2U;

    if (doc->count >= (size_t)BRAIN_LIST_MAX) {
        return false;
    }
    if (doc->count < doc->cap) {
        return true;
    }
    next = (BrainRow *)realloc(doc->rows, cap * sizeof(BrainRow));
    if (next == NULL) {
        return false;
    }
    doc->rows = next;
    doc->cap = cap;
    return true;
}

static bool push_row(BrainDoc *doc, const char *path, const char *brain_id, const char *when)
{
    BrainRow *row = NULL;

    if (!grow(doc)) {
        return false;
    }
    row = &doc->rows[doc->count];
    row->path = dup_text(path);
    row->brain_id = dup_text(brain_id);
    row->added_at = dup_text(when);
    if (row->path == NULL || row->brain_id == NULL || row->added_at == NULL) {
        free(row->path);
        free(row->brain_id);
        free(row->added_at);
        row->path = NULL;
        row->brain_id = NULL;
        row->added_at = NULL;
        return false;
    }
    doc->count += 1U;
    return true;
}

static void drop_at(BrainDoc *doc, size_t index)
{
    free(doc->rows[index].path);
    free(doc->rows[index].brain_id);
    free(doc->rows[index].added_at);
    if (index + 1U < doc->count) {
        memmove(&doc->rows[index], &doc->rows[index + 1U],
                (doc->count - index - 1U) * sizeof(BrainRow));
    }
    doc->count -= 1U;
}

static BrainListCode apply_record(BrainDoc *doc, const char *real_path, const char *brain_id,
                                  const char *now, const char *minted_id, BrainStillFn still,
                                  void *ctx)
{
    size_t i = 0;
    size_t path_at = doc->count;
    size_t id_at = doc->count;

    for (i = 0; i < doc->count; i++) {
        if (strcmp(doc->rows[i].path, real_path) == 0) {
            path_at = i;
        }
        if (strcmp(doc->rows[i].brain_id, brain_id) == 0 &&
            strcmp(doc->rows[i].path, real_path) != 0) {
            id_at = i;
        }
    }
    if (id_at < doc->count && still(ctx, doc->rows[id_at].path, brain_id)) {
        char *id_copy = NULL;

        if (minted_id == NULL || minted_id[0] == '\0') {
            return BRAIN_LIST_IO;
        }
        id_copy = dup_text(minted_id);
        if (id_copy == NULL) {
            return BRAIN_LIST_IO;
        }
        if (path_at < doc->count) {
            free(doc->rows[path_at].brain_id);
            doc->rows[path_at].brain_id = id_copy;
        } else if (!push_row(doc, real_path, minted_id, now)) {
            free(id_copy);
            return BRAIN_LIST_IO;
        } else {
            free(id_copy);
        }
        return BRAIN_LIST_CLONED;
    }
    if (id_at < doc->count) {
        char *path_copy = dup_text(real_path);

        if (path_copy == NULL) {
            return BRAIN_LIST_IO;
        }
        free(doc->rows[id_at].path);
        doc->rows[id_at].path = path_copy;
        if (path_at < doc->count && path_at != id_at) {
            drop_at(doc, path_at);
        }
        return BRAIN_LIST_MOVED;
    }
    if (path_at < doc->count) {
        char *id_copy = NULL;

        if (strcmp(doc->rows[path_at].brain_id, brain_id) == 0) {
            return BRAIN_LIST_UNCHANGED;
        }
        id_copy = dup_text(brain_id);
        if (id_copy == NULL) {
            return BRAIN_LIST_IO;
        }
        free(doc->rows[path_at].brain_id);
        doc->rows[path_at].brain_id = id_copy;
        return BRAIN_LIST_UPDATED;
    }
    if (!push_row(doc, real_path, brain_id, now)) {
        return BRAIN_LIST_IO;
    }
    return BRAIN_LIST_ADDED;
}

BrainListCode brain_list_read(const char *json_path, BrainList *out)
{
    BrainDoc doc;
    bool existed = false;
    BrainListCode code = BRAIN_LIST_UNCHANGED;

    if (out == NULL || json_path == NULL) {
        return BRAIN_LIST_IO;
    }
    out->rows = NULL;
    out->count = 0U;
    code = load_file(json_path, &doc, &existed);
    if (code != BRAIN_LIST_UNCHANGED) {
        doc_clear(&doc);
        return code;
    }
    out->rows = doc.rows;
    out->count = doc.count;
    return BRAIN_LIST_UNCHANGED;
}

BrainListCode brain_list_record(const char *json_path, const char *real_path, const char *brain_id,
                                const char *now, const char *minted_id, BrainStillFn still,
                                void *ctx)
{
    BrainDoc doc;
    bool existed = false;
    BrainListCode loaded = BRAIN_LIST_UNCHANGED;
    BrainListCode applied = BRAIN_LIST_UNCHANGED;
    int lock_fd = -1;

    if (json_path == NULL || real_path == NULL || brain_id == NULL || now == NULL ||
        still == NULL) {
        return BRAIN_LIST_IO;
    }
    lock_fd = lock_file(json_path);
    if (lock_fd < 0) {
        return BRAIN_LIST_IO;
    }
    loaded = load_file(json_path, &doc, &existed);
    if (loaded != BRAIN_LIST_UNCHANGED) {
        doc_clear(&doc);
        (void)close(lock_fd);
        return loaded;
    }
    applied = apply_record(&doc, real_path, brain_id, now, minted_id, still, ctx);
    if (applied != BRAIN_LIST_UNCHANGED && applied != BRAIN_LIST_IO &&
        store_file(json_path, &doc) != BRAIN_LIST_UNCHANGED) {
        applied = BRAIN_LIST_IO;
    }
    doc_clear(&doc);
    (void)close(lock_fd);
    return applied;
}

BrainListCode brain_list_prune(const char *json_path, BrainMissingFn missing, void *ctx,
                               size_t *removed)
{
    BrainDoc doc;
    bool existed = false;
    BrainListCode loaded = BRAIN_LIST_UNCHANGED;
    size_t dropped = 0;
    size_t i = 0;
    int lock_fd = -1;

    if (removed != NULL) {
        *removed = 0U;
    }
    if (json_path == NULL || missing == NULL) {
        return BRAIN_LIST_IO;
    }
    lock_fd = lock_file(json_path);
    if (lock_fd < 0) {
        return BRAIN_LIST_IO;
    }
    loaded = load_file(json_path, &doc, &existed);
    if (loaded != BRAIN_LIST_UNCHANGED) {
        doc_clear(&doc);
        (void)close(lock_fd);
        return loaded;
    }
    i = 0;
    while (i < doc.count) {
        if (missing(ctx, doc.rows[i].path)) {
            drop_at(&doc, i);
            dropped += 1U;
            continue;
        }
        i++;
    }
    if (dropped > 0U && store_file(json_path, &doc) != BRAIN_LIST_UNCHANGED) {
        doc_clear(&doc);
        (void)close(lock_fd);
        return BRAIN_LIST_IO;
    }
    doc_clear(&doc);
    (void)close(lock_fd);
    if (removed != NULL) {
        *removed = dropped;
    }
    return dropped > 0U ? BRAIN_LIST_PRUNED : BRAIN_LIST_UNCHANGED;
}
