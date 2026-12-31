/* Region allocator. The only place in seqc that owns heap memory.
 *
 * Rust calls this a bump allocator; Blood spells it
 * `provide { std.mem.Arena } { ... }`. The idea is the same: a phase takes an
 * arena, allocates freely, and the whole arena is released at the end of the
 * phase. There is no per-object lifetime to get wrong, so there is no double
 * free, no leak that survives the phase, and no cleanup path to forget on an
 * error return.
 *
 * That last point is why this is worth the trouble. A literal C port of the
 * C++ compiler would have replaced 674 std::string and 119 std::vector uses
 * with malloc/free pairs, each needing a cleanup path on every error return,
 * and nothing would have checked any of it.
 *
 *   SeqArena arena;
 *   SEQ_TRY(seq_arena_init(&arena, 0));
 *   ... allocate freely, return early on error ...
 *   seq_arena_release(&arena);        // one call, frees everything
 *
 * What it costs: memory is held until the phase ends, and a value that must
 * outlive the arena has to be copied into a longer-lived one. Both are fine
 * for a compiler that runs once per build.
 *
 * Lifetime discipline, which the compiler cannot check for you:
 *
 *   - A pointer from an arena is valid until seq_arena_release or
 *     seq_arena_reset on that arena. Not after.
 *   - Never store an arena pointer in something that outlives the arena.
 *   - seq_arena_reset invalidates every pointer handed out since init. The
 *     build pipeline uses it between repair attempts, which is exactly the
 *     case where a rejected attempt should leave nothing behind.
 */
#ifndef SEQ_CORE_ARENA_H_
#define SEQ_CORE_ARENA_H_

#include "core/compat.h"
#include "core/result.h"

/* Default size of the first chunk. Chosen so that parsing a typical .seq file
 * and its plan needs exactly one chunk. */
#define SEQ_ARENA_DEFAULT_CHUNK (64u * 1024u)

/* Upper bound on everything one arena may hold, so that a hostile input
 * cannot exhaust the machine. seqc's own limits (source bytes, response size,
 * input totals) are all far below this; reaching it means a bug or an attack,
 * and either way kSeqErrOutOfMemory is the right answer rather than the OOM
 * killer. OWASP Denial of Service cheat sheet. */
#define SEQ_ARENA_DEFAULT_CAP (512u * 1024u * 1024u)

typedef struct SeqArenaChunk SeqArenaChunk;

typedef struct SeqArenaStats {
  /* Bytes handed out, not counting alignment padding or chunk headers. */
  size_t bytes_requested;
  /* Bytes obtained from the C allocator. */
  size_t bytes_reserved;
  size_t chunk_count;
  size_t allocation_count;
  /* High-water mark of bytes_reserved across resets, for sizing decisions. */
  size_t peak_reserved;
} SeqArenaStats;

typedef struct SeqArena {
  SeqArenaChunk *head;
  /* Kept across a reset so the common case needs no new allocation. */
  SeqArenaChunk *first;
  size_t chunk_size;
  size_t cap_bytes;
  SeqArenaStats stats;
} SeqArena;

/* chunk_size of 0 means SEQ_ARENA_DEFAULT_CHUNK. No memory is obtained here;
 * the first chunk is allocated on first use, so an arena that is never used
 * costs nothing. */
SEQ_NODISCARD SeqStatus seq_arena_init(SEQ_MUT SeqArena *arena,
                                       size_t chunk_size);

/* As seq_arena_init, with an explicit total cap. A cap of 0 means
 * SEQ_ARENA_DEFAULT_CAP. Used by the parsers, which get a cap derived from the
 * declared input limits rather than the default. */
SEQ_NODISCARD SeqStatus seq_arena_init_capped(SEQ_MUT SeqArena *arena,
                                              size_t chunk_size,
                                              size_t cap_bytes);

/* Releases every chunk. Safe on a zeroed or already-released arena, and safe
 * to call twice, so it can sit on a cleanup path unconditionally. */
void seq_arena_release(SEQ_MUT SeqArena *arena);

/* Keeps the first chunk and releases the rest, so the next phase starts warm.
 * Invalidates every pointer the arena has handed out. */
void seq_arena_reset(SEQ_MUT SeqArena *arena);

/* Zero-initialized, aligned to alignof(max_align_t). A size of 0 yields a
 * unique non-null pointer, so that a zero-length allocation still compares
 * unequal to nullptr and `== nullptr` keeps meaning "failed". */
SEQ_NODISCARD SeqStatus seq_arena_alloc(SEQ_MUT SeqArena *arena, size_t size,
                                        void **out);

/* count * element_size with the multiply checked. Prefer this to computing
 * the product at the call site; an unchecked product here is the classic heap
 * overflow. */
SEQ_NODISCARD SeqStatus seq_arena_alloc_array(SEQ_MUT SeqArena *arena,
                                              size_t count,
                                              size_t element_size, void **out);

/* Typed convenience. Yields a T* in `out_ptr`, zeroed. */
#define SEQ_ARENA_NEW(arena, T, out_ptr) \
  seq_arena_alloc((arena), sizeof(T), (void **)(out_ptr))

#define SEQ_ARENA_NEW_ARRAY(arena, T, count, out_ptr) \
  seq_arena_alloc_array((arena), (count), sizeof(T), (void **)(out_ptr))

/* Copies `size` bytes into the arena. `source` may be nullptr only when
 * `size` is 0. */
SEQ_NODISCARD SeqStatus seq_arena_dup(SEQ_MUT SeqArena *arena,
                                      SEQ_BORROWED const void *source,
                                      size_t size, void **out);

static inline SeqArenaStats seq_arena_stats(SEQ_BORROWED const SeqArena *a) {
  return a->stats;
}

#endif /* SEQ_CORE_ARENA_H_ */
