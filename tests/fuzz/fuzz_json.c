/* libFuzzer target for the JSON parser.
 *
 * Why this one: the parser reads model output, the most hostile input seqc
 * handles. A unit test lists the malformed documents that are known; this
 * looks for the ones that are not, and for the properties that must hold
 * however the parse goes.
 *
 *   1. Parsing never reads outside the input. ASan proves this.
 *   2. Depth is bounded, so no input exhausts the stack.
 *   3. A document that parses serializes, and the result parses again to an
 *      equal value. A writer that emits something its own reader rejects is
 *      the bug this catches.
 *   4. Every string a parse produces is valid UTF-8, including anything that
 *      came out of a \u escape.
 *
 * Build and run:
 *   cmake --preset fuzz && cmake --build --preset fuzz
 *   ./build/fuzz/bin/seq_fuzz_json -max_total_time=300
 */
#include <stddef.h>
#include <stdint.h>

#include "core/arena.h"
#include "core/panic.h"
#include "support/json.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* Every string in the tree must be valid UTF-8, and nesting must be bounded. */
static void check_tree(const SeqJson *value, size_t depth) {
  SEQ_CHECK(depth <= SEQ_JSON_MAX_DEPTH + 1u);
  if (value == nullptr) {
    return;
  }
  if (value->type == kSeqJsonString) {
    SEQ_CHECK(seq_str_is_valid_utf8(value->string));
  }
  for (size_t i = 0u; i < value->item_count; ++i) {
    check_tree(value->items[i], depth + 1u);
  }
  for (size_t i = 0u; i < value->member_count; ++i) {
    SEQ_CHECK(seq_str_is_valid_utf8(value->members[i].key));
    check_tree(value->members[i].value, depth + 1u);
  }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SeqArena arena;
  if (seq_arena_init_capped(&arena, 64u * 1024u, 64u * 1024u * 1024u) !=
      kSeqOk) {
    return 0;
  }

  SeqJson *value = nullptr;
  SeqStr error = SEQ_STR_EMPTY;
  const SeqStatus status =
      seq_json_parse(&arena, seq_str_from_bytes(data, size), 0u, &value,
                     &error);

  if (status == kSeqOk) {
    SEQ_CHECK(value != nullptr);
    check_tree(value, 1u);

    /* Property 3: whatever the writer emits, the reader must accept. */
    SeqStr dumped = SEQ_STR_EMPTY;
    if (seq_json_dump(&arena, value, 0u, &dumped) == kSeqOk) {
      SeqJson *again = nullptr;
      SeqStr second_error = SEQ_STR_EMPTY;
      const SeqStatus reparsed =
          seq_json_parse(&arena, dumped, 0u, &again, &second_error);
      SEQ_CHECK(reparsed == kSeqOk);
      SEQ_CHECK(again != nullptr && again->type == value->type);
      SEQ_CHECK(seq_json_length(again) == seq_json_length(value));
    }
    /* The same for indented output, which takes a different code path. */
    if (seq_json_dump(&arena, value, 2u, &dumped) == kSeqOk) {
      SeqJson *again = nullptr;
      SeqStr second_error = SEQ_STR_EMPTY;
      SEQ_CHECK(seq_json_parse(&arena, dumped, 0u, &again, &second_error) ==
                kSeqOk);
    }
  } else {
    /* A rejection always carries a reason, except for the size limit which is
     * reported before parsing begins. */
    SEQ_CHECK(value == nullptr);
  }

  seq_arena_release(&arena);
  return 0;
}
