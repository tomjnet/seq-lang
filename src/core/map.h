/* Insertion-ordered map and set with SeqStr keys.
 *
 * The replacement for the std::map and std::set uses in the C++ compiler. A
 * survey of those uses drove this design:
 *
 *   std::map<std::string, std::string>    config values, published record
 *   std::map<std::string, std::size_t>    name to index, name to first line
 *   std::map<std::string, std::uintmax_t> staged file sizes
 *   std::set<std::string>                 seen names, declared outputs
 *
 * so the value type varies while the key is always a string. That is the same
 * shape as vec.h: type-erased storage with the element type supplied by a
 * macro, so the type survives to the call site and -Wconversion still works.
 *
 *   SEQ_MAP_DECLARE(SeqLineMap, size_t);     // in the .h
 *
 *   SeqLineMap lines;
 *   SEQ_TRY(seq_map_init(&lines, &arena, 0));
 *   size_t *slot;
 *   SEQ_TRY(SEQ_MAP_PUT(&lines, name, &slot));
 *   *slot = line_number;
 *
 *   const size_t *found = SEQ_MAP_GET(&lines, name);
 *   if (found != nullptr) { ... }
 *
 * Iteration is in insertion order, always. Two reasons that matters here:
 * manifests and diagnostics must be byte-for-byte reproducible across runs
 * (the build cache key depends on it), and a hash-order iteration would make
 * the output depend on the hash seed.
 *
 * What this is NOT for: a fixed table known at compile time, such as the
 * header allowlists in the C backend. Those are a sorted static array and
 * seq_str_sorted_contains, which needs no construction and no allocation.
 * See the note in str.h and the "Common patterns" guidance in the Google C++
 * guide on static collections.
 */
#ifndef SEQ_CORE_MAP_H_
#define SEQ_CORE_MAP_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"

/* Open addressing with linear probing. Keys are stored as slices into the
 * arena, copied on insert, so a caller may pass a borrowed key and drop it. */
typedef struct SeqMapEntry {
  SeqStr key;
  /* 0 means the bucket is empty. The stored hash is never 0: hash_key folds a
   * zero result to 1, so there is no sentinel collision. */
  uint64_t hash;
  /* Index into the insertion-order array, so iteration does not touch the
   * bucket table at all. */
  size_t order;
} SeqMapEntry;

typedef struct SeqMapHeader {
  SeqArena *arena;
  /* Bucket table, always a power of two, or nullptr before the first insert. */
  SeqMapEntry *buckets;
  size_t bucket_count;
  /* Values in insertion order; `len` of them. */
  void *values;
  SeqStr *keys;
  size_t len;
  size_t capacity;
  size_t value_size;
} SeqMapHeader;

#define SEQ_MAP_DECLARE(MapName, ValueType) \
  typedef struct MapName {                  \
    SeqArena *arena;                        \
    SeqMapEntry *buckets;                   \
    size_t bucket_count;                    \
    ValueType *values;                      \
    SeqStr *keys;                           \
    size_t len;                             \
    size_t capacity;                        \
    size_t value_size;                      \
  } MapName

#define SEQ_MAP_CHECK_LAYOUT(MapName)                                     \
  SEQ_STATIC_ASSERT(sizeof(MapName) == sizeof(SeqMapHeader),              \
                    #MapName " layout does not match SeqMapHeader");      \
  SEQ_STATIC_ASSERT(offsetof(MapName, len) == offsetof(SeqMapHeader, len), \
                    #MapName " len offset does not match SeqMapHeader")

SEQ_NODISCARD SeqStatus seq_map_init_impl(SEQ_MUT SeqMapHeader *map,
                                          SEQ_MUT SeqArena *arena,
                                          size_t value_size,
                                          size_t initial_capacity);

/* Inserts or finds `key`. On return *out_slot points at the value, zeroed if
 * the key is new and left as it was if the key was already present.
 * *out_inserted says which happened, so a caller enforcing uniqueness can
 * tell a duplicate from a first sighting without a separate lookup. */
SEQ_NODISCARD SeqStatus seq_map_put_impl(SEQ_MUT SeqMapHeader *map,
                                         SeqStr key, void **out_slot,
                                         bool *out_inserted);

/* nullptr when absent. */
SEQ_NODISCARD void *seq_map_get_impl(SEQ_BORROWED const SeqMapHeader *map,
                                     SeqStr key);

#define seq_map_init(map_ptr, arena_ptr, capacity)                 \
  seq_map_init_impl((SeqMapHeader *)(map_ptr), (arena_ptr),        \
                    sizeof(*(map_ptr)->values), (capacity))

/* Both forms take the address of a typed pointer, as vec.h does. */
#define SEQ_MAP_PUT(map_ptr, key, out_slot_ptr)                        \
  seq_map_put_impl((SeqMapHeader *)(map_ptr), (key),                   \
                   (void **)(out_slot_ptr), nullptr)

#define SEQ_MAP_PUT_NEW(map_ptr, key, out_slot_ptr, out_inserted_ptr)  \
  seq_map_put_impl((SeqMapHeader *)(map_ptr), (key),                   \
                   (void **)(out_slot_ptr), (out_inserted_ptr))

/* The cast restores the value type that seq_map_get_impl erased, so the
 * result can be dereferenced. Without it every call site would need its own
 * cast, which is exactly the blind casting the memory model exists to avoid. */
#define SEQ_MAP_GET(map_ptr, key)                              \
  ((typeof((map_ptr)->values))seq_map_get_impl(                \
      (const SeqMapHeader *)(map_ptr), (key)))

#define SEQ_MAP_LEN(map_ptr) ((map_ptr)->len)

/* Insertion-order access, for iteration:
 *
 *   for (size_t i = 0; i < SEQ_MAP_LEN(&m); ++i) {
 *     SeqStr k = SEQ_MAP_KEY_AT(&m, i);
 *     const size_t *v = SEQ_MAP_VALUE_AT(&m, i);
 *   }
 */
#define SEQ_MAP_KEY_AT(map_ptr, index) \
  ((map_ptr)->keys[SEQ_BOUNDS_CHECK((index), (map_ptr)->len)])

#define SEQ_MAP_VALUE_AT(map_ptr, index) \
  (&(map_ptr)->values[SEQ_BOUNDS_CHECK((index), (map_ptr)->len)])

static inline bool seq_map_contains_impl(const SeqMapHeader *map, SeqStr key) {
  return seq_map_get_impl(map, key) != nullptr;
}

#define SEQ_MAP_CONTAINS(map_ptr, key) \
  seq_map_contains_impl((const SeqMapHeader *)(map_ptr), (key))

/* --- Set -----------------------------------------------------------------
 *
 * A set is a map whose value carries no information, so it is exactly that: a
 * map with a one-byte value. Keeping one implementation means the ordering
 * and hashing behaviour cannot drift between the two.
 */
SEQ_MAP_DECLARE(SeqStrSet, unsigned char);

static inline SeqStatus seq_set_init(SEQ_MUT SeqStrSet *set,
                                     SEQ_MUT SeqArena *arena,
                                     size_t initial_capacity) {
  return seq_map_init(set, arena, initial_capacity);
}

/* True in *out_added when the key was not already present. */
SEQ_NODISCARD static inline SeqStatus seq_set_add(SEQ_MUT SeqStrSet *set,
                                                  SeqStr key,
                                                  bool *out_added) {
  unsigned char *slot = nullptr;
  return seq_map_put_impl((SeqMapHeader *)set, key, (void **)&slot, out_added);
}

static inline bool seq_set_contains(SEQ_BORROWED const SeqStrSet *set,
                                    SeqStr key) {
  return seq_map_get_impl((const SeqMapHeader *)set, key) != nullptr;
}

#endif /* SEQ_CORE_MAP_H_ */
