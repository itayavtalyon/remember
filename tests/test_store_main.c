#include "harness.h"
#include "register.h"
#include "test.h"

#include <stdio.h>

/*
 * In-process unit tests under ASan/UBSan (and LSan on Linux CI).
 * No fork/exec harness — the process under test is instrumented directly.
 * Covers store port + normalize/hash pure helpers.
 *
 * usage: remember_store_tests
 */
int main(void)
{
    harness_pin_environment();
    register_store_tests();
    register_normalize_tests();
    register_schema_v5_tests();
    register_schema_v6_tests();
    register_unicode_tests();
    register_search_terms_tests();
    register_output_tests();
    register_jsonread_tests();
    register_import_validate_tests();
    register_outbox_tests();
    register_plugins_tests();

    (void)printf("\n== unit (sanitized) summary ==\n");
    (void)printf("tests run:     %d\n", g_tests_run);
    (void)printf("tests failed:  %d\n", g_tests_failed);
    (void)printf("asserts run:   %d\n", g_asserts_run);
    (void)printf("asserts fail:  %d\n", g_asserts_failed);

    if (g_tests_run == 0) {
        (void)fprintf(stderr, "no unit tests registered\n");
        return 2;
    }
    return (g_asserts_failed == 0) ? 0 : 1;
}
