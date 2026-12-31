/* libFuzzer target for the whole front end: normalize, lex, parse, validate.
 *
 * Why this one: `.seq` source is trusted input in the threat model, which is
 * exactly the argument people use to skip fuzzing it. The reason to fuzz it
 * anyway is that a parser reading past the end of a buffer is a defect whatever
 * wrote the file, and the front end is where most of the hand-written scanning
 * in seqc lives.
 *
 * The four phases are driven together rather than separately because the
 * parser drives the lexer and the validator reads the parser's tree, so a
 * separate target for each would mostly re-test the one before it over inputs
 * that never reach it.
 *
 * Properties, for every input:
 *
 *   1. Nothing reads outside the input. ASan proves this.
 *   2. The call returns kSeqOk or an allocation failure, and never anything
 *      else: a malformed source is a diagnostic, not an error status. This is
 *      the property that catches a new failure path being wired to the wrong
 *      channel.
 *   3. Invalid implies at least one diagnostic, and valid implies none. An
 *      input rejected with nothing to say is unactionable for a user, and one
 *      accepted while carrying an error means a diagnostic did not stop it.
 *   4. Every diagnostic has a code, a message, and a line at or after 1. A
 *      location of line 0 would point at nothing.
 *   5. A valid workflow has a name, a model repository, and at least one step,
 *      because every later phase reads all three without checking again.
 *   6. Normalization is idempotent: normalizing normalized text changes
 *      nothing. The cache key is computed over normalized text, so a second
 *      pass that differed would move the key.
 *
 * Build and run:
 *   cmake --preset fuzz && cmake --build --preset fuzz
 *   ./build/fuzz/bin/seq_fuzz_source -max_total_time=300
 */
#include <stddef.h>
#include <stdint.h>

#include "core/arena.h"
#include "core/panic.h"
#include "core/str.h"
#include "lexer/lexer.h"
#include "support/diagnostics.h"
#include "validation/validator.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SeqArena arena;
  if (seq_arena_init_capped(&arena, 64u * 1024u, 64u * 1024u * 1024u) !=
      kSeqOk) {
    return 0;
  }

  const SeqStr raw = seq_str_from_bytes(data, size);

  SeqDiagnostics diagnostics;
  if (seq_diagnostics_init(&diagnostics, &arena) != kSeqOk) {
    seq_arena_release(&arena);
    return 0;
  }

  SeqSourceText source = {0};
  SeqWorkflow workflow = {0};
  bool valid = false;
  const SeqStatus status =
      seq_check_source_text(&arena, raw, SEQ_STR_LIT("fuzz.seq"), &source,
                            &diagnostics, &workflow, &valid);

  /* Property 2. kSeqErrOutOfMemory is the one status a capped arena can
   * produce here, and it says nothing about the input. */
  SEQ_CHECK(status == kSeqOk || status == kSeqErrOutOfMemory);

  if (status == kSeqOk) {
    /* Property 3. */
    SEQ_CHECK(valid == !seq_diagnostics_has_errors(&diagnostics));

    /* Property 4. */
    for (size_t i = 0u; i < diagnostics.items.len; ++i) {
      const SeqDiagnostic *const item = SEQ_VEC_AT(&diagnostics.items, i);
      SEQ_CHECK(!seq_str_is_empty(item->code));
      SEQ_CHECK(!seq_str_is_empty(item->message));
      SEQ_CHECK(item->location.line >= 1u);
    }

    if (valid) {
      /* Property 5. */
      SEQ_CHECK(!seq_str_is_empty(workflow.name));
      SEQ_CHECK(!seq_str_is_empty(workflow.model.url));
      SEQ_CHECK(workflow.steps.len >= 1u);
      /* Normalized text is what the rest of the pipeline sees, so it must be
       * valid UTF-8 by the time anything accepts it. */
      SEQ_CHECK(seq_str_is_valid_utf8(source.text));
    }

    /* Property 6. A second pass gets its own diagnostics: the first pass's
     * findings are about the original bytes, and mixing them would make the
     * comparison meaningless. */
    SeqDiagnostics second;
    SeqSourceText again = {0};
    if (seq_diagnostics_init(&second, &arena) == kSeqOk &&
        seq_normalize_source(&arena, source.text, SEQ_STR_LIT("fuzz.seq"),
                             &again, &second) == kSeqOk) {
      SEQ_CHECK(seq_str_eq(again.text, source.text));
    }
  }

  seq_arena_release(&arena);
  return 0;
}
