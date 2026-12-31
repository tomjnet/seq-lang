/* Arithmetic that cannot silently wrap.
 *
 * An unchecked `count * sizeof(T)` handed to an allocator is the classic C
 * heap overflow, and it is the single easiest mistake to make while porting
 * code that used std::vector. Every size computation in seqc that could
 * overflow goes through this header.
 *
 * These wrap the builtins selected in compat.h. <stdckdint.h> is not used:
 * Clang 18 has it, GCC 13.3 does not.
 *
 * Two shapes, deliberately:
 *
 *   seq_checked_*   returns a SeqStatus, for sizes derived from input. Almost
 *                   everything in seqc is in this category, because .seq
 *                   source, JSON from the model, and input/ are all
 *                   attacker-controlled.
 *
 *   SEQ_SATURATE_*  clamps instead of failing, for display and progress
 *                   figures where a wrong-but-bounded number is harmless and
 *                   an error path is noise.
 */
#ifndef SEQ_CORE_CHECKED_H_
#define SEQ_CORE_CHECKED_H_

#include "core/compat.h"
#include "core/result.h"

/* out must not alias either input. */
SEQ_NODISCARD static inline SeqStatus seq_checked_add(size_t a, size_t b,
                                                      size_t *out) {
  if (SEQ_UNLIKELY(SEQ_ADD_OVERFLOW(a, b, out))) {
    return kSeqErrLimit;
  }
  return kSeqOk;
}

SEQ_NODISCARD static inline SeqStatus seq_checked_sub(size_t a, size_t b,
                                                      size_t *out) {
  if (SEQ_UNLIKELY(SEQ_SUB_OVERFLOW(a, b, out))) {
    return kSeqErrLimit;
  }
  return kSeqOk;
}

SEQ_NODISCARD static inline SeqStatus seq_checked_mul(size_t a, size_t b,
                                                      size_t *out) {
  if (SEQ_UNLIKELY(SEQ_MUL_OVERFLOW(a, b, out))) {
    return kSeqErrLimit;
  }
  return kSeqOk;
}

/* count * element_size, the allocation case. Separate from seq_checked_mul so
 * that call sites read as what they are and so that a zero-size element,
 * which would make a bounds check vacuous, is rejected. */
SEQ_NODISCARD static inline SeqStatus seq_checked_array_size(
    size_t count, size_t element_size, size_t *out) {
  if (SEQ_UNLIKELY(element_size == 0)) {
    return kSeqErrInvalidArgument;
  }
  return seq_checked_mul(count, element_size, out);
}

/* Narrowing a size_t to the int that a C library or syscall wants. The
 * conversion itself would be silent; -Wconversion catches the implicit case,
 * and this catches the explicit one. */
SEQ_NODISCARD static inline SeqStatus seq_checked_to_int(size_t value,
                                                         int *out) {
  if (SEQ_UNLIKELY(value > (size_t)INT_MAX)) {
    return kSeqErrLimit;
  }
  *out = (int)value;
  return kSeqOk;
}

/* A length that must fit a declared limit. Returns kSeqErrLimit rather than
 * OutOfMemory because the caller is enforcing policy, and the distinction is
 * what lets the CLI say "source file exceeds 1 MiB" instead of "out of
 * memory". */
SEQ_NODISCARD static inline SeqStatus seq_check_limit(size_t value,
                                                      size_t limit) {
  return value <= limit ? kSeqOk : kSeqErrLimit;
}

/* Clamping forms, for figures that are reported rather than used as sizes.
 * Never use these to compute an allocation or an index. */
static inline size_t seq_saturating_add(size_t a, size_t b) {
  size_t result;
  return SEQ_ADD_OVERFLOW(a, b, &result) ? SIZE_MAX : result;
}

static inline size_t seq_saturating_mul(size_t a, size_t b) {
  size_t result;
  return SEQ_MUL_OVERFLOW(a, b, &result) ? SIZE_MAX : result;
}

/* Growth for a dynamic buffer: at least `needed`, otherwise 1.5x, which keeps
 * amortized appends cheap without the 2x memory spike. Saturates rather than
 * failing; the caller's allocation then fails cleanly on the real size. */
static inline size_t seq_grow_capacity(size_t current, size_t needed) {
  const size_t half = current / 2u;
  const size_t grown = seq_saturating_add(current, half);
  return grown < needed ? needed : grown;
}

#endif /* SEQ_CORE_CHECKED_H_ */
