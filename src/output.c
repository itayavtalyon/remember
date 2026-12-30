#include "output.h"

#include "normalize.h"
#include "store.h"

#include <stdbool.h>
#include <stdio.h>
#include <string.h>

/* ASCII / UTF-8 byte constants (see also normalize.c). Unsigned to keep the
   mask arithmetic unsigned. */
static const unsigned ASCII_FIRST_PRINTABLE = 0x20U; /* first non-control byte */
static const unsigned ASCII_DEL = 0x7FU;             /* DEL control */
static const unsigned UTF8_C1_LEAD = 0xC2U;          /* lead byte of U+0080..U+00BF */
static const unsigned UTF8_C1_FIRST = 0x80U;         /* U+0080 continuation byte */
static const unsigned UTF8_C1_LAST = 0x9FU;          /* U+009F continuation byte */
static const unsigned UTF8_HIGH_BIT = 0x80U;         /* set => multibyte lead/continuation */
static const unsigned UTF8_LEAD2_MASK = 0xE0U;
static const unsigned UTF8_LEAD2_TAG = 0xC0U;
static const unsigned UTF8_LEAD3_MASK = 0xF0U;
static const unsigned UTF8_LEAD3_TAG = 0xE0U;
static const unsigned UTF8_LEAD4_MASK = 0xF8U;
static const unsigned UTF8_LEAD4_TAG = 0xF0U;

static const char *empty_str(void)
{
    static const char e[] = "";
    return e;
}

static int write_json_escape(FILE *out, unsigned char c)
{
    switch (c) {
    case '"':
        return fputs("\\\"", out);
    case '\\':
        return fputs("\\\\", out);
    case '\b':
        return fputs("\\b", out);
    case '\f':
        return fputs("\\f", out);
    case '\n':
        return fputs("\\n", out);
    case '\r':
        return fputs("\\r", out);
    case '\t':
        return fputs("\\t", out);
    default:
        if (c < ASCII_FIRST_PRINTABLE) {
            return fprintf(out, "\\u%04x", (unsigned)c);
        }
        return fputc((int)c, out);
    }
}

/* One piece of a string: len bytes of well-formed UTF-8 at at, or len 0 for one byte that is
   not (written as U+FFFD, so the document stays valid JSON). */
typedef struct {
    const char *at;
    size_t len;
} JsonUnit;

static int write_json_unit(FILE *out, JsonUnit unit)
{
    if (unit.len == 0U) {
        return fputs("\xEF\xBF\xBD", out) < 0 ? -1 : 0;
    }
    if (unit.len == 1U) {
        return write_json_escape(out, (unsigned char)unit.at[0]) < 0 ? -1 : 0;
    }
    return fwrite(unit.at, 1U, unit.len, out) == unit.len ? 0 : -1;
}

/* cppcheck-suppress staticFunction ; public API (output.h); used by tests */
int output_json_string(FILE *out, const char *s)
{
    size_t n = 0;
    size_t i = 0;

    if (out == NULL) {
        return -1;
    }
    if (s == NULL) {
        s = empty_str();
    }
    if (fputc('"', out) == EOF) {
        return -1;
    }
    n = strlen(s);
    while (i < n) {
        size_t seq = utf8_seq_len(s + i, n - i);

        if (write_json_unit(out, (JsonUnit){.at = s + i, .len = seq}) != 0) {
            return -1;
        }
        i += (seq == 0U) ? 1U : seq;
    }
    if (fputc('"', out) == EOF) {
        return -1;
    }
    return 0;
}

/* One JSON object field: its name and string value (NULL renders as ""). */
typedef struct {
    const char *name;
    const char *value;
} JsonField;

static int write_json_field_str(FILE *out, JsonField field)
{
    if (fprintf(out, ",\"%s\":", field.name) < 0) {
        return -1;
    }
    return output_json_string(out, field.value);
}

static int write_json_nullable(FILE *out, const char *name, const char *value)
{
    if (value == NULL) {
        return fprintf(out, ",\"%s\":null", name) < 0 ? -1 : 0;
    }
    return write_json_field_str(out, (JsonField){.name = name, .value = value});
}

/* A --json writer writes only the data object; remember_run wraps it in the
   remember-message envelope (decision:plan21-envelope-closed-by-app). */
static int write_data_open(FILE *out)
{
    return fputc('{', out) == EOF ? -1 : 0;
}

static const char DATA_END[] = "}";

/* Indexed by one of the three bins: a store_bin_of result, or a checked query bin. */
static const char *const BIN_TOKENS[] = {
    [STORE_BIN_LIVE] = "live",
    [STORE_BIN_EXPIRED] = "expired",
    [STORE_BIN_DELETED] = "deleted",
};

int output_json_string_array(FILE *out, const char *const *items, size_t n)
{
    size_t i = 0;

    if (fputc('[', out) == EOF) {
        return -1;
    }
    for (i = 0; i < n; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (output_json_string(out, items[i]) != 0) {
            return -1;
        }
    }
    return fputc(']', out) == EOF ? -1 : 0;
}

static int write_json_tags(FILE *out, const char *const *tags, size_t ntags)
{
    if (fputs(",\"tags\":", out) < 0) {
        return -1;
    }
    return output_json_string_array(out, tags, ntags);
}

static int write_json_raw_object(FILE *out, JsonField field)
{
    if (fprintf(out, ",\"%s\":", field.name) < 0) {
        return -1;
    }
    return fputs(field.value, out) < 0 ? -1 : 0;
}

/* Actors are written raw. Only the compact form actor_json writes may pass. */
static int actors_ok(const Entry *e)
{
    if (e->created_by == NULL || !actor_json_is_canonical(e->created_by)) {
        return 0;
    }
    if (e->updated_by == NULL || !actor_json_is_canonical(e->updated_by)) {
        return 0;
    }
    return 1;
}

/* What an entry object carries. The CLI writes local_id and the version vector; an export
   file drops local_id (JE-3.5); an event drops both and adds change_seq (R3.7, R3.8). */
typedef enum { SHAPE_CLI = 0, SHAPE_EXPORT, SHAPE_EVENT } EntryShape;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) the shape, then the event's change_seq
static int write_entry_core(FILE *out, const Entry *e, const char *now, EntryShape shape,
                            long long change_seq)
{
    const char *bin = NULL;

    /* The vector is written raw, so only the canonical compact form may pass
       (decision:plan18c-validate-peer-fields). */
    if (now == NULL || e->sync_id == NULL || !actors_ok(e) ||
        !vv_json_is_canonical(e->version_vector)) {
        return -1;
    }
    bin = BIN_TOKENS[store_bin_of(e->deleted_at, e->expires_at, now)];
    if (fputs("{\"id\":", out) < 0 || output_json_string(out, e->sync_id) != 0) {
        return -1;
    }
    if (shape == SHAPE_CLI && fprintf(out, ",\"local_id\":%lld", e->id) < 0) {
        return -1;
    }
    if (write_json_nullable(out, "key", e->key) != 0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "body", .value = e->body}) != 0) {
        return -1;
    }
    if (write_json_tags(out, (const char *const *)e->tags, e->ntags) != 0) {
        return -1;
    }
    if (write_json_raw_object(out, (JsonField){.name = "created_by", .value = e->created_by}) !=
            0 ||
        write_json_raw_object(out, (JsonField){.name = "updated_by", .value = e->updated_by}) !=
            0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "created_at", .value = e->created_at}) != 0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "updated_at", .value = e->updated_at}) != 0) {
        return -1;
    }
    if (write_json_nullable(out, "expires_at", e->expires_at) != 0) {
        return -1;
    }
    if (write_json_nullable(out, "deleted_at", e->deleted_at) != 0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "bin", .value = bin}) != 0) {
        return -1;
    }
    if (shape == SHAPE_EVENT) {
        return fprintf(out, ",\"change_seq\":%lld", change_seq) < 0 ? -1 : 0;
    }
    return write_json_raw_object(out,
                                 (JsonField){.name = "version_vector", .value = e->version_vector});
}

/* cppcheck-suppress staticFunction ; public API (output.h); used by tests */
int output_entry_json(FILE *out, const Entry *e, const char *now)
{
    if (out == NULL || e == NULL) {
        return -1;
    }
    if (write_entry_core(out, e, now, SHAPE_CLI, 0) != 0) {
        return -1;
    }
    if (fputc('}', out) == EOF) {
        return -1;
    }
    return 0;
}

int output_export_entry_json(FILE *out, const Entry *e, const char *now)
{
    if (out == NULL || e == NULL || write_entry_core(out, e, now, SHAPE_EXPORT, 0) != 0) {
        return -1;
    }
    return fputc('}', out) == EOF ? -1 : 0;
}

static int write_entry_with_links(FILE *out, const Entry *e, const StoreNeighbor *links,
                                  size_t nlinks, const char *now);

/* data{[action,] memory{}}: links only when with_links (get and add). */
static int write_memory_data(FILE *out, const char *action, const Entry *e,
                             const StoreNeighbor *links, size_t nlinks, bool with_links,
                             const char *now)
{
    int rc = 0;

    if (write_data_open(out) != 0) {
        return -1;
    }
    if (action != NULL && (fputs("\"action\":", out) < 0 || output_json_string(out, action) != 0 ||
                           fputc(',', out) == EOF)) {
        return -1;
    }
    if (fputs("\"memory\":", out) < 0) {
        return -1;
    }
    if (with_links) {
        rc = write_entry_with_links(out, e, links, nlinks, now);
    } else {
        rc = output_entry_json(out, e, now);
    }
    if (rc != 0) {
        return -1;
    }
    return fputs(DATA_END, out) < 0 ? -1 : 0;
}

int output_action_data(FILE *out, const char *action, const Entry *e, const char *now)
{
    if (out == NULL || action == NULL || e == NULL) {
        return -1;
    }
    return write_memory_data(out, action, e, NULL, 0U, false, now);
}

int output_memory_data(FILE *out, const char *action, const Entry *e, const StoreNeighbor *links,
                       size_t nlinks, const char *now)
{
    if (out == NULL || e == NULL || now == NULL) {
        return -1;
    }
    if (nlinks > 0U && links == NULL) {
        return -1;
    }
    return write_memory_data(out, action, e, links, nlinks, true, now);
}

int output_entries_data(FILE *out, const char *action, const Entry *entries, size_t count,
                        const char *now)
{
    size_t i = 0;

    if (out == NULL || action == NULL) {
        return -1;
    }
    if (count > 0U && entries == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fputs("\"action\":", out) < 0 ||
        output_json_string(out, action) != 0 ||
        fprintf(out, ",\"count\":%zu,\"entries\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (output_entry_json(out, &entries[i], now) != 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

/* Shared head of list and search data, through "total". */
static int write_page_head(FILE *out, size_t count, size_t total)
{
    if (write_data_open(out) != 0) {
        return -1;
    }
    return fprintf(out, "\"count\":%zu,\"total\":%zu", count, total) < 0 ? -1 : 0;
}

/* Shared tail: the entries array. The caller closes the data object. */
static int write_page_entries(FILE *out, const Entry *entries, size_t count,
                              const StoreNeighbor *links, size_t nlinks, const char *now)
{
    size_t i = 0;

    if (fputs(",\"entries\":[", out) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (write_entry_with_links(out, &entries[i], links, nlinks, now) != 0) {
            return -1;
        }
    }
    return fputc(']', out) == EOF ? -1 : 0;
}

/* A JSON string, or null when s is NULL. */
static int write_string_or_null(FILE *out, const char *s)
{
    if (s == NULL) {
        return fputs("null", out) < 0 ? -1 : 0;
    }
    return output_json_string(out, s);
}

/* The arguments both page envelopes share: a stream, now, and arrays that
   hold what their counts say. */
static bool page_args_ok(const FILE *out, const char *now, const Entry *entries, size_t count,
                         const StoreNeighbor *links, size_t nlinks)
{
    if (out == NULL || now == NULL) {
        return false;
    }
    if (count > 0U && entries == NULL) {
        return false;
    }
    if (nlinks > 0U && links == NULL) {
        return false;
    }
    return true;
}

int output_list_data(FILE *out, size_t count, size_t total, const Entry *entries,
                     const StoreNeighbor *links, size_t nlinks, const char *now)
{
    if (!page_args_ok(out, now, entries, count, links, nlinks)) {
        return -1;
    }
    if (write_page_head(out, count, total) != 0 ||
        write_page_entries(out, entries, count, links, nlinks, now) != 0) {
        return -1;
    }
    return fputs(DATA_END, out) < 0 ? -1 : 0;
}

/* Each facet holds the items its count says. */
static bool facets_ok(const SearchResult *res)
{
    if (res->keys.count > 0U && res->keys.items == NULL) {
        return false;
    }
    if (res->tags.count > 0U && res->tags.items == NULL) {
        return false;
    }
    return true;
}

static int write_key_item(FILE *out, const SearchKeyItem *item)
{
    const JsonField rest[] = {
        {.name = "id", .value = item->sync_id},
        {.name = "label", .value = item->label},
        {.name = "updated_at", .value = item->updated_at},
    };
    size_t i = 0;

    if (fputs("{\"key\":", out) < 0 || output_json_string(out, item->key) != 0) {
        return -1;
    }
    for (i = 0; i < sizeof rest / sizeof rest[0]; i++) {
        if (write_json_field_str(out, rest[i]) != 0) {
            return -1;
        }
    }
    return fputc('}', out) == EOF ? -1 : 0;
}

static int write_key_facet(FILE *out, const SearchKeyFacet *keys)
{
    size_t i = 0;

    if (fprintf(out, ",\"keys\":{\"total\":%zu,\"items\":[", keys->total) < 0) {
        return -1;
    }
    for (i = 0; i < keys->count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (write_key_item(out, &keys->items[i]) != 0) {
            return -1;
        }
    }
    return fputs("]}", out) < 0 ? -1 : 0;
}

static int write_tag_facet(FILE *out, const SearchTagFacet *tags)
{
    size_t i = 0;

    if (fprintf(out, ",\"tags\":{\"total\":%zu,\"items\":[", tags->total) < 0) {
        return -1;
    }
    for (i = 0; i < tags->count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (fputs("{\"tag\":", out) < 0 || output_json_string(out, tags->items[i].tag) != 0 ||
            fprintf(out, ",\"count\":%zu}", tags->items[i].count) < 0) {
            return -1;
        }
    }
    return fputs("]}", out) < 0 ? -1 : 0;
}

/* ,"bins":[...]: the bins the query covers (one, or the several a request named), in bin order. */
static int write_query_bins(FILE *out, const ListQuery *f)
{
    unsigned mask = f->bin_mask != 0U ? f->bin_mask : STORE_BIN_BIT(f->bin);
    const char *sep = "";
    unsigned bin = 0U;

    if (fputs(",\"bins\":[", out) < 0) {
        return -1;
    }
    for (bin = STORE_BIN_LIVE; bin <= STORE_BIN_DELETED; bin++) {
        if ((mask & (1U << bin)) == 0U) {
            continue;
        }
        if (fprintf(out, "%s\"%s\"", sep, BIN_TOKENS[bin]) < 0) {
            return -1;
        }
        sep = ",";
    }
    return fputc(']', out) == EOF ? -1 : 0;
}

/* query.original in the common query shape, then ranked_by and filters. */
static int write_search_query(FILE *out, const SearchQuery *q)
{
    if (fputs(",\"query\":{\"original\":{\"text\":", out) < 0 ||
        output_json_string(out, q->query) != 0 ||
        write_json_tags(out, q->filters.tags, q->filters.ntags) != 0 ||
        write_query_bins(out, &q->filters) != 0 ||
        fputs(",\"time_range\":{\"field\":\"updated_at\",\"after\":", out) < 0 ||
        write_string_or_null(out, q->filters.since) != 0 || fputs(",\"before\":", out) < 0 ||
        write_string_or_null(out, q->filters.until) != 0 ||
        fputs("}}},\"ranked_by\":\"bm25\",\"filters\":[]", out) < 0) {
        return -1;
    }
    return 0;
}

int output_search_data(FILE *out, const SearchQuery *q, const SearchResult *res,
                       const StoreNeighbor *links, size_t nlinks, const char *now)
{
    const PageResult *page = NULL;

    if (q == NULL || q->query == NULL || q->filters.bin > STORE_BIN_DELETED || res == NULL ||
        (q->filters.ntags > 0U && q->filters.tags == NULL)) {
        return -1;
    }
    page = &res->page;
    if (!page_args_ok(out, now, page->entries, page->count, links, nlinks) || !facets_ok(res)) {
        return -1;
    }
    /* archived_hidden is the number of archived memories the search did not show. It is always
       there, and it is 0 while no archive exists (decision:2026-11-12-x1-gaps-bin-keep-archived-
       hidden G3 A). */
    if (write_page_head(out, page->count, page->total) != 0 ||
        fputs(",\"archived_hidden\":0", out) < 0) {
        return -1;
    }
    if (write_key_facet(out, &res->keys) != 0 || write_tag_facet(out, &res->tags) != 0 ||
        write_page_entries(out, page->entries, page->count, links, nlinks, now) != 0 ||
        write_search_query(out, q) != 0) {
        return -1;
    }
    return fputs(DATA_END, out) < 0 ? -1 : 0;
}

enum { HUMAN_FACET_CAP = 10U }; /* E2.7 */

/* Shown items are capped at E2.7's 10 and at what the facet holds. */
static size_t facet_shown(size_t count)
{
    return count < HUMAN_FACET_CAP ? count : HUMAN_FACET_CAP;
}

/* Line end: ", ... and N more" when the facet has more matches than shown. */
static int write_facet_line_end(FILE *out, size_t shown, size_t total)
{
    if (total > shown && fprintf(out, ", \xe2\x80\xa6 and %zu more", total - shown) < 0) {
        return -1;
    }
    return fputc('\n', out) == EOF ? -1 : 0;
}

static int write_keys_human(FILE *out, const SearchKeyFacet *keys)
{
    size_t shown = facet_shown(keys->count);
    size_t i = 0;

    if (shown == 0U) {
        return 0;
    }
    if (fputs("keys: ", out) < 0) {
        return -1;
    }
    for (i = 0; i < shown; i++) {
        if ((i > 0U && fputs(", ", out) < 0) ||
            output_text_human(out, keys->items[i].key, false) != 0) {
            return -1;
        }
    }
    return write_facet_line_end(out, shown, keys->total);
}

static int write_tags_human(FILE *out, const SearchTagFacet *tags)
{
    size_t shown = facet_shown(tags->count);
    size_t i = 0;

    if (shown == 0U) {
        return 0;
    }
    if (fputs("tags: ", out) < 0) {
        return -1;
    }
    for (i = 0; i < shown; i++) {
        if ((i > 0U && fputs(", ", out) < 0) ||
            output_text_human(out, tags->items[i].tag, false) != 0 ||
            fprintf(out, " (%zu)", tags->items[i].count) < 0) {
            return -1;
        }
    }
    return write_facet_line_end(out, shown, tags->total);
}

int output_search_facets_human(FILE *out, const SearchResult *res)
{
    if (out == NULL || res == NULL || !facets_ok(res)) {
        return -1;
    }
    if (write_keys_human(out, &res->keys) != 0) {
        return -1;
    }
    return write_tags_human(out, &res->tags);
}

int output_id_human(FILE *out, long long id)
{
    if (out == NULL) {
        return -1;
    }
    if (fprintf(out, "%lld\n", id) < 0) {
        return -1;
    }
    return 0;
}

/* Control byte that could drive the terminal. Tab is safe whitespace. A
   multi-line body keeps \n; a one-line notice does not
   (decision:plan17a-notice-shared-classifier). Shared intent with
   write_preview's '?' mapping. */
static int is_terminal_ctrl(unsigned char c, bool keep_newline)
{
    if (c == (unsigned char)'\t' || (keep_newline && c == (unsigned char)'\n')) {
        return 0;
    }
    return c < ASCII_FIRST_PRINTABLE || c == ASCII_DEL;
}

/* A UTF-8 C1 control (U+0080..U+009F, bytes C2 80..C2 9F) starts at p. Some
   terminals honor U+009B as CSI (decision:plan18c-mask-c1). p[1] is read only
   after p[0] matched, so a NUL ends the string first. */
static bool is_c1_control_at(const unsigned char *p)
{
    if (p[0] == UTF8_C1_LEAD && p[1] >= UTF8_C1_FIRST && p[1] <= UTF8_C1_LAST) {
        return true;
    }
    return false;
}

/* output_text_human, and with keep_tab false a TAB is '?' too: a field of a tab-separated row
   (decision:2026-11-16-plan26-review-grill G1 A). */
static int write_masked(FILE *out, const char *text, bool keep_newline, bool keep_tab)
{
    const unsigned char *p = NULL;

    if (text == NULL) {
        return 0;
    }
    for (p = (const unsigned char *)text; *p != '\0'; p++) {
        int ch = (int)*p;

        if (is_c1_control_at(p)) {
            ch = '?';
            p++; /* both bytes of the control become one '?' */
        } else if ((!keep_tab && *p == (unsigned char)'\t') || is_terminal_ctrl(*p, keep_newline)) {
            ch = '?';
        }
        if (fputc(ch, out) == EOF) {
            return -1;
        }
    }
    return 0;
}

void output_mask_in_place(char *text)
{
    unsigned char *p = (unsigned char *)text;
    unsigned char *w = p;

    for (; *p != '\0'; p++) {
        if (is_c1_control_at(p)) {
            *w++ = (unsigned char)'?';
            p++; /* both bytes of the control become one '?' */
        } else {
            *w++ = is_terminal_ctrl(*p, false) ? (unsigned char)'?' : *p;
        }
    }
    *w = '\0';
}

int output_text_human(FILE *out, const char *text, bool keep_newline)
{
    return write_masked(out, text, keep_newline, true);
}

int output_body_human(FILE *out, const char *body)
{
    if (out == NULL) {
        return -1;
    }
    if (output_text_human(out, body, true) != 0) {
        return -1;
    }
    if (fputc('\n', out) == EOF) {
        return -1;
    }
    return 0;
}

static size_t utf8_clen(unsigned char c)
{
    if ((c & UTF8_HIGH_BIT) == 0U) {
        return 1U;
    }
    if ((c & UTF8_LEAD2_MASK) == UTF8_LEAD2_TAG) {
        return 2U;
    }
    if ((c & UTF8_LEAD3_MASK) == UTF8_LEAD3_TAG) {
        return 3U;
    }
    if ((c & UTF8_LEAD4_MASK) == UTF8_LEAD4_TAG) {
        return 4U;
    }
    return 1U;
}

/* Byte length of the UTF-8 sequence at body[i], clamped so a truncated
   trailing sequence never reads past the NUL. Bodies are validated UTF-8 on
   add; this keeps the scan in-bounds regardless. */
static size_t utf8_clen_bounded(const char *body, size_t i)
{
    size_t clen = utf8_clen((unsigned char)body[i]);
    size_t k = 0;

    for (k = 1U; k < clen; k++) {
        if (body[i + k] == '\0') {
            return 1U;
        }
    }
    return clen;
}

enum { LIST_PREVIEW_CP = 80U, STUB_PREVIEW_CP = 40U, PREVIEW_BUF = 192U };

static void fill_preview(char dst[PREVIEW_BUF], const char *body, size_t max_cp);

/* First line, max 80 codepoints, ellipsis if truncated. Control bytes → '?'. */
static int write_preview(FILE *out, const char *body)
{
    char buf[PREVIEW_BUF];

    fill_preview(buf, body, LIST_PREVIEW_CP);
    return fputs(buf, out) < 0 ? -1 : 0;
}

int output_tags_data(FILE *out, const TagCount *tags, size_t count)
{
    size_t i = 0;

    if (out == NULL) {
        return -1;
    }
    if (count > 0U && tags == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fprintf(out, "\"count\":%zu,\"tags\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (fputs("{\"name\":", out) < 0) {
            return -1;
        }
        if (output_json_string(out, tags[i].name) != 0) {
            return -1;
        }
        if (fprintf(out, ",\"count\":%lld}", tags[i].count) < 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

int output_tags_human(FILE *out, const TagCount *tags, size_t count)
{
    size_t i = 0;

    if (out == NULL) {
        return -1;
    }
    if (count > 0U && tags == NULL) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        /* Masked: stored text may come from a peer (decision:import-control-bytes-followup). */
        if (output_text_human(out, tags[i].name, false) != 0 ||
            fprintf(out, "\t%lld\n", tags[i].count) < 0) {
            return -1;
        }
    }
    return 0;
}

enum { HUMAN_RELATED_CAP = 5U };

static int write_related_ids_cell(FILE *out, long long subject_id, const StoreNeighbor *links,
                                  size_t nlinks, const char *now);

int output_entry_human_line(FILE *out, const Entry *e, const StoreNeighbor *links, size_t nlinks,
                            const char *now)
{
    size_t i = 0;

    if (out == NULL || e == NULL) {
        return -1;
    }
    if (nlinks > 0U && links == NULL) {
        return -1;
    }
    if (fprintf(out, "%lld | ", e->id) < 0) {
        return -1;
    }
    /* Masked: stored text may come from a peer (decision:import-control-bytes-followup). */
    if (output_text_human(out, e->key, false) != 0 || fputs(" | ", out) < 0) {
        return -1;
    }
    for (i = 0; i < e->ntags; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (output_text_human(out, e->tags[i], false) != 0) {
            return -1;
        }
    }
    if (fputs(" | ", out) < 0 || write_preview(out, e->body) != 0 || fputs(" | ", out) < 0) {
        return -1;
    }
    if (output_text_human(out, e->updated_at, false) != 0 || fputs(" | ", out) < 0) {
        return -1;
    }
    if (write_related_ids_cell(out, e->id, links, nlinks, now) != 0) {
        return -1;
    }
    return fputc('\n', out) == EOF ? -1 : 0;
}

static const char *link_type_token(const StoreNeighbor *n)
{
    if (n->kind == STORE_EDGE_RELATED) {
        return "related";
    }
    if (n->kind == STORE_EDGE_CITES) {
        return (n->subject_id == n->from_id) ? "cites" : "cited_by";
    }
    return (n->subject_id == n->from_id) ? "supersedes" : "superseded_by";
}

static StoreBin neighbor_bin(const StoreNeighbor *n, const char *now)
{
    return store_bin_of(n->neighbor_deleted_at, n->neighbor_expires_at, now);
}

static const char *human_bin_mark(StoreBin bin)
{
    if (bin == STORE_BIN_EXPIRED) {
        return "[expired]";
    }
    if (bin == STORE_BIN_DELETED) {
        return "[deleted]";
    }
    return NULL;
}

static void fill_preview(char dst[PREVIEW_BUF], const char *body, size_t max_cp)
{
    size_t i = 0U;
    size_t o = 0U;
    size_t cps = 0U;
    int truncated = 0;

    dst[0] = '\0';
    if (body == NULL) {
        return;
    }
    while (body[i] != '\0' && body[i] != '\n' && body[i] != '\r') {
        unsigned char c = (unsigned char)body[i];
        size_t clen = utf8_clen_bounded(body, i);
        if (cps >= max_cp) {
            truncated = 1;
            break;
        }
        if (o + clen + 4U >= PREVIEW_BUF) {
            truncated = 1;
            break;
        }
        if (c < ASCII_FIRST_PRINTABLE || c == ASCII_DEL ||
            is_c1_control_at((const unsigned char *)body + i)) {
            dst[o++] = '?';
        } else {
            size_t k = 0;
            /* utf8_clen_bounded already stops clen before a NUL. */
            for (k = 0; k < clen; k++) {
                dst[o++] = body[i + k];
            }
        }
        i += clen;
        cps++;
    }
    /* o starts at 0 and each copy leaves o + 4 < PREVIEW_BUF, so the dots and the NUL fit. */
    if (truncated) {
        dst[o++] = '.';
        dst[o++] = '.';
        dst[o++] = '.';
    }
    dst[o] = '\0';
}

/* An event's link stub has no local_id (R3.8): with_local_id is false there. */
static int write_stub_json(FILE *out, const StoreNeighbor *n, const char *now, bool with_local_id)
{
    char preview[PREVIEW_BUF];
    const char *bin = NULL;

    if (n->neighbor_sync_id == NULL) {
        return -1;
    }
    bin = BIN_TOKENS[neighbor_bin(n, now)];
    fill_preview(preview, n->neighbor_body, STUB_PREVIEW_CP);
    if (fputs("{\"id\":", out) < 0 || output_json_string(out, n->neighbor_sync_id) != 0 ||
        (with_local_id && fprintf(out, ",\"local_id\":%lld", n->neighbor_id) < 0)) {
        return -1;
    }
    if (write_json_nullable(out, "key", n->neighbor_key) != 0) {
        return -1;
    }
    if (fputs(",\"type\":", out) < 0) {
        return -1;
    }
    if (output_json_string(out, link_type_token(n)) != 0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "bin", .value = bin}) != 0) {
        return -1;
    }
    if (write_json_field_str(out, (JsonField){.name = "preview", .value = preview}) != 0) {
        return -1;
    }
    if (fputc('}', out) == EOF) {
        return -1;
    }
    return 0;
}

static int write_links_json_field(FILE *out, long long subject_id, const StoreNeighbor *links,
                                  size_t nlinks, const char *now, bool with_local_id)
{
    size_t i = 0;
    int first = 1;

    if (fputs(",\"links\":[", out) < 0) {
        return -1;
    }
    for (i = 0; i < nlinks; i++) {
        if (links[i].subject_id != subject_id) {
            continue;
        }
        if (!first && fputc(',', out) == EOF) {
            return -1;
        }
        first = 0;
        if (write_stub_json(out, &links[i], now, with_local_id) != 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF) {
        return -1;
    }
    return 0;
}

static int write_entry_with_links(FILE *out, const Entry *e, const StoreNeighbor *links,
                                  size_t nlinks, const char *now)
{
    if (write_entry_core(out, e, now, SHAPE_CLI, 0) != 0) {
        return -1;
    }
    if (write_links_json_field(out, e->id, links, nlinks, now, true) != 0) {
        return -1;
    }
    if (fputc('}', out) == EOF) {
        return -1;
    }
    return 0;
}

int output_event_memory_json(FILE *out, const Entry *e, long long change_seq, EventLinks links,
                             const char *now)
{
    if (out == NULL || e == NULL || now == NULL || (links.count > 0U && links.rows == NULL)) {
        return -1;
    }
    if (write_entry_core(out, e, now, SHAPE_EVENT, change_seq) != 0 ||
        write_links_json_field(out, e->id, links.rows, links.count, now, false) != 0) {
        return -1;
    }
    return fputc('}', out) == EOF ? -1 : 0;
}

static int write_related_ids_cell(FILE *out, long long subject_id, const StoreNeighbor *links,
                                  size_t nlinks, const char *now)
{
    size_t i = 0;
    size_t shown = 0U;
    size_t total = 0U;

    if (nlinks == 0U) {
        return 0;
    }
    for (i = 0; i < nlinks; i++) {
        if (links[i].subject_id == subject_id) {
            total++;
        }
    }
    for (i = 0; i < nlinks; i++) {
        if (links[i].subject_id != subject_id) {
            continue;
        }
        if (shown >= HUMAN_RELATED_CAP) {
            break;
        }
        if (shown > 0U && fputs(", ", out) < 0) {
            return -1;
        }
        if (fprintf(out, "%lld", links[i].neighbor_id) < 0) {
            return -1;
        }
        {
            const char *mark = human_bin_mark(neighbor_bin(&links[i], now));
            if (mark != NULL && fputs(mark, out) < 0) {
                return -1;
            }
        }
        shown++;
    }
    if (total > HUMAN_RELATED_CAP) {
        if (fprintf(out, ", +%zu", total - HUMAN_RELATED_CAP) < 0) {
            return -1;
        }
    }
    return 0;
}

int output_links_write_data(FILE *out, const char *action, const StoreNeighbor *links, size_t count,
                            const char *now)
{
    size_t i = 0;

    if (out == NULL || action == NULL || now == NULL) {
        return -1;
    }
    if (count > 0U && links == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fputs("\"action\":", out) < 0) {
        return -1;
    }
    if (output_json_string(out, action) != 0) {
        return -1;
    }
    if (fprintf(out, ",\"count\":%zu,\"links\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (write_stub_json(out, &links[i], now, true) != 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

int output_related_data(FILE *out, const Entry *subject, const StoreNeighbor *links, size_t count,
                        const char *now)
{
    size_t i = 0;

    if (out == NULL || now == NULL || subject == NULL || subject->sync_id == NULL) {
        return -1;
    }
    if (count > 0U && links == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fputs("\"id\":", out) < 0 ||
        output_json_string(out, subject->sync_id) != 0 ||
        fprintf(out, ",\"local_id\":%lld,\"key\":", subject->id) < 0) {
        return -1;
    }
    if (write_string_or_null(out, subject->key) != 0 ||
        fprintf(out, ",\"count\":%zu,\"links\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (write_stub_json(out, &links[i], now, true) != 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

int output_related_human(FILE *out, const StoreNeighbor *links, size_t count, const char *now)
{
    size_t i = 0;
    char preview[PREVIEW_BUF];

    if (out == NULL || now == NULL) {
        return -1;
    }
    if (count == 0U) {
        return 0;
    }
    if (links == NULL) {
        return -1;
    }
    if (fputs("Related:\n", out) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        const StoreNeighbor *n = &links[i];
        fill_preview(preview, n->neighbor_body, STUB_PREVIEW_CP);
        if (fprintf(out, "%s ", link_type_token(n)) < 0) {
            return -1;
        }
        if (n->neighbor_key != NULL) {
            if (output_text_human(out, n->neighbor_key, false) != 0) {
                return -1;
            }
        } else if (fprintf(out, "%lld", n->neighbor_id) < 0) {
            return -1;
        }
        {
            const char *mark = human_bin_mark(neighbor_bin(n, now));
            if (mark != NULL && fprintf(out, " %s", mark) < 0) {
                return -1;
            }
        }
        if (preview[0] != '\0' && fprintf(out, " %s", preview) < 0) {
            return -1;
        }
        if (fputc('\n', out) == EOF) {
            return -1;
        }
    }
    return 0;
}

static int write_device_id_field(FILE *out, const char *device_id)
{
    if (fputs("\"device_id\":", out) < 0) {
        return -1;
    }
    return output_json_string(out, device_id);
}

int output_device_human(FILE *out, const char *device_id)
{
    if (out == NULL || device_id == NULL) {
        return -1;
    }
    if (fprintf(out, "%s\n", device_id) < 0) {
        return -1;
    }
    return 0;
}

int output_device_data(FILE *out, const char *device_id)
{
    if (out == NULL || device_id == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || write_device_id_field(out, device_id) != 0) {
        return -1;
    }
    if (fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

/* device_id then previous: the new id, then the id it replaced (NULL is JSON null). */
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
int output_device_new_data(FILE *out, const char *device_id, const char *previous)
{
    if (out == NULL || device_id == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || write_device_id_field(out, device_id) != 0) {
        return -1;
    }
    if (fputs(",\"previous\":", out) < 0) {
        return -1;
    }
    if (write_string_or_null(out, previous) != 0) {
        return -1;
    }
    if (fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

/* brain_id then previous_brain_id: the new id, then the id it replaced. */
int output_brain_new_id_data(FILE *out, const StoreBrainId *ids)
{
    if (out == NULL || ids == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fputs("\"brain_id\":", out) < 0 ||
        output_json_string(out, ids->id) != 0 || fputs(",\"previous_brain_id\":", out) < 0 ||
        output_json_string(out, ids->previous) != 0 || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

int output_brain_rows_json(FILE *out, const BrainList *list)
{
    size_t i = 0;

    if (fputs("\"brains\":[", out) < 0) {
        return -1;
    }
    for (i = 0; i < list->count; i++) {
        const BrainRow *row = &list->rows[i];

        if ((i > 0U && fputc(',', out) == EOF) || fputs("{\"path\":", out) < 0 ||
            output_json_string(out, row->path) != 0 || fputs(",\"brain_id\":", out) < 0 ||
            output_json_string(out, row->brain_id) != 0 || fputs(",\"added_at\":", out) < 0 ||
            output_json_string(out, row->added_at) != 0 || fputc('}', out) == EOF) {
            return -1;
        }
    }
    return fputc(']', out) == EOF ? -1 : 0;
}

/* path, brain_id and added_at, tab-separated (decision:2026-11-15-plan26-coder-grill). Each
   field comes from brains.json, a file another program may have written, so each is masked,
   a TAB included, so a row always has three columns (G1 A). */
int output_brain_row_human(FILE *out, const BrainRow *row)
{
    if (out == NULL || row == NULL) {
        return -1;
    }
    if (write_masked(out, row->path, false, false) != 0 || fputc('\t', out) == EOF ||
        write_masked(out, row->brain_id, false, false) != 0 || fputc('\t', out) == EOF ||
        write_masked(out, row->added_at, false, false) != 0 || fputc('\n', out) == EOF) {
        return -1;
    }
    return 0;
}

int output_brain_list_data(FILE *out, const BrainList *list)
{
    if (out == NULL || list == NULL || (list->count > 0U && list->rows == NULL)) {
        return -1;
    }
    if (write_data_open(out) != 0 || fprintf(out, "\"count\":%zu,", list->count) < 0 ||
        output_brain_rows_json(out, list) != 0 || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

int output_brain_prune_data(FILE *out, const BrainList *removed)
{
    if (out == NULL || removed == NULL || (removed->count > 0U && removed->rows == NULL)) {
        return -1;
    }
    if (write_data_open(out) != 0 ||
        fprintf(out, "\"action\":\"pruned\",\"count\":%zu,", removed->count) < 0 ||
        output_brain_rows_json(out, removed) != 0 || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

static int output_one_conflict_json(FILE *out, const StoreConflict *row)
{
    const char *reason = NULL;

    reason = store_conflict_reason_str(row->reason);
    if (reason == NULL || row->sync_id == NULL || row->local_json == NULL ||
        row->incoming_json == NULL || row->created_at == NULL) {
        return -1;
    }
    if (fprintf(out, "{\"id\":%lld,\"memory_id\":", row->id) < 0 ||
        output_json_string(out, row->sync_id) != 0) {
        return -1;
    }
    if (fprintf(out, ",\"reason\":") < 0) {
        return -1;
    }
    if (output_json_string(out, reason) != 0) {
        return -1;
    }
    if (fprintf(out, ",\"local\":%s,\"incoming\":%s,\"created_at\":", row->local_json,
                row->incoming_json) < 0) {
        return -1;
    }
    if (output_json_string(out, row->created_at) != 0) {
        return -1;
    }
    if (fputs(",\"origin\":", out) < 0) {
        return -1;
    }
    if (row->origin == NULL) {
        if (fputs("null", out) < 0) {
            return -1;
        }
    } else if (output_json_string(out, row->origin) != 0) {
        return -1;
    }
    return (fputc('}', out) == EOF) ? -1 : 0;
}

int output_conflicts_data(FILE *out, const StoreConflict *rows, size_t count)
{
    size_t i = 0;

    if (out == NULL) {
        return -1;
    }
    if (count > 0U && rows == NULL) {
        return -1;
    }
    if (write_data_open(out) != 0 || fprintf(out, "\"count\":%zu,\"conflicts\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (i > 0U && fputc(',', out) == EOF) {
            return -1;
        }
        if (output_one_conflict_json(out, &rows[i]) != 0) {
            return -1;
        }
    }
    if (fputc(']', out) == EOF || fputs(DATA_END, out) < 0) {
        return -1;
    }
    return 0;
}

static int write_import_rejects(FILE *out, const StoreImportReject *items, size_t count)
{
    size_t i = 0;

    if (fprintf(out, ",\"rejected\":{\"count\":%zu,\"items\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (items[i].field == NULL || (i > 0U && fputc(',', out) == EOF) ||
            fprintf(out, "{\"source_local_id\":%lld,\"field\":", items[i].source_local_id) < 0 ||
            output_json_string(out, items[i].field) != 0 || fputc('}', out) == EOF) {
            return -1;
        }
    }
    return fputs("]}", out) < 0 ? -1 : 0;
}

static int write_import_errors(FILE *out, const StoreImportError *items, size_t count)
{
    size_t i = 0;

    if (fprintf(out, ",\"skipped\":%zu,\"errors\":[", count) < 0) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        if (items[i].message == NULL || items[i].file == NULL ||
            (i > 0U && fputc(',', out) == EOF) || fputs("{\"file\":", out) < 0 ||
            output_json_string(out, items[i].file) != 0 ||
            fprintf(out, ",\"line\":%lld,\"message\":", items[i].line) < 0 ||
            output_json_string(out, items[i].message) != 0 || fputc('}', out) == EOF) {
            return -1;
        }
    }
    return fputc(']', out) == EOF ? -1 : 0;
}

int output_import_data(FILE *out, const StoreImportResult *r)
{
    size_t i = 0;

    if (out == NULL || r == NULL || (r->nconflicts > 0U && r->conflicts == NULL) ||
        (r->nrejected > 0U && r->rejected == NULL) || (r->nerrors > 0U && r->errors == NULL) ||
        r->skipped != r->nerrors) {
        return -1;
    }
    if (write_data_open(out) != 0 ||
        fprintf(out,
                "\"action\":\"imported\",\"inserted\":%zu,\"updated\":%zu,\"unchanged\":%zu,"
                "\"conflicts\":{\"count\":%zu,\"items\":[",
                r->inserted, r->updated, r->unchanged, r->nconflicts) < 0) {
        return -1;
    }
    for (i = 0; i < r->nconflicts; i++) {
        if ((i > 0U && fputc(',', out) == EOF) ||
            output_one_conflict_json(out, &r->conflicts[i]) != 0) {
            return -1;
        }
    }
    if (fputs("]}", out) < 0 || write_import_rejects(out, r->rejected, r->nrejected) != 0 ||
        write_import_errors(out, r->errors, r->nerrors) != 0) {
        return -1;
    }
    if (fprintf(out, ",\"settings\":{\"written\":%zu,\"unchanged\":%zu,\"skipped\":%zu}",
                r->settings.written, r->settings.unchanged, r->settings.skipped) < 0) {
        return -1;
    }
    return fputs(DATA_END, out) < 0 ? -1 : 0;
}

int output_export_data(FILE *out, const OutputExport *result)
{
    if (fputs("{\"action\":\"exported\",\"format\":", out) < 0 ||
        output_json_string(out, result->format) != 0 || fputs(",\"path\":", out) < 0 ||
        output_json_string(out, result->path) != 0 ||
        fprintf(out, ",\"count\":%zu,\"links\":%zu}", result->count, result->links) < 0) {
        return -1;
    }
    return 0;
}

int output_rebuilt(FILE *out, bool json, size_t entries)
{
    int n = 0;

    if (out == NULL) {
        return -1;
    }
    if (json) {
        n = fprintf(out, "{\"action\":\"rebuilt\",\"entries\":%zu}", entries);
    } else {
        n = fprintf(out, "rebuilt %zu\n", entries);
    }
    if (n < 0) {
        return -1;
    }
    return 0;
}
