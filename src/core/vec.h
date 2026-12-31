/* Typed growable arrays over an arena. The replacement for std::vector.
 *
 * C has no generics, so this is macros. The alternative, a void* plus an
 * element size, loses the element type and makes every access a cast, which
 * is exactly the kind of blind pointer arithmetic the memory model forbids.
 * Macros keep the type and let -Wconversion still do its job.
 *
 * Declare a vector type once per element type, in the header that owns that
 * type:
 *
 *   SEQ_VEC_DECLARE(SeqStepVec, SeqStep);     // in the .h
 *
 * Then:
 *
 *   SeqStepVec steps;
 *   SEQ_TRY(seq_vec_init(&steps, &arena, 0));
 *   SEQ_TRY(SEQ_VEC_PUSH(&steps, step));
 *   for (size_t i = 0; i < steps.len; ++i) {
 *     const SeqStep *s = SEQ_VEC_AT(&steps, i);   // traps out of range
 *   }
 *
 * Growth copies into a fresh, larger arena block, as SeqStrBuf does and for
 * the same reason: a bump allocator cannot resize in place. Give a capacity
 * up front for anything that grows in a loop.
 */
#ifndef SEQ_CORE_VEC_H_
#define SEQ_CORE_VEC_H_

#include <string.h>

#include "core/arena.h"
#include "core/checked.h"
#include "core/compat.h"
#include "core/panic.h"
#include "core/result.h"

/* Every vector type has the same layout prefix, which lets the growth logic
 * live in one non-macro function instead of being expanded per type. */
#define SEQ_VEC_DECLARE(VecName, ElementType) \
  typedef struct VecName {                    \
    SeqArena *arena;                          \
    ElementType *items;                       \
    size_t len;                               \
    size_t capacity;                          \
    size_t element_size;                      \
  } VecName

/* The type-erased view the shared helpers operate on. Layout must match the
 * prefix above; the static assertions in vec.c check that for the one
 * instantiation it can see, and SEQ_VEC_CHECK_LAYOUT below checks any other. */
typedef struct SeqVecHeader {
  SeqArena *arena;
  void *items;
  size_t len;
  size_t capacity;
  size_t element_size;
} SeqVecHeader;

#define SEQ_VEC_CHECK_LAYOUT(VecName)                                      \
  SEQ_STATIC_ASSERT(sizeof(VecName) == sizeof(SeqVecHeader),               \
                    #VecName " layout does not match SeqVecHeader");       \
  SEQ_STATIC_ASSERT(offsetof(VecName, len) == offsetof(SeqVecHeader, len), \
                    #VecName " len offset does not match SeqVecHeader")

SEQ_NODISCARD SeqStatus seq_vec_init_impl(SEQ_MUT SeqVecHeader *vec,
                                          SEQ_MUT SeqArena *arena,
                                          size_t element_size,
                                          size_t initial_capacity);

/* Ensures room for `additional` more elements. */
SEQ_NODISCARD SeqStatus seq_vec_reserve_impl(SEQ_MUT SeqVecHeader *vec,
                                             size_t additional);

/* Reserves one slot and returns a pointer to it, zeroed. The caller writes
 * through it. Keeping the write at the call site is what preserves the element
 * type: a memcpy-based push would take a void* and lose it. */
SEQ_NODISCARD SeqStatus seq_vec_push_slot_impl(SEQ_MUT SeqVecHeader *vec,
                                               void **out_slot);

#define seq_vec_init(vec_ptr, arena_ptr, capacity)                  \
  seq_vec_init_impl((SeqVecHeader *)(vec_ptr), (arena_ptr),         \
                    sizeof(*(vec_ptr)->items), (capacity))

#define seq_vec_reserve(vec_ptr, additional) \
  seq_vec_reserve_impl((SeqVecHeader *)(vec_ptr), (additional))

/* Appends an element in two steps: reserve a slot, then write through the
 * typed pointer.
 *
 *   SeqStep *slot;
 *   SEQ_TRY(SEQ_VEC_PUSH(&steps, &slot));
 *   *slot = step;
 *
 * A one-line `push(vec, value)` would need a GCC statement expression, which
 * Google_C_Style_Guide section 2 bans outside a portability header. The two
 * steps also make the failure point explicit: the allocation can fail, the
 * assignment cannot. The slot is zeroed, so a partially filled struct has
 * defined contents. */
#define SEQ_VEC_PUSH(vec_ptr, out_slot_ptr)                     \
  seq_vec_push_slot_impl((SeqVecHeader *)(vec_ptr),             \
                         (void **)(out_slot_ptr))

/* Traps if out of range. For indices the code itself guarantees. */
#define SEQ_VEC_AT(vec_ptr, index) \
  (&(vec_ptr)->items[SEQ_BOUNDS_CHECK((index), (vec_ptr)->len)])

/* Returns nullptr instead of trapping. For indices derived from data. */
#define SEQ_VEC_TRY_AT(vec_ptr, index) \
  ((index) < (vec_ptr)->len ? &(vec_ptr)->items[(index)] : nullptr)

/* On an empty vector len - 1 wraps to SIZE_MAX, which the bounds check then
 * traps on, so the empty case needs no separate guard. */
#define SEQ_VEC_LAST(vec_ptr) \
  (&(vec_ptr)->items[SEQ_BOUNDS_CHECK((vec_ptr)->len - 1u, (vec_ptr)->len)])

#define SEQ_VEC_IS_EMPTY(vec_ptr) ((vec_ptr)->len == 0u)

/* Drops the last element. Traps when empty: popping an empty vector is a bug
 * in the caller, not a condition to report. */
#define SEQ_VEC_POP(vec_ptr)                                        \
  do {                                                              \
    SEQ_CHECK_MSG((vec_ptr)->len != 0u, "pop of an empty vector");  \
    (vec_ptr)->len -= 1u;                                           \
  } while (0)

/* Keeps the capacity, so a cleared vector can be refilled without allocating.
 * Does not zero the retained memory; push_slot does that per slot. */
#define SEQ_VEC_CLEAR(vec_ptr) ((vec_ptr)->len = 0u)

#endif /* SEQ_CORE_VEC_H_ */
