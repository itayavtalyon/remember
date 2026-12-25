#ifndef REMEMBER_IMPORT_READ_H
#define REMEMBER_IMPORT_READ_H

#include <stdbool.h>
#include <stddef.h>

enum {
    IMPORT_TAIL_PAD = 7,
    IMPORT_MEMORY_PAD = 11
}; /* explicit tail padding (kept -Wpadded-clean) */

/*
 * In-memory import document (plan 23). Readers fill this; validate marks bad
 * memories and links; the store merge writes the good ones. Settings land in
 * a later stage.
 */

/* The memory fields a file reader can fault. A bad record names one, so the Markdown
   reader can report that front-matter line (plan 23, D37). IF_NONE is a problem with
   no field of its own (a body, a whole record). */
typedef enum {
    IF_NONE = 0,
    IF_ID,
    IF_KEY,
    IF_BODY,
    IF_TAGS,
    IF_CREATED_BY,
    IF_CREATED_AT,
    IF_UPDATED_AT,
    IF_EXPIRES_AT,
    IF_DELETED_AT,
    IF_VERSION_VECTOR,
    IF_COUNT
} ImportField;

typedef struct {
    char *id;   /* lowercase UUID, or NULL when absent */
    char *key;  /* NULL when absent */
    char *body; /* required after validate; may be NULL before */
    char **tags;
    size_t ntags;
    char *created_by;         /* canonical actor JSON, or NULL */
    char *created_at;         /* or NULL → now on insert */
    char *updated_at;         /* or NULL → now on insert */
    char *expires_at;         /* or NULL */
    char *deleted_at;         /* or NULL */
    char *version_vector;     /* or NULL → "{}" on insert */
    char *file;               /* basename (JSON/CSV) or relative path (MD) */
    const char *bad_message;  /* static message when bad */
    int line;                 /* 1-based line of the entry's '{' */
    ImportField bad_field;    /* the field a bad record faults, else IF_NONE */
    int field_line[IF_COUNT]; /* Markdown: the front-matter line of each field, else 0 */
    bool bad;
    char pad_[IMPORT_MEMORY_PAD];
} ImportMemory;

typedef struct {
    char *from;       /* lowercase UUID; required for top-level JSON links */
    char *to;         /* lowercase UUID */
    char *kind;       /* related | cites | supersedes */
    char *created_at; /* or NULL → now */
    char *updated_at; /* or NULL → now */
    char *deleted_at; /* or NULL (live); set → tombstone */
    char *file;
    const char *bad_message;
    long long line; /* JSON line, or the source entry_links rowid for --from-db */
    bool bad;
    char pad_[IMPORT_TAIL_PAD];
} ImportLink;

/* A folder entry the Markdown reader did not read (warning import_entry_skipped). */
typedef struct {
    char *name;         /* the entry's path inside the folder (heap) */
    const char *reason; /* symlink, device, directory or not_text (static) */
} ImportSkipped;

typedef struct {
    char *brain_id; /* lowercase, or NULL when absent */
    ImportMemory *entries;
    size_t nentries;
    ImportLink *links;
    size_t nlinks;
    size_t links_cap;       /* slots allocated in links (import_links_append doubles it) */
    ImportSkipped *skipped; /* Markdown: the entries left out, in folder order */
    size_t nskipped;
    size_t skipped_cap; /* slots allocated in skipped (doubles) */
    char *settings_doc; /* nested remember-settings-export JSON, or NULL */
    size_t settings_len;
    char *unknown_field; /* first unknown member name (heap), or NULL */
    /* Whole-file failure (import_parse). parse_message is heap when set. */
    char *parse_message;
    /* Optional heap fix; NULL means the catalog fix. */
    char *parse_fix;
    /* Heap: the file a failed read could not read, when not the source itself. */
    char *io_path;
    /* Heap: the sidecar settings file, or NULL. */
    char *settings_path;
    /* Document version when known. */
    long long version;
    bool version_too_new;
    char pad_[IMPORT_TAIL_PAD];
} ImportDoc;

void import_doc_free(ImportDoc *doc);

/* The name of an import source for conflicts.origin and messages: the last path component,
   without trailing slashes, so --from-md dir/ is named dir. Heap, NULL out of memory. */
char *import_source_name(const char *path);

/*
 * Read a remember-export JSON file through fileio + jsonread. On a whole-file
 * failure, returns 0 with doc->parse_message set. On I/O failure returns -1
 * and sets *sys_errno. Settings are ignored until stage 6.
 */
int import_read_json(const char *path, ImportDoc *doc, int *sys_errno);

/*
 * Read a Markdown export folder (plan 23a) the same way: the three bin folders,
 * or the folder itself, then settings.json. Same return values.
 */
int import_read_md(const char *dir, ImportDoc *doc, int *sys_errno);

/*
 * Read a CSV export file (plan 23a) and the settings file beside it. Same return
 * values.
 */
int import_read_csv(const char *path, ImportDoc *doc, int *sys_errno);

#endif /* REMEMBER_IMPORT_READ_H */
