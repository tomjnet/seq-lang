/* A small JSON reader and writer.
 *
 * This parses model output, which is the most hostile input seqc handles: it
 * arrives over a socket from a program that was asked to produce a schema and
 * may produce anything. Three limits bound it, and all three matter:
 *
 *   depth      64 nested arrays or objects, carried over from the C++ version.
 *              Without it, "[[[[..." recurses until the stack runs out.
 *   size       the caller's byte cap, checked before parsing starts.
 *   memory     the arena's own cap, as a backstop.
 *
 * OWASP Denial of Service cheat sheet, ASVS V2.
 *
 * Objects keep insertion order, so a serialized manifest is byte-for-byte
 * stable from run to run. The build cache compares manifests, so an
 * unordered map here would invalidate the cache on every run.
 *
 * Parsing is strict: no trailing commas, no comments, no single quotes, no
 * NaN or Infinity, no leading zeros, no control characters in strings, and no
 * unpaired UTF-16 surrogate in a \u escape. Accepting any of those would mean
 * seqc and the schema validator disagree about what a response says.
 */
#ifndef SEQ_SUPPORT_JSON_H_
#define SEQ_SUPPORT_JSON_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/str.h"

#define SEQ_JSON_MAX_DEPTH 64u
/* Default byte cap when a caller passes 0. Model responses are separately
 * capped by model.max_response_kib, which is smaller. */
#define SEQ_JSON_DEFAULT_MAX_BYTES (8u * 1024u * 1024u)

typedef enum SeqJsonType {
  kSeqJsonNull = 0,
  kSeqJsonBool,
  kSeqJsonNumber,
  kSeqJsonString,
  kSeqJsonArray,
  kSeqJsonObject,
} SeqJsonType;

typedef struct SeqJson SeqJson;

typedef struct SeqJsonMember {
  SeqStr key;
  SeqJson *value;
} SeqJsonMember;

/* Arrays and objects hold arena-allocated arrays rather than a SEQ_VEC, because
 * a vector of SeqJson would need SeqJson complete before it is declared. Access
 * goes through the functions below, which bounds-check. */
struct SeqJson {
  SeqJsonType type;
  bool boolean;
  /* True when the number was written without a fraction or exponent, so
   * round-tripping an integer does not turn 1 into 1.0. */
  bool is_integer;
  int64_t integer;
  double number;
  SeqStr string;
  SeqJson **items;
  size_t item_count;
  size_t item_capacity;
  SeqJsonMember *members;
  size_t member_count;
  size_t member_capacity;
};

/* --- Construction --------------------------------------------------------- */

SEQ_NODISCARD SeqStatus seq_json_new_null(SEQ_MUT SeqArena *arena,
                                          SeqJson **out);
SEQ_NODISCARD SeqStatus seq_json_new_bool(SEQ_MUT SeqArena *arena, bool value,
                                          SeqJson **out);
SEQ_NODISCARD SeqStatus seq_json_new_int(SEQ_MUT SeqArena *arena, int64_t value,
                                         SeqJson **out);
SEQ_NODISCARD SeqStatus seq_json_new_double(SEQ_MUT SeqArena *arena,
                                            double value, SeqJson **out);
/* Copies `value` into the arena. */
SEQ_NODISCARD SeqStatus seq_json_new_string(SEQ_MUT SeqArena *arena,
                                            SeqStr value, SeqJson **out);
SEQ_NODISCARD SeqStatus seq_json_new_array(SEQ_MUT SeqArena *arena,
                                           SeqJson **out);
SEQ_NODISCARD SeqStatus seq_json_new_object(SEQ_MUT SeqArena *arena,
                                            SeqJson **out);

/* Appends to an array. Fails with kSeqErrInvalidArgument if `array` is not
 * one. */
SEQ_NODISCARD SeqStatus seq_json_push(SEQ_MUT SeqArena *arena,
                                      SEQ_MUT SeqJson *array,
                                      SEQ_OWNED SeqJson *value);

/* Sets a member, replacing an existing key in place so insertion order is
 * preserved. The key is copied into the arena. */
SEQ_NODISCARD SeqStatus seq_json_set(SEQ_MUT SeqArena *arena,
                                     SEQ_MUT SeqJson *object, SeqStr key,
                                     SEQ_OWNED SeqJson *value);

/* --- Access ----------------------------------------------------------------
 *
 * The getters take a fallback rather than failing, because almost every call
 * site is reading an optional field out of a manifest and would otherwise
 * write the same three-line guard. Use seq_json_find when the difference
 * between absent and present-but-wrong-type matters. */

/* nullptr when `object` is not an object or the key is absent. */
SEQ_NODISCARD const SeqJson *seq_json_find(SEQ_BORROWED const SeqJson *object,
                                           SeqStr key);

SeqStr seq_json_get_string(SEQ_BORROWED const SeqJson *object, SeqStr key,
                           SeqStr fallback);
int64_t seq_json_get_int(SEQ_BORROWED const SeqJson *object, SeqStr key,
                         int64_t fallback);
bool seq_json_get_bool(SEQ_BORROWED const SeqJson *object, SeqStr key,
                       bool fallback);

/* Bounds-checked array access; nullptr when out of range or not an array. */
SEQ_NODISCARD const SeqJson *seq_json_at(SEQ_BORROWED const SeqJson *array,
                                         size_t index);

static inline size_t seq_json_length(SEQ_BORROWED const SeqJson *value) {
  if (value == nullptr) {
    return 0u;
  }
  if (value->type == kSeqJsonArray) {
    return value->item_count;
  }
  if (value->type == kSeqJsonObject) {
    return value->member_count;
  }
  return 0u;
}

/* --- Parsing and serialization -------------------------------------------- */

/* Parses strict JSON. On failure returns a status and, when `error` is not
 * null, fills it with a message naming the byte offset. `max_bytes` of 0 means
 * SEQ_JSON_DEFAULT_MAX_BYTES. */
SEQ_NODISCARD SeqStatus seq_json_parse(SEQ_MUT SeqArena *arena, SeqStr text,
                                       size_t max_bytes, SeqJson **out,
                                       SeqStr *error);

/* Serializes. `indent` of 0 produces a single line; otherwise that many spaces
 * per level. Object members appear in insertion order. */
SEQ_NODISCARD SeqStatus seq_json_dump(SEQ_MUT SeqArena *arena,
                                      SEQ_BORROWED const SeqJson *value,
                                      unsigned indent, SeqStr *out);

/* Appends `text` to `buf` as a quoted JSON string, escaping what RFC 8259
 * requires plus every byte below 0x20. */
SEQ_NODISCARD SeqStatus seq_json_append_quoted(SEQ_MUT SeqStrBuf *buf,
                                               SeqStr text);

#endif /* SEQ_SUPPORT_JSON_H_ */
