#include "fileio.h"
#include "import_read.h"
#include "import_reader.h"
#include "import_validate.h"
#include "jsonread.h"
#include "util.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include "test_alloc.h" /* IWYU pragma: keep */

/*
 * The CSV reader (plan 23a): a remember-export CSV into an ImportDoc, with the
 * settings file beside it. The cells are RFC 4180, BOM or none, CRLF or LF
 * (P10). Cell bytes are never parsed as anything but what the column says.
 */

enum { CSV_COLUMNS = 13, CSV_FIRST_CAP = 64 };

/* The JE-8.3 header, in order. */
static const char *const k_header[CSV_COLUMNS] = {
    "id",         "key",        "body",       "tags", "created_by",     "updated_by", "created_at",
    "updated_at", "expires_at", "deleted_at", "bin",  "version_vector", "links"};

/* Column positions of the fields import reads. updated_by and bin are known and ignored (but a
   \u0000 escape in updated_by still makes the row bad). */
enum {
    COL_ID = 0,
    COL_KEY = 1,
    COL_BODY = 2,
    COL_TAGS = 3,
    COL_CREATED_BY = 4,
    COL_UPDATED_BY = 5,
    COL_CREATED_AT = 6,
    COL_UPDATED_AT = 7,
    COL_EXPIRES_AT = 8,
    COL_DELETED_AT = 9,
    COL_VERSION_VECTOR = 11,
    COL_LINKS = 12
};

typedef struct {
    char *bytes;
    size_t len;
    size_t cap;
} CellBuf;

/* One record: its cells (heap, NUL-terminated) and the physical line it starts on. */
typedef struct {
    char *cells[CSV_COLUMNS];
    size_t ncells; /* may exceed CSV_COLUMNS: the extra cells are counted, not kept */
    int line;
    bool has_nul; /* a NUL byte somewhere in the record's bytes */
    char pad_[3]; /* explicit tail padding (kept -Wpadded-clean) */
} CsvRow;

static void row_free(CsvRow *row)
{
    size_t i = 0;

    for (i = 0; i < row->ncells && i < (size_t)CSV_COLUMNS; i++) {
        free(row->cells[i]);
    }
    memset(row, 0, sizeof(*row));
}

static bool buf_push(CellBuf *b, char c)
{
    if (b->bytes == NULL || b->len + 1U >= b->cap) {
        size_t next = (b->cap == 0U) ? (size_t)CSV_FIRST_CAP : b->cap * 2U;
        char *grown = (char *)import_regrow(b->bytes, (ImportRegrow){b->cap, next});

        if (grown == NULL) {
            return false;
        }
        b->bytes = grown;
        b->cap = next;
    }
    b->bytes[b->len++] = c;
    b->bytes[b->len] = '\0';
    return true;
}

/* A quoted cell from p (just past the opening quote). Text after the closing quote up to the
   delimiter is kept as it stands. Returns the position after the cell. */
static const char *cell_quoted(const char *p, const char *end, CellBuf *b, int *line, bool *fine)
{
    while (*fine && p < end) {
        if (*p == '"' && p + 1 < end && p[1] == '"') {
            *fine = buf_push(b, '"');
            p += 2;
        } else if (*p == '"') {
            p++;
            break;
        } else {
            if (*p == '\n') {
                (*line)++;
            }
            *fine = buf_push(b, *p++);
        }
    }
    return p;
}

/* True when p is at the end of a record's text: LF, CRLF or the end of the file. */
static bool at_terminator(const char *p, const char *end)
{
    return (bool)(p >= end || *p == '\n' || (*p == '\r' && p + 1 < end && p[1] == '\n'));
}

/* One cell from p. Returns the position of the delimiter, terminator or end. */
static const char *cell_read(const char *p, const char *end, CellBuf *b, int *line, bool *fine)
{
    if (p < end && *p == '"') {
        p = cell_quoted(p + 1, end, b, line, fine);
    }
    while (*fine && p < end && *p != ',' && !at_terminator(p, end)) {
        *fine = buf_push(b, *p++);
    }
    if (*fine && b->bytes == NULL) {
        *fine = buf_push(b, '\0'); /* an empty cell is still a string */
        b->len = 0;
    }
    return p;
}

/* The record at p: its cells, and the position after its terminator. false out of memory. */
static bool row_read(const char **pos, const char *end, int *line, CsvRow *row)
{
    const char *p = *pos;
    const char *start = p;
    bool fine = true;

    memset(row, 0, sizeof(*row));
    row->line = *line;
    for (;;) {
        CellBuf b = {NULL, 0, 0};

        p = cell_read(p, end, &b, line, &fine);
        if (!fine) {
            free(b.bytes);
            row_free(row);
            return false;
        }
        if (row->ncells < (size_t)CSV_COLUMNS) {
            row->cells[row->ncells] = b.bytes;
        } else {
            free(b.bytes);
        }
        row->ncells++;
        if (p < end && *p == ',') {
            p++;
            continue;
        }
        break;
    }
    if (p < end) {
        p += (*p == '\r') ? 2 : 1;
        (*line)++;
    }
    row->has_nul = (memchr(start, '\0', (size_t)(p - start)) != NULL);
    *pos = p;
    return true;
}

static bool header_ok(const CsvRow *row)
{
    size_t i = 0;

    if (row->ncells != (size_t)CSV_COLUMNS) {
        return false;
    }
    for (i = 0; i < (size_t)CSV_COLUMNS; i++) {
        if (strcmp(row->cells[i], k_header[i]) != 0) {
            return false;
        }
    }
    return true;
}

/* A cell the way import reads it: one leading ' stripped first
   (decision:plan23-import-csv-formula-unescape); empty means absent (D31). */
static const char *cell_text(const CsvRow *row, int col)
{
    const char *c = row->cells[col];

    if (c[0] == '\'') {
        c++;
    }
    return (c[0] == '\0') ? NULL : c;
}

/* A string cell as a JSON string value over the cell's own bytes. NULL when absent. */
static const JsonValue *string_field(const CsvRow *row, int col, JsonValue *slot)
{
    const char *c = cell_text(row, col);

    if (c == NULL) {
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    slot->type = JSON_STRING;
    slot->u.string.bytes = row->cells[col] + (c - row->cells[col]);
    slot->u.string.len = strlen(c);
    return slot;
}

/* A JSON cell as a tree. *shape_bad when the cell holds no JSON value (or a \u0000 escape); *out
   stays NULL for an absent cell. JSONREAD_ERR_OOM ends the read; any other status is JSONREAD_OK.
 */
static JsonReadStatus json_field(const CsvRow *row, int col, JsonValue **out, bool *shape_bad)
{
    const char *c = cell_text(row, col);
    JsonReadStatus st = JSONREAD_OK;

    *out = NULL;
    if (c == NULL) {
        return JSONREAD_OK;
    }
    st = jsonread_parse(c, strlen(c), out);
    *shape_bad = (st != JSONREAD_OK);
    return (st == JSONREAD_ERR_OOM) ? st : JSONREAD_OK;
}

/* An ignored cell (updated_by) is still looked at for a \u0000 escape, wherever the text stops
   being JSON (decision:2026-12-30-pr96-nul-makes-the-record-bad). */
static bool updated_by_has_nul(const CsvRow *row)
{
    const char *c = cell_text(row, COL_UPDATED_BY);

    if (c == NULL) {
        return false;
    }
    return import_has_nul_escape(c, strlen(c));
}

/* One data row into doc->entries (and doc->links). 1 fine, -1 out of memory. A row with a NUL byte
   is a bad record, and so is one with a \u0000 escape in a JSON cell (the cell is then no JSON for
   the field's own message): decision:2026-12-30-pr96-nul-makes-the-record-bad. */
static int record_add(ImportDoc *doc, const CsvRow *row, const char *base, size_t *cap)
{
    JsonValue slots[IF_COUNT];
    JsonValue poison;
    const JsonValue *f[IF_COUNT] = {NULL};
    JsonValue *tags = NULL;
    JsonValue *actor = NULL;
    JsonValue *vvec = NULL;
    JsonValue *links = NULL;
    bool tags_bad = false;
    bool actor_bad = false;
    bool vv_bad = false;
    bool links_bad = false;
    ImportMemory *m = NULL;
    JsonReadStatus st = JSONREAD_OK;
    bool fine = true;

    if (!import_entries_grow(doc, cap)) {
        return -1;
    }
    m = &doc->entries[doc->nentries];
    memset(m, 0, sizeof(*m));
    doc->nentries++;
    m->line = row->line;
    m->file = import_dup_bytes(base, strlen(base));
    if (m->file == NULL) {
        return -1;
    }
    if (row->has_nul) {
        m->bad = true;
        m->bad_message = IMPORT_MSG_NUL;
        return 1;
    }
    if (row->ncells != (size_t)CSV_COLUMNS) {
        m->bad = true;
        m->bad_message = "column count does not match the header";
        return 1;
    }
    if (updated_by_has_nul(row)) {
        m->bad = true;
        m->bad_message = "invalid actor";
        return 1;
    }
    memset(&poison, 0, sizeof(poison));
    poison.type = JSON_BOOL; /* a cell that is no JSON: every shape check refuses it */
    f[IF_ID] = string_field(row, COL_ID, &slots[IF_ID]);
    f[IF_KEY] = string_field(row, COL_KEY, &slots[IF_KEY]);
    f[IF_BODY] = string_field(row, COL_BODY, &slots[IF_BODY]);
    f[IF_CREATED_AT] = string_field(row, COL_CREATED_AT, &slots[IF_CREATED_AT]);
    f[IF_UPDATED_AT] = string_field(row, COL_UPDATED_AT, &slots[IF_UPDATED_AT]);
    f[IF_EXPIRES_AT] = string_field(row, COL_EXPIRES_AT, &slots[IF_EXPIRES_AT]);
    f[IF_DELETED_AT] = string_field(row, COL_DELETED_AT, &slots[IF_DELETED_AT]);
    st = json_field(row, COL_TAGS, &tags, &tags_bad);
    if (st == JSONREAD_OK) {
        st = json_field(row, COL_CREATED_BY, &actor, &actor_bad);
    }
    if (st == JSONREAD_OK) {
        st = json_field(row, COL_VERSION_VECTOR, &vvec, &vv_bad);
    }
    if (st == JSONREAD_OK) {
        st = json_field(row, COL_LINKS, &links, &links_bad);
    }
    fine = (st == JSONREAD_OK);
    if (fine) {
        f[IF_TAGS] = tags;
        f[IF_CREATED_BY] = actor;
        f[IF_VERSION_VECTOR] = vvec;
        if (tags_bad) {
            f[IF_TAGS] = &poison;
        }
        if (actor_bad) {
            f[IF_CREATED_BY] = &poison;
        }
        if (vv_bad) {
            f[IF_VERSION_VECTOR] = &poison;
        }
        fine = import_memory_from_fields(f, m);
    }
    if (fine && (links_bad || (links != NULL && links->type != JSON_ARRAY))) {
        if (!m->bad) {
            m->bad = true;
            m->bad_message = "invalid link";
        }
    } else if (fine) {
        fine = import_links_append(doc, links, &(ImportLinkSource){m->id, base, row->line});
    }
    jsonread_free(tags);
    jsonread_free(actor);
    jsonread_free(vvec);
    jsonread_free(links);
    if (fine) {
        return 1;
    }
    return -1;
}

/* A file beside path: the whole CSV file name, extension included, then tail
   (decision:2026-12-24-export-sidecar-names-keep-extension). Heap, or NULL out of memory. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the CSV path, then the tail
static char *beside_path(const char *path, const char *tail)
{
    size_t n = strlen(path) + strlen(tail) + 1U;
    char *out = (char *)malloc(n);

    if (out != NULL) {
        (void)snprintf(out, n, "%s%s", path, tail);
    }
    return out;
}

/* Whether <CSV file name>.manifest.json is beside path. Every export with the current names
   writes it, so a CSV that has one and no settings file came from a brain without settings.
   1 there, 0 absent, -1 I/O or OOM. */
static int current_manifest(const char *path, ImportDoc *doc, int *sys_errno)
{
    char *manifest = beside_path(path, ".manifest.json");
    mode_t mode = 0;
    int state = 0;

    if (manifest == NULL) {
        *sys_errno = ENOMEM;
        return -1;
    }
    state = import_path_state(manifest, &mode, doc, sys_errno);
    free(manifest);
    return state;
}

/* The pre-2026-12-24 sidecar name: strip the last extension of the file name, then
   ".settings.json". NULL when that name is the current name (no extension to strip)
   or out of memory with *oom set. Heap otherwise. */
static char *old_settings_path(const char *path, bool *oom)
{
    const char *slash = strrchr(path, '/');
    const char *base = (slash != NULL) ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    static const char k_tail[] = ".settings.json";
    size_t keep = 0;
    char *out = NULL;

    *oom = false;
    if (dot == NULL || dot == base) {
        return NULL; /* no extension, or a leading-dot name: old and new names match */
    }
    keep = (size_t)(dot - path);
    out = (char *)malloc(keep + sizeof(k_tail));
    if (out == NULL) {
        *oom = true;
        return NULL;
    }
    (void)snprintf(out, keep + sizeof(k_tail), "%.*s%s", (int)keep, path, k_tail);
    return out;
}

/* When the current settings file and the current manifest are absent and the old-style name is
   present, refuse the import: the old name may belong to this CSV or to another export, and
   only the user knows. Never read the old name. 1 continue, 0 parse refused, -1 I/O or OOM. */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) csv path, then the current sidecar path
static int refuse_old_settings(const char *csv_path, const char *settings, ImportDoc *doc,
                               int *sys_errno)
{
    bool oom = false;
    char *old = NULL;
    mode_t mode = 0;
    int state = current_manifest(csv_path, doc, sys_errno);

    if (state != 0) {
        return state;
    }
    old = old_settings_path(csv_path, &oom);
    if (oom) {
        *sys_errno = ENOMEM;
        return -1;
    }
    if (old == NULL) {
        return 1;
    }
    state = import_path_state(old, &mode, doc, sys_errno);
    if (state < 0) {
        free(old);
        return -1;
    }
    if (state == 0) {
        free(old);
        return 1;
    }
    doc->parse_message = str_fmt("\"%s\" may be an old settings file for this CSV.", old);
    doc->parse_fix = str_fmt("If it is, rename it to \"%s\". If it isn't, move it to another "
                             "folder. Then try again.",
                             settings);
    free(old);
    if (doc->parse_message == NULL || doc->parse_fix == NULL) {
        *sys_errno = ENOMEM;
        return -1;
    }
    return 0;
}

/* All rows of bytes into doc. 1 fine, 0 not an export (the header), -1 out of memory. */
static int rows_read(const char *bytes, size_t len, const char *base, ImportDoc *doc)
{
    const char *p = bytes;
    const char *end = bytes + len;
    int line = 1;
    CsvRow row;
    size_t cap = 0;
    bool header = false;

    if (len >= 3U && memcmp(p, "\xef\xbb\xbf", 3) == 0) {
        p += 3;
    }
    if (p >= end) {
        return import_not_export(doc, base);
    }
    if (!row_read(&p, end, &line, &row)) {
        return -1;
    }
    header = (bool)(!row.has_nul && header_ok(&row)); /* a NUL in the header: no record to skip */
    row_free(&row);
    if (!header) {
        return import_not_export(doc, base);
    }
    while (p < end) {
        int rc = 0;

        if (!row_read(&p, end, &line, &row)) {
            return -1;
        }
        rc = record_add(doc, &row, base, &cap);
        row_free(&row);
        if (rc < 0) {
            return -1;
        }
    }
    return 1;
}

int import_read_csv(const char *path, ImportDoc *doc, int *sys_errno)
{
    char *bytes = NULL;
    size_t len = 0;
    char *settings = NULL;
    int rc = 0;

    if (doc == NULL || path == NULL || sys_errno == NULL) {
        return -1;
    }
    memset(doc, 0, sizeof(*doc));
    if (fileio_read_source(path, SIZE_MAX, &bytes, &len, sys_errno) != 0) {
        return -1;
    }
    *sys_errno = ENOMEM; /* every later -1 is out of memory */
    settings = beside_path(path, ".settings.json");
    if (settings == NULL || import_read_settings_file(settings, doc, sys_errno) < 0) {
        free(settings);
        free(bytes);
        return -1; /* doc holds only io_path */
    }
    if (doc->settings_doc == NULL) {
        int refused = refuse_old_settings(path, settings, doc, sys_errno);

        if (refused != 1) {
            free(settings);
            free(bytes);
            return refused; /* 0: parse_message names the old sidecar; -1: I/O or OOM */
        }
    }
    free(settings);
    rc = rows_read(bytes, len, import_basename_of(path), doc);
    free(bytes);
    if (rc == 1) {
        rc = (import_validate_memories(doc->entries, doc->nentries) == 0) ? 1 : -1;
    }
    if (rc < 0) {
        import_doc_free(doc);
        return -1;
    }
    if (rc == 1) {
        import_validate_links(doc->links, doc->nlinks);
    }
    return 0;
}
