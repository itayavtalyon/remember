#ifndef REMEMBER_PREFLIGHT_H
#define REMEMBER_PREFLIGHT_H

#include "plugin_manifest.h"

#include <stdbool.h>
#include <stddef.h>

/* After the commit, before a once-action is started (H-6, E1 A). */

typedef enum {
    PREFLIGHT_OK = 0,
    PREFLIGHT_MISSING,   /* a file is not there: plugin_preflight_failed */
    PREFLIGHT_NOT_EXEC,  /* command[0] is not executable */
    PREFLIGHT_UNTRUSTED, /* hash mismatch or no record: plugin_untrusted */
    PREFLIGHT_ERROR
} PreflightStatus;

typedef struct {
    PluginManifest *manifest;
    char *folder;
    char *name;       /* the installed name, not the one plugin.json claims */
    const char *word; /* "hook" or "plugin", a literal */
    char *text;       /* the plugin.json bytes that manifest was parsed from */
    size_t text_len;
    bool absent; /* no plugin.json and no trust record: not a plugin of this data dir */
    char pad_[sizeof(size_t) - 1U]; /* explicit tail padding (kept -Wpadded-clean) */
} PreflightPlugin;

/* Load name's manifest. word is hook when the trust record says so.
   0, or -1 (out is cleared). A missing install is 0 with a NULL manifest:
   the command check then reports MISSING. */
int preflight_open(const char *name, PreflightPlugin *out);
void preflight_close(PreflightPlugin *plugin);

/* command[0], then the trust check. path receives the command path that a
   warning names. */
PreflightStatus preflight_command(const PreflightPlugin *plugin, const PluginEntry *entry,
                                  char *path, size_t cap);

/* The action named entry, or NULL. */
const PluginEntry *preflight_action(const PreflightPlugin *plugin, const char *entry);

#endif /* REMEMBER_PREFLIGHT_H */
