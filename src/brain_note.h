#ifndef REMEMBER_BRAIN_NOTE_H
#define REMEMBER_BRAIN_NOTE_H

#include "store.h"

#include <stddef.h>

/* <dir of the user db>/brains.json. 0, or -1 when the user db path will not resolve. */
int brain_json_path(char *out, size_t cap);

/*
 * JE-3.10 for one read-write open. A read-only open does nothing.
 * On a copy, warning receives the C-38 sentence without "remember: warning: ".
 * warning may be NULL when the caller does not print.
 */
int brain_note_open(Store *store, const char *json_path, char *warning, size_t warning_cap);

/* C-01 brain_missing sentence, without the "remember: warning: " prefix. */
int brain_missing_message(const char *path, char *out, size_t cap);

#endif /* REMEMBER_BRAIN_NOTE_H */
