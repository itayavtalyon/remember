#include "brain_note.h"

#include "brains.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool still_there(void *ctx, const char *path, const char *brain_id)
{
    (void)ctx;
    return store_path_has_brain_id(path, brain_id);
}

int brain_json_path(char *out, size_t cap)
{
    char userdb[REMEMBER_PATH_MAX];
    char err[64];
    char *slash = NULL;

    if (out == NULL || cap == 0U) {
        return -1;
    }
    out[0] = '\0';
    err[0] = '\0';
    if (util_resolve_user_db_path(userdb, sizeof(userdb), err, sizeof(err)) != 0) {
        return -1;
    }
    slash = strrchr(userdb, '/');
    if (slash == NULL) {
        return -1;
    }
    *slash = '\0';
    if ((size_t)snprintf(out, cap, "%s/brains.json", userdb) >= cap) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

int brain_missing_message(const char *path, char *out, size_t cap)
{
    int wrote = 0;

    if (path == NULL || out == NULL || cap == 0U) {
        return -1;
    }
    wrote = snprintf(out, cap,
                     "brain \"%s\" is in the list but isn't on disk. If you moved it, open it "
                     "once from its new place. Otherwise run 'remember brain prune' to remove it "
                     "from the list.",
                     path);
    if (wrote < 0 || (size_t)wrote >= cap) {
        out[0] = '\0';
        return -1;
    }
    return 0;
}

int brain_note_open(Store *store, const char *json_path, char *warning, size_t warning_cap)
{
    char id[64];
    char minted[64];
    char real_path[REMEMBER_PATH_MAX];
    char now[40];
    char *resolved = NULL;
    BrainListCode code = BRAIN_LIST_IO;

    if (warning != NULL && warning_cap > 0U) {
        warning[0] = '\0';
    }
    if (store == NULL || json_path == NULL || json_path[0] == '\0' || !store_is_writable(store)) {
        return 0;
    }
    if (store_brain_id(store, id, sizeof(id)) != STORE_OK) {
        return -1;
    }
    resolved = realpath(store_path(store), real_path);
    if (resolved == NULL) {
        if (strlen(store_path(store)) >= sizeof(real_path)) {
            return -1;
        }
        memcpy(real_path, store_path(store), strlen(store_path(store)) + 1U);
    }
    if (utc_now(now, sizeof(now)) != 0 || store_mint_uuid(minted, sizeof(minted)) != 0) {
        return -1;
    }
    code = brain_list_record(json_path, real_path, id, now, minted, still_there, NULL);
    if (code == BRAIN_LIST_CLONED) {
        if (store_brain_set_id(store, minted) != STORE_OK) {
            return -1;
        }
        if (warning != NULL && warning_cap > 0U) {
            int wrote = snprintf(warning, warning_cap,
                                 "brain \"%s\" looks like a copy of another brain, so it got its "
                                 "own new id, %s. The original keeps the old id. Both now sync "
                                 "and run hooks as separate brains.",
                                 real_path, minted);
            if (wrote < 0 || (size_t)wrote >= warning_cap) {
                warning[0] = '\0';
                return -1;
            }
        }
        return 0;
    }
    if (code == BRAIN_LIST_IO || code == BRAIN_LIST_PARSE) {
        return -1;
    }
    return 0;
}
