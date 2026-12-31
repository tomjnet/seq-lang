/* Fat pointers: a pointer and a length that travel together.
 *
 * Rust spells these &[u8] and &str, Blood spells them [u8] and view str. The
 * property that matters is that the length cannot be separated from the
 * pointer, so a bounds check is always possible. A `const char *` loses its
 * length at the first assignment and makes every subsequent check a guess.
 *
 * A SeqStr is NOT NUL-terminated unless a function's comment says so. Passing
 * one to strlen, strcmp, or a %s format is a bug. Use SEQ_STR_FMT below when
 * printing, or seq_str_to_cstr (str.h) when a C API genuinely needs a
 * terminator.
 *
 * Two accessor families, and the choice between them matters:
 *
 *   seq_str_at        traps on an out-of-range index, like Blood's v[i] and
 *                     Rust's panic on slice indexing. Use where the index is
 *                     derived from the program's own logic, so an out-of-range
 *                     value is a bug in seqc.
 *
 *   seq_str_try_at    returns false instead. Use where the index came from
 *                     data, which in this project means nearly always: .seq
 *                     source, model responses, JSON, and input/ are all
 *                     attacker-controlled.
 *
 * When in doubt, use the try form. A trap on untrusted input is a denial of
 * service; a missing check is worse.
 */
#ifndef SEQ_CORE_SLICE_H_
#define SEQ_CORE_SLICE_H_

#include <string.h>

#include "core/compat.h"
#include "core/panic.h"
#include "core/result.h"

/* Borrowed bytes. Used for text and for binary alike: seqc validates UTF-8
 * explicitly at the boundaries where it matters (str.h) rather than carrying
 * two near-identical types. */
typedef struct SeqStr {
  const unsigned char *ptr;
  size_t len;
} SeqStr;

/* Writable bytes. Separate type so that a function taking a read-only slice
 * cannot be handed one it may scribble on, and so that casting away const,
 * which -Wcast-qual rejects, is never the way to get one. */
typedef struct SeqMutStr {
  unsigned char *ptr;
  size_t len;
} SeqMutStr;

#define SEQ_STR_EMPTY ((SeqStr){.ptr = nullptr, .len = 0u})

/* From a string literal, without walking it at run time. Only for literals:
 * sizeof on a pointer would silently give the wrong length, so this must
 * never be handed a variable. The `"" literal ""` concatenation is what
 * enforces that; a variable fails to compile. */
#define SEQ_STR_LIT(literal)                                 \
  ((SeqStr){.ptr = (const unsigned char *)("" literal ""),   \
            .len = sizeof(literal) - 1u})

/* The same, as a brace initializer rather than a compound literal, for a
 * static or file-scope definition:
 *
 *   static const SeqStr kHeaders[] = {
 *       SEQ_STR_INIT("assert.h"), SEQ_STR_INIT("ctype.h"),
 *   };
 *
 * SEQ_STR_LIT cannot be used there: a compound literal is not a constant
 * expression, so it is rejected for anything with static storage duration. */
#define SEQ_STR_INIT(literal)                              \
  {.ptr = (const unsigned char *)("" literal ""),          \
   .len = sizeof(literal) - 1u}

/* Printing. A SeqStr has no terminator, so "%s" is wrong; this expands to the
 * precision-and-pointer pair that printf needs:
 *
 *   printf("name: %" SEQ_STR_FMT "\n", SEQ_STR_ARG(name));
 *
 * The precision is an int, so a slice longer than INT_MAX would be truncated
 * in the output. Nothing in seqc approaches that, and truncating a diagnostic
 * is preferable to refusing to print one. */
#define SEQ_STR_FMT ".*s"
#define SEQ_STR_ARG(s) (int)((s).len > (size_t)INT_MAX ? (size_t)INT_MAX : (s).len), (const char *)((s).ptr)

static inline SeqStr seq_str_from_bytes(SEQ_BORROWED const void *ptr,
                                        size_t len) {
  SEQ_ASSERT(ptr != nullptr || len == 0u);
  return (SeqStr){.ptr = (const unsigned char *)ptr, .len = len};
}

/* From a NUL-terminated C string. The terminator is not included in the
 * length. Only for strings that really are terminated: an argv entry, an
 * environment value, a literal. */
static inline SeqStr seq_str_from_cstr(SEQ_BORROWED const char *text) {
  return text == nullptr ? SEQ_STR_EMPTY
                         : seq_str_from_bytes(text, strlen(text));
}

static inline SeqStr seq_str_of_mut(SeqMutStr s) {
  return (SeqStr){.ptr = s.ptr, .len = s.len};
}

static inline bool seq_str_is_empty(SeqStr s) { return s.len == 0u; }

/* --- Access ---------------------------------------------------------------
 *
 * Both forms check. The difference is only what happens on failure. */

/* Traps if `index` is out of range. For indices the code itself guarantees. */
static inline unsigned char seq_str_at(SeqStr s, size_t index) {
  SEQ_CHECK_MSG(index < s.len, "index %zu out of range for length %zu", index,
                s.len);
  return s.ptr[index];
}

/* Returns false if `index` is out of range, leaving *out untouched. For
 * indices derived from data. */
SEQ_NODISCARD static inline bool seq_str_try_at(SeqStr s, size_t index,
                                                unsigned char *out) {
  if (index >= s.len) {
    return false;
  }
  *out = s.ptr[index];
  return true;
}

/* Traps unless offset + len is within range. */
static inline SeqStr seq_str_slice(SeqStr s, size_t offset, size_t len) {
  SEQ_CHECK_MSG(offset <= s.len, "offset %zu past length %zu", offset, s.len);
  SEQ_CHECK_MSG(len <= s.len - offset,
                "slice of %zu at %zu exceeds length %zu", len, offset, s.len);
  return (SeqStr){.ptr = s.ptr + offset, .len = len};
}

SEQ_NODISCARD static inline bool seq_str_try_slice(SeqStr s, size_t offset,
                                                   size_t len, SeqStr *out) {
  if (offset > s.len || len > s.len - offset) {
    return false;
  }
  *out = (SeqStr){.ptr = s.ptr + offset, .len = len};
  return true;
}

/* Everything from `offset` on. Clamps rather than trapping, because "the rest
 * of the string" is well defined as empty when offset is past the end, and
 * every caller would otherwise write the same guard. */
static inline SeqStr seq_str_from(SeqStr s, size_t offset) {
  return offset >= s.len ? SEQ_STR_EMPTY
                         : (SeqStr){.ptr = s.ptr + offset,
                                    .len = s.len - offset};
}

/* First `len` bytes, clamped to what is there. */
static inline SeqStr seq_str_take(SeqStr s, size_t len) {
  return (SeqStr){.ptr = s.ptr, .len = len < s.len ? len : s.len};
}

/* --- Comparison -----------------------------------------------------------
 *
 * memcmp is only valid when both pointers are non-null, which an empty slice
 * need not be, so length is compared first throughout. */

static inline bool seq_str_eq(SeqStr a, SeqStr b) {
  if (a.len != b.len) {
    return false;
  }
  return a.len == 0u || memcmp(a.ptr, b.ptr, a.len) == 0;
}

static inline bool seq_str_eq_cstr(SeqStr a, SEQ_BORROWED const char *b) {
  return seq_str_eq(a, seq_str_from_cstr(b));
}

/* Lexicographic by unsigned byte value, like strcmp but length-safe. */
static inline int seq_str_compare(SeqStr a, SeqStr b) {
  const size_t shared = a.len < b.len ? a.len : b.len;
  if (shared != 0u) {
    const int diff = memcmp(a.ptr, b.ptr, shared);
    if (diff != 0) {
      return diff;
    }
  }
  if (a.len == b.len) {
    return 0;
  }
  return a.len < b.len ? -1 : 1;
}

static inline bool seq_str_starts_with(SeqStr s, SeqStr prefix) {
  return prefix.len <= s.len &&
         seq_str_eq(seq_str_take(s, prefix.len), prefix);
}

static inline bool seq_str_ends_with(SeqStr s, SeqStr suffix) {
  return suffix.len <= s.len &&
         seq_str_eq(seq_str_from(s, s.len - suffix.len), suffix);
}

/* --- Searching ------------------------------------------------------------
 *
 * Absence is reported as `false` with the position untouched, rather than as
 * a sentinel index. A sentinel such as SIZE_MAX invites arithmetic on a value
 * that is not a position. */

SEQ_NODISCARD static inline bool seq_str_find_byte(SeqStr s, unsigned char c,
                                                   size_t *out_index) {
  if (s.len == 0u) {
    return false;
  }
  const unsigned char *const hit = memchr(s.ptr, c, s.len);
  if (hit == nullptr) {
    return false;
  }
  *out_index = (size_t)(hit - s.ptr);
  return true;
}

SEQ_NODISCARD static inline bool seq_str_find(SeqStr haystack, SeqStr needle,
                                              size_t *out_index) {
  if (needle.len == 0u) {
    *out_index = 0u;
    return true;
  }
  if (needle.len > haystack.len) {
    return false;
  }
  /* memmem is a GNU extension; this stays portable and is fast enough for the
   * sizes involved, since memchr skips to each candidate start. */
  const size_t last = haystack.len - needle.len;
  for (size_t start = 0u; start <= last;) {
    SeqStr rest;
    if (!seq_str_try_slice(haystack, start, haystack.len - start, &rest)) {
      return false;
    }
    size_t offset;
    if (!seq_str_find_byte(rest, needle.ptr[0], &offset)) {
      return false;
    }
    start += offset;
    if (start > last) {
      return false;
    }
    if (memcmp(haystack.ptr + start, needle.ptr, needle.len) == 0) {
      *out_index = start;
      return true;
    }
    start += 1u;
  }
  return false;
}

static inline bool seq_str_contains(SeqStr haystack, SeqStr needle) {
  size_t ignored;
  return seq_str_find(haystack, needle, &ignored);
}

/* --- Trimming -------------------------------------------------------------
 *
 * ASCII whitespace only. seqc's grammar and the manifest formats are ASCII,
 * and a locale-dependent isspace() would make parsing depend on the
 * environment, which the run contract forbids (LC_ALL=C). */

static inline bool seq_is_ascii_space(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
         c == '\f';
}

static inline SeqStr seq_str_trim_start(SeqStr s) {
  size_t start = 0u;
  while (start < s.len && seq_is_ascii_space(s.ptr[start])) {
    ++start;
  }
  return seq_str_from(s, start);
}

static inline SeqStr seq_str_trim_end(SeqStr s) {
  size_t len = s.len;
  while (len > 0u && seq_is_ascii_space(s.ptr[len - 1u])) {
    --len;
  }
  return seq_str_take(s, len);
}

static inline SeqStr seq_str_trim(SeqStr s) {
  return seq_str_trim_end(seq_str_trim_start(s));
}

/* --- Splitting ------------------------------------------------------------
 *
 * An iterator rather than a vector, so that splitting a large input does not
 * allocate. Shaped so the loop reads clearly:
 *
 *   SeqStrSplit it = seq_str_split(text, SEQ_STR_LIT("\n"));
 *   SeqStr line;
 *   while (seq_str_split_next(&it, &line)) { ... }
 */
typedef struct SeqStrSplit {
  SeqStr rest;
  SeqStr separator;
  bool done;
} SeqStrSplit;

static inline SeqStrSplit seq_str_split(SeqStr s, SeqStr separator) {
  SEQ_ASSERT(separator.len != 0u);
  return (SeqStrSplit){.rest = s, .separator = separator, .done = false};
}

SEQ_NODISCARD static inline bool seq_str_split_next(SEQ_MUT SeqStrSplit *it,
                                                    SeqStr *out) {
  if (it->done) {
    return false;
  }
  size_t at;
  if (seq_str_find(it->rest, it->separator, &at)) {
    *out = seq_str_take(it->rest, at);
    it->rest = seq_str_from(it->rest, at + it->separator.len);
  } else {
    *out = it->rest;
    it->rest = SEQ_STR_EMPTY;
    it->done = true;
  }
  return true;
}

#endif /* SEQ_CORE_SLICE_H_ */
