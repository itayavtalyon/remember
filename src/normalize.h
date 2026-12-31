#ifndef REMEMBER_NORMALIZE_H
#define REMEMBER_NORMALIZE_H

#include <stdbool.h>
#include <stddef.h>

/* Design: body max after trim is 64 KiB. */
enum { REMEMBER_BODY_MAX = 65536 };

/* Design: tag/key max UTF-8 bytes after trim. */
enum { REMEMBER_TOKEN_MAX = 64 };

/* Lowercase hex SHA-256 (no NUL). Buffer needs +1 for terminator. */
enum { REMEMBER_SHA256_HEX_LEN = 64 };

typedef enum {
    NORM_OK = 0,
    NORM_ERR_EMPTY,        /* empty after trim */
    NORM_ERR_TOO_LONG,     /* body > 64 KiB or token > 64 bytes */
    NORM_ERR_INVALID_UTF8, /* ill-formed UTF-8 sequence */
    NORM_ERR_INVALID_CHAR, /* ASCII control or non-space whitespace inside token */
    NORM_ERR_OOM,          /* allocation failure (body_trim_copy only) */
    NORM_ERR_INTERNAL      /* caller contract violation: missing/too-small out buffer */
} NormStatus;

/*
 * Trim leading/trailing ASCII whitespace and copy.
 *
 * The body is a C string: the first NUL within src[0..src_len) ends it, and any
 * bytes after are ignored (so *out_len always equals strlen(*out)). Pass
 * src_len as the readable extent; strlen(src) is the common choice.
 *
 * Reject empty (NORM_ERR_EMPTY), length > REMEMBER_BODY_MAX (NORM_ERR_TOO_LONG),
 * or invalid UTF-8 (NORM_ERR_INVALID_UTF8). On NORM_OK, *out is a heap
 * NUL-terminated copy of the trimmed body (free with free()); if out_len is
 * non-NULL, *out_len is the byte length (no NUL). src == NULL → NORM_ERR_EMPTY
 * (src_len is ignored). out == NULL is a contract violation → NORM_ERR_INTERNAL.
 */
NormStatus body_trim_copy(const char *src, size_t src_len, char **out, size_t *out_len);

/*
 * Shared tag/key algorithm (design: identical rules).
 * Trim edges; internal ASCII spaces are allowed; reject empty / invalid UTF-8 /
 * internal ASCII control or non-space whitespace (tab, LF, CR, VT, FF) /
 * length > REMEMBER_TOKEN_MAX (NORM_ERR_TOO_LONG); ASCII A–Z → a–z. Writes
 * NUL-terminated result into out. out_cap must be at least REMEMBER_TOKEN_MAX + 1;
 * a missing or too-small buffer is a contract violation → NORM_ERR_INTERNAL
 * (distinct from an over-long token).
 */
NormStatus normalize_token(const char *src, char *out, size_t out_cap);

/* Aliases for call-site clarity; same implementation as normalize_token. */
NormStatus normalize_tag(const char *src, char *out, size_t out_cap);
NormStatus normalize_key(const char *src, char *out, size_t out_cap);

/*
 * Copy src with the Hebrew marks U+0591–U+05BD, U+05BF, U+05C1–U+05C2,
 * U+05C4–U+05C5 and U+05C7 removed. The stored body keeps the original bytes;
 * FTS rows use this copy. Invalid or truncated UTF-8 is copied one byte at a
 * time and is never read past src_len. A NUL inside src_len ends the input.
 * On NORM_OK, *out is a heap NUL-terminated string (free it). out == NULL or
 * src == NULL is a contract violation → NORM_ERR_INTERNAL.
 */
NormStatus fold_hebrew_marks(const char *src, size_t src_len, char **out);

/*
 * True when s[0..len) is well-formed UTF-8: no overlong encodings, no
 * surrogates, nothing above U+10FFFF.
 */
bool utf8_is_valid(const char *s, size_t len);

/*
 * The byte length (1 to 4) of the well-formed UTF-8 sequence at s[0], reading at most len
 * bytes (len >= 1), or 0 when the bytes there are not well-formed.
 */
size_t utf8_seq_len(const char *s, size_t len);

/* True for the E10.1 marks that fold_hebrew_marks removes. */
bool is_hebrew_mark(unsigned int cp);

/*
 * Shrink [*start, *end) of s past leading and trailing ASCII whitespace (space,
 * tab, LF, CR, VT, FF): the one trim every design rule means by "ASCII-trimmed".
 */
void ascii_ws_trim(const char *s, size_t *start, size_t *end);

/* A C0 control (below 0x20, tab included) or DEL: the one byte class the
   token rules and the credential lookup refuse. */
bool is_ascii_control(unsigned char c);

/*
 * Lowercase hex SHA-256 of data[0..len) into out_hex
 * (must provide REMEMBER_SHA256_HEX_LEN + 1 bytes).
 */
void body_hash_hex(const void *data, size_t len, char out_hex[REMEMBER_SHA256_HEX_LEN + 1]);

/*
 * The same digest in pieces (plan 33: a file is read in chunks, never held whole). Caller-alloc:
 * the owner allocates hash_stream_size() bytes (malloc alignment), hash_stream_init makes the
 * stream in that block (NULL mem gives NULL), and the owner frees the block. hash_stream_hex
 * ends the stream: lowercase hex into out_hex (REMEMBER_SHA256_HEX_LEN + 1 bytes).
 */
typedef struct HashStream HashStream;
size_t hash_stream_size(void);
HashStream *hash_stream_init(void *mem);
void hash_stream_update(HashStream *stream, const void *data, size_t len);
void hash_stream_hex(HashStream *stream, char out_hex[REMEMBER_SHA256_HEX_LEN + 1]);

/* Short ASCII label for st (no trailing newline). Never NULL. */
const char *norm_status_string(NormStatus st);

/*
 * Canonical stored forms. Import accepts a peer row only when its fields have
 * the shape a local write produces (decision:plan18c-validate-peer-fields).
 */

/* 36-char lowercase UUID v7 text: 8-4-4-4-12 hex, version 7, variant 8..b. */
bool uuid_v7_is_canonical(const char *s);

/* The UTC stamp every release writes: YYYY-MM-DDTHH:MM:SS.mmmZ (shape only). */
bool utc_stamp_is_canonical(const char *s);

/* A compact version vector: {} or {"<uuid v7>":<n>,...} with n a non-negative
   integer of at most 18 digits, no spaces, and no device twice. */
bool vv_json_is_canonical(const char *s);

/* Longest version_vector text a merge can hold (store's VV_OUT_MAX). A wider
   vector from a file or a peer is a bad record, not a failed import. */
enum { REMEMBER_VV_TEXT_MAX = 4096 };

/* One of the closed source tokens: human, agent, tool, share, unknown.
   v4 and v5 import rows still use this. A memory does not. */
bool source_is_valid(const char *s);

/* Canonical actor JSON: {"kind":"<kind>","id":null} or {"kind":"<kind>","id":"<id>"}.
   kind is human, agent, tool, share, or import. id is 1 to 64 of [A-Za-z0-9_./:-]. */
enum { ACTOR_JSON_CAP = 96, ACTOR_ID_MAX = 64 };

typedef enum { ACTOR_OK = 0, ACTOR_BAD_KIND = 1, ACTOR_BAD_ID = 2, ACTOR_HOOK = 3 } ActorStatus;

/* kind NULL is not a kind. id NULL is JSON null. */
typedef struct {
    const char *kind;
    const char *id;
} Actor;

/* Stored form, including kind import. Rejects sync and unknown. */
ActorStatus actor_json(Actor actor, char *out, size_t cap);

/* True for the five stored kinds. */
bool actor_kind_is_stored(const char *kind);

/* True when s is the compact form actor_json writes. */
bool actor_json_is_canonical(const char *s);

/* The kind of a stored actor ({"kind":"<kind>",...}) into kind (cap bytes). False, with kind "",
   when s is not that shape or its kind is not a stored kind. */
bool actor_json_kind(const char *s, char *kind, size_t cap);

/* Copy a canonical actor, or the migration form {"kind":"<kind>"} (id omitted),
   into out as canonical JSON. */
bool actor_json_store_to_canonical(const char *stored, char *out, size_t cap);

/* REMEMBER_HOOK_DEPTH is a whole integer of 1 or more. Anything else is false.
   One definition: actor_from_cli and the settings writer both call this. */
bool hook_depth_blocks(void);

/* CLI writer. kind NULL means human. id NULL means JSON null.
   Allowed kinds: human, agent, tool, share. Not sync. Not import.
   When hook_depth_blocks and either field was passed (non-NULL), returns
   ACTOR_HOOK and writes nothing. With neither field, a run stamps
   {kind: tool, id: REMEMBER_HOOK_NAME} (H-5.4). */
ActorStatus actor_from_cli(Actor flags, char *out, size_t cap);

/* Bucket prefix (007 ST-5.4): at most 32 code points before the ':'. */
enum { REMEMBER_BUCKET_PREFIX_MAX_POINTS = 32 };
/* Output bytes: 32 four-byte code points, the ':', and the NUL. */
enum { REMEMBER_BUCKET_PREFIX_BUF = (REMEMBER_BUCKET_PREFIX_MAX_POINTS * 4) + 2 };

/*
 * 007 ST-5.4: 1 to 32 code points of \p{L}, \p{Nd}, '-', '_' or '.', then one
 * ':'. ASCII letters fold to lowercase. No trim and no NFC: the input is the
 * stored text. NORM_OK writes the folded prefix into out. An empty name or no
 * final ':' is NORM_ERR_EMPTY or NORM_ERR_INVALID_CHAR, any other code point
 * is NORM_ERR_INVALID_CHAR, more than 32 is NORM_ERR_TOO_LONG, ill-formed
 * UTF-8 is NORM_ERR_INVALID_UTF8; each of these leaves out empty. NULL src
 * or out, or out_cap below REMEMBER_BUCKET_PREFIX_BUF, is NORM_ERR_INTERNAL
 * and writes nothing.
 */
NormStatus bucket_prefix_fold(const char *src, char *out, size_t out_cap);

/* Canonical duration or size text, including the NUL. Long enough for any
   whole-millisecond or whole-byte value that fits in a long long. */
enum { NORM_MEASURE_CANON_CAP = 24 };

/*
 * Duration grammar ^[0-9]+(\.[0-9]{1,15})?(ms|s|m|h)$ as a whole number of
 * milliseconds, then the canonical unit: the largest of h, m, s, ms in which
 * the number is at least 1 and has at most 3 fraction digits. No trailing
 * zeros. 0 uses ms. False leaves *whole_ms unchanged. A buffer of
 * NORM_MEASURE_CANON_CAP bytes is left empty, including when src or
 * whole_ms is NULL. A shorter buffer is not written.
 */
bool norm_duration_canonical(const char *src, long long *whole_ms, char *out, size_t out_cap);

/* Same rules for ^[0-9]+(\.[0-9]{1,15})?(MiB|KiB|B)$ and a whole number of
   bytes. 0 uses B. */
bool norm_size_canonical(const char *src, long long *whole_bytes, char *out, size_t out_cap);

/*
 * JSON string escaping for plugin-controlled text inside one printed line
 * (R25-2 Q2; decision:2026-11-15-plan25-review-grill G1 A, G2 A). ", \, the
 * C0 controls, DEL and the C1 controls (U+0080 to U+009F) change, so a line
 * stays one line and no escape sequence reaches a terminal. Every other byte
 * is kept. Writes into out when it is not NULL, and returns the escaped
 * length either way (the NUL not counted).
 */
size_t text_json_escape(const char *text, char *out);

/* A heap copy of text, escaped as above. NULL on OOM. */
char *text_json_escaped(const char *text);

#endif /* REMEMBER_NORMALIZE_H */
