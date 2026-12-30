#ifndef REMEMBER_IMPORT_READER_H
#define REMEMBER_IMPORT_READER_H

#include "import_read.h"
#include "jsonread.h"

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

/*
 * What the three file readers share (plan 23, plan 23a). Private to the readers:
 * import_read.c (JSON), import_csv.c and import_md.c.
 */

/* A heap copy of n bytes plus a NUL, or NULL out of memory. */
char *import_dup_bytes(const char *s, size_t n);

/* The size of a block before and after import_regrow. */
typedef struct {
    size_t have;
    size_t want;
} ImportRegrow;

/* A block of bytes.want that starts with old's first bytes.have (old is freed), or NULL out of
   memory, when old is left as it was. Like realloc, but through the allocator the tests fail on
   demand. old may be NULL when bytes.have is 0. */
void *import_regrow(void *old, ImportRegrow bytes);

/* Room for one more entry in doc->entries, whose capacity is *cap (doubling). false out of
   memory. */
bool import_entries_grow(ImportDoc *doc, size_t *cap);

/* The last path component of path (the whole path when it has no '/'). */
const char *import_basename_of(const char *path);

/*
 * One memory from its field values; a NULL slot is an absent field. out must be zeroed with
 * file and line set. A wrong shape marks out bad. false when memory runs out.
 */
bool import_memory_from_fields(const JsonValue *const f[IF_COUNT], ImportMemory *out);

/* Where a memory's own links come from: the memory's id (NULL when it has none: each link is
   then an invalid link), the file name an error shows, and the line it shows. */
typedef struct {
    const char *from_id;
    const char *file;
    long long line;
} ImportLinkSource;

/*
 * Append each object of the links array (a memory's own links) to doc->links, with from set
 * to src->from_id. false when memory runs out. A value that is not an array adds nothing
 * and is the caller's to refuse.
 */
bool import_links_append(ImportDoc *doc, const JsonValue *links, const ImportLinkSource *src);

/* Why a folder entry of this file type is not read: "symlink", "directory" or "device" (a
   character or block device, or a socket); NULL for a regular file or a FIFO, which
   are read. */
const char *import_entry_skip_reason(mode_t mode);

/* The message of a bad record that holds a NUL byte (a file, a CSV row)
   (decision:2026-12-30-pr96-nul-makes-the-record-bad). Wording not yet approved by Story Weaver. */
#define IMPORT_MSG_NUL "contains a NUL byte"

/* Whole-file failure: "<base>" isn't a remember export. Returns 0. */
int import_not_export(ImportDoc *doc, const char *base);

/* Whether text holds a JSON \u0000 escape, wherever the value stops being JSON. */
bool import_has_nul_escape(const char *text, size_t len);

/* The settings file beside the export (ST-8.3a): its bytes become doc->settings_doc. 1 on
   success or when no file is there, -1 with *sys_errno set when it cannot be read. */
int import_read_settings_file(const char *path, ImportDoc *doc, int *sys_errno);

/* 1 the path exists (*mode is its lstat mode), 0 nothing is there (fileio_errno_means_absent; a
   too-long name only when its last part is over NAME_MAX), -1 it cannot be checked: doc->io_path
   names it and *sys_errno says why. */
int import_path_state(const char *path, mode_t *mode, ImportDoc *doc, int *sys_errno);

#endif /* REMEMBER_IMPORT_READER_H */
