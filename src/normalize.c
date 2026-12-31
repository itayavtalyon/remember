#include "normalize.h"

#include "sha256.h"
#include "unicode.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Last: under REMEMBER_TEST_HOOKS every malloc below goes through the shared
   fault hook (decision:plan18b-shared-alloc-hook). */
#ifdef REMEMBER_TEST_HOOKS
#include "test_alloc.h" // IWYU pragma: keep
#endif

/* ---- ASCII / UTF-8 byte constants (RFC 3629) -----------------------------
 * Kept unsigned so the mask/shift arithmetic below stays unsigned (avoids
 * sign-conversion on the unsigned-int code point and signed-bitwise shifts). */
static const unsigned ASCII_MAX = 0x7FU;             /* last single-byte code point */
static const unsigned ASCII_DEL = 0x7FU;             /* DEL control */
static const unsigned ASCII_FIRST_PRINTABLE = 0x20U; /* first non-control byte */

static const unsigned UTF8_CONT_MASK = 0xC0U;
static const unsigned UTF8_CONT_TAG = 0x80U;
static const unsigned UTF8_CONT_PAYLOAD = 0x3FU;
static const unsigned UTF8_CONT_SHIFT = 6U;
static const unsigned UTF8_LEAD2_MASK = 0xE0U;
static const unsigned UTF8_LEAD2_TAG = 0xC0U;
static const unsigned UTF8_LEAD2_MIN = 0xC2U;
static const unsigned UTF8_LEAD2_PAYLOAD = 0x1FU;
static const unsigned UTF8_LEAD3_MASK = 0xF0U;
static const unsigned UTF8_LEAD3_TAG = 0xE0U;
static const unsigned UTF8_LEAD3_PAYLOAD = 0x0FU;
static const unsigned UTF8_LEAD4_MASK = 0xF8U;
static const unsigned UTF8_LEAD4_TAG = 0xF0U;
static const unsigned UTF8_LEAD4_MAX = 0xF4U;
static const unsigned UTF8_LEAD4_PAYLOAD = 0x07U;

static const unsigned CP_2BYTE_MIN = 0x800U;
static const unsigned CP_SURROGATE_MIN = 0xD800U;
static const unsigned CP_SURROGATE_MAX = 0xDFFFU;
static const unsigned CP_4BYTE_MIN = 0x10000U;
static const unsigned CP_MAX = 0x10FFFFU;

static const unsigned HEX_NIBBLE_MASK = 0x0FU;

/* ---- ASCII class helpers ------------------------------------------------- */

static bool is_ascii_ws(unsigned char c)
{
    /* Design: space, tab, LF, CR, VT, FF. */
    /* Explicit true/false: C relational ops yield int (clang-tidy). */
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f') {
        return true;
    }
    return false;
}

bool is_ascii_control(unsigned char c)
{
    if (c < ASCII_FIRST_PRINTABLE || c == ASCII_DEL) {
        return true;
    }
    return false;
}

/* Token forbids ASCII control and non-space whitespace (after outer trim).
   Internal spaces are allowed; edges are already trimmed by the caller.
   ponytail: internal space runs are kept as-typed (not collapsed), same as
   the body — collapse in normalize_token if "a  b" vs "a b" duplicates bite. */
static bool is_token_forbidden(unsigned char c)
{
    if (c == ' ') {
        return false;
    }
    if (is_ascii_ws(c) || is_ascii_control(c)) {
        return true;
    }
    return false;
}

void ascii_ws_trim(const char *s, size_t *start, size_t *end)
{
    while (*start < *end && is_ascii_ws((unsigned char)s[*start])) {
        (*start)++;
    }
    while (*end > *start && is_ascii_ws((unsigned char)s[*end - 1U])) {
        (*end)--;
    }
}

/* ---- UTF-8 (RFC 3629) ---------------------------------------------------- */

/* Decode one non-ASCII lead byte into need/cp_prefix; false = invalid lead. */
static bool utf8_lead(unsigned char c, size_t *need, unsigned int *cp)
{
    if ((c & UTF8_LEAD2_MASK) == UTF8_LEAD2_TAG) {
        if (c < UTF8_LEAD2_MIN) {
            return false; /* overlong 2-byte */
        }
        *need = 2;
        *cp = c & UTF8_LEAD2_PAYLOAD;
        return true;
    }
    if ((c & UTF8_LEAD3_MASK) == UTF8_LEAD3_TAG) {
        *need = 3;
        *cp = c & UTF8_LEAD3_PAYLOAD;
        return true;
    }
    if ((c & UTF8_LEAD4_MASK) == UTF8_LEAD4_TAG) {
        if (c > UTF8_LEAD4_MAX) {
            return false; /* would exceed U+10FFFF */
        }
        *need = 4;
        *cp = c & UTF8_LEAD4_PAYLOAD;
        return true;
    }
    return false;
}

/* Append continuation bytes; false if truncated or bad continuation. */
static bool utf8_cont(const char *s, size_t len, size_t i, size_t need, unsigned int *cp)
{
    size_t j = 0;

    if (i + need > len) {
        return false;
    }
    for (j = 1; j < need; j++) {
        unsigned char cc = (unsigned char)s[i + j];
        if ((cc & UTF8_CONT_MASK) != UTF8_CONT_TAG) {
            return false;
        }
        *cp = (*cp << UTF8_CONT_SHIFT) | (cc & UTF8_CONT_PAYLOAD);
    }
    return true;
}

/* A decoded scalar: the sequence length that produced it and its code point.
   Grouped so the two convertible values cannot be transposed at the call site. */
typedef struct {
    size_t need;
    unsigned int cp;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} Utf8Scalar;

/* Reject overlong encodings, surrogates, and out-of-range scalar values. */
static bool utf8_cp_ok(Utf8Scalar dec)
{
    if (dec.need == 3U) {
        if (dec.cp < CP_2BYTE_MIN) {
            return false;
        }
        if (dec.cp >= CP_SURROGATE_MIN && dec.cp <= CP_SURROGATE_MAX) {
            return false;
        }
        return true;
    }
    if (dec.need == 4U) {
        if (dec.cp >= CP_4BYTE_MIN && dec.cp <= CP_MAX) {
            return true;
        }
        return false;
    }
    return true; /* 2-byte lead already rejected overlongs */
}

size_t utf8_seq_len(const char *s, size_t len)
{
    unsigned char c = (unsigned char)s[0];
    size_t need = 0;
    unsigned int cp = 0;

    if (c <= ASCII_MAX) {
        return 1U;
    }
    if (!utf8_lead(c, &need, &cp)) {
        return 0U;
    }
    if (!utf8_cont(s, len, 0U, need, &cp)) {
        return 0U;
    }
    if (!utf8_cp_ok((Utf8Scalar){.need = need, .cp = cp})) {
        return 0U;
    }
    return need;
}

bool utf8_is_valid(const char *s, size_t len)
{
    size_t i = 0;

    while (i < len) {
        size_t n = utf8_seq_len(s + i, len - i);

        if (n == 0U) {
            return false;
        }
        i += n;
    }
    return true;
}

/* Hebrew points and cantillation dropped from FTS rows (E10.1). Letters stay. */
static const unsigned HEBREW_MARK_BLOCK_LO = 0x0591U;
static const unsigned HEBREW_MARK_BLOCK_HI = 0x05BDU;
static const unsigned HEBREW_MARK_RAFE = 0x05BFU;
static const unsigned HEBREW_MARK_SHIN_LO = 0x05C1U;
static const unsigned HEBREW_MARK_SHIN_HI = 0x05C2U;
static const unsigned HEBREW_MARK_DOT_LO = 0x05C4U;
static const unsigned HEBREW_MARK_DOT_HI = 0x05C5U;
static const unsigned HEBREW_MARK_QAMATS = 0x05C7U;

bool is_hebrew_mark(unsigned int cp)
{
    if (cp >= HEBREW_MARK_BLOCK_LO && cp <= HEBREW_MARK_BLOCK_HI) {
        return true;
    }
    if (cp == HEBREW_MARK_RAFE) {
        return true;
    }
    if (cp >= HEBREW_MARK_SHIN_LO && cp <= HEBREW_MARK_SHIN_HI) {
        return true;
    }
    if (cp >= HEBREW_MARK_DOT_LO && cp <= HEBREW_MARK_DOT_HI) {
        return true;
    }
    if (cp == HEBREW_MARK_QAMATS) {
        return true;
    }
    return false;
}

/* Decode one scalar at s[i], or false without reading past len. */
static bool utf8_one(const char *s, size_t len, size_t i, Utf8Scalar *out)
{
    unsigned char c = (unsigned char)s[i];
    size_t need = 0;
    unsigned int cp = 0;

    if (!utf8_lead(c, &need, &cp)) {
        return false;
    }
    if (!utf8_cont(s, len, i, need, &cp)) {
        return false;
    }
    *out = (Utf8Scalar){.need = need, .cp = cp};
    return utf8_cp_ok(*out);
}

/* cppcheck-suppress staticFunction ; public API (normalize.h); FTS row text */
NormStatus fold_hebrew_marks(const char *src, size_t src_len, char **out)
{
    char *buf = NULL;
    size_t i = 0;
    size_t w = 0;

    if (out == NULL) {
        return NORM_ERR_INTERNAL;
    }
    *out = NULL;
    if (src == NULL) {
        return NORM_ERR_INTERNAL;
    }
    for (i = 0; i < src_len; i++) {
        if (src[i] == '\0') {
            src_len = i;
            break;
        }
    }

    buf = (char *)malloc(src_len + 1U);
    if (buf == NULL) {
        return NORM_ERR_OOM;
    }
    i = 0;
    while (i < src_len) {
        unsigned char c = (unsigned char)src[i];
        Utf8Scalar dec;

        if (c <= ASCII_MAX) {
            buf[w++] = (char)c;
            i++;
            continue;
        }
        if (!utf8_one(src, src_len, i, &dec)) {
            buf[w++] = (char)c;
            i++;
            continue;
        }
        if (!is_hebrew_mark(dec.cp)) {
            memcpy(buf + w, src + i, dec.need);
            w += dec.need;
        }
        i += dec.need;
    }
    buf[w] = '\0';
    *out = buf;
    return NORM_OK;
}

/* ---- body ---------------------------------------------------------------- */

NormStatus body_trim_copy(const char *src, size_t src_len, char **out, size_t *out_len)
{
    size_t start = 0;
    size_t end = 0;
    size_t n = 0;
    char *buf = NULL;

    if (out == NULL) {
        return NORM_ERR_INTERNAL;
    }
    *out = NULL;
    if (out_len != NULL) {
        *out_len = 0;
    }

    if (src == NULL) {
        return NORM_ERR_EMPTY;
    }

    /* NUL ends the string: ignore anything past the first NUL so the stored
       body, its length, and its hash all agree (no bytes after the terminator).
       Pure C11 (no strnlen — POSIX, and IWYU/glibc hide it under -std=c11). */
    {
        size_t i = 0;
        for (i = 0; i < src_len; i++) {
            if (src[i] == '\0') {
                src_len = i;
                break;
            }
        }
    }

    end = src_len;
    ascii_ws_trim(src, &start, &end);
    if (start >= end) {
        return NORM_ERR_EMPTY;
    }
    n = end - start;
    if (n > (size_t)REMEMBER_BODY_MAX) {
        return NORM_ERR_TOO_LONG;
    }
    if (!utf8_is_valid(src + start, n)) {
        return NORM_ERR_INVALID_UTF8;
    }

    buf = (char *)malloc(n + 1U);
    if (buf == NULL) {
        return NORM_ERR_OOM;
    }
    memcpy(buf, src + start, n);
    buf[n] = '\0';
    *out = buf;
    if (out_len != NULL) {
        *out_len = n;
    }
    return NORM_OK;
}

/* ---- tag / key ----------------------------------------------------------- */

/* cppcheck-suppress staticFunction ; public API (normalize.h); used by output.c and tests */
NormStatus normalize_token(const char *src, char *out, size_t out_cap)
{
    size_t start = 0;
    size_t end = 0;
    size_t n = 0;
    size_t i = 0;

    /* No usable output buffer is a caller bug, not an over-long token. */
    if (out == NULL || out_cap == 0U) {
        return NORM_ERR_INTERNAL;
    }
    out[0] = '\0';

    if (src == NULL) {
        return NORM_ERR_EMPTY;
    }

    end = strlen(src);
    ascii_ws_trim(src, &start, &end);
    if (start >= end) {
        return NORM_ERR_EMPTY;
    }
    n = end - start;
    if (n > (size_t)REMEMBER_TOKEN_MAX) {
        return NORM_ERR_TOO_LONG;
    }
    /* Token fits the spec but not the caller's buffer: contract violation. */
    if (n + 1U > out_cap) {
        return NORM_ERR_INTERNAL;
    }
    if (!utf8_is_valid(src + start, n)) {
        return NORM_ERR_INVALID_UTF8;
    }

    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)src[start + i];
        if (is_token_forbidden(c)) {
            return NORM_ERR_INVALID_CHAR;
        }
        /* ASCII casefold only. */
        if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c - (unsigned char)'A' + (unsigned char)'a');
        }
        out[i] = (char)c;
    }
    out[n] = '\0';
    return NORM_OK;
}

NormStatus normalize_tag(const char *src, char *out, size_t out_cap)
{
    return normalize_token(src, out, out_cap);
}

NormStatus normalize_key(const char *src, char *out, size_t out_cap)
{
    return normalize_token(src, out, out_cap);
}

/* ---- canonical stored forms (plan 18c) ------------------------------------ */

enum {
    UUID_TEXT_LEN = 36,
    UUID_DASH_A = 8,
    UUID_DASH_B = 13,
    UUID_DASH_C = 18,
    UUID_DASH_D = 23,
    UUID_VERSION_AT = 14,
    UUID_VARIANT_AT = 19,
    VV_COUNTER_DIGITS_MAX = 18 /* any 18-digit number fits int64: no range check */
};

static bool is_lower_hex(unsigned char c)
{
    if (c >= '0' && c <= '9') {
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        return true;
    }
    return false;
}

/* s[0..36) is a UUID v7. It stops at the first wrong byte, so it never reads
   past a NUL. */
static bool uuid_v7_prefix(const char *s)
{
    size_t i = 0;

    for (i = 0; i < (size_t)UUID_TEXT_LEN; i++) {
        unsigned char c = (unsigned char)s[i];

        if (i == UUID_DASH_A || i == UUID_DASH_B || i == UUID_DASH_C || i == UUID_DASH_D) {
            if (c != '-') {
                return false;
            }
        } else if (!is_lower_hex(c)) {
            return false;
        }
    }
    if (s[UUID_VERSION_AT] != '7') {
        return false;
    }
    /* A lowercase hex digit is never NUL, so strchr finds only the variants. */
    if (strchr("89ab", s[UUID_VARIANT_AT]) == NULL) {
        return false;
    }
    return true;
}

bool uuid_v7_is_canonical(const char *s)
{
    if (s == NULL || !uuid_v7_prefix(s) || s[UUID_TEXT_LEN] != '\0') {
        return false;
    }
    return true;
}

bool utc_stamp_is_canonical(const char *s)
{
    static const char shape[] = "dddd-dd-ddTdd:dd:dd.dddZ";
    size_t i = 0;

    if (s == NULL) {
        return false;
    }
    for (i = 0; shape[i] != '\0'; i++) {
        unsigned char c = (unsigned char)s[i];

        if (shape[i] == 'd') {
            if (c < '0' || c > '9') {
                return false;
            }
        } else if (c != (unsigned char)shape[i]) {
            return false;
        }
    }
    if (s[i] != '\0') {
        return false;
    }
    return true;
}

/* A JSON counter: "0", or a digit 1-9 and more digits, at most 18 in all. */
static bool skip_vv_counter(const char **cursor)
{
    const char *p = *cursor;
    size_t n = 0;

    if (*p == '0') {
        p++;
        n = 1;
    } else {
        while (*p >= '0' && *p <= '9') {
            p++;
            n++;
        }
    }
    if (n == 0U || n > (size_t)VV_COUNTER_DIGITS_MAX) {
        return false;
    }
    *cursor = p;
    return true;
}

/* The device that starts at vec[dev_at] already appears earlier in vec. The pairs
   before it are canonical, so a device starts right after {" or ,". */
// ponytail: rescans earlier pairs, O(n^2) over at most a few hundred bytes of devices.
static bool vv_repeats_device(const char *vec, size_t dev_at)
{
    size_t i = 0;

    for (i = 2; i < dev_at; i++) {
        if (vec[i - 1U] == '"' && (vec[i - 2U] == '{' || vec[i - 2U] == ',') &&
            memcmp(vec + i, vec + dev_at, (size_t)UUID_TEXT_LEN) == 0) {
            return true;
        }
    }
    return false;
}

bool vv_json_is_canonical(const char *s)
{
    const char *p = NULL;

    if (s == NULL || s[0] != '{') {
        return false;
    }
    p = s + 1;
    if (*p != '}') {
        for (;;) {
            if (*p != '"' || !uuid_v7_prefix(p + 1) || p[1 + UUID_TEXT_LEN] != '"' ||
                p[2 + UUID_TEXT_LEN] != ':' || vv_repeats_device(s, (size_t)(p + 1 - s))) {
                return false;
            }
            p += UUID_TEXT_LEN + 3;
            if (!skip_vv_counter(&p)) {
                return false;
            }
            if (*p == '}') {
                break;
            }
            if (*p != ',') {
                return false;
            }
            p++;
        }
    }
    if (p[1] != '\0') {
        return false;
    }
    return true;
}

bool source_is_valid(const char *s)
{
    static const char *const tokens[] = {"human", "agent", "tool", "share", "unknown"};
    size_t i = 0;

    if (s == NULL) {
        return false;
    }
    for (i = 0; i < sizeof(tokens) / sizeof(tokens[0]); i++) {
        if (strcmp(s, tokens[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* ---- actors (JE-4.4) ----------------------------------------------------- */

enum { ACTOR_KIND_CAP = 8, ACTOR_BASE_TEN = 10 };

static const char *const k_actor_stored[] = {"human", "agent", "tool", "share", "import"};
static const char *const k_actor_cli[] = {"human", "agent", "tool", "share"};

static bool actor_kind_listed(const char *kind, const char *const *kinds, size_t n)
{
    size_t i = 0;

    if (kind == NULL) {
        return false;
    }
    for (i = 0; i < n; i++) {
        if (strcmp(kind, kinds[i]) == 0) {
            return true;
        }
    }
    return false;
}

bool actor_kind_is_stored(const char *kind)
{
    return actor_kind_listed(kind, k_actor_stored,
                             sizeof k_actor_stored / sizeof k_actor_stored[0]);
}

static bool actor_kind_is_cli(const char *kind)
{
    return actor_kind_listed(kind, k_actor_cli, sizeof k_actor_cli / sizeof k_actor_cli[0]);
}

static bool actor_id_char_ok(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return true;
    }
    if (c >= 'a' && c <= 'z') {
        return true;
    }
    if (c >= '0' && c <= '9') {
        return true;
    }
    if (c == '_' || c == '.' || c == '/' || c == ':' || c == '-') {
        return true;
    }
    return false;
}

static bool actor_id_chars_ok(const char *id, size_t n)
{
    size_t i = 0;

    for (i = 0; i < n; i++) {
        if (!actor_id_char_ok((unsigned char)id[i])) {
            return false;
        }
    }
    return true;
}

static bool actor_id_ok(const char *id)
{
    size_t n = 0;

    if (id == NULL) {
        return true;
    }
    n = strlen(id);
    if (n < 1U || n > (size_t)ACTOR_ID_MAX) {
        return false;
    }
    return actor_id_chars_ok(id, n);
}

/* kind is a stored token. id is null or already checked. cap is ACTOR_JSON_CAP. */
static void actor_write(char *out, const char *kind, const char *id)
{
    static const char k_head[] = "{\"kind\":\"";
    static const char k_null[] = "\",\"id\":null}";
    static const char k_id[] = "\",\"id\":\"";
    char *p = out;
    size_t n = strlen(kind);

    memcpy(p, k_head, sizeof k_head - 1U);
    p += sizeof k_head - 1U;
    memcpy(p, kind, n);
    p += n;
    if (id == NULL) {
        memcpy(p, k_null, sizeof k_null - 1U);
        p += sizeof k_null - 1U;
    } else {
        size_t id_len = strlen(id);

        memcpy(p, k_id, sizeof k_id - 1U);
        p += sizeof k_id - 1U;
        memcpy(p, id, id_len);
        p += id_len;
        *p++ = '"';
        *p++ = '}';
    }
    *p = '\0';
}

/* cppcheck-suppress staticFunction ; public API (normalize.h); used by store_sqlite.c and tests */
ActorStatus actor_json(Actor actor, char *out, size_t cap)
{
    if (out == NULL || cap < (size_t)ACTOR_JSON_CAP) {
        return ACTOR_BAD_KIND;
    }
    out[0] = '\0';
    if (!actor_kind_is_stored(actor.kind) || !actor_id_ok(actor.id)) {
        if (actor_kind_is_stored(actor.kind)) {
            return ACTOR_BAD_ID;
        }
        return ACTOR_BAD_KIND;
    }
    actor_write(out, actor.kind, actor.id);
    return ACTOR_OK;
}

static bool actor_starts(const char *s, const char *prefix)
{
    if (s == NULL) {
        return false;
    }
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

/* Read the kind token after {"kind":" . *end is the closing quote. */
static bool actor_take_kind(const char *s, char *kind, size_t kind_cap, const char **end)
{
    static const char k_prefix[] = "{\"kind\":\"";
    const char *p = NULL;
    size_t n = 0;

    if (!actor_starts(s, k_prefix)) {
        return false;
    }
    p = s + (sizeof k_prefix - 1U);
    while (*p != '\0' && *p != '"') {
        if (n + 1U >= kind_cap) {
            return false;
        }
        kind[n++] = *p++;
    }
    if (*p != '"') {
        return false;
    }
    kind[n] = '\0';
    *end = p;
    return actor_kind_is_stored(kind);
}

bool actor_json_kind(const char *s, char *kind, size_t cap)
{
    const char *end = NULL;

    if (cap == 0U) {
        return false;
    }
    if (!actor_take_kind(s, kind, cap, &end)) {
        kind[0] = '\0';
        return false;
    }
    return true;
}

bool actor_json_is_canonical(const char *s)
{
    char kind[ACTOR_KIND_CAP];
    const char *p = NULL;
    const char *id = NULL;
    size_t n = 0;

    if (!actor_take_kind(s, kind, sizeof kind, &p)) {
        return false;
    }
    p++;
    if (!actor_starts(p, ",\"id\":")) {
        return false;
    }
    p += strlen(",\"id\":");
    if (actor_starts(p, "null}")) {
        return p[sizeof "null}" - 1U] == '\0';
    }
    if (*p != '"') {
        return false;
    }
    id = ++p;
    while (*p != '\0' && *p != '"') {
        p++;
        n++;
    }
    if (*p != '"' || p[1] != '}' || p[2] != '\0') {
        return false;
    }
    if (n < 1U || n > (size_t)ACTOR_ID_MAX || !actor_id_chars_ok(id, n)) {
        return false;
    }
    return true;
}

bool actor_json_store_to_canonical(const char *stored, char *out, size_t cap)
{
    char kind[ACTOR_KIND_CAP];
    const char *end = NULL;

    if (out == NULL || cap < (size_t)ACTOR_JSON_CAP) {
        return false;
    }
    if (actor_json_is_canonical(stored)) {
        memcpy(out, stored, strlen(stored) + 1U);
        return true;
    }
    if (!actor_take_kind(stored, kind, sizeof kind, &end)) {
        return false;
    }
    if (end[1] != '}' || end[2] != '\0') {
        return false;
    }
    /* kind is one of the five stored tokens, so the canonical line fits. */
    actor_write(out, kind, NULL);
    return true;
}

/* REMEMBER_HOOK_DEPTH of 1 or more. Anything that is not a whole integer does not. */
bool hook_depth_blocks(void)
{
    // NOLINTNEXTLINE(concurrency-mt-unsafe) — process-global hook depth, read once per write
    const char *v = getenv("REMEMBER_HOOK_DEPTH");
    unsigned long n = 0U;
    size_t i = 0U;

    if (v == NULL || v[0] == '\0') {
        return false;
    }
    for (i = 0U; v[i] != '\0'; i++) {
        unsigned char c = (unsigned char)v[i];

        if (c < '0' || c > '9') {
            return false;
        }
        n = (n * (unsigned long)ACTOR_BASE_TEN) + (unsigned long)(c - '0');
        if (n > 1U) {
            return true;
        }
    }
    return n >= 1U;
}

ActorStatus actor_from_cli(Actor flags, char *out, size_t cap)
{
    const char *kind = (flags.kind != NULL) ? flags.kind : "human";

    /* A plugin write is {kind: tool, id: plugin/<name>/<entry>} (H-5.4). --as and --actor
       are rejected. A missing or unusable REMEMBER_HOOK_NAME leaves the id null. */
    if (hook_depth_blocks()) {
        const char *name = getenv("REMEMBER_HOOK_NAME"); // NOLINT(concurrency-mt-unsafe)
        Actor tool = {.kind = "tool", .id = NULL};

        if (flags.kind != NULL || flags.id != NULL) {
            return ACTOR_HOOK;
        }
        if (name != NULL && name[0] != '\0') {
            tool.id = name;
        }
        if (actor_json(tool, out, cap) != ACTOR_OK) {
            return actor_json((Actor){.kind = "tool", .id = NULL}, out, cap);
        }
        return ACTOR_OK;
    }
    if (!actor_kind_is_cli(kind)) {
        return ACTOR_BAD_KIND;
    }
    return actor_json((Actor){.kind = kind, .id = flags.id}, out, cap);
}

/* ---- bucket prefixes (007 ST-5.4) ---------------------------------------- */

static bool bucket_prefix_point_ok(uint32_t cp)
{
    /* \p{L} is the five letter categories, LU through LO in the enum. */
    UnicodeCategory cat = unicode_category(cp);

    if (cp == (uint32_t)'-' || cp == (uint32_t)'_' || cp == (uint32_t)'.') {
        return true;
    }
    if (cat >= UNICODE_CAT_LU && cat <= UNICODE_CAT_LO) {
        return true;
    }
    return cat == UNICODE_CAT_ND;
}

NormStatus bucket_prefix_fold(const char *src, char *out, size_t out_cap)
{
    NormStatus st = NORM_OK;
    size_t len = 0;
    size_t name_len = 0;
    size_t i = 0;
    size_t points = 0;

    if (src == NULL || out == NULL || out_cap < (size_t)REMEMBER_BUCKET_PREFIX_BUF) {
        return NORM_ERR_INTERNAL;
    }
    len = strlen(src);
    name_len = (len > 0U) ? len - 1U : 0U;
    if (len == 0U || src[name_len] != ':') {
        st = NORM_ERR_INVALID_CHAR;
    } else if (name_len == 0U) {
        st = NORM_ERR_EMPTY;
    }
    while (st == NORM_OK && i < name_len) {
        uint32_t cp = 0;
        size_t nbytes = 0;

        if (unicode_decode(src + i, name_len - i, &cp, &nbytes) != UNICODE_OK) {
            st = NORM_ERR_INVALID_UTF8;
        } else if (!bucket_prefix_point_ok(cp)) {
            st = NORM_ERR_INVALID_CHAR;
        } else if (++points > (size_t)REMEMBER_BUCKET_PREFIX_MAX_POINTS) {
            st = NORM_ERR_TOO_LONG;
        } else {
            memcpy(out + i, src + i, nbytes);
            if (cp >= (uint32_t)'A' && cp <= (uint32_t)'Z') {
                out[i] = (char)(cp - (uint32_t)'A' + (uint32_t)'a');
            }
            i += nbytes;
        }
    }
    if (st != NORM_OK) {
        out[0] = '\0';
        return st;
    }
    out[name_len] = ':';
    out[len] = '\0';
    return NORM_OK;
}

/* ---- duration and size (plan 20) ---------------------------------------- */

enum {
    MEASURE_FRAC_MAX = 15,
    DECIMAL_BASE = 10,
    CANON_FRAC_SCALE = 1000, /* 10^3: at most three fraction digits */
    LLONG_DIGIT_CAP = 20     /* 19 digits of LLONG_MAX, plus one */
};

typedef struct MeasureUnit {
    const char *suffix;
    long long mul;
} MeasureUnit;

static char *write_ll(char *p, long long v)
{
    char tmp[LLONG_DIGIT_CAP];
    int n = 0;
    int i = 0;

    if (v == 0) {
        *p++ = '0';
        return p;
    }
    while (v > 0) {
        tmp[n++] = (char)('0' + (int)(v % DECIMAL_BASE));
        v /= DECIMAL_BASE;
    }
    for (i = n - 1; i >= 0; i--) {
        *p++ = tmp[i];
    }
    return p;
}

typedef struct ScaledParts {
    long long lead;
    long long frac;
    long long mul;
    int frac_n;
    char pad_[4]; /* explicit tail padding (kept -Wpadded-clean) */
} ScaledParts;

static bool scaled_whole(ScaledParts parts, long long *whole)
{
    long long scale = 1;
    long long base = 0;
    long long add = 0;
    int i = 0;

    for (i = 0; i < parts.frac_n; i++) {
        scale *= DECIMAL_BASE;
    }
    if (parts.lead > LLONG_MAX / parts.mul) {
        return false;
    }
    base = parts.lead * parts.mul;
    if (parts.frac > 0 && parts.mul > LLONG_MAX / parts.frac) {
        return false;
    }
    add = parts.frac * parts.mul;
    if (add % scale != 0) {
        return false;
    }
    add /= scale;
    if (base > LLONG_MAX - add) {
        return false;
    }
    *whole = base + add;
    return true;
}

/* Largest unit whose quotient is at least 1 and has at most 3 fraction digits.
   0 stays on the smallest unit, which is the last row. */
static void format_canonical(long long whole, const MeasureUnit *units, int n, char *out)
{
    int i = 0;
    const MeasureUnit *chosen = &units[n - 1];
    long long rem = 0;
    int d3 = 0;
    int len = 3;
    char digits[3];
    char *p = NULL;

    for (i = 0; i < n; i++) {
        if (whole < units[i].mul) {
            continue;
        }
        rem = whole % units[i].mul;
        if ((rem * CANON_FRAC_SCALE) % units[i].mul != 0) {
            continue;
        }
        chosen = &units[i];
        break;
    }
    rem = whole % chosen->mul;
    d3 = (int)((rem * CANON_FRAC_SCALE) / chosen->mul);
    digits[0] = (char)('0' + (d3 / (DECIMAL_BASE * DECIMAL_BASE)));
    digits[1] = (char)('0' + ((d3 / DECIMAL_BASE) % DECIMAL_BASE));
    digits[2] = (char)('0' + (d3 % DECIMAL_BASE));
    while (len > 0 && digits[len - 1] == '0') {
        len--;
    }
    p = write_ll(out, whole / chosen->mul);
    if (len > 0) {
        int k = 0;

        *p++ = '.';
        for (k = 0; k < len; k++) {
            *p++ = digits[k];
        }
    }
    for (i = 0; chosen->suffix[i] != '\0'; i++) {
        *p++ = chosen->suffix[i];
    }
    *p = '\0';
}

/* A full buffer is emptied on every false return, including NULL src.
   A short buffer is left untouched. */
static bool measure_args_ok(const char *src, const long long *whole, char *out, size_t out_cap)
{
    if (out != NULL && out_cap >= (size_t)NORM_MEASURE_CANON_CAP) {
        out[0] = '\0';
    } else {
        return false;
    }
    if (src == NULL || whole == NULL) {
        return false;
    }
    return true;
}

static bool measure_canonical(const char *src, const MeasureUnit *units, int n, long long *whole,
                              char *out, size_t out_cap)
{
    const char *p = NULL;
    long long lead = 0;
    long long frac = 0;
    int frac_n = 0;
    int idx = 0;
    bool matched = false;

    if (!measure_args_ok(src, whole, out, out_cap)) {
        return false;
    }
    p = src;
    if (*p < '0' || *p > '9') {
        return false;
    }
    while (*p >= '0' && *p <= '9') {
        int dig = *p - '0';

        if (lead > (LLONG_MAX - dig) / DECIMAL_BASE) {
            return false;
        }
        lead = (lead * DECIMAL_BASE) + dig;
        p++;
    }
    if (*p == '.') {
        p++;
        if (*p < '0' || *p > '9') {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            int dig = *p - '0';

            if (frac_n == MEASURE_FRAC_MAX) {
                return false;
            }
            frac = (frac * DECIMAL_BASE) + dig;
            frac_n++;
            p++;
        }
    }
    for (idx = 0; idx < n; idx++) {
        size_t len = strlen(units[idx].suffix);

        if (strncmp(p, units[idx].suffix, len) == 0 && p[len] == '\0') {
            matched = true;
            break;
        }
    }
    if (!matched) {
        return false;
    }
    if (!scaled_whole(
            (ScaledParts){.lead = lead, .frac = frac, .mul = units[idx].mul, .frac_n = frac_n},
            whole)) {
        return false;
    }
    format_canonical(*whole, units, n, out);
    return true;
}

/* cppcheck-suppress staticFunction ; public API (normalize.h); used by tests */
bool norm_duration_canonical(const char *src, long long *whole_ms, char *out, size_t out_cap)
{
    static const MeasureUnit units[] = {
        {"h", 3600000LL},
        {"m", 60000LL},
        {"s", 1000LL},
        {"ms", 1LL},
    };

    return measure_canonical(src, units, (int)(sizeof(units) / sizeof(units[0])), whole_ms, out,
                             out_cap);
}

/* cppcheck-suppress staticFunction ; public API (normalize.h); used by tests */
bool norm_size_canonical(const char *src, long long *whole_bytes, char *out, size_t out_cap)
{
    static const MeasureUnit units[] = {
        {"MiB", 1048576LL},
        {"KiB", 1024LL},
        {"B", 1LL},
    };

    return measure_canonical(src, units, (int)(sizeof(units) / sizeof(units[0])), whole_bytes, out,
                             out_cap);
}

/* ---- hash ---------------------------------------------------------------- */

struct HashStream {
    SHA256_CTX ctx;
};

size_t hash_stream_size(void)
{
    return sizeof(struct HashStream);
}

HashStream *hash_stream_init(void *mem)
{
    struct HashStream *stream = (struct HashStream *)mem;

    if (stream == NULL) {
        return NULL;
    }
    sha256_init(&stream->ctx);
    return stream;
}

void hash_stream_update(HashStream *stream, const void *data, size_t len)
{
    if (data != NULL && len > 0U) {
        sha256_update(&stream->ctx, (const BYTE *)data, len);
    }
}

void hash_stream_hex(HashStream *stream, char out_hex[REMEMBER_SHA256_HEX_LEN + 1])
{
    BYTE digest[SHA256_BLOCK_SIZE];
    size_t i = 0;
    static const char k_hex[] = "0123456789abcdef";

    sha256_final(&stream->ctx, digest);
    for (i = 0; i < SHA256_BLOCK_SIZE; i++) {
        unsigned char b = digest[i];
        size_t hi = i * 2U;
        size_t lo = hi + 1U;
        out_hex[hi] = k_hex[((unsigned int)b >> 4U) & HEX_NIBBLE_MASK];
        out_hex[lo] = k_hex[b & HEX_NIBBLE_MASK];
    }
    out_hex[REMEMBER_SHA256_HEX_LEN] = '\0';
}

/* Empty-string digest is well-defined (NIST vector); callers reject empty bodies before
   hashing, but zero-length (and NULL data) stays valid for tests. */
void body_hash_hex(const void *data, size_t len, char out_hex[REMEMBER_SHA256_HEX_LEN + 1])
{
    struct HashStream stream;

    (void)hash_stream_init(&stream);
    hash_stream_update(&stream, data, len);
    hash_stream_hex(&stream, out_hex);
}

const char *norm_status_string(NormStatus st)
{
    switch (st) {
    case NORM_OK:
        return "ok";
    case NORM_ERR_EMPTY:
        return "empty";
    case NORM_ERR_TOO_LONG:
        return "too long";
    case NORM_ERR_INVALID_UTF8:
        return "invalid UTF-8";
    case NORM_ERR_INVALID_CHAR:
        return "invalid character";
    case NORM_ERR_OOM:
        return "out of memory";
    case NORM_ERR_INTERNAL:
        return "internal error";
    default:
        return "unknown normalize error";
    }
}

/* The letter after the backslash of a short JSON escape, or NUL. byte is never NUL here. */
static char short_escape(unsigned char byte)
{
    static const char raw[] = "\"\\\n\r\t\b\f";
    static const char letter[] = "\"\\nrtbf";
    const char *hit = strchr(raw, (int)byte);

    if (hit == NULL) {
        return '\0';
    }
    return letter[hit - raw];
}

/* The second byte of a C1 control (U+0080 to U+009F is C2 80 to C2 9F), or 0. */
static unsigned c1_code(const unsigned char *p)
{
    static const unsigned char C1_LEAD = 0xC2U;
    static const unsigned char C1_FIRST = 0x80U;
    static const unsigned char C1_LAST = 0x9FU;

    if (p[0] != C1_LEAD || p[1] < C1_FIRST || p[1] > C1_LAST) {
        return 0U;
    }
    return p[1];
}

/* cppcheck-suppress staticFunction ; public API (normalize.h), used by diag.c and the tests */
size_t text_json_escape(const char *text, char *out)
{
    static const char hex[] = "0123456789abcdef";
    static const unsigned SPACE = 0x20U;
    static const unsigned DEL = 0x7FU;
    static const size_t U_PREFIX = 4U; /* backslash, u, 0, 0 */
    static const unsigned HEX_SHIFT = 4U;
    static const unsigned HEX_MASK = 0xFU;
    const unsigned char *p = (const unsigned char *)text;
    size_t n = 0;

    for (; *p != 0U; p++) {
        unsigned code = c1_code(p);
        char letter = short_escape(*p);

        if (letter != '\0') {
            if (out != NULL) {
                out[n] = '\\';
                out[n + 1U] = letter;
            }
            n += 2U;
            continue;
        }
        if (code == 0U) {
            code = *p;
            if (code >= SPACE && code != DEL) {
                if (out != NULL) {
                    out[n] = (char)code;
                }
                n += 1U;
                continue;
            }
        } else {
            p++; /* the C1 lead byte is done; code is its second byte */
        }
        if (out != NULL) {
            (void)memcpy(out + n, "\\u00", U_PREFIX);
            out[n + U_PREFIX] = hex[(code >> HEX_SHIFT) & HEX_MASK];
            out[n + U_PREFIX + 1U] = hex[code & HEX_MASK];
        }
        n += U_PREFIX + 2U;
    }
    if (out != NULL) {
        out[n] = '\0';
    }
    return n;
}

char *text_json_escaped(const char *text)
{
    char *out = (char *)malloc(text_json_escape(text, NULL) + 1U);

    if (out != NULL) {
        (void)text_json_escape(text, out);
    }
    return out;
}
