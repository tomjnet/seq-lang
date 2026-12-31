#include "core/arena.h"

#include <stdlib.h>
#include <string.h>

#include "core/checked.h"
#include "core/panic.h"

/* This file and this file alone calls the C allocator. Everything else in
 * src/ allocates from an arena; see docs/memory-model.md and the grep in
 * AGENTS.md that enforces it. */

/* Chunks are linked newest first: head -> ... -> first -> nullptr. The newest
 * chunk is the allocation target, and `first` is the one a reset retains, so
 * both insertion and reset are O(1) in the number of chunks. Linking the other
 * way round would make every grow() walk to the tail. */
struct SeqArenaChunk {
  SeqArenaChunk *next;
  size_t capacity; /* usable bytes in data */
  size_t used;
  /* Over-aligned so that the first byte of data, and therefore every
   * suballocation after rounding, satisfies the strictest fundamental
   * alignment. */
  alignas(max_align_t) unsigned char data[];
};

/* Rounds `value` up to a multiple of `alignment`, which must be a power of
 * two. Fails rather than wrapping: with value near SIZE_MAX the naive
 * expression silently yields a small number, which would then pass a capacity
 * check it should fail. */
SEQ_NODISCARD static SeqStatus round_up(size_t value, size_t alignment,
                                        size_t *out) {
  SEQ_ASSERT(alignment != 0u && (alignment & (alignment - 1u)) == 0u);
  size_t sum;
  SEQ_TRY(seq_checked_add(value, alignment - 1u, &sum));
  *out = sum & ~(alignment - 1u);
  return kSeqOk;
}

SeqStatus seq_arena_init_capped(SeqArena *arena, size_t chunk_size,
                                size_t cap_bytes) {
  SEQ_REQUIRE(arena != nullptr);

  arena->head = nullptr;
  arena->first = nullptr;
  arena->chunk_size = chunk_size == 0u ? SEQ_ARENA_DEFAULT_CHUNK : chunk_size;
  arena->cap_bytes = cap_bytes == 0u ? SEQ_ARENA_DEFAULT_CAP : cap_bytes;
  arena->stats = (SeqArenaStats){0};

  /* A chunk size above the cap can never be satisfied; catch it here rather
   * than at the first allocation. */
  if (arena->chunk_size > arena->cap_bytes) {
    return kSeqErrInvalidArgument;
  }
  return kSeqOk;
}

SeqStatus seq_arena_init(SeqArena *arena, size_t chunk_size) {
  return seq_arena_init_capped(arena, chunk_size, 0u);
}

static void release_chain(SeqArenaChunk *chunk) {
  while (chunk != nullptr) {
    SeqArenaChunk *const next = chunk->next;
    free(chunk);
    chunk = next;
  }
}

void seq_arena_release(SeqArena *arena) {
  if (arena == nullptr) {
    return;
  }
  release_chain(arena->head);
  arena->first = nullptr;
  arena->head = nullptr;
  /* Keep peak_reserved: it is the one figure worth reading after the fact. */
  const size_t peak = arena->stats.peak_reserved;
  arena->stats = (SeqArenaStats){0};
  arena->stats.peak_reserved = peak;
}

void seq_arena_reset(SeqArena *arena) {
  if (arena == nullptr || arena->first == nullptr) {
    return;
  }
  /* Free everything newer than `first`, which sits at the end of the chain. */
  SeqArenaChunk *chunk = arena->head;
  while (chunk != arena->first) {
    SeqArenaChunk *const next = chunk->next;
    free(chunk);
    chunk = next;
  }
  arena->first->used = 0u;
  arena->head = arena->first;

  const size_t peak = arena->stats.peak_reserved;
  arena->stats = (SeqArenaStats){0};
  arena->stats.peak_reserved = peak;
  arena->stats.chunk_count = 1u;
  arena->stats.bytes_reserved = arena->first->capacity;
  /* The retained chunk is zeroed so that a later allocation out of it keeps
   * the zero-initialized guarantee without re-zeroing on every alloc. */
  memset(arena->first->data, 0, arena->first->capacity);
}

/* Obtains a chunk with room for at least `needed` usable bytes. */
SEQ_NODISCARD static SeqStatus grow(SeqArena *arena, size_t needed) {
  size_t capacity = arena->chunk_size;
  if (capacity < needed) {
    capacity = needed;
  }

  size_t total;
  SEQ_TRY(seq_checked_add(capacity, sizeof(SeqArenaChunk), &total));

  size_t reserved_after;
  SEQ_TRY(seq_checked_add(arena->stats.bytes_reserved, capacity,
                          &reserved_after));
  if (reserved_after > arena->cap_bytes) {
    return kSeqErrOutOfMemory;
  }

  /* calloc, not malloc: the zero-initialized guarantee is part of the
   * contract, and calloc can get zeroed pages from the kernel rather than
   * memset them. Google_C_Style_Guide 7.3 requires the result be checked. */
  SeqArenaChunk *const chunk = calloc(1u, total);
  if (chunk == nullptr) {
    return kSeqErrOutOfMemory;
  }
  chunk->capacity = capacity;
  chunk->used = 0u;
  chunk->next = nullptr;

  chunk->next = arena->head;
  arena->head = chunk;
  if (arena->first == nullptr) {
    arena->first = chunk;
  }

  arena->stats.chunk_count += 1u;
  arena->stats.bytes_reserved = reserved_after;
  if (reserved_after > arena->stats.peak_reserved) {
    arena->stats.peak_reserved = reserved_after;
  }
  return kSeqOk;
}

SeqStatus seq_arena_alloc(SeqArena *arena, size_t size, void **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = nullptr;

  /* A zero-size request still yields a distinct non-null pointer, so that
   * `== nullptr` keeps meaning "failed" at every call site. One byte is the
   * cheapest way to guarantee distinctness. */
  size_t request = size == 0u ? 1u : size;
  SEQ_TRY(round_up(request, alignof(max_align_t), &request));

  if (arena->head == nullptr ||
      arena->head->capacity - arena->head->used < request) {
    SEQ_TRY(grow(arena, request));
  }
  SEQ_ASSERT(arena->head != nullptr);
  SEQ_CHECK(arena->head->capacity - arena->head->used >= request);

  unsigned char *const result = arena->head->data + arena->head->used;
  arena->head->used += request;

  arena->stats.bytes_requested += size;
  arena->stats.allocation_count += 1u;
  *out = result;
  return kSeqOk;
}

SeqStatus seq_arena_alloc_array(SeqArena *arena, size_t count,
                                size_t element_size, void **out) {
  size_t bytes;
  SEQ_TRY(seq_checked_array_size(count, element_size, &bytes));
  return seq_arena_alloc(arena, bytes, out);
}

SeqStatus seq_arena_dup(SeqArena *arena, const void *source, size_t size,
                        void **out) {
  SEQ_REQUIRE(source != nullptr || size == 0u);

  void *copy;
  SEQ_TRY(seq_arena_alloc(arena, size, &copy));
  if (size != 0u) {
    memcpy(copy, source, size);
  }
  *out = copy;
  return kSeqOk;
}
