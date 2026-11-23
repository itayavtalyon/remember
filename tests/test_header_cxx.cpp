// include/remember.h compiles as C++17 and keeps the layout a host built against it relies on
// (plan 29, header_compiles_cxx). No code runs: tests/test_header_cxx.sh compiles this file only.
#include "remember.h"

#include <cstddef>
#include <type_traits>

static_assert(REMEMBER_FLAG_NO_CREATE == 0x1u, "flag bit");
static_assert(REMEMBER_CAP_PROCESSES == 0x1u && REMEMBER_CAP_SOCKETS == 0x2u &&
                  REMEMBER_CAP_HOOKS == 0x4u && REMEMBER_CAP_DAEMON == 0x8u,
              "capability bits");
static_assert(std::is_standard_layout<RememberEnv>::value, "RememberEnv is a C struct");
static_assert(offsetof(RememberEnv, struct_size) == 0, "struct_size is first");
static_assert(offsetof(RememberEnv, data_dir) > offsetof(RememberEnv, struct_size), "order");
static_assert(offsetof(RememberEnv, callback_ctx) > offsetof(RememberEnv, progress), "order");
static_assert(std::is_same<decltype(&remember_open),
                           int (*)(const RememberEnv *, const char *, RememberHandle **,
                                   char **)>::value,
              "remember_open");
static_assert(std::is_same<decltype(&remember_call), char *(*)(RememberHandle *, const char *)>::value,
              "remember_call");
static_assert(std::is_same<decltype(&remember_close), void (*)(RememberHandle *)>::value,
              "remember_close");
static_assert(std::is_same<decltype(&remember_free), void (*)(char *)>::value, "remember_free");

// A redeclaration with C linkage fails to compile when the header forgot extern "C".
extern "C" int remember_open(const RememberEnv *, const char *, RememberHandle **, char **);
extern "C" char *remember_call(RememberHandle *, const char *);
extern "C" void remember_close(RememberHandle *);
extern "C" void remember_free(char *);

int main()
{
    RememberEnv env = {};

    env.struct_size = sizeof(RememberEnv);
    return env.struct_size == sizeof(RememberEnv) ? 0 : 1;
}
