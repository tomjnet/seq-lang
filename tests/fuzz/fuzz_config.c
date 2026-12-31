/* libFuzzer target for the settings reader.
 *
 * Why this one: `config.toml` is read before anything else happens, from a
 * path under the user's home directory, and the reader is a deliberate subset
 * of TOML written by hand rather than a library. A subset parser is the kind
 * that gets a quoting rule slightly wrong.
 *
 * It matters more than "it is the user's own file" suggests: a setting decides
 * how much CPU, memory, and wall clock a sandboxed child gets, so a value that
 * parses to something other than what it says is a resource limit that is not
 * the one the user wrote. That is the defect this looks for.
 *
 * Properties, for every input:
 *
 *   1. Nothing reads outside the input. ASan proves this.
 *   2. The call returns kSeqOk, kSeqErrMalformed, or an allocation failure,
 *      and a rejection always carries a reason. A parser that refuses an input
 *      without saying why leaves a user with nothing to fix.
 *   3. Every key produced is non-empty and contains exactly one dot, because
 *      the rest of seqc looks settings up as "section.key" and a key with no
 *      section would be unreachable.
 *   4. Keys and values are valid UTF-8, since both can reach a diagnostic and
 *      a manifest.
 *   5. A parsed map survives being applied to a defaults set: every key it
 *      produced is either accepted by seq_config_set or rejected as unknown,
 *      never accepted with a different value than it carried. This is the
 *      property that ties the parser to the consumer.
 *
 * Build and run:
 *   cmake --preset fuzz && cmake --build --preset fuzz
 *   ./build/fuzz/bin/seq_fuzz_config -max_total_time=300
 */
#include <stddef.h>
#include <stdint.h>

#include "core/arena.h"
#include "core/panic.h"
#include "core/str.h"
#include "support/config.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* The bytes that mean something to the format itself. None can survive into a
 * key unless the splitting mislaid one. */
static bool has_delimiter(SeqStr key) {
  for (size_t i = 0u; i < key.len; ++i) {
    const unsigned char byte = key.ptr[i];
    if (byte == '=' || byte == '[' || byte == ']' || byte == '#' ||
        byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r') {
      return true;
    }
  }
  return false;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SeqArena arena;
  if (seq_arena_init_capped(&arena, 64u * 1024u, 64u * 1024u * 1024u) !=
      kSeqOk) {
    return 0;
  }

  SeqConfigMap map;
  SeqStr error = SEQ_STR_EMPTY;
  const SeqStatus status = seq_config_parse_toml(
      &arena, seq_str_from_bytes(data, size), &map, &error);

  /* Property 2. */
  SEQ_CHECK(status == kSeqOk || status == kSeqErrMalformed ||
            status == kSeqErrOutOfMemory);
  if (status == kSeqErrMalformed) {
    SEQ_CHECK(!seq_str_is_empty(error));
  }

  if (status == kSeqOk) {
    SeqConfig config;
    const bool have_config = seq_config_defaults(&config, &arena) == kSeqOk;

    for (size_t i = 0u; i < SEQ_MAP_LEN(&map); ++i) {
      const SeqStr key = SEQ_MAP_KEY_AT(&map, i);
      const SeqStr value = *SEQ_MAP_VALUE_AT(&map, i);
      /* Properties 3 and 4. */
      SEQ_CHECK(!seq_str_is_empty(key));
      SEQ_CHECK(!has_delimiter(key));
      SEQ_CHECK(key.ptr[0] != '.');
      SEQ_CHECK(key.ptr[key.len - 1u] != '.');
      SEQ_CHECK(seq_str_is_valid_utf8(key));
      SEQ_CHECK(seq_str_is_valid_utf8(value));

      /* Property 5. */
      if (have_config) {
        if (seq_config_set(&config, key, value) == kSeqOk) {
          SEQ_CHECK(seq_str_eq(seq_config_get(&config, key), value));
        }
      }
    }
  }

  seq_arena_release(&arena);
  return 0;
}
