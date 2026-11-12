#include "commands.h"
#include "commands_common.h"
#include "diag.h"

#include "appio.h"
#include "brain_note.h"
#include "brains.h"
#include "exit_codes.h"
#include "output.h"
#include "store.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool path_is_missing(void *ctx, const char *path)
{
    (void)ctx;
    return path == NULL || access(path, F_OK) != 0;
}

const char *cmd_brain_reply(int rest_argc, const char **rest_argv)
{
    if (rest_argc >= 1 && rest_argv != NULL && strcmp(rest_argv[0], "list") == 0) {
        return "brain.list";
    }
    if (rest_argc >= 1 && rest_argv != NULL && strcmp(rest_argv[0], "prune") == 0) {
        return "brain.prune";
    }
    return "brain.new_id";
}

/* 0 when the subcommand is one this plan owns. Anything else is usage. */
int cmd_brain_reject_args(int rest_argc, const char **rest_argv)
{
    if (rest_argc == 1 && rest_argv != NULL &&
        (strcmp(rest_argv[0], "new-id") == 0 || strcmp(rest_argv[0], "list") == 0 ||
         strcmp(rest_argv[0], "prune") == 0)) {
        return 0;
    }
    if (rest_argc > 1 && rest_argv != NULL &&
        (strcmp(rest_argv[0], "new-id") == 0 || strcmp(rest_argv[0], "list") == 0 ||
         strcmp(rest_argv[0], "prune") == 0)) {
        err_msg(DIAG_USAGE, "brain takes one of 'new-id', 'list', or 'prune'");
        return -1;
    }
    err_msg(DIAG_USAGE, "brain takes 'new-id', 'list', or 'prune'");
    return -1;
}

static int cmd_brain_list(bool json)
{
    char file[REMEMBER_PATH_MAX];
    BrainList list;
    const char **paths = NULL;
    size_t i = 0;
    int rc = REMEMBER_OK;

    if (brain_json_path(file, sizeof(file)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, "cannot open the brain list");
        return REMEMBER_ERR;
    }
    memset(&list, 0, sizeof(list));
    if (brain_list_read(file, &list) != BRAIN_LIST_UNCHANGED) {
        err_msg(DIAG_IMPORT_PARSE, "the brain list could not be read");
        return REMEMBER_ERR;
    }
    if (!json) {
        for (i = 0; i < list.count; i++) {
            /* Masked: brains.json is a file anyone with the data dir can edit. */
            if (output_text_human(app_out(), list.rows[i].path, false) != 0 ||
                fputc('\n', app_out()) == EOF) {
                rc = REMEMBER_ERR;
                break;
            }
        }
    } else {
        paths = (const char **)calloc(list.count == 0U ? 1U : list.count, sizeof(*paths));
        if (paths == NULL && list.count > 0U) {
            brain_list_free(&list);
            err_msg(DIAG_OUT_OF_MEMORY, "out of memory");
            return REMEMBER_ERR;
        }
        for (i = 0; i < list.count; i++) {
            paths[i] = list.rows[i].path;
        }
        if (output_string_list_data(app_out(), "paths", paths, list.count) != 0) {
            rc = REMEMBER_ERR;
        }
        free(paths);
    }
    brain_list_free(&list);
    if (rc != REMEMBER_OK) {
        err_msg(DIAG_INTERNAL, "failed to write output");
    }
    return rc;
}

static int cmd_brain_prune(bool json)
{
    char file[REMEMBER_PATH_MAX];
    size_t removed = 0;
    BrainListCode code = BRAIN_LIST_IO;

    if (brain_json_path(file, sizeof(file)) != 0) {
        err_msg(DIAG_CANNOT_OPEN, "cannot open the brain list");
        return REMEMBER_ERR;
    }
    code = brain_list_prune(file, path_is_missing, NULL, &removed);
    if (code != BRAIN_LIST_UNCHANGED && code != BRAIN_LIST_PRUNED) {
        err_msg(DIAG_IO_ERROR, "the brain list could not be updated");
        return REMEMBER_ERR;
    }
    if (json && output_removed_count_data(app_out(), removed) != 0) {
        err_msg(DIAG_INTERNAL, "failed to write output");
        return REMEMBER_ERR;
    }
    return REMEMBER_OK;
}

int cmd_brain(Store *s, bool json, int rest_argc, const char **rest_argv)
{
    StoreBrainId ids = {0};
    StoreStatus st = STORE_OK;
    int rc = 0;

    if (rest_argc == 1 && rest_argv != NULL && strcmp(rest_argv[0], "list") == 0) {
        (void)s;
        return cmd_brain_list(json);
    }
    if (rest_argc == 1 && rest_argv != NULL && strcmp(rest_argv[0], "prune") == 0) {
        (void)s;
        return cmd_brain_prune(json);
    }
    st = store_brain_new_id(s, &ids);
    if (st != STORE_OK) {
        err_store(s, st);
        return REMEMBER_ERR;
    }
    if (json) {
        rc = output_brain_new_id_data(app_out(), &ids);
    } else {
        rc = output_device_human(app_out(), ids.id);
    }
    if (rc != 0) {
        err_msg(DIAG_INTERNAL, "failed to write output");
        return REMEMBER_ERR;
    }
    return REMEMBER_OK;
}
