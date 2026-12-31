#include "core/map.h"

#include <string.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"

SEQ_MAP_CHECK_LAYOUT(SeqStrSet);

/* Load factor of 1/2, as a shift. Linear probing degrades sharply past about
 * 0.7, and the tables here are small enough that the memory is irrelevant. */
#define SEQ_MAP_MIN_BUCKETS 16u

/* FNV-1a.
 *
 * Deliberately not seeded. Keys reaching a map can come from untrusted input
 * (JSON member names from the model, config keys), so hash flooding is worth
 * a thought: an attacker who controls keys and knows the hash can force every
 * key into one bucket and turn lookups linear.
 *
 * It is not a practical risk here, for a reason that is a property of the
 * program rather than of the hash: every collection seqc builds is bounded by
 * a declared limit well before it is large enough for quadratic behaviour to
 * matter. At most 64 steps, 16 requests per step, 256 input files, a few tens
 * of config keys, a response capped at 512 KiB. Quadratic on 256 items is
 * 65536 comparisons, which is nothing.
 *
 * A random seed was considered and rejected: it would make bucket order vary
 * between runs, and although iteration here is insertion-ordered and so would
 * not change any output, the absence of a seed is one less thing that could
 * silently make a build non-reproducible. If a future collection becomes
 * unbounded, revisit this rather than assuming it still holds. */
static uint64_t hash_key(SeqStr key) {
  uint64_t hash = 1469598103934665603u; /* FNV offset basis */
  for (size_t i = 0u; i < key.len; ++i) {
    hash ^= (uint64_t)key.ptr[i];
    hash *= 1099511628211u; /* FNV prime */
  }
  /* 0 marks an empty bucket, so it must never be a real hash. */
  return hash == 0u ? 1u : hash;
}

SeqStatus seq_map_init_impl(SeqMapHeader *map, SeqArena *arena,
                            size_t value_size, size_t initial_capacity) {
  SEQ_REQUIRE(map != nullptr);
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(value_size != 0u);

  map->arena = arena;
  map->buckets = nullptr;
  map->bucket_count = 0u;
  map->values = nullptr;
  map->keys = nullptr;
  map->len = 0u;
  map->capacity = 0u;
  map->value_size = value_size;
  (void)initial_capacity; /* Storage is allocated lazily on first insert. */
  return kSeqOk;
}

/* Places an entry in a bucket table that is known to have room. Used both on
 * insert and when rehashing, so the probe sequence is defined in one place. */
static void place(SeqMapEntry *buckets, size_t bucket_count, SeqStr key,
                  uint64_t hash, size_t order) {
  const size_t mask = bucket_count - 1u;
  size_t index = (size_t)hash & mask;
  while (buckets[index].hash != 0u) {
    index = (index + 1u) & mask;
  }
  buckets[index].key = key;
  buckets[index].hash = hash;
  buckets[index].order = order;
}

SEQ_NODISCARD static SeqStatus rehash(SeqMapHeader *map, size_t wanted) {
  size_t bucket_count = SEQ_MAP_MIN_BUCKETS;
  while (bucket_count < wanted * 2u) {
    size_t doubled;
    SEQ_TRY(seq_checked_mul(bucket_count, 2u, &doubled));
    bucket_count = doubled;
  }

  void *memory;
  SEQ_TRY(seq_arena_alloc_array(map->arena, bucket_count, sizeof(SeqMapEntry),
                                &memory));
  SeqMapEntry *const buckets = memory;

  /* Reinsert from the insertion-order arrays rather than from the old bucket
   * table: the order index stays correct by construction. */
  for (size_t i = 0u; i < map->len; ++i) {
    place(buckets, bucket_count, map->keys[i], hash_key(map->keys[i]), i);
  }
  map->buckets = buckets;
  map->bucket_count = bucket_count;
  return kSeqOk;
}

/* Grows the insertion-order arrays. */
SEQ_NODISCARD static SeqStatus grow_storage(SeqMapHeader *map) {
  const size_t capacity = seq_grow_capacity(map->capacity, map->len + 1u);

  void *values;
  SEQ_TRY(seq_arena_alloc_array(map->arena, capacity, map->value_size,
                                &values));
  void *keys;
  SEQ_TRY(seq_arena_alloc_array(map->arena, capacity, sizeof(SeqStr), &keys));

  if (map->len != 0u) {
    size_t value_bytes;
    SEQ_TRY(seq_checked_array_size(map->len, map->value_size, &value_bytes));
    memcpy(values, map->values, value_bytes);
    memcpy(keys, map->keys, map->len * sizeof(SeqStr));
  }
  map->values = values;
  map->keys = keys;
  map->capacity = capacity;
  return kSeqOk;
}

static void *value_at(const SeqMapHeader *map, size_t order) {
  return (unsigned char *)map->values + order * map->value_size;
}

/* Returns the bucket holding `key`, or nullptr. */
static const SeqMapEntry *find(const SeqMapHeader *map, SeqStr key,
                               uint64_t hash) {
  if (map->bucket_count == 0u) {
    return nullptr;
  }
  const size_t mask = map->bucket_count - 1u;
  size_t index = (size_t)hash & mask;
  /* The table is never full, because the load factor is kept at 1/2, so this
   * terminates at an empty bucket. */
  while (map->buckets[index].hash != 0u) {
    if (map->buckets[index].hash == hash &&
        seq_str_eq(map->buckets[index].key, key)) {
      return &map->buckets[index];
    }
    index = (index + 1u) & mask;
  }
  return nullptr;
}

void *seq_map_get_impl(const SeqMapHeader *map, SeqStr key) {
  SEQ_ASSERT(map != nullptr);

  const SeqMapEntry *const entry = find(map, key, hash_key(key));
  return entry == nullptr ? nullptr : value_at(map, entry->order);
}

SeqStatus seq_map_put_impl(SeqMapHeader *map, SeqStr key, void **out_slot,
                           bool *out_inserted) {
  SEQ_REQUIRE(map != nullptr && map->arena != nullptr);
  SEQ_REQUIRE(out_slot != nullptr);
  SEQ_ASSERT(map->value_size != 0u);

  const uint64_t hash = hash_key(key);

  const SeqMapEntry *const existing = find(map, key, hash);
  if (existing != nullptr) {
    if (out_inserted != nullptr) {
      *out_inserted = false;
    }
    *out_slot = value_at(map, existing->order);
    return kSeqOk;
  }

  if (map->len == map->capacity) {
    SEQ_TRY(grow_storage(map));
  }
  /* Keep the load factor at or below 1/2. */
  if (map->bucket_count == 0u || (map->len + 1u) * 2u > map->bucket_count) {
    SEQ_TRY(rehash(map, map->len + 1u));
  }

  /* The key is copied into the arena so the caller may pass a borrowed slice
   * and let it go. Without this a map would silently hold a dangling key
   * whenever the caller's buffer was reused. */
  SeqStr owned;
  SEQ_TRY(seq_str_dup(map->arena, key, &owned));

  const size_t order = map->len;
  map->keys[order] = owned;
  void *const slot = value_at(map, order);
  memset(slot, 0, map->value_size);
  map->len = order + 1u;

  place(map->buckets, map->bucket_count, owned, hash, order);

  if (out_inserted != nullptr) {
    *out_inserted = true;
  }
  *out_slot = slot;
  return kSeqOk;
}
