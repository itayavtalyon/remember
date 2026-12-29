#include "fileio.h"
#include "import_read.h"
#include "import_reader.h"
#include "import_validate.h"
#include "jsonread.h"
#include "normalize.h"

#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "test_alloc.h" /* IWYU pragma: keep */

/*
 * The Markdown reader (plan 23a): an export folder into an ImportDoc. A file is
 * front matter (D32) and a body. The front matter lines are `<field>: <JSON>`.
 */

enum { MD_FIRST_CAP = 32, MD_BINS = 3 };

/* The three bin folders export writes, in the order import reads them. */
static const char *const k_bin_dirs[MD_BINS] = {"memories", "expired", "deleted"};

/* The front-matter names import knows. remember_export and updated_by are known and ignored. */
typedef struct {
    const char *name;
    ImportField field; /* IF_NONE for a known name import does not read */
    bool links;
    char pad_[3]; /* explicit tail padding (kept -Wpadded-clean) */
} MdName;

static const MdName k_names[] = {
    {"id", IF_ID, false, {0}},
    {"key", IF_KEY, false, {0}},
    {"tags", IF_TAGS, false, {0}},
    {"created_by", IF_CREATED_BY, false, {0}},
    {"created_at", IF_CREATED_AT, false, {0}},
    {"updated_at", IF_UPDATED_AT, false, {0}},
    {"expires_at", IF_EXPIRES_AT, false, {0}},
    {"deleted_at", IF_DELETED_AT, false, {0}},
    {"version_vector", IF_VERSION_VECTOR, false, {0}},
    {"links", IF_NONE, true, {0}},
    {"updated_by", IF_NONE, false, {0}},
    {"remember_export", IF_NONE, false, {0}},
};

static const MdName *name_find(const char *name, size_t len)
{
    size_t i = 0;

    for (i = 0; i < sizeof k_names / sizeof k_names[0]; i++) {
        if (strlen(k_names[i].name) == len && memcmp(k_names[i].name, name, len) == 0) {
            return &k_names[i];
        }
    }
    return NULL;
}

/* One file's lines. text is the whole file; a line runs to '\n' (not included). */
typedef struct {
    const char *text;
    size_t len;
    size_t pos;
    int line;     /* number of the last line line_next returned (0 before the first) */
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} Lines;

/* The next line: *out and *n. false at the end of the text. */
static bool line_next(Lines *l, const char **out, size_t *n)
{
    const char *eol = NULL;

    if (l->pos >= l->len) {
        return false;
    }
    *out = l->text + l->pos;
    eol = (const char *)memchr(*out, '\n', l->len - l->pos);
    *n = (eol != NULL) ? (size_t)(eol - *out) : l->len - l->pos;
    l->pos += *n + ((eol != NULL) ? 1U : 0U);
    l->line++;
    return true;
}

static bool is_fence(const char *s, size_t n)
{
    return (bool)(n == 3U && memcmp(s, "---", 3) == 0);
}

/* Front matter exists only when line 1 is exactly --- and a later line is exactly ---
   (D32). On true, *body_at is where the body starts and *fm_end where the fence line starts. */
typedef struct {
    size_t start;   /* first byte of the front-matter lines */
    size_t end;     /* where the closing fence line starts */
    size_t body_at; /* first byte after the closing fence line */
} FrontMatter;

static bool front_matter_span(const char *text, size_t len, FrontMatter *span)
{
    Lines l = {text, len, 0, 0, {0}};
    const char *s = NULL;
    size_t n = 0;

    if (!line_next(&l, &s, &n) || !is_fence(s, n)) {
        return false;
    }
    span->start = l.pos;
    while (true) {
        span->end = l.pos;
        if (!line_next(&l, &s, &n)) {
            return false;
        }
        if (is_fence(s, n)) {
            span->body_at = l.pos;
            return true;
        }
    }
}

/* One parsed file's pieces while its fields are read. */
typedef struct {
    JsonValue *values[IF_COUNT];
    JsonValue *links;
    bool seen[IF_COUNT];
    bool seen_links;
    bool seen_other[2]; /* updated_by, remember_export */
    char pad0_[2];      /* explicit padding (kept -Wpadded-clean) */
    int field_line[IF_COUNT];
    int links_line;
    int bad_line; /* the front-matter line that made the record bad, or 0 */
    char pad_[4];
} Fields;

static void fields_free(Fields *f)
{
    size_t i = 0;

    for (i = 0; i < (size_t)IF_COUNT; i++) {
        jsonread_free(f->values[i]);
    }
    jsonread_free(f->links);
    memset(f, 0, sizeof(*f));
}

/* LINE_NUL: a value holds a \u0000 escape, a whole-file failure
   (decision:plan23-review-g3-nul-is-import-parse). */
typedef enum { LINE_OK, LINE_BAD, LINE_NUL, LINE_OOM } LineStatus;

/* One front-matter line into f. LINE_BAD sets f->bad_line. An unknown name is kept in
 *unknown (heap, the first one) and the line is otherwise ignored. */
typedef struct {
    const char *text;
    size_t len;
    int line;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} FmLine;

/* A value that is not kept (an unknown field, a repeat, a line after an invalid one) is still
   looked at for a \u0000 escape: LINE_NUL or LINE_OOM, else LINE_OK
   (decision:2026-12-29-pr96-nul-escape-anywhere). */
static LineStatus value_nul_probe(const char *value, size_t len)
{
    JsonValue *v = NULL;
    JsonReadStatus st = jsonread_parse(value, len, &v);

    jsonread_free(v);
    if (st == JSONREAD_ERR_OOM) {
        return LINE_OOM;
    }
    return (st == JSONREAD_ERR_NUL) ? LINE_NUL : LINE_OK;
}

/* The status of a line whose value is not kept: its escape check, else `otherwise`. */
static LineStatus not_kept(const char *value, size_t len, LineStatus otherwise)
{
    LineStatus probe = value_nul_probe(value, len);

    return (probe == LINE_OK) ? otherwise : probe;
}

static LineStatus fm_line(Fields *f, const FmLine *fml, char **unknown)
{
    const char *s = fml->text;
    size_t n = fml->len;
    int line = fml->line;
    const char *colon = (const char *)memchr(s, ':', n);
    const MdName *name = NULL;
    JsonValue *value = NULL;
    JsonReadStatus st = JSONREAD_OK;
    bool *seen = NULL;
    size_t nlen = 0;

    f->bad_line = line;
    if (colon == NULL || (size_t)(colon - s) + 1U >= n || colon[1] != ' ') {
        return LINE_BAD;
    }
    nlen = (size_t)(colon - s);
    if (nlen == 0U) { /* the file is valid UTF-8 (entry_read), so a name only can be empty */
        return not_kept(colon + 2, n - 2U, LINE_BAD);
    }
    name = name_find(s, nlen);
    if (name == NULL) {
        LineStatus probe = not_kept(colon + 2, n - nlen - 2U, LINE_OK);

        if (probe == LINE_OK && *unknown == NULL) {
            *unknown = import_dup_bytes(s, nlen);
            probe = (*unknown == NULL) ? LINE_OOM : LINE_OK;
        }
        return probe;
    }
    if (name->links) {
        seen = &f->seen_links;
    } else if (name->field != IF_NONE) {
        seen = &f->seen[name->field];
    } else {
        seen = &f->seen_other[(name->name[0] == 'u') ? 0 : 1];
    }
    if (*seen) {
        return not_kept(colon + 2, n - nlen - 2U, LINE_BAD);
    }
    *seen = true;
    st = jsonread_parse(colon + 2, n - nlen - 2U, &value);
    if (st == JSONREAD_ERR_OOM) {
        return LINE_OOM;
    }
    if (st == JSONREAD_ERR_NUL) {
        return LINE_NUL;
    }
    if (st != JSONREAD_OK) {
        return LINE_BAD;
    }
    if (name->links) {
        f->links = value;
        f->links_line = line;
    } else if (name->field != IF_NONE) {
        f->values[name->field] = value;
        f->field_line[name->field] = line;
    } else {
        jsonread_free(value);
    }
    f->bad_line = 0;
    return LINE_OK;
}

/* The fields into m, then its links. false out of memory. */
static bool record_fill(ImportDoc *doc, ImportMemory *m, Fields *f, char *body, const char *rel)
{
    JsonValue bodyv;
    const JsonValue *vals[IF_COUNT] = {NULL};
    size_t i = 0;
    bool fine = true;

    memset(&bodyv, 0, sizeof(bodyv));
    bodyv.type = JSON_STRING;
    bodyv.u.string.bytes = body;
    bodyv.u.string.len = strlen(body);
    for (i = (size_t)IF_ID; i < (size_t)IF_COUNT; i++) {
        vals[i] = f->values[i];
        m->field_line[i] = f->field_line[i];
    }
    vals[IF_BODY] = &bodyv;
    fine = import_memory_from_fields(vals, m);
    if (fine && f->links != NULL && f->links->type != JSON_ARRAY) {
        if (!m->bad) {
            m->bad = true;
            m->bad_message = "invalid link";
            m->line = f->links_line;
        }
    } else if (fine) {
        fine = import_links_append(doc, f->links, &(ImportLinkSource){m->id, rel, f->links_line});
    }
    return fine;
}

/* The front-matter lines after an invalid one are not read as fields, but each value is still
   looked at for a \u0000 escape. LINE_BAD when none holds one, else LINE_NUL or LINE_OOM. */
static LineStatus tail_nul_scan(Lines *l)
{
    const char *s = NULL;
    size_t n = 0;

    while (line_next(l, &s, &n)) {
        const char *colon = (const char *)memchr(s, ':', n);

        if (colon != NULL && (size_t)(colon - s) + 1U < n && colon[1] == ' ') {
            LineStatus probe = value_nul_probe(colon + 2, n - (size_t)(colon - s) - 2U);

            if (probe != LINE_OK) {
                return probe;
            }
        }
    }
    return LINE_BAD;
}

/* One file into doc: a memory, bad or not, and its links. 1 fine, 0 not an export (a NUL escape),
   -1 out of memory. */
static int file_read(ImportDoc *doc, size_t *cap, const char *text, size_t len, const char *rel)
{
    FrontMatter span = {0, 0, 0};
    bool has_fm = front_matter_span(text, len, &span);
    Fields f;
    Lines l = {text, span.end, span.start, 1, {0}};
    const char *s = NULL;
    size_t n = 0;
    LineStatus st = LINE_OK;
    ImportMemory *m = NULL;
    char *body = NULL;
    bool fine = true;

    memset(&f, 0, sizeof(f));
    if (!import_entries_grow(doc, cap)) {
        return -1;
    }
    m = &doc->entries[doc->nentries];
    memset(m, 0, sizeof(*m));
    doc->nentries++;
    m->line = 1;
    m->file = import_dup_bytes(rel, strlen(rel));
    if (m->file == NULL) {
        return -1;
    }
    while (has_fm && st == LINE_OK && line_next(&l, &s, &n)) {
        st = fm_line(&f, &(FmLine){s, n, l.line, {0}}, &doc->unknown_field);
    }
    if (st == LINE_BAD) {
        st = tail_nul_scan(&l); /* LINE_BAD stays unless a later value holds a \u0000 escape */
    }
    if (st == LINE_OOM || st == LINE_NUL) {
        fields_free(&f);
        return (st == LINE_NUL) ? 0 : -1;
    }
    if (st == LINE_BAD) {
        m->bad = true;
        m->bad_message = "invalid front matter";
        m->line = f.bad_line;
        fields_free(&f);
        return 1;
    }
    if (has_fm) {
        body = import_dup_bytes(text + span.body_at, len - span.body_at);
    } else {
        body = import_dup_bytes(text, len);
    }
    fine = (bool)(body != NULL && record_fill(doc, m, &f, body, rel));
    free(body);
    fields_free(&f);
    if (fine) {
        return 1;
    }
    return -1;
}

/* After validation a bad record names its front-matter line, or line 1 (D37). */
static void lines_fix(ImportDoc *doc, size_t first)
{
    size_t i = 0;

    for (i = first; i < doc->nentries; i++) {
        ImportMemory *m = &doc->entries[i];

        if (m->bad && m->line == 1 && m->bad_field != IF_NONE && m->field_line[m->bad_field] > 0) {
            m->line = m->field_line[m->bad_field];
        }
    }
}

static int cmp_names(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void names_free(char **names, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        free(names[i]);
    }
    free((void *)names);
}

/* The names directly inside dir, but not dot files (heap, sorted). -1 with *sys_errno on
   failure. */
static int names_list(const char *dir, char ***out, size_t *nout, int *sys_errno)
{
    DIR *d = opendir(dir);
    const struct dirent *e = NULL;
    char **names = NULL;
    size_t n = 0;
    size_t cap = 0;

    *out = NULL;
    *nout = 0;
    if (d == NULL) {
        *sys_errno = errno;
        return -1;
    }
    for (;;) {
        errno = 0;
        // NOLINTNEXTLINE(concurrency-mt-unsafe) one thread: readdir's buffer is not shared
        e = readdir(d);
        if (e == NULL) {
            break;
        }
        if (e->d_name[0] == '.') {
            continue; /* ".", "..", and every dot file (.DS_Store) */
        }
        if (n == cap) {
            size_t next = (cap == 0U) ? (size_t)MD_FIRST_CAP : cap * 2U;
            char **grown = (char **)import_regrow(
                (void *)names, (ImportRegrow){n * sizeof(*grown), next * sizeof(*grown)});

            if (grown == NULL) {
                names_free(names, n);
                (void)closedir(d);
                *sys_errno = ENOMEM;
                return -1;
            }
            names = grown;
            cap = next;
        }
        names[n] = import_dup_bytes(e->d_name, strlen(e->d_name));
        if (names[n] == NULL) {
            names_free(names, n);
            (void)closedir(d);
            *sys_errno = ENOMEM;
            return -1;
        }
        n++;
    }
    /* NULL is the end, or a failure: only errno tells them apart. */
    if (errno != 0 || fileio_fault_hit("readdir")) {
        *sys_errno = errno;
        names_free(names, n);
        (void)closedir(d);
        return -1;
    }
    (void)closedir(d);
    if (n > 1U) {
        qsort((void *)names, n, sizeof(*names), cmp_names);
    }
    *out = names;
    *nout = n;
    return 0;
}

/* cppcheck-suppress staticFunction ; public API (import_reader.h); used by tests */
const char *import_entry_skip_reason(mode_t mode)
{
    if (S_ISREG(mode) || S_ISFIFO(mode)) {
        return NULL;
    }
    if (S_ISLNK(mode)) {
        return "symlink";
    }
    if (S_ISDIR(mode)) {
        return "directory";
    }
    return "device"; /* or a socket (decision:2026-12-23-pr96-socket-reason-device) */
}

/* A folder entry: where it is on disk, and its path inside the folder (what a message shows). */
typedef struct {
    const char *path;
    const char *rel;
} EntryRef;

/* Note that the entry was left out. false out of memory. */
static bool skipped_add(ImportDoc *doc, const EntryRef *entry, const char *reason)
{
    if (doc->nskipped == doc->skipped_cap) {
        size_t next = (doc->skipped_cap == 0U) ? (size_t)MD_FIRST_CAP : doc->skipped_cap * 2U;
        ImportSkipped *grown = (ImportSkipped *)import_regrow(
            (void *)doc->skipped,
            (ImportRegrow){doc->nskipped * sizeof(*grown), next * sizeof(*grown)});

        if (grown == NULL) {
            return false;
        }
        doc->skipped = grown;
        doc->skipped_cap = next;
    }
    doc->skipped[doc->nskipped].name = import_dup_bytes(entry->rel, strlen(entry->rel));
    if (doc->skipped[doc->nskipped].name == NULL) {
        return false;
    }
    doc->skipped[doc->nskipped].reason = reason;
    doc->nskipped++;
    return true;
}

/* Name the file a read failed on (the reply says "can't read <path>"). Always -1; *sys_errno
   becomes ENOMEM when the name cannot be kept. */
static int io_path_set(ImportDoc *doc, const char *path, int *sys_errno)
{
    free(doc->io_path);
    doc->io_path = import_dup_bytes(path, strlen(path));
    if (doc->io_path == NULL) {
        *sys_errno = ENOMEM;
    }
    return -1;
}

/* Note an entry as skipped. 1 fine, -1 with *sys_errno (out of memory). */
static int entry_skip(ImportDoc *doc, const EntryRef *entry, const char *reason, int *sys_errno)
{
    if (!skipped_add(doc, entry, reason)) {
        *sys_errno = ENOMEM;
        return -1;
    }
    return 1;
}

/* One entry's text into doc. 1 fine, 0 not an export (a NUL), -1 with *sys_errno. */
static int entry_read(ImportDoc *doc, size_t *cap, const EntryRef *entry, int *sys_errno)
{
    char *bytes = NULL;
    size_t len = 0;
    int rc = 1;

    if (fileio_read_entry(entry->path, &bytes, &len, sys_errno) != 0) {
        return io_path_set(doc, entry->path, sys_errno);
    }
    if (memchr(bytes, '\0', len) != NULL) {
        rc = 0; /* decision:plan23-review-g3-nul-is-import-parse */
    } else if (!utf8_is_valid(bytes, len)) {
        /* decision:2026-12-23-pr96-non-utf8-skip-with-warning: not text, so not a bad record */
        rc = entry_skip(doc, entry, "not_text", sys_errno);
    } else {
        /* decision:2026-12-28-pr96-import-spec-holes, 2A: one leading UTF-8 BOM is not text */
        size_t skip = (len >= 3 && memcmp(bytes, "\xEF\xBB\xBF", 3) == 0) ? 3U : 0U;

        rc = file_read(doc, cap, bytes + skip, len - skip, entry->rel);
        if (rc < 0) {
            *sys_errno = ENOMEM;
        }
    }
    free(bytes);
    return rc;
}

/* One entry of a folder: read, or noted as skipped. A symlink is never followed. 1 fine, 0 not
   an export, -1 with *sys_errno. */
static int entry_take(ImportDoc *doc, size_t *cap, const EntryRef *entry, int *sys_errno)
{
    struct stat st;
    const char *reason = NULL;

    /* An entry that vanished since the listing (ENOENT) keeps mode 0: skipped as a "device". Any
       other failure (EACCES on a folder that can be listed but not searched) is an unreadable
       entry, which fails the import (decision:2026-12-28-pr96-import-spec-holes, 1A). */
    memset(&st, 0, sizeof(st));
    if (lstat(entry->path, &st) != 0 && errno != ENOENT) {
        *sys_errno = errno;
        return io_path_set(doc, entry->path, sys_errno);
    }
    reason = import_entry_skip_reason(st.st_mode);
    if (reason == NULL) {
        return entry_read(doc, cap, entry, sys_errno);
    }
    return entry_skip(doc, entry, reason, sys_errno);
}

/* Every readable entry directly in <dir>/<sub> (sub NULL: dir itself, without its
   settings.json). 1 fine, 0 not an export (a NUL), -1 with *sys_errno. No recursion. A symlink,
   folder, device or socket is noted and skipped; a FIFO is read as a stream. */
static int folder_read(ImportDoc *doc, size_t *cap, const char *dir, const char *sub,
                       int *sys_errno)
{
    char *where =
        (sub != NULL) ? fileio_join(dir, sub, sys_errno) : import_dup_bytes(dir, strlen(dir));
    char **names = NULL;
    size_t n = 0;
    size_t i = 0;
    int rc = 1;

    if (where == NULL) {
        *sys_errno = ENOMEM;
        return -1;
    }
    if (names_list(where, &names, &n, sys_errno) != 0) {
        rc = io_path_set(doc, where, sys_errno);
        free(where);
        return rc;
    }
    for (i = 0; i < n && rc == 1; i++) {
        char *path = fileio_join(where, names[i], sys_errno);
        char *rel = (sub != NULL) ? fileio_join(sub, names[i], sys_errno)
                                  : import_dup_bytes(names[i], strlen(names[i]));

        if (path == NULL || rel == NULL) {
            *sys_errno = ENOMEM;
            rc = -1;
        } else if (sub != NULL || strcmp(names[i], "settings.json") != 0) {
            rc = entry_take(doc, cap, &(EntryRef){.path = path, .rel = rel}, sys_errno);
        }
        free(path);
        free(rel);
    }
    names_free(names, n);
    free(where);
    return rc;
}

/* The bin folders that exist, else the folder itself. 1 fine, 0 not an export, -1 failure. */
static int folders_read(ImportDoc *doc, const char *dir, int *sys_errno)
{
    size_t cap = 0;
    size_t b = 0;
    bool any = false;
    int rc = 1;

    for (b = 0; b < (size_t)MD_BINS && rc == 1; b++) {
        char *sub = fileio_join(dir, k_bin_dirs[b], sys_errno);

        if (sub == NULL) {
            *sys_errno = ENOMEM;
            return -1;
        }
        {
            /* A symlinked bin folder counts as missing (R5 B). Only "nothing is there" means
               missing: a folder that cannot be checked is unreadable, so it fails the import (1A).
             */
            mode_t mode = 0;
            int state = import_path_state(sub, &mode, doc, sys_errno);

            if (state > 0 && S_ISDIR(mode) != 0) {
                any = true;
                rc = folder_read(doc, &cap, dir, k_bin_dirs[b], sys_errno);
            }
            free(sub);
            if (state < 0) {
                return -1;
            }
        }
    }
    if (rc == 1 && !any) {
        rc = folder_read(doc, &cap, dir, NULL, sys_errno);
    }
    return rc;
}

int import_read_md(const char *dir, ImportDoc *doc, int *sys_errno)
{
    char *settings = NULL;
    int rc = 0;

    if (doc == NULL || dir == NULL || sys_errno == NULL) {
        return -1;
    }
    memset(doc, 0, sizeof(*doc));
    if (!fileio_is_dir(dir)) {
        *sys_errno = ENOENT;
        if (fileio_exists(dir)) {
            *sys_errno = ENOTDIR;
        }
        return -1;
    }
    settings = fileio_join(dir, "settings.json", sys_errno);
    if (settings == NULL) {
        *sys_errno = ENOMEM;
        return -1;
    }
    rc = import_read_settings_file(settings, doc, sys_errno);
    free(settings);
    if (rc < 0) {
        return -1; /* doc holds only io_path */
    }
    rc = folders_read(doc, dir, sys_errno);
    if (rc == 0) {
        char *name = import_source_name(dir); /* dir/ is named dir, as in conflicts.origin */

        *sys_errno = ENOMEM; /* read only when name is NULL */
        rc = (name != NULL) ? import_not_export(doc, name) : -1;
        free(name);
    }
    if (rc == 1) {
        rc = (import_validate_memories(doc->entries, doc->nentries) == 0) ? 1 : -1;
        *sys_errno = ENOMEM;
    }
    if (rc < 0) {
        char *io_path = doc->io_path; /* the file the read failed on outlives the rest */

        doc->io_path = NULL;
        import_doc_free(doc);
        doc->io_path = io_path;
        return -1;
    }
    if (rc == 1) {
        lines_fix(doc, 0);
        import_validate_links(doc->links, doc->nlinks);
    }
    return 0;
}
