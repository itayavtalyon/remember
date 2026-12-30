#!/usr/bin/env bash
# scripts/check-api-boundaries.sh passes on this tree, and fails on each violation it names, in
# each form the syntax allows (plan 29; the gate's own fixture).
# usage: test_api_boundaries.sh SOURCE_ROOT
set -euo pipefail
root="${1:?usage: $0 SOURCE_ROOT}"
check="$root/scripts/check-api-boundaries.sh"
fixture="$(mktemp -d)"
trap 'rm -rf "$fixture"' EXIT

"$check" "$root"

# A copy of the three places the check reads, with one violation put in.
expect_fail() {
  local what="$1" file="$2" line="$3"
  rm -rf "$fixture/t"
  mkdir -p "$fixture/t/src" "$fixture/t/include"
  cp "$root"/src/*.c "$root"/src/*.h "$fixture/t/src/"
  cp "$root/include/remember.h" "$fixture/t/include/"
  printf '%s\n' "$line" >>"$fixture/t/$file"
  if "$check" "$fixture/t" >/dev/null 2>&1; then
    echo "FAIL: the check let through: $what"
    exit 1
  fi
}

expect_pass() {
  local what="$1" file="$2" line="$3"
  rm -rf "$fixture/t"
  mkdir -p "$fixture/t/src" "$fixture/t/include"
  cp "$root"/src/*.c "$root"/src/*.h "$fixture/t/src/"
  cp "$root/include/remember.h" "$fixture/t/include/"
  printf '%s\n' "$line" >>"$fixture/t/$file"
  if ! "$check" "$fixture/t" >/dev/null 2>&1; then
    echo "FAIL: the check refused: $what"
    exit 1
  fi
}

expect_fail "getenv HOME in util.c" src/util.c 'static const char *x(void) { return getenv("HOME"); }'
expect_fail "getenv XDG_DATA_HOME in the app" src/remember_app.c 'static const char *y(void) { return getenv("XDG_DATA_HOME"); }'
expect_fail "getenv XDG_RUNTIME_DIR in a header" src/util.h '#define Z getenv("XDG_RUNTIME_DIR")'
expect_fail "env_nonempty HOME" src/brain_note.c 'static const char *e(void) { return env_nonempty("HOME"); }'
expect_fail "XDG_CONFIG_HOME" src/diag.c 'static const char *c(void) { return getenv("XDG_CONFIG_HOME"); }'
expect_fail "getpwuid" src/store_sqlite.c 'static void p(void) { (void)getpwuid(0); }'
expect_fail "fork in the api" src/remember_api.c 'static void f(void) { (void)fork(); }'
expect_fail "pthread_create in the api" src/remember_api.c 'static void t(void) { pthread_create(0, 0, 0, 0); }'
expect_fail "thrd_create in the api" src/remember_api.c 'static void t2(void) { thrd_create(0, 0, 0); }'
expect_fail "execv in the api" src/remember_api.c 'static void x2(void) { execv("a", 0); }'
expect_fail "system in the api" src/remember_api.c 'static void s(void) { system("a"); }'
expect_fail "remember_run in the public header" include/remember.h 'int remember_run(int, char *const *, FILE *, FILE *);'
expect_fail "remember_main in the public header" include/remember.h 'int remember_main(int, char *const *);'
expect_fail "a mutable static int" src/util.c 'static int g_x;'
expect_fail "a static pointer to const" src/store_sqlite.c 'static const char *g_y;'
expect_fail "a static pointer array set to NULL" src/diag.c 'static char **g_z = NULL;'
expect_fail "a function-scope static" src/util.c 'static void q(void) {
    static int calls;
    calls++;
}'
expect_fail "a static under a non-test #ifdef" src/events.c '#ifdef REMEMBER_PROCESSES
static size_t g_n;
#endif'
expect_fail "a static in the #else of a test block" src/util.c '#ifdef REMEMBER_TEST_HOOKS
#else
static int g_e;
#endif'
expect_fail "a static whose name starts with const" src/util.c 'static int constant_n;'
expect_fail "a static pointer whose name starts with const" src/util.c 'static char *constp;'
expect_pass "a _Thread_local static" src/util.c 'static _Thread_local int g_ok;'
expect_pass "a const table of const pointers" src/util.c 'static const char *const k_names[] = {"a"};'
expect_pass "a static in a test block" src/util.c '#ifdef REMEMBER_TEST_HOOKS
static int g_t;
#endif'
expect_pass "a static function" src/util.c 'static int h(int v) { return v; }'
expect_pass "the process-wide SQLite pthread_once" src/store_sqlite.c \
  'static pthread_once_t g_sqlite_library_once = PTHREAD_ONCE_INIT;'
expect_pass "the process-wide SQLite init rc" src/store_sqlite.c \
  'static int g_sqlite_library_init_rc = 0;'
echo "ok: the boundary check passes here and fails on every injected violation"
