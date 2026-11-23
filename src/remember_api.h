#ifndef REMEMBER_API_H
#define REMEMBER_API_H

/*
 * Engine-private companions of include/remember.h: what the engine's tests and the table of
 * requests (api_table.h) see of a handle.
 */

#include "remember.h"
#include "remember_env.h"

/* The env a handle copied from its caller. Never NULL for an open handle. */
const EngineEnv *api_handle_env(const RememberHandle *h);

/* remember_call that also returns the exit code the CLI would have given (0, 1, 2, 3, 5 ...), for
   the engine's tests. rc_out may be NULL. */
char *api_call_rc(RememberHandle *h, const char *request_json, int *rc_out);

#endif /* REMEMBER_API_H */
