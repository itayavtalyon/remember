#include "fileio.h"
#include "import_read.h"
#include "import_reader.h"
#include "import_validate.h"
#include "jsonread.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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

/* Column positions of the fields import reads. updated_by and bin are known and ignored. */
enum {
    COL_ID = 0,
    COL_KEY = 1,
    COL_BODY = 2,
    COL_TAGS = 3,
    COL_CREATED_BY = 4,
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
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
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

/* A JSON cell as a tree. *shape_bad when the cell holds no JSON value; *out stays NULL for an
   absent cell. JSONREAD_ERR_OOM, and JSONREAD_ERR_NUL for a \u0000 escape (a whole-file failure:
   decision:plan23-review-g3-nul-is-import-parse), end the read; any other status is JSONREAD_OK. */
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
    return (st == JSONREAD_ERR_OOM || st == JSONREAD_ERR_NUL) ? st : JSONREAD_OK;
}

/* The JSON cells of a row with the wrong number of cells are not read as fields, but each one that
   is there is still looked at for a \u0000 escape
   (decision:2026-12-29-pr96-nul-escape-anywhere). JSONREAD_ERR_NUL, JSONREAD_ERR_OOM or OK. */
static JsonReadStatus cells_nul_probe(const CsvRow *row)
{
    static const int cols[] = {COL_TAGS, COL_CREATED_BY, COL_VERSION_VECTOR, COL_LINKS};
    size_t i = 0;

    for (i = 0; i < sizeof cols / sizeof cols[0]; i++) {
        JsonValue *v = NULL;
        bool shape_bad = false;

        if ((size_t)cols[i] < row->ncells) {
            JsonReadStatus st = json_field(row, cols[i], &v, &shape_bad);

            jsonread_free(v);
            if (st != JSONREAD_OK) {
                return st;
            }
        }
    }
    return JSONREAD_OK;
}

/* 1 for a wrong-count row to stay a bad record, 0 for a NUL escape in it, -1 out of memory. */
static int wrong_count_status(const CsvRow *row)
{
    JsonReadStatus st = cells_nul_probe(row);

    if (st == JSONREAD_ERR_NUL) {
        return 0;
    }
    return (st == JSONREAD_ERR_OOM) ? -1 : 1;
}

/* One data row into doc->entries (and doc->links). 1 fine, 0 not an export (a NUL escape in a
   JSON cell), -1 out of memory. */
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
    if (row->ncells != (size_t)CSV_COLUMNS) {
        m->bad = true;
        m->bad_message = "column count does not match the header";
        return wrong_count_status(row);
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
    if (st == JSONREAD_ERR_NUL) {
        return 0;
    }
    if (fine) {
        return 1;
    }
    return -1;
}

/* The settings file beside path: <basename without .csv>.settings.json in the same folder.
   Heap, or NULL out of memory. */
static char *settings_path(const char *path)
{
    size_t len = strlen(path);
    const char *suffix = ".csv";
    size_t slen = strlen(suffix);
    static const char k_tail[] = ".settings.json";
    char *out = NULL;

    if (len >= slen && strcmp(path + len - slen, suffix) == 0) {
        len -= slen;
    }
    out = (char *)malloc(len + sizeof(k_tail));
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, path, len);
    memcpy(out + len, k_tail, sizeof(k_tail));
    return out;
}

/* All rows of bytes into doc. 1 fine, 0 not an export (the header, or a NUL escape), -1 out of
   memory. */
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
    header = header_ok(&row);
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
        if (rc == 0) {
            return import_not_export(doc, base);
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
    settings = settings_path(path);
    if (settings == NULL || import_read_settings_file(settings, doc, sys_errno) < 0) {
        free(settings);
        free(bytes);
        return -1; /* doc holds only io_path */
    }
    free(settings);
    if (memchr(bytes, '\0', len) != NULL) {
        /* A NUL would cut a cell short, with no error
         * (decision:plan23-review-g3-nul-is-import-parse). */
        rc = import_not_export(doc, import_basename_of(path));
    } else {
        rc = rows_read(bytes, len, import_basename_of(path), doc);
    }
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
