/* Invariant checks that abort, as distinct from errors that are returned.
 *
 * Getting this boundary right is most of what Google_C_Style_Guide section 8
 * asks for: assert is for programmer errors, not for bad input or I/O
 * failure. Picking the wrong one here turns a recoverable condition into a
 * crash, or an exploitable overrun into a silent wrong answer.
 *
 *   SEQ_ASSERT   Debug builds only. An invariant inside seqc that the code
 *                itself guarantees. Compiled out of release, so the condition
 *                must have no side effects and must never be the only thing
 *                standing between untrusted input and memory corruption.
 *
 *   SEQ_CHECK    Every build, including release. For invariants whose
 *                violation would be unsafe to continue past: a bounds check,
 *                an alignment assumption, a slice whose length disagrees with
 *                its pointer. This is the mechanism behind the trapping
 *                accessors in slice.h, and the reason Blood's `v[i]` trapping
 *                semantics can be reproduced here at all.
 *
 *   SEQ_UNREACHABLE  A branch the code proves cannot be taken. Aborts in
 *                every build rather than inviting the compiler to optimize on
 *                an assumption that might be wrong.
 *
 * None of these is an error channel. Anything a correct seqc can meet while
 * processing a valid or invalid input is a SeqStatus; see result.h.
 */
#ifndef SEQ_CORE_PANIC_H_
#define SEQ_CORE_PANIC_H_

#include "core/compat.h"

/* Prints file, line, function and message to stderr, then aborts. Never
 * returns. abort() is used rather than exit() so that a core dump and a
 * useful stack are available, and because the run sandbox permits a process
 * to signal itself precisely so that abort() still works
 * (docs/security.md). */
SEQ_NORETURN void seq_panic(const char *file, int line, const char *function,
                            const char *format, ...) SEQ_PRINTF_LIKE(4, 5);

/* Always checked. Use where continuing would be unsafe. */
#define SEQ_CHECK(cond)                                                    \
  do {                                                                     \
    if (SEQ_UNLIKELY(!(cond))) {                                           \
      seq_panic(__FILE__, __LINE__, __func__, "check failed: %s", #cond);  \
    }                                                                      \
  } while (0)

/* Always checked, with context. The format arguments are evaluated only on
 * failure. */
#define SEQ_CHECK_MSG(cond, ...)                              \
  do {                                                        \
    if (SEQ_UNLIKELY(!(cond))) {                              \
      seq_panic(__FILE__, __LINE__, __func__, __VA_ARGS__);   \
    }                                                         \
  } while (0)

/* Debug only. `cond` is not evaluated in release, so it must be free of side
 * effects. */
#ifdef NDEBUG
#define SEQ_ASSERT(cond) ((void)0)
#else
#define SEQ_ASSERT(cond) SEQ_CHECK(cond)
#endif

#define SEQ_UNREACHABLE()                                                 \
  seq_panic(__FILE__, __LINE__, __func__, "reached unreachable code")

/* An expression-form bounds check, returning the index it was given.
 *
 * SEQ_CHECK and SEQ_CHECK_MSG are statements, so they cannot appear inside an
 * expression such as an array subscript. The trapping accessors in vec.h need
 * exactly that, which is what this is for:
 *
 *   &vec->items[SEQ_BOUNDS_CHECK(index, vec->len)]
 *
 * The check is unconditional, in release as well as debug, because it is what
 * stands between an index derived from data and an out-of-bounds read. */
static inline size_t seq_bounds_check(size_t index, size_t length,
                                      const char *file, int line,
                                      const char *function) {
  if (SEQ_UNLIKELY(index >= length)) {
    seq_panic(file, line, function, "index %zu out of range for length %zu",
              index, length);
  }
  return index;
}

#define SEQ_BOUNDS_CHECK(index, length) \
  seq_bounds_check((index), (length), __FILE__, __LINE__, __func__)

/* --- Test support ---------------------------------------------------------
 *
 * The trapping accessors cannot be tested by calling them and seeing what
 * happens: they abort the process. Tests install a handler that longjmps out
 * instead, which is the one sanctioned use of setjmp in this project and is
 * confined to test builds.
 *
 * seq_panic_set_hook is not thread-safe and is not for production code. It
 * exists so that tests/core/ can assert "this index traps" rather than
 * documenting it and hoping.
 */
typedef void (*SeqPanicHook)(const char *message);

/* Returns the previous hook, so a test can restore it. Passing nullptr
 * restores the default, which prints and aborts. */
SeqPanicHook seq_panic_set_hook(SeqPanicHook hook);

#endif /* SEQ_CORE_PANIC_H_ */
