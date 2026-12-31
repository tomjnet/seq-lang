/* Tests for the safe-C substrate in src/core/.
 *
 * Two things here are worth more than the rest: the UTF-8 rejection cases and
 * the path traversal cases. Both are the project's actual security boundary
 * for untrusted bytes, and both are easy to write a plausible-looking
 * implementation of that accepts exactly the input an attacker wants.
 *
 * The trapping accessors are tested through the panic hook, since calling one
 * out of range aborts the process by design.
 */
/* fmemopen, used to capture what seq_str_write_display puts on a stream. */
#define _POSIX_C_SOURCE 200809L

#include <setjmp.h>
#include <stdio.h>
#include <string.h>

#include "core/arena.h"
#include "core/checked.h"
#include "core/io.h"
#include "core/map.h"
#include "core/panic.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/str.h"
#include "core/vec.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++checks;                                                           \
    if (!(cond)) {                                                      \
      (void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                             \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

#define CHECK_STATUS(expr, expected)                                      \
  do {                                                                    \
    const SeqStatus seq_actual_ = (expr);                                 \
    ++checks;                                                             \
    if (seq_actual_ != (expected)) {                                      \
      (void)fprintf(stderr, "%s:%d: %s: expected %s, got %s\n", __FILE__, \
                    __LINE__, #expr, seq_status_name(expected),           \
                    seq_status_name(seq_actual_));                        \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

/* --- Trap testing ---------------------------------------------------------
 *
 * seq_panic aborts. To assert that an accessor traps, the hook longjmps out
 * instead. This is the one sanctioned use of setjmp in the project and is
 * confined to this file. */

static jmp_buf g_trap_return;
static bool g_trapped = false;

static void trap_hook(const char *message) {
  (void)message;
  g_trapped = true;
  longjmp(g_trap_return, 1);
}

/* Runs `body` and records whether it trapped. Used as:
 *   SEQ_EXPECT_TRAP({ (void)seq_str_at(s, 99); });
 */
#define SEQ_EXPECT_TRAP(body)                                      \
  do {                                                             \
    ++checks;                                                      \
    g_trapped = false;                                             \
    const SeqPanicHook previous = seq_panic_set_hook(trap_hook);   \
    if (setjmp(g_trap_return) == 0) {                              \
      body;                                                        \
    }                                                              \
    (void)seq_panic_set_hook(previous);                            \
    if (!g_trapped) {                                              \
      (void)fprintf(stderr, "%s:%d: expected a trap from %s\n",    \
                    __FILE__, __LINE__, #body);                    \
      ++failures;                                                  \
    }                                                              \
  } while (0)

/* --- Arena ---------------------------------------------------------------- */

static void test_arena(void) {
  SeqArena arena;
  CHECK_STATUS(seq_arena_init(&arena, 0u), kSeqOk);

  void *block = nullptr;
  CHECK_STATUS(seq_arena_alloc(&arena, 100u, &block), kSeqOk);
  CHECK(block != nullptr);
  /* Zero-initialized and aligned for any fundamental type. */
  CHECK(((const unsigned char *)block)[99] == 0u);
  CHECK(((uintptr_t)block % alignof(max_align_t)) == 0u);

  /* A zero-size request still yields a distinct non-null pointer, so that
   * `== nullptr` keeps meaning "failed" everywhere. */
  void *zero_a = nullptr;
  void *zero_b = nullptr;
  CHECK_STATUS(seq_arena_alloc(&arena, 0u, &zero_a), kSeqOk);
  CHECK_STATUS(seq_arena_alloc(&arena, 0u, &zero_b), kSeqOk);
  CHECK(zero_a != nullptr && zero_b != nullptr && zero_a != zero_b);

  /* The multiply is checked, not wrapped. An unchecked count * size here is
   * the classic heap overflow. */
  CHECK_STATUS(seq_arena_alloc_array(&arena, SIZE_MAX, 8u, &block),
               kSeqErrLimit);
  CHECK_STATUS(seq_arena_alloc_array(&arena, 4u, 0u, &block),
               kSeqErrInvalidArgument);

  /* Growth across chunks, then reset back to one. */
  for (int i = 0; i < 500; ++i) {
    CHECK_STATUS(seq_arena_alloc(&arena, 1024u, &block), kSeqOk);
  }
  CHECK(seq_arena_stats(&arena).chunk_count > 1u);
  seq_arena_reset(&arena);
  CHECK(seq_arena_stats(&arena).chunk_count == 1u);
  CHECK(seq_arena_stats(&arena).peak_reserved > 0u);

  /* Memory retained across a reset is zeroed again. */
  CHECK_STATUS(seq_arena_alloc(&arena, 64u, &block), kSeqOk);
  for (size_t i = 0u; i < 64u; ++i) {
    CHECK(((const unsigned char *)block)[i] == 0u);
  }
  seq_arena_release(&arena);
  /* Releasing twice is safe, so it can sit on a cleanup path. */
  seq_arena_release(&arena);

  /* The cap bounds total memory, so hostile input cannot exhaust the host. */
  SeqArena capped;
  CHECK_STATUS(seq_arena_init_capped(&capped, 1024u, 4096u), kSeqOk);
  bool refused = false;
  for (int i = 0; i < 100; ++i) {
    if (seq_arena_alloc(&capped, 1024u, &block) != kSeqOk) {
      refused = true;
      break;
    }
  }
  CHECK(refused);
  seq_arena_release(&capped);

  /* A chunk larger than the cap can never be satisfied; caught at init. */
  CHECK_STATUS(seq_arena_init_capped(&capped, 8192u, 4096u),
               kSeqErrInvalidArgument);
}

/* --- Checked arithmetic --------------------------------------------------- */

static void test_checked(void) {
  size_t out = 0u;
  CHECK_STATUS(seq_checked_add(2u, 3u, &out), kSeqOk);
  CHECK(out == 5u);
  CHECK_STATUS(seq_checked_add(SIZE_MAX, 1u, &out), kSeqErrLimit);
  CHECK_STATUS(seq_checked_sub(3u, 5u, &out), kSeqErrLimit);
  CHECK_STATUS(seq_checked_mul(SIZE_MAX, 2u, &out), kSeqErrLimit);
  CHECK_STATUS(seq_checked_array_size(10u, 4u, &out), kSeqOk);
  CHECK(out == 40u);

  int narrowed = 0;
  CHECK_STATUS(seq_checked_to_int((size_t)INT_MAX, &narrowed), kSeqOk);
  CHECK_STATUS(seq_checked_to_int((size_t)INT_MAX + 1u, &narrowed),
               kSeqErrLimit);

  CHECK(seq_saturating_add(SIZE_MAX, 5u) == SIZE_MAX);
  CHECK(seq_saturating_mul(SIZE_MAX, 2u) == SIZE_MAX);
  CHECK(seq_grow_capacity(8u, 1u) == 12u);
  CHECK(seq_grow_capacity(8u, 100u) == 100u);
  CHECK(seq_grow_capacity(0u, 4u) == 4u);
  CHECK_STATUS(seq_check_limit(10u, 10u), kSeqOk);
  CHECK_STATUS(seq_check_limit(11u, 10u), kSeqErrLimit);
}

/* --- Slices --------------------------------------------------------------- */

static void test_slice(void) {
  const SeqStr text = SEQ_STR_LIT("hello world");
  CHECK(text.len == 11u);
  CHECK(seq_str_at(text, 0u) == 'h');
  CHECK(seq_str_at(text, 10u) == 'd');

  unsigned char byte = 0u;
  CHECK(seq_str_try_at(text, 10u, &byte) && byte == 'd');
  CHECK(!seq_str_try_at(text, 11u, &byte));
  CHECK(!seq_str_try_at(SEQ_STR_EMPTY, 0u, &byte));

  /* Out of range traps rather than reading past the end. */
  SEQ_EXPECT_TRAP({ (void)seq_str_at(text, 11u); });
  SEQ_EXPECT_TRAP({ (void)seq_str_at(SEQ_STR_EMPTY, 0u); });
  SEQ_EXPECT_TRAP({ (void)seq_str_slice(text, 5u, 100u); });
  SEQ_EXPECT_TRAP({ (void)seq_str_slice(text, 100u, 0u); });

  SeqStr part = SEQ_STR_EMPTY;
  CHECK(seq_str_try_slice(text, 6u, 5u, &part));
  CHECK(seq_str_eq(part, SEQ_STR_LIT("world")));
  CHECK(!seq_str_try_slice(text, 6u, 6u, &part));
  /* offset + len must not be allowed to wrap into range. */
  CHECK(!seq_str_try_slice(text, 1u, SIZE_MAX, &part));

  CHECK(seq_str_eq(seq_str_take(text, 5u), SEQ_STR_LIT("hello")));
  CHECK(seq_str_eq(seq_str_from(text, 6u), SEQ_STR_LIT("world")));
  CHECK(seq_str_is_empty(seq_str_from(text, 99u)));
  CHECK(seq_str_eq(seq_str_take(text, 99u), text));

  CHECK(seq_str_starts_with(text, SEQ_STR_LIT("hello")));
  CHECK(!seq_str_starts_with(SEQ_STR_LIT("he"), SEQ_STR_LIT("hello")));
  CHECK(seq_str_ends_with(text, SEQ_STR_LIT("world")));
  CHECK(seq_str_eq_cstr(SEQ_STR_LIT("abc"), "abc"));

  CHECK(seq_str_compare(SEQ_STR_LIT("a"), SEQ_STR_LIT("b")) < 0);
  CHECK(seq_str_compare(SEQ_STR_LIT("b"), SEQ_STR_LIT("a")) > 0);
  CHECK(seq_str_compare(SEQ_STR_LIT("ab"), SEQ_STR_LIT("a")) > 0);
  CHECK(seq_str_compare(SEQ_STR_LIT("a"), SEQ_STR_LIT("a")) == 0);
  CHECK(seq_str_compare(SEQ_STR_EMPTY, SEQ_STR_EMPTY) == 0);
  /* A high byte must sort above ASCII: comparing as signed char would put it
   * below, which silently breaks ordering for any non-ASCII name. */
  CHECK(seq_str_compare(SEQ_STR_LIT("\xC3\xA9"), SEQ_STR_LIT("z")) > 0);

  size_t at = 0u;
  CHECK(seq_str_find(text, SEQ_STR_LIT("o w"), &at) && at == 4u);
  CHECK(seq_str_find(text, SEQ_STR_LIT("h"), &at) && at == 0u);
  CHECK(seq_str_find(text, SEQ_STR_LIT("d"), &at) && at == 10u);
  CHECK(!seq_str_find(text, SEQ_STR_LIT("xyz"), &at));
  CHECK(!seq_str_find(SEQ_STR_LIT("ab"), SEQ_STR_LIT("abc"), &at));
  /* An empty needle is found at the start, matching strstr. */
  CHECK(seq_str_find(text, SEQ_STR_EMPTY, &at) && at == 0u);
  /* A near-miss that shares the first byte must not match. */
  CHECK(!seq_str_find(SEQ_STR_LIT("aaab"), SEQ_STR_LIT("aac"), &at));
  CHECK(seq_str_find(SEQ_STR_LIT("aaab"), SEQ_STR_LIT("aab"), &at) &&
        at == 1u);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("lo wo")));

  CHECK(seq_str_eq(seq_str_trim(SEQ_STR_LIT("  hi \n\t")),
                   SEQ_STR_LIT("hi")));
  CHECK(seq_str_is_empty(seq_str_trim(SEQ_STR_LIT("   "))));
  CHECK(seq_str_eq(seq_str_trim(SEQ_STR_LIT("hi")), SEQ_STR_LIT("hi")));

  /* Splitting keeps empty fields, which is what a parser needs. */
  SeqStrSplit it = seq_str_split(SEQ_STR_LIT("a,b,,c"), SEQ_STR_LIT(","));
  SeqStr field = SEQ_STR_EMPTY;
  int count = 0;
  while (seq_str_split_next(&it, &field)) {
    ++count;
  }
  CHECK(count == 4);

  it = seq_str_split(SEQ_STR_EMPTY, SEQ_STR_LIT(","));
  count = 0;
  while (seq_str_split_next(&it, &field)) {
    ++count;
  }
  CHECK(count == 1);
}

/* --- UTF-8 ----------------------------------------------------------------
 *
 * The rejection cases matter more than the acceptance ones. A decoder that
 * accepts overlong forms lets "\xC0\xAF" through as '/', which is how a path
 * check gets bypassed after the fact. */

static void test_utf8(void) {
  CHECK(seq_str_is_valid_utf8(SEQ_STR_EMPTY));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("plain ascii")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("caf\xC3\xA9")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xE2\x82\xAC")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xF0\x9F\x92\xA9")));
  /* Boundaries that must be accepted. */
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xC2\x80")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xDF\xBF")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xE0\xA0\x80")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xEF\xBF\xBF")));
  CHECK(seq_str_is_valid_utf8(SEQ_STR_LIT("\xF4\x8F\xBF\xBF")));

  /* Overlong encodings. */
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xC0\xAF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xC1\xBF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xE0\x80\xAF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xE0\x9F\xBF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xF0\x80\x80\xAF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xF0\x8F\xBF\xBF")));
  /* UTF-16 surrogate halves, which are not valid UTF-8. */
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xED\xA0\x80")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xED\xBF\xBF")));
  /* Above U+10FFFF. */
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xF4\x90\x80\x80")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xF5\x80\x80\x80")));
  /* Truncated sequences and stray continuation bytes. */
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xC3")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xE2\x82")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xF0\x9F\x92")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\x80")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xBF")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xFE")));
  CHECK(!seq_str_is_valid_utf8(SEQ_STR_LIT("\xFF")));

  CHECK(seq_utf8_count(SEQ_STR_LIT("caf\xC3\xA9")) == 4u);
  CHECK(seq_utf8_count(SEQ_STR_EMPTY) == 0u);
  CHECK(seq_utf8_count(SEQ_STR_LIT("\xF0\x9F\x92\xA9")) == 1u);

  SeqUtf8Decoded decoded = seq_utf8_decode(SEQ_STR_LIT("A"), 0u);
  CHECK(decoded.length == 1u && decoded.code_point == 0x41u);
  decoded = seq_utf8_decode(SEQ_STR_LIT("\xC3\xA9"), 0u);
  CHECK(decoded.length == 2u && decoded.code_point == 0xE9u);
  decoded = seq_utf8_decode(SEQ_STR_LIT("\xE2\x82\xAC"), 0u);
  CHECK(decoded.length == 3u && decoded.code_point == 0x20ACu);
  decoded = seq_utf8_decode(SEQ_STR_LIT("\xF0\x9F\x92\xA9"), 0u);
  CHECK(decoded.length == 4u && decoded.code_point == 0x1F4A9u);
  /* An invalid sequence decodes to length 0, never to a code point. */
  decoded = seq_utf8_decode(SEQ_STR_LIT("\xED\xA0\x80"), 0u);
  CHECK(decoded.length == 0u);
  decoded = seq_utf8_decode(SEQ_STR_EMPTY, 0u);
  CHECK(decoded.length == 0u);

  CHECK(seq_str_is_printable_ascii(SEQ_STR_LIT("ok text\n")));
  CHECK(!seq_str_is_printable_ascii(SEQ_STR_LIT("bad\x01")));
  CHECK(!seq_str_is_printable_ascii(SEQ_STR_LIT("\xC3\xA9")));
}

/* Untrusted text on its way to a terminal. The cases that matter are the
 * escape introducer and the carriage return: the first can move the cursor and
 * recolour the lines above, the second can overwrite the line just printed, so
 * a rejected build could be made to read as an accepted one. */
static void test_write_display(void) {
  static const struct {
    SeqStr input;
    const char *expected;
  } cases[] = {
      {SEQ_STR_INIT("plain text"), "plain text"},
      {SEQ_STR_INIT("two\nlines\tapart"), "two\nlines\tapart"},
      {SEQ_STR_INIT("\x1b[31mred"), "<1b>[31mred"},
      {SEQ_STR_INIT("overwrite\rme"), "overwrite<0d>me"},
      {SEQ_STR_INIT("bell\x07"), "bell<07>"},
      {SEQ_STR_INIT("del\x7f"), "del<7f>"},
      {SEQ_STR_INIT("\x1b\x1b"), "<1b><1b>"},
      /* UTF-8 is passed through: it is text, not control. */
      {SEQ_STR_INIT("caf\xC3\xA9"), "caf\xC3\xA9"},
      {SEQ_STR_INIT(""), ""},
  };

  const size_t case_count = sizeof(cases) / sizeof(cases[0]);
  for (size_t i = 0u; i < case_count; ++i) {
    char buffer[64] = {0};
    FILE *const stream = fmemopen(buffer, sizeof(buffer), "w");
    CHECK(stream != nullptr);
    if (stream == nullptr) {
      continue;
    }
    seq_str_write_display(stream, cases[i].input);
    (void)fputc('\0', stream);
    CHECK(fclose(stream) == 0);
    CHECK(strcmp(buffer, cases[i].expected) == 0);
  }
}

/* --- Strings -------------------------------------------------------------- */

static void test_str(SeqArena *arena) {
  SeqStr copy = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_str_dup(arena, SEQ_STR_LIT("abc"), &copy), kSeqOk);
  CHECK(seq_str_eq(copy, SEQ_STR_LIT("abc")));
  CHECK(copy.ptr != SEQ_STR_LIT("abc").ptr);

  const char *text = nullptr;
  CHECK_STATUS(seq_str_to_cstr(arena, SEQ_STR_LIT("hi"), &text), kSeqOk);
  CHECK(strcmp(text, "hi") == 0);
  /* An interior NUL is refused rather than truncated: a checker that sees
   * "safe/../../etc" and an open() that sees "safe" is how a path check gets
   * bypassed. */
  CHECK_STATUS(seq_str_to_cstr(arena, seq_str_from_bytes("ab\0cd", 5u), &text),
               kSeqErrMalformed);

  SeqStr lowered = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_str_ascii_lower(arena, SEQ_STR_LIT("AbC9_\xC3\xA9"),
                                   &lowered),
               kSeqOk);
  CHECK(seq_str_eq(lowered, SEQ_STR_LIT("abc9_\xC3\xA9")));

  SeqStrBuf buf;
  CHECK_STATUS(seq_strbuf_init(&buf, arena, 0u), kSeqOk);
  CHECK_STATUS(seq_strbuf_append(&buf, SEQ_STR_LIT("n=")), kSeqOk);
  CHECK_STATUS(seq_strbuf_append_u64(&buf, 0u), kSeqOk);
  CHECK_STATUS(seq_strbuf_push(&buf, ' '), kSeqOk);
  CHECK_STATUS(seq_strbuf_append_u64(&buf, UINT64_MAX), kSeqOk);
  CHECK_STATUS(seq_strbuf_push(&buf, ' '), kSeqOk);
  CHECK_STATUS(seq_strbuf_append_i64(&buf, INT64_MIN), kSeqOk);
  CHECK_STATUS(seq_strbuf_appendf(&buf, " %s/%d", "x", 7), kSeqOk);
  CHECK(seq_str_eq(
      seq_strbuf_str(&buf),
      SEQ_STR_LIT("n=0 18446744073709551615 -9223372036854775808 x/7")));

  CHECK_STATUS(seq_strbuf_to_cstr(&buf, &text), kSeqOk);
  CHECK(strlen(text) == seq_strbuf_str(&buf).len);

  /* Growth across many appends. */
  const size_t before = seq_strbuf_str(&buf).len;
  for (int i = 0; i < 5000; ++i) {
    CHECK_STATUS(seq_strbuf_push(&buf, 'x'), kSeqOk);
  }
  CHECK(seq_strbuf_str(&buf).len == before + 5000u);
  seq_strbuf_clear(&buf);
  CHECK(seq_strbuf_str(&buf).len == 0u);

  /* Parsing: the replacement for atoi, which cannot report failure. */
  uint64_t unsigned_value = 0u;
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("0"), &unsigned_value), kSeqOk);
  CHECK(unsigned_value == 0u);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("18446744073709551615"),
                                 &unsigned_value),
               kSeqOk);
  CHECK(unsigned_value == UINT64_MAX);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("18446744073709551616"),
                                 &unsigned_value),
               kSeqErrLimit);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_EMPTY, &unsigned_value),
               kSeqErrMalformed);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("12a"), &unsigned_value),
               kSeqErrMalformed);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT(" 12"), &unsigned_value),
               kSeqErrMalformed);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("12 "), &unsigned_value),
               kSeqErrMalformed);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("-1"), &unsigned_value),
               kSeqErrMalformed);
  CHECK_STATUS(seq_str_parse_u64(SEQ_STR_LIT("0x10"), &unsigned_value),
               kSeqErrMalformed);

  int64_t signed_value = 0;
  CHECK_STATUS(seq_str_parse_i64(SEQ_STR_LIT("-9223372036854775808"),
                                 &signed_value),
               kSeqOk);
  CHECK(signed_value == INT64_MIN);
  CHECK_STATUS(seq_str_parse_i64(SEQ_STR_LIT("9223372036854775807"),
                                 &signed_value),
               kSeqOk);
  CHECK(signed_value == INT64_MAX);
  CHECK_STATUS(seq_str_parse_i64(SEQ_STR_LIT("-9223372036854775809"),
                                 &signed_value),
               kSeqErrLimit);
  CHECK_STATUS(seq_str_parse_i64(SEQ_STR_LIT("+5"), &signed_value), kSeqOk);
  CHECK(signed_value == 5);
  CHECK_STATUS(seq_str_parse_i64(SEQ_STR_LIT("-"), &signed_value),
               kSeqErrMalformed);

  size_t size_value = 0u;
  CHECK_STATUS(seq_str_parse_size(SEQ_STR_LIT("42"), &size_value), kSeqOk);
  CHECK(size_value == 42u);

  char formatted[32];
  CHECK(seq_format_bytes(0u, formatted, sizeof formatted) > 0u);
  CHECK(strcmp(formatted, "0 bytes") == 0);
  (void)seq_format_bytes(1u, formatted, sizeof formatted);
  CHECK(strcmp(formatted, "1 byte") == 0);
  (void)seq_format_bytes(1023u, formatted, sizeof formatted);
  CHECK(strcmp(formatted, "1023 bytes") == 0);
  (void)seq_format_bytes(1229u, formatted, sizeof formatted);
  CHECK(strcmp(formatted, "1.2 KiB") == 0);
}

/* --- Vectors -------------------------------------------------------------- */

typedef struct TestPair {
  int first;
  long second;
} TestPair;

SEQ_VEC_DECLARE(TestPairVec, TestPair);
SEQ_VEC_CHECK_LAYOUT(TestPairVec);
SEQ_VEC_DECLARE(TestIntVec, int);
SEQ_VEC_CHECK_LAYOUT(TestIntVec);

static void test_vec(SeqArena *arena) {
  TestPairVec pairs;
  CHECK_STATUS(seq_vec_init(&pairs, arena, 0u), kSeqOk);
  CHECK(SEQ_VEC_IS_EMPTY(&pairs));

  for (int i = 0; i < 1000; ++i) {
    TestPair *slot = nullptr;
    CHECK_STATUS(SEQ_VEC_PUSH(&pairs, &slot), kSeqOk);
    slot->first = i;
    slot->second = (long)i * 2;
  }
  CHECK(pairs.len == 1000u);
  CHECK(SEQ_VEC_AT(&pairs, 0u)->first == 0);
  CHECK(SEQ_VEC_AT(&pairs, 999u)->first == 999);
  CHECK(SEQ_VEC_AT(&pairs, 999u)->second == 1998);
  CHECK(SEQ_VEC_LAST(&pairs)->first == 999);
  CHECK(SEQ_VEC_TRY_AT(&pairs, 999u) != nullptr);
  CHECK(SEQ_VEC_TRY_AT(&pairs, 1000u) == nullptr);

  /* Out of range traps rather than reading past the end. */
  SEQ_EXPECT_TRAP({ (void)SEQ_VEC_AT(&pairs, 1000u); });

  SEQ_VEC_POP(&pairs);
  CHECK(pairs.len == 999u);

  SEQ_VEC_CLEAR(&pairs);
  CHECK(pairs.len == 0u && pairs.capacity > 0u);
  SEQ_EXPECT_TRAP({ (void)SEQ_VEC_LAST(&pairs); });
  SEQ_EXPECT_TRAP({ SEQ_VEC_POP(&pairs); });

  /* A fresh slot is zeroed, so a partially filled struct is still defined. */
  TestPair *slot = nullptr;
  CHECK_STATUS(SEQ_VEC_PUSH(&pairs, &slot), kSeqOk);
  CHECK(slot->first == 0 && slot->second == 0);

  /* A second element type in the same translation unit must not collide. */
  TestIntVec numbers;
  CHECK_STATUS(seq_vec_init(&numbers, arena, 4u), kSeqOk);
  int *number = nullptr;
  CHECK_STATUS(SEQ_VEC_PUSH(&numbers, &number), kSeqOk);
  *number = 7;
  CHECK(*SEQ_VEC_AT(&numbers, 0u) == 7);

  SeqVecHeader invalid;
  CHECK_STATUS(seq_vec_init_impl(&invalid, arena, 0u, 0u),
               kSeqErrInvalidArgument);
}

/* --- Paths ----------------------------------------------------------------
 *
 * The traversal cases are the reason this file exists. Each of these is a
 * real bypass against a validator that looks correct. */

static void test_path_validation(void) {
  /* Accepted. */
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("a")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("a/b/c.txt")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("caf\xC3\xA9.txt")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("a.b.c")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("...")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("..a")));
  CHECK(seq_path_is_safe_relative(SEQ_STR_LIT("a..")));

  /* Refused, with the specific reason. */
  CHECK(seq_path_check_relative(SEQ_STR_EMPTY) == kSeqPathEmpty);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("/etc/passwd")) ==
        kSeqPathAbsolute);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("..")) ==
        kSeqPathDotDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("../etc")) ==
        kSeqPathDotDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a/../../etc")) ==
        kSeqPathDotDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a/..")) ==
        kSeqPathDotDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT(".")) == kSeqPathDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("./a")) == kSeqPathDotComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a//b")) ==
        kSeqPathEmptyComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a/")) == kSeqPathEmptyComponent);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a\\b")) == kSeqPathBackslash);
  /* A NUL would truncate the path at the syscall while the check saw it all. */
  CHECK(seq_path_check_relative(seq_str_from_bytes("a\0b", 3u)) ==
        kSeqPathControlChar);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a\nb")) == kSeqPathControlChar);
  /* "\x7F" "b" and not "\x7Fb": a hex escape consumes every following hex
   * digit, and 'b' is one, so the single-literal form is \x7FB = 2043. */
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a\x7F" "b")) ==
        kSeqPathControlChar);
  /* Overlong-encoded "/" must not slip through as a separator later. */
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a\xC0\xAF" "b")) ==
        kSeqPathNotUtf8);
  CHECK(seq_path_check_relative(SEQ_STR_LIT("a\xED\xA0\x80" "b")) ==
        kSeqPathNotUtf8);

  CHECK(strcmp(seq_path_reject_reason(kSeqPathDotDotComponent),
               "path contains a \"..\" component") == 0);
}

static void test_path_textual(SeqArena *arena) {
  SeqStr joined = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_path_join(arena, SEQ_STR_LIT("out"), SEQ_STR_LIT("a.txt"),
                             &joined),
               kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("out/a.txt")));

  CHECK_STATUS(seq_path_join(arena, SEQ_STR_LIT("out/"), SEQ_STR_LIT("a.txt"),
                             &joined),
               kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("out/a.txt")));

  CHECK_STATUS(
      seq_path_join(arena, SEQ_STR_LIT("/"), SEQ_STR_LIT("a"), &joined),
      kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("/a")));

  CHECK_STATUS(
      seq_path_join(arena, SEQ_STR_EMPTY, SEQ_STR_LIT("a"), &joined), kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("a")));

  /* A join can never be the step that escapes a root. */
  CHECK_STATUS(seq_path_join(arena, SEQ_STR_LIT("out"), SEQ_STR_LIT("../x"),
                             &joined),
               kSeqErrDenied);
  CHECK_STATUS(seq_path_join(arena, SEQ_STR_LIT("out"), SEQ_STR_LIT("/x"),
                             &joined),
               kSeqErrDenied);

  CHECK(seq_str_eq(seq_path_parent(SEQ_STR_LIT("a/b/c")),
                   SEQ_STR_LIT("a/b")));
  CHECK(seq_str_is_empty(seq_path_parent(SEQ_STR_LIT("c"))));
  CHECK(seq_str_eq(seq_path_parent(SEQ_STR_LIT("/c")), SEQ_STR_LIT("/")));

  CHECK(seq_str_eq(seq_path_basename(SEQ_STR_LIT("a/b/c.txt")),
                   SEQ_STR_LIT("c.txt")));
  CHECK(seq_str_eq(seq_path_basename(SEQ_STR_LIT("c.txt")),
                   SEQ_STR_LIT("c.txt")));

  CHECK(seq_str_eq(seq_path_extension(SEQ_STR_LIT("a/b.png")),
                   SEQ_STR_LIT(".png")));
  CHECK(seq_str_eq(seq_path_extension(SEQ_STR_LIT("a.tar.gz")),
                   SEQ_STR_LIT(".gz")));
  CHECK(seq_str_is_empty(seq_path_extension(SEQ_STR_LIT("plain"))));
  /* A leading dot is a hidden-file marker, not an extension. */
  CHECK(seq_str_is_empty(seq_path_extension(SEQ_STR_LIT(".gitignore"))));
  CHECK(seq_str_is_empty(seq_path_extension(SEQ_STR_LIT("a/.config"))));

  SeqStr normalized = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_path_normalize(arena, SEQ_STR_LIT("a//b/./c"),
                                  &normalized),
               kSeqOk);
  CHECK(seq_str_eq(normalized, SEQ_STR_LIT("a/b/c")));
  CHECK_STATUS(seq_path_normalize(arena, SEQ_STR_LIT("/a//b"), &normalized),
               kSeqOk);
  CHECK(seq_str_eq(normalized, SEQ_STR_LIT("/a/b")));
  CHECK_STATUS(seq_path_normalize(arena, SEQ_STR_LIT("./."), &normalized),
               kSeqOk);
  CHECK(seq_str_eq(normalized, SEQ_STR_LIT(".")));
  /* ".." is refused, never resolved: rewriting "a/../b" to "b" is wrong when
   * "a" is a symlink, and that gap is the mechanism behind a long line of
   * traversal advisories. */
  CHECK_STATUS(seq_path_normalize(arena, SEQ_STR_LIT("a/../b"), &normalized),
               kSeqErrDenied);

  SeqPathComponents it = seq_path_components(SEQ_STR_LIT("/a//b/c"));
  SeqStr component = SEQ_STR_EMPTY;
  int count = 0;
  while (seq_path_components_next(&it, &component)) {
    ++count;
  }
  CHECK(count == 3);
}

/* --- Maps and sets -------------------------------------------------------- */

SEQ_MAP_DECLARE(TestSizeMap, size_t);
SEQ_MAP_CHECK_LAYOUT(TestSizeMap);
SEQ_MAP_DECLARE(TestStrMap, SeqStr);
SEQ_MAP_CHECK_LAYOUT(TestStrMap);

static void test_map(SeqArena *arena) {
  TestSizeMap map;
  CHECK_STATUS(seq_map_init(&map, arena, 0u), kSeqOk);
  CHECK(SEQ_MAP_LEN(&map) == 0u);
  CHECK(SEQ_MAP_GET(&map, SEQ_STR_LIT("absent")) == nullptr);
  CHECK(!SEQ_MAP_CONTAINS(&map, SEQ_STR_LIT("absent")));

  size_t *slot = nullptr;
  bool inserted = false;
  CHECK_STATUS(SEQ_MAP_PUT_NEW(&map, SEQ_STR_LIT("alpha"), &slot, &inserted),
               kSeqOk);
  CHECK(inserted);
  /* A new value starts zeroed. */
  CHECK(*slot == 0u);
  *slot = 11u;

  /* Putting an existing key finds it and reports that it was not new, so a
   * caller enforcing uniqueness needs no separate lookup. */
  CHECK_STATUS(SEQ_MAP_PUT_NEW(&map, SEQ_STR_LIT("alpha"), &slot, &inserted),
               kSeqOk);
  CHECK(!inserted);
  CHECK(*slot == 11u);
  CHECK(SEQ_MAP_LEN(&map) == 1u);

  const size_t *found = SEQ_MAP_GET(&map, SEQ_STR_LIT("alpha"));
  CHECK(found != nullptr && *found == 11u);

  /* A key that is a prefix of another must not collide. */
  CHECK_STATUS(SEQ_MAP_PUT(&map, SEQ_STR_LIT("alph"), &slot), kSeqOk);
  *slot = 22u;
  CHECK(*SEQ_MAP_GET(&map, SEQ_STR_LIT("alpha")) == 11u);
  CHECK(*SEQ_MAP_GET(&map, SEQ_STR_LIT("alph")) == 22u);

  /* An empty key is a legitimate key. */
  CHECK_STATUS(SEQ_MAP_PUT(&map, SEQ_STR_EMPTY, &slot), kSeqOk);
  *slot = 33u;
  CHECK(*SEQ_MAP_GET(&map, SEQ_STR_EMPTY) == 33u);

  /* Keys are copied on insert, so a caller may pass a borrowed slice and let
   * the original go. Without that a map would hold a dangling key whenever a
   * caller reused its buffer. */
  unsigned char scratch[8] = {'t', 'e', 'm', 'p', 0, 0, 0, 0};
  CHECK_STATUS(SEQ_MAP_PUT(&map, seq_str_from_bytes(scratch, 4u), &slot),
               kSeqOk);
  *slot = 44u;
  memset(scratch, 'X', sizeof scratch);
  CHECK(*SEQ_MAP_GET(&map, SEQ_STR_LIT("temp")) == 44u);
  CHECK(SEQ_MAP_GET(&map, SEQ_STR_LIT("XXXX")) == nullptr);

  /* Enough entries to force several rehashes, checking every one afterwards.
   * A rehash that loses or duplicates an entry is the classic open-addressing
   * bug and is invisible at small sizes. */
  TestSizeMap big;
  CHECK_STATUS(seq_map_init(&big, arena, 0u), kSeqOk);
  enum { kEntryCount = 2000 };
  for (size_t i = 0u; i < (size_t)kEntryCount; ++i) {
    SeqStrBuf key;
    CHECK_STATUS(seq_strbuf_init(&key, arena, 16u), kSeqOk);
    CHECK_STATUS(seq_strbuf_append_cstr(&key, "key"), kSeqOk);
    CHECK_STATUS(seq_strbuf_append_u64(&key, i), kSeqOk);
    size_t *value = nullptr;
    CHECK_STATUS(SEQ_MAP_PUT(&big, seq_strbuf_str(&key), &value), kSeqOk);
    *value = i * 3u;
  }
  CHECK(SEQ_MAP_LEN(&big) == (size_t)kEntryCount);
  int wrong = 0;
  for (size_t i = 0u; i < (size_t)kEntryCount; ++i) {
    SeqStrBuf key;
    if (seq_strbuf_init(&key, arena, 16u) != kSeqOk ||
        seq_strbuf_append_cstr(&key, "key") != kSeqOk ||
        seq_strbuf_append_u64(&key, i) != kSeqOk) {
      ++wrong;
      continue;
    }
    const size_t *value = SEQ_MAP_GET(&big, seq_strbuf_str(&key));
    if (value == nullptr || *value != i * 3u) {
      ++wrong;
    }
  }
  CHECK(wrong == 0);

  /* Iteration is in insertion order, always. Manifests and diagnostics must
   * be byte-for-byte reproducible, and the build cache key depends on it. */
  CHECK(seq_str_eq(SEQ_MAP_KEY_AT(&map, 0u), SEQ_STR_LIT("alpha")));
  CHECK(seq_str_eq(SEQ_MAP_KEY_AT(&map, 1u), SEQ_STR_LIT("alph")));
  CHECK(seq_str_eq(SEQ_MAP_KEY_AT(&map, 2u), SEQ_STR_EMPTY));
  CHECK(seq_str_eq(SEQ_MAP_KEY_AT(&map, 3u), SEQ_STR_LIT("temp")));
  CHECK(*SEQ_MAP_VALUE_AT(&map, 0u) == 11u);
  CHECK(*SEQ_MAP_VALUE_AT(&map, 3u) == 44u);
  SEQ_EXPECT_TRAP({ (void)SEQ_MAP_KEY_AT(&map, 4u); });

  /* A map whose value is itself a slice, the config and published-record
   * shape. */
  TestStrMap strings;
  CHECK_STATUS(seq_map_init(&strings, arena, 0u), kSeqOk);
  SeqStr *text_slot = nullptr;
  CHECK_STATUS(SEQ_MAP_PUT(&strings, SEQ_STR_LIT("model.seed"), &text_slot),
               kSeqOk);
  *text_slot = SEQ_STR_LIT("1");
  CHECK(seq_str_eq(*SEQ_MAP_GET(&strings, SEQ_STR_LIT("model.seed")),
                   SEQ_STR_LIT("1")));

  /* The set is the same implementation with a valueless payload. */
  SeqStrSet seen;
  CHECK_STATUS(seq_set_init(&seen, arena, 0u), kSeqOk);
  bool added = false;
  CHECK_STATUS(seq_set_add(&seen, SEQ_STR_LIT("step1"), &added), kSeqOk);
  CHECK(added);
  CHECK_STATUS(seq_set_add(&seen, SEQ_STR_LIT("step1"), &added), kSeqOk);
  CHECK(!added);
  CHECK(seq_set_contains(&seen, SEQ_STR_LIT("step1")));
  CHECK(!seq_set_contains(&seen, SEQ_STR_LIT("step2")));
  CHECK(SEQ_MAP_LEN(&seen) == 1u);
}

/* --- Static sorted tables -------------------------------------------------
 *
 * The shape the C backend allowlists should use: no allocation, no
 * construction, data in rodata. */

static void test_sorted_table(void) {
  static const SeqStr kHeaders[] = {
      SEQ_STR_INIT("assert.h"), SEQ_STR_INIT("ctype.h"),
      SEQ_STR_INIT("errno.h"),  SEQ_STR_INIT("stdio.h"),
      SEQ_STR_INIT("stdlib.h"), SEQ_STR_INIT("string.h"),
  };
  const size_t count = SEQ_ARRAY_COUNT(kHeaders);

  /* The precondition is checked rather than trusted, so a hand-maintained
   * list that falls out of order fails here instead of silently missing
   * entries at run time. */
  CHECK(seq_str_sorted_is_ordered(kHeaders, count));

  CHECK(seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("assert.h")));
  CHECK(seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("string.h")));
  CHECK(seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("stdio.h")));
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("signal.h")));
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("")));
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("zzz.h")));
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("aaa.h")));
  /* A prefix of a present entry must not match. */
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("stdio")));
  CHECK(!seq_str_sorted_contains(kHeaders, count, SEQ_STR_LIT("stdio.hh")));
  CHECK(!seq_str_sorted_contains(kHeaders, 0u, SEQ_STR_LIT("assert.h")));

  static const SeqStr kUnsorted[] = {SEQ_STR_INIT("b"), SEQ_STR_INIT("a")};
  CHECK(!seq_str_sorted_is_ordered(kUnsorted, SEQ_ARRAY_COUNT(kUnsorted)));
  static const SeqStr kDuplicated[] = {SEQ_STR_INIT("a"), SEQ_STR_INIT("a")};
  CHECK(!seq_str_sorted_is_ordered(kDuplicated,
                                   SEQ_ARRAY_COUNT(kDuplicated)));
}

/* --- File I/O -------------------------------------------------------------
 *
 * Uses a directory under the build tree, supplied as argv[1], so nothing is
 * written outside it. */

static void test_io(SeqArena *arena, const char *work_dir) {
  SeqDir dir = SEQ_DIR_INVALID;
  if (seq_dir_open_root(work_dir, &dir) != kSeqOk) {
    (void)fprintf(stderr, "core_test: cannot open work dir %s\n", work_dir);
    ++failures;
    return;
  }

  const SeqStr name = SEQ_STR_LIT("sample.txt");
  const SeqStr content = SEQ_STR_LIT("line one\nline two\n");

  CHECK_STATUS(seq_io_write_file_atomic(arena, dir, name, content, 0600u),
               kSeqOk);

  SeqStr read_back = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_io_read_file(arena, dir, name, 0u, &read_back), kSeqOk);
  CHECK(seq_str_eq(read_back, content));

  uint64_t size = 0u;
  CHECK_STATUS(seq_io_file_size(dir, name, arena, &size), kSeqOk);
  CHECK(size == content.len);

  /* Overwriting is atomic and leaves no temporary behind. */
  const SeqStr replacement = SEQ_STR_LIT("replaced");
  CHECK_STATUS(seq_io_write_file_atomic(arena, dir, name, replacement, 0600u),
               kSeqOk);
  CHECK_STATUS(seq_io_read_file(arena, dir, name, 0u, &read_back), kSeqOk);
  CHECK(seq_str_eq(read_back, replacement));
  SeqFileKind kind = kSeqFileMissing;
  CHECK_STATUS(seq_path_kind_at(dir, SEQ_STR_LIT("sample.txt.tmp"), arena,
                                &kind),
               kSeqOk);
  CHECK(kind == kSeqFileMissing);

  /* An empty file round-trips. */
  CHECK_STATUS(seq_io_write_file_atomic(arena, dir, SEQ_STR_LIT("empty"),
                                        SEQ_STR_EMPTY, 0600u),
               kSeqOk);
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("empty"), 0u,
                                &read_back),
               kSeqOk);
  CHECK(read_back.len == 0u);

  /* A read fails rather than truncating, so a caller cannot hash or cache a
   * partial file believing it whole. */
  CHECK_STATUS(seq_io_read_file(arena, dir, name, 4u, &read_back),
               kSeqErrLimit);

  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("no-such-file"), 0u,
                                &read_back),
               kSeqErrNotFound);

  /* The path rules apply to I/O as much as to path handling: an escape is
   * refused before any syscall. */
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("../etc/passwd"), 0u,
                                &read_back),
               kSeqErrDenied);
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("/etc/passwd"), 0u,
                                &read_back),
               kSeqErrDenied);
  CHECK_STATUS(seq_io_write_file_atomic(arena, dir, SEQ_STR_LIT("../out"),
                                        content, 0600u),
               kSeqErrDenied);

  /* A directory is not a regular file and must not read as one. */
  CHECK_STATUS(seq_dir_make_all(dir, SEQ_STR_LIT("nested/deep"), arena),
               kSeqOk);
  CHECK_STATUS(seq_path_kind_at(dir, SEQ_STR_LIT("nested"), arena, &kind),
               kSeqOk);
  CHECK(kind == kSeqFileDirectory);
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("nested"), 0u,
                                &read_back),
               kSeqErrDenied);
  /* Creating an existing tree again succeeds. */
  CHECK_STATUS(seq_dir_make_all(dir, SEQ_STR_LIT("nested/deep"), arena),
               kSeqOk);

  SeqDir nested = SEQ_DIR_INVALID;
  CHECK_STATUS(seq_dir_open_at(dir, SEQ_STR_LIT("nested"), arena, &nested),
               kSeqOk);
  CHECK(seq_dir_is_open(nested));
  CHECK_STATUS(seq_io_write_file_atomic(arena, nested, SEQ_STR_LIT("in.txt"),
                                        content, 0600u),
               kSeqOk);
  seq_dir_close(&nested);
  CHECK(!seq_dir_is_open(nested));

  CHECK_STATUS(seq_dir_open_at(dir, SEQ_STR_LIT("../"), arena, &nested),
               kSeqErrDenied);
  CHECK_STATUS(seq_dir_open_at(dir, SEQ_STR_LIT("missing"), arena, &nested),
               kSeqErrNotFound);

  seq_dir_close(&dir);
}

int main(int argc, char *argv[]) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "core_test: arena init failed\n");
    return 1;
  }

  test_arena();
  test_checked();
  test_slice();
  test_utf8();
  test_write_display();
  test_str(&arena);
  test_vec(&arena);
  test_map(&arena);
  test_sorted_table();
  test_path_validation();
  test_path_textual(&arena);

  if (argc > 1) {
    test_io(&arena, argv[1]);
  } else {
    (void)fprintf(stderr,
                  "core_test: no work directory given, skipping I/O tests\n");
    ++failures;
  }

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "core_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("core_test: all %d checks passed\n", checks);
  return 0;
}
