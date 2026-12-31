#include "core/vec.h"

#include <string.h>

/* The shared growth logic lives here rather than in the macros so that it is
 * compiled once and can be read, reviewed and stepped through like ordinary
 * code. The macros in vec.h only supply the element type. */

SeqStatus seq_vec_init_impl(SeqVecHeader *vec, SeqArena *arena,
                            size_t element_size, size_t initial_capacity) {
  SEQ_REQUIRE(vec != nullptr);
  SEQ_REQUIRE(arena != nullptr);
  /* A zero element size would make every bounds check vacuous and every
   * offset zero. */
  SEQ_REQUIRE(element_size != 0u);

  vec->arena = arena;
  vec->items = nullptr;
  vec->len = 0u;
  vec->capacity = 0u;
  vec->element_size = element_size;

  if (initial_capacity != 0u) {
    SEQ_TRY(seq_vec_reserve_impl(vec, initial_capacity));
  }
  return kSeqOk;
}

SeqStatus seq_vec_reserve_impl(SeqVecHeader *vec, size_t additional) {
  SEQ_REQUIRE(vec != nullptr && vec->arena != nullptr);
  SEQ_ASSERT(vec->element_size != 0u);

  size_t needed;
  SEQ_TRY(seq_checked_add(vec->len, additional, &needed));
  if (needed <= vec->capacity) {
    return kSeqOk;
  }

  const size_t capacity = seq_grow_capacity(vec->capacity, needed);
  void *fresh;
  SEQ_TRY(seq_arena_alloc_array(vec->arena, capacity, vec->element_size,
                                &fresh));
  if (vec->len != 0u) {
    size_t used_bytes;
    SEQ_TRY(seq_checked_array_size(vec->len, vec->element_size, &used_bytes));
    memcpy(fresh, vec->items, used_bytes);
  }
  vec->items = fresh;
  vec->capacity = capacity;
  return kSeqOk;
}

SeqStatus seq_vec_push_slot_impl(SeqVecHeader *vec, void **out_slot) {
  SEQ_REQUIRE(out_slot != nullptr);

  SEQ_TRY(seq_vec_reserve_impl(vec, 1u));
  SEQ_CHECK(vec->len < vec->capacity);

  size_t offset;
  SEQ_TRY(seq_checked_array_size(vec->len, vec->element_size, &offset));
  unsigned char *const slot = (unsigned char *)vec->items + offset;
  /* Zero the slot so a caller that fills only some fields still has defined
   * contents in the rest, matching the arena's guarantee. */
  memset(slot, 0, vec->element_size);

  vec->len += 1u;
  *out_slot = slot;
  return kSeqOk;
}
