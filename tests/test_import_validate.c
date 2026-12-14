#include "import_read.h"
#include "import_validate.h"
#include "register.h"
#include "test.h"

#include <stdlib.h>
#include <string.h>

/*
 * Pure unit tests for import_validate (plan 23a): the field a bad record names. The readers
 * only hand it canonical actors and vectors, so the two checks that guard a record filled by
 * any other code are driven here with a record built by hand.
 */

static char *dup_text(const char *text)
{
    size_t n = strlen(text) + 1U;
    char *out = (char *)malloc(n);

    if (out == NULL) {
        ASSERT_TRUE(out != NULL);
        return NULL;
    }
    memcpy(out, text, n);
    return out;
}

static void free_memory(ImportMemory *m)
{
    free(m->body);
    free(m->created_by);
    free(m->version_vector);
}

TEST(import_validate_names_a_created_by_that_is_not_canonical)
{
    ImportMemory m;

    memset(&m, 0, sizeof(m));
    m.body = dup_text("body");
    m.created_by = dup_text("{\"id\":null,\"kind\":\"human\"}");
    ASSERT_EQ_INT(import_validate_memories(&m, 1U), 0);
    ASSERT_TRUE(m.bad);
    ASSERT_STREQ(m.bad_message, "invalid actor");
    ASSERT_EQ_INT(m.bad_field, IF_CREATED_BY);
    free_memory(&m);
}

TEST(import_validate_names_a_version_vector_that_is_not_canonical)
{
    ImportMemory m;

    memset(&m, 0, sizeof(m));
    m.body = dup_text("body");
    m.version_vector = dup_text("{\"x\":1}");
    ASSERT_EQ_INT(import_validate_memories(&m, 1U), 0);
    ASSERT_TRUE(m.bad);
    ASSERT_STREQ(m.bad_message, "invalid version_vector");
    ASSERT_EQ_INT(m.bad_field, IF_VERSION_VECTOR);
    free_memory(&m);
}

void register_import_validate_tests(void)
{
    RUN_TEST(import_validate_names_a_created_by_that_is_not_canonical);
    RUN_TEST(import_validate_names_a_version_vector_that_is_not_canonical);
}
