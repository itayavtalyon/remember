#ifndef REMEMBER_BRAINS_H
#define REMEMBER_BRAINS_H

#include <stdbool.h>
#include <stddef.h>

/* <data dir>/brains.json (JE-3.10). Remember is the only writer. */

enum { BRAIN_LIST_MAX = 128, BRAIN_ID_CAP = 64, BRAIN_WHEN_CAP = 40 };

typedef enum BrainListCode {
    BRAIN_LIST_UNCHANGED = 0,
    BRAIN_LIST_ADDED,
    BRAIN_LIST_MOVED,
    BRAIN_LIST_CLONED,
    BRAIN_LIST_UPDATED,
    BRAIN_LIST_PRUNED,
    BRAIN_LIST_IO,
    BRAIN_LIST_PARSE
} BrainListCode;

typedef struct BrainRow {
    char *path;
    char *brain_id;
    char *added_at;
} BrainRow;

typedef struct BrainList {
    BrainRow *rows;
    size_t count;
} BrainList;

/* True when path is a brain file whose brain_meta.brain_id is brain_id. */
typedef bool (*BrainStillFn)(void *ctx, const char *path, const char *brain_id);

/* True when path has no brain file. */
typedef bool (*BrainMissingFn)(void *ctx, const char *path);

void brain_list_free(BrainList *list);

/* Missing file is an empty list and BRAIN_LIST_UNCHANGED. */
BrainListCode brain_list_read(const char *json_path, BrainList *out);

/*
 * Record the brain just opened at real_path. still is required: a NULL
 * callback writes nothing and returns BRAIN_LIST_IO. minted_id is used only
 * when this file is a copy of a brain that is still at the other path.
 * now is the added_at of a new entry (RFC 3339 UTC).
 */
BrainListCode brain_list_record(const char *json_path, const char *real_path, const char *brain_id,
                                const char *now, const char *minted_id, BrainStillFn still,
                                void *ctx);

/* Drop rows whose path missing() says is gone. missing NULL writes nothing. */
BrainListCode brain_list_prune(const char *json_path, BrainMissingFn missing, void *ctx,
                               size_t *removed);

#endif /* REMEMBER_BRAINS_H */
