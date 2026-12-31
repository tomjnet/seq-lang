/* The error channel for seqc's own C.
 *
 * Every fallible function returns SeqStatus and delivers its result through an
 * out-parameter. Nothing returns a sentinel int, nothing uses errno as the
 * channel across a module boundary, and nothing uses setjmp/longjmp.
 * Google_C_Style_Guide section 8.
 *
 * SeqStatus answers "what kind of failure". When the caller needs to tell the
 * user *which* input failed, pair it with a SeqError, which carries a message
 * and, for anything that came from a source file, a location. A status alone
 * is enough inside a module; a status plus an error is what reaches the CLI.
 *
 * Three channels, and they do not overlap. See docs/memory-model.md:
 *
 *   SeqStatus   bad input, I/O failure, a limit reached: anything a correct
 *               program can meet at run time
 *   SEQ_ASSERT  a violated invariant in seqc's own logic, debug builds
 *   SEQ_CHECK   a violated invariant that must still be caught in release
 */
#ifndef SEQ_CORE_RESULT_H_
#define SEQ_CORE_RESULT_H_

#include "core/compat.h"

/* Kept deliberately small. A new value has to earn its place: the point is
 * that a caller can switch over all of them without a default case, which is
 * what -Wswitch-enum enforces. */
typedef enum SeqStatus {
  kSeqOk = 0,
  /* A caller passed something this function's contract forbids. This is a bug
   * in seqc, not bad user input; prefer SEQ_ASSERT where the caller is
   * internal and the condition is cheap to state. */
  kSeqErrInvalidArgument,
  /* The arena could not satisfy a request, or its total cap was reached. */
  kSeqErrOutOfMemory,
  /* A syscall failed. The caller reads errno immediately, before any other
   * library call, and copies what it needs into a SeqError. */
  kSeqErrIo,
  /* Input was well-formed enough to read but not to accept: invalid UTF-8, a
   * malformed number, a JSON document that does not match its schema. */
  kSeqErrMalformed,
  /* A declared limit was reached: source bytes, step count, nesting depth,
   * response size. Distinct from OutOfMemory because it is a policy decision
   * with a setting behind it, not an allocation failure. */
  kSeqErrLimit,
  kSeqErrNotFound,
  /* The operation is refused by policy rather than by the kernel: a path that
   * escapes its root, an output that would overwrite a file seqc did not
   * create. Kernel refusals arrive as kSeqErrIo with EACCES or EPERM. */
  kSeqErrDenied,
} SeqStatus;

/* A human-readable name, for diagnostics and test failure output. Never shown
 * to the user on its own: a status names the category, a SeqError explains the
 * case. */
const char *seq_status_name(SeqStatus status);

static inline bool seq_ok(SeqStatus status) { return status == kSeqOk; }

/* --- Propagation ---------------------------------------------------------- */

/* The equivalent of Rust's `?` and Blood's `f()?`: evaluate a call, and return
 * its status unchanged if it failed.
 *
 *   SeqStatus seq_plan_load(SeqArena *arena, SeqStr json, SeqPlan *out) {
 *     SeqJsonValue root;
 *     SEQ_TRY(seq_json_parse(arena, json, &root));
 *     SEQ_TRY(seq_plan_from_json(arena, &root, out));
 *     return kSeqOk;
 *   }
 *
 * The expression is evaluated exactly once. Do not use this where a failure
 * needs cleanup; use `goto cleanup` there, per Google_C_Style_Guide 7.5.
 * Inside an arena the usual case needs no cleanup at all, which is most of
 * why the arena model is worth having. */
#define SEQ_TRY(expr)                            \
  do {                                           \
    const SeqStatus seq_try_status_ = (expr);    \
    if (SEQ_UNLIKELY(seq_try_status_ != kSeqOk)) \
      return seq_try_status_;                    \
  } while (0)

/* As SEQ_TRY, but jumps to a label instead of returning, for the functions
 * that do hold a resource. The status lands in `dest`, which must be a
 * SeqStatus lvalue in scope. */
#define SEQ_TRY_GOTO(expr, dest, label)   \
  do {                                    \
    (dest) = (expr);                      \
    if (SEQ_UNLIKELY((dest) != kSeqOk)) { \
      goto label;                         \
    }                                     \
  } while (0)

/* Reject a caller's argument. Reads better than a bare return at the top of a
 * function and keeps the shape of the guard consistent. */
#define SEQ_REQUIRE(cond)                     \
  do {                                        \
    if (SEQ_UNLIKELY(!(cond))) {              \
      return kSeqErrInvalidArgument;          \
    }                                         \
  } while (0)

#endif /* SEQ_CORE_RESULT_H_ */
