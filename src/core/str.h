/* Owned and growable text, UTF-8 validation, and the conversions a C API
 * needs. Built on the borrowed SeqStr in slice.h.
 *
 * This is the replacement for the 674 std::string, 128 std::string_view and
 * 81 std::to_string uses in the C++ compiler. The split is deliberate:
 * SeqStr borrows and is what nearly every function takes, while SeqStrBuf
 * owns and is what the few functions that build text use.
 *
 * Nothing here calls strcpy, strcat, sprintf, or atoi. Those are banned by
 * Google_C_Style_Guide 7.6, and the parse functions below exist precisely so
 * that there is a checked alternative to atoi at hand.
 */
#ifndef SEQ_CORE_STR_H_
#define SEQ_CORE_STR_H_

#include <stdarg.h>
#include <stdio.h>

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"

/* --- UTF-8 ----------------------------------------------------------------
 *
 * Validation is strict: overlong encodings, surrogates, and anything above
 * U+10FFFF are rejected. That matters because a lax decoder is a classic way
 * to smuggle a byte past a filter, and seqc filters model output and .seq
 * source. OWASP Input Validation, ASVS V1.
 *
 * Logic ported from the C++ Utf8SequenceLength, which was already correct. */

/* Byte length of the well-formed sequence starting at `offset`, or 0 if the
 * bytes there are not valid UTF-8. */
size_t seq_utf8_sequence_length(SeqStr s, size_t offset);

bool seq_str_is_valid_utf8(SeqStr s);

/* Number of code points. The string must already be valid UTF-8; call
 * seq_str_is_valid_utf8 first. */
size_t seq_utf8_count(SeqStr s);

typedef struct SeqUtf8Decoded {
  uint32_t code_point;
  /* 0 when the bytes at the offset are not valid UTF-8. */
  size_t length;
} SeqUtf8Decoded;

SeqUtf8Decoded seq_utf8_decode(SeqStr s, size_t offset);

/* True if every byte is printable ASCII or ASCII whitespace. Used where
 * control characters would corrupt a manifest or a terminal. */
bool seq_str_is_printable_ascii(SeqStr s);

/* Writes `text` to `stream` with every byte a terminal would act on, rather
 * than show, written as <XX> instead.
 *
 * Newline and tab survive, because the callers print multi-line compiler
 * output. Everything else below 0x20, and 0x7F, does not. Bytes at 0x80 and
 * above are passed through: they are UTF-8 to a terminal that speaks it, and
 * harmless to one that does not.
 *
 * This exists because compiler diagnostics quote model-written source and
 * generated test names come out of a generated program, so text that nothing
 * trusts reaches the user's terminal on the way out of a failed build. An
 * escape sequence there can rewrite the lines above it, which is a cheap way
 * to make a rejected build look like an accepted one. Paths do not need this:
 * seq_path_check_relative already rejects a control character outright.
 *
 * Writing rather than returning a string keeps it allocation-free, so it is
 * usable on a failure path that may be out of arena. */
void seq_str_write_display(FILE *stream, SeqStr text);

/* --- Copying into an arena ------------------------------------------------ */

/* An arena-owned copy. The result borrows nothing from `s`. */
SEQ_NODISCARD SeqStatus seq_str_dup(SEQ_MUT SeqArena *arena, SeqStr s,
                                    SeqStr *out);

/* An arena-owned, NUL-terminated copy, for the C and POSIX APIs that require
 * a terminator. Fails with kSeqErrMalformed if `s` contains an interior NUL,
 * because a silently truncated path or argument is how a check gets bypassed.
 * OWASP Input Validation. */
SEQ_NODISCARD SeqStatus seq_str_to_cstr(SEQ_MUT SeqArena *arena, SeqStr s,
                                        const char **out);

SEQ_NODISCARD SeqStatus seq_str_ascii_lower(SEQ_MUT SeqArena *arena, SeqStr s,
                                            SeqStr *out);

/* --- SeqStrBuf ------------------------------------------------------------
 *
 * A growable buffer over an arena. Growth copies into a fresh, larger block,
 * because a bump allocator cannot resize in place; the old block stays until
 * the arena is released. That trades some arena space for having no realloc
 * and no per-buffer free, which is the trade this project wants. Buffers that
 * grow in a tight loop should be given a capacity up front.
 */
typedef struct SeqStrBuf {
  SeqArena *arena;
  unsigned char *ptr;
  size_t len;
  size_t capacity;
} SeqStrBuf;

SEQ_NODISCARD SeqStatus seq_strbuf_init(SEQ_MUT SeqStrBuf *buf,
                                        SEQ_MUT SeqArena *arena,
                                        size_t initial_capacity);

/* A borrowed view. Valid until the next append or the arena is released. */
static inline SeqStr seq_strbuf_str(SEQ_BORROWED const SeqStrBuf *buf) {
  return (SeqStr){.ptr = buf->ptr, .len = buf->len};
}

static inline void seq_strbuf_clear(SEQ_MUT SeqStrBuf *buf) { buf->len = 0u; }

SEQ_NODISCARD SeqStatus seq_strbuf_reserve(SEQ_MUT SeqStrBuf *buf,
                                           size_t additional);

SEQ_NODISCARD SeqStatus seq_strbuf_push(SEQ_MUT SeqStrBuf *buf,
                                        unsigned char byte);
SEQ_NODISCARD SeqStatus seq_strbuf_append(SEQ_MUT SeqStrBuf *buf, SeqStr s);
SEQ_NODISCARD SeqStatus seq_strbuf_append_cstr(SEQ_MUT SeqStrBuf *buf,
                                               SEQ_BORROWED const char *text);
SEQ_NODISCARD SeqStatus seq_strbuf_append_u64(SEQ_MUT SeqStrBuf *buf,
                                              uint64_t value);
SEQ_NODISCARD SeqStatus seq_strbuf_append_i64(SEQ_MUT SeqStrBuf *buf,
                                              int64_t value);

/* snprintf-backed, never sprintf. Fails with kSeqErrLimit rather than
 * truncating, so a caller cannot act on a partial result believing it
 * complete. */
SEQ_NODISCARD SeqStatus seq_strbuf_appendf(SEQ_MUT SeqStrBuf *buf,
                                           const char *format, ...)
    SEQ_PRINTF_LIKE(2, 3);

/* The va_list form, for a module that wraps appendf behind its own variadic
 * function. Added in M6 for the project module's error formatter; a wrapper
 * cannot forward `...` any other way. The caller owns `args` and must va_end
 * it; this consumes it once. */
SEQ_NODISCARD SeqStatus seq_strbuf_vappendf(SEQ_MUT SeqStrBuf *buf,
                                            const char *format, va_list args)
    SEQ_PRINTF_LIKE(2, 0);

/* Appends a NUL and returns a pointer to the start. The NUL is not counted in
 * len, so appending afterwards still works. */
SEQ_NODISCARD SeqStatus seq_strbuf_to_cstr(SEQ_MUT SeqStrBuf *buf,
                                           const char **out);

/* --- Parsing --------------------------------------------------------------
 *
 * The replacement for atoi and for std::stoul. Each rejects an empty string,
 * leading or trailing characters, and anything that does not fit, rather than
 * returning 0 and leaving the caller unable to tell the difference. */

SEQ_NODISCARD SeqStatus seq_str_parse_u64(SeqStr s, uint64_t *out);
SEQ_NODISCARD SeqStatus seq_str_parse_i64(SeqStr s, int64_t *out);
SEQ_NODISCARD SeqStatus seq_str_parse_size(SeqStr s, size_t *out);

/* --- Static tables --------------------------------------------------------
 *
 * For a fixed set known at compile time, such as the header allowlists and
 * forbidden-name lists in the C backend, a sorted static array plus a binary
 * search beats building a hash map at startup: no allocation, no
 * construction, and the data lives in rodata. This is what the Google C++
 * guide recommends for static collections, and it is why those tables do not
 * use map.h.
 *
 *   static const SeqStr kAllowed[] = { SEQ_STR_LIT("assert.h"), ... };
 *   if (seq_str_sorted_contains(kAllowed, SEQ_ARRAY_COUNT(kAllowed), name))
 *
 * The array must be sorted by seq_str_compare. seq_str_sorted_is_ordered
 * checks that, so a test can assert it rather than trusting the author to
 * keep a hand-written list in order. */
#define SEQ_ARRAY_COUNT(array) (sizeof(array) / sizeof((array)[0]))

SEQ_NODISCARD bool seq_str_sorted_contains(SEQ_BORROWED const SeqStr *sorted,
                                           size_t count, SeqStr needle);

/* True when `sorted` is strictly ascending by seq_str_compare, which is the
 * precondition seq_str_sorted_contains relies on. */
SEQ_NODISCARD bool seq_str_sorted_is_ordered(SEQ_BORROWED const SeqStr *sorted,
                                             size_t count);

/* --- Formatting ----------------------------------------------------------- */

/* A byte count for people, such as "1.2 KiB". Ported from the C++
 * FormatBytes. Writes into `out`, which must have room for at least 32 bytes,
 * and returns the length written. */
size_t seq_format_bytes(uint64_t bytes, char *out, size_t out_size);

#endif /* SEQ_CORE_STR_H_ */
