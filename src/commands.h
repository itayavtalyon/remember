#ifndef REMEMBER_COMMANDS_H
#define REMEMBER_COMMANDS_H

#include "store.h"

#include <stdbool.h>

/* Subcommand runners. rest_argv is command-local (globals already stripped).
 * Return process exit codes: REMEMBER_OK / REMEMBER_ERR / REMEMBER_NOT_FOUND.
 */
int cmd_add(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_get(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_list(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_search(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_delete(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_update(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_tags(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_purge(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_link(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_unlink(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_related(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_rekey(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_import(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_conflicts(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_conflict(Store *s, bool json, int rest_argc, const char **rest_argv);
/* The invalid_argument failure of a keep by authorship that found no one version from this device:
   conflict_id and the versions, with the failure's detail listing each. Returns the exit code. */
int cmd_conflict_report_unclear(long long conflict_id, const StoreConflictVersions *versions);
int cmd_device(Store *s, bool json, int rest_argc, const char **rest_argv);
int cmd_repair(Store *s, bool json, int rest_argc, const char **rest_argv);
/* Exactly `device new`: its open replaces an invalid sidecar (Itay 2026-10-13). */
bool cmd_device_mints(int rest_argc, const char **rest_argv);
/* 0 for exactly `search-index`; else prints usage and returns -1. Runs before
   the open, which never creates a brain (decision:plan16-repair-no-create). */
int cmd_repair_reject_args(int rest_argc, const char **rest_argv);
int cmd_brain(Store *s, bool json, int rest_argc, const char **rest_argv);
/* True for `new-id`, which opens the brain. `list` and `prune` do not. */
bool cmd_brain_uses_store(int rest_argc, const char **rest_argv);
/* `brain list` and `brain prune`: brains.json only, no brain is opened. */
int cmd_brain_file(bool json, int busy_timeout_ms, int rest_argc, const char **rest_argv);
/* The envelope type noun.verb of a brain subcommand. */
const char *cmd_brain_reply(int rest_argc, const char **rest_argv);
/* 0 for `new-id`, `list` or `prune` with no argument; else prints usage and
   returns -1. Runs before the open, so `remember brain` does not create a brain
   file. */
int cmd_brain_reject_args(int rest_argc, const char **rest_argv);
int cmd_export(Store *s, bool json, int rest_argc, const char **rest_argv);
/* 0 when the export flags parse; else prints the usage error and returns -1.
   Runs before the open, which never creates a brain for export. */
int cmd_export_reject_args(int rest_argc, const char **rest_argv);
int cmd_settings(Store *s, bool json, int rest_argc, const char **rest_argv);
/* Emit ST-8.4 / ST-8.5 skip warnings for a settings import report.
   settings_alone keeps the D-15 "This brain wasn't changed." sentence. */
int settings_import_warn_skips(const SettingsRegistry *reg, const SettingImportReport *rep,
                               bool settings_alone);
/* "setting.get" when rest starts with get, otherwise "unknown". */
const char *cmd_settings_reply(int rest_argc, const char **rest_argv);
int cmd_plugin(Store *s, bool json, int rest_argc, const char **rest_argv);
/* 0 when the subcommand is one this plan ships. Else prints usage and returns -1,
   before a brain is opened. */
int cmd_plugin_reject_args(int rest_argc, const char **rest_argv);
/* "plugin.<verb>" of the reply type. */
const char *cmd_plugin_reply(int rest_argc, const char **rest_argv);

#endif /* REMEMBER_COMMANDS_H */
