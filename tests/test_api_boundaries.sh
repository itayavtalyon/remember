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
echo "ok: the boundary check passes here and fails on every injected violation"
