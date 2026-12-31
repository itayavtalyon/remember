#ifndef REMEMBER_H
#define REMEMBER_H

/*
 * The Remember library: a host opens a brain, sends requests as JSON, and gets
 * remember-message replies (specs/LIBRARY-API.md). C11 and C++17 compile this file.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One open brain. Opaque. One thread uses a handle at a time. */
typedef struct RememberHandle RememberHandle;

/* Ask the user to allow something. A NULL callback never counts as a yes. Called on the
   thread that made the call. */
typedef bool (*remember_confirm_fn)(void *ctx, const char *kind, const char *name,
                                    const char *body);
/* The engine tells the host a brain has events to deliver. */
typedef void (*remember_dispatch_fn)(void *ctx, const char *brain_path);
/* Fill buf with the secret that helper_id names. Return 0 after writing it as a NUL-terminated,
   non-empty string with no control byte, inside buflen. Any other return, or a bad buffer, means
   no token. buf is never NULL and starts zeroed. A NULL callback means no token. */
typedef int (*remember_token_fn)(void *ctx, const char *helper_id, char *buf, size_t buflen);
/* Called just before a write transaction commits, and before device.new writes the new id. A
   non-zero return cancels that write. */
typedef int (*remember_progress_fn)(void *ctx, const char *phase, uint64_t done, uint64_t total);

/* RememberEnv::flags */
#define REMEMBER_FLAG_NO_CREATE 0x1u

/* RememberEnv::capabilities */
#define REMEMBER_CAP_PROCESSES 0x1u
#define REMEMBER_CAP_SOCKETS 0x2u
#define REMEMBER_CAP_HOOKS 0x4u
#define REMEMBER_CAP_DAEMON 0x8u

/* Set struct_size to sizeof(RememberEnv). Every string is absolute and is copied by
   remember_open. The layout is the ABI; the padding the compiler adds on a 64-bit target is
   part of it (clang's -Wpadded is off for this struct). */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wpadded"
#endif
typedef struct RememberEnv {
    uint32_t struct_size;
    const char *data_dir;     /* required */
    const char *user_db_path; /* NULL: <data_dir>/user.db */
    const char *runtime_dir;  /* NULL: the default */
    const char *plugins_dir;  /* NULL: <data_dir>/plugins */
    uint32_t capabilities;    /* REMEMBER_CAP_* */
    uint32_t flags;           /* REMEMBER_FLAG_* */
    uint32_t busy_timeout_ms; /* 0: 2000 */
    remember_confirm_fn confirm;
    remember_dispatch_fn dispatch;
    remember_token_fn token;
    remember_progress_fn progress;
    void *callback_ctx;
} RememberEnv;
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

/* Open a handle on the brain at brain_path. Returns 0 and sets *out, or returns 1, sets *out to
   NULL and sets *error_json to a remember-message failure (free it with remember_free). out must
   not be NULL (else it fails with invalid_argument); error_json may be NULL when the caller does
   not want the failure, and is set to NULL on success. A struct_size above sizeof(RememberEnv)
   fails with invalid_argument. Nothing past env->struct_size is read. */
int remember_open(const RememberEnv *env, const char *brain_path, RememberHandle **out,
                  char **error_json);

/* Run one request (a remember-message, version 1) on an open handle. Returns the reply (free
   it with remember_free); NULL when h is NULL or memory ran out. A NULL request_json is an
   invalid_argument reply. A callback may call remember_call on another handle; on its own handle it
   gets handle_busy. */
char *remember_call(RememberHandle *h, const char *request_json);

/* Close the handle. NULL is allowed. Never close a handle while a call on it is running, from
   another thread or from one of its own callbacks. */
void remember_close(RememberHandle *h);

/* Free a string that remember_open or remember_call returned. NULL is allowed. */
void remember_free(char *s);

#ifdef __cplusplus
}
#endif

#endif /* REMEMBER_H */
