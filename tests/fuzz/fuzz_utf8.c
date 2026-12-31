/* libFuzzer target for the UTF-8 decoder.
 *
 * Why this one: seqc validates UTF-8 at three boundaries where the input is
 * attacker-controlled, and a decoder that disagrees with itself between the
 * "is this valid" and "what does it decode to" paths is how a byte gets past
 * a filter. A unit test covers the known attacks; a fuzzer covers the ones
 * nobody thought of.
 *
 * The properties asserted hold for every input, which is what makes them
 * fuzzable:
 *
 *   1. Validation never reads outside the slice. ASan proves this.
 *   2. seq_utf8_sequence_length agrees with seq_utf8_decode at every offset:
 *      either both reject or both return the same length.
 *   3. Walking by sequence length lands exactly on the end of a valid string,
 *      never past it.
 *   4. A valid string's code point count equals the number of steps taken.
 *   5. Every decoded code point is in range and is not a surrogate.
 *
 * Build and run:
 *   cmake --preset fuzz && cmake --build --preset fuzz
 *   ./build/fuzz/bin/seq_fuzz_utf8 -max_total_time=300
 */
#include <stddef.h>
#include <stdint.h>

#include "core/panic.h"
#include "core/slice.h"
#include "core/str.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  const SeqStr input = seq_str_from_bytes(data, size);

  const bool valid = seq_str_is_valid_utf8(input);

  /* Property 2: the two entry points must never disagree. */
  for (size_t offset = 0u; offset < input.len; ++offset) {
    const size_t length = seq_utf8_sequence_length(input, offset);
    const SeqUtf8Decoded decoded = seq_utf8_decode(input, offset);
    SEQ_CHECK(length == decoded.length);

    if (decoded.length != 0u) {
      /* Property 5: a sequence that decoded must yield a legal scalar value.
       * Overlongs, surrogates and anything above U+10FFFF must have been
       * rejected as a length of 0 instead. */
      SEQ_CHECK(decoded.code_point <= 0x10FFFFu);
      SEQ_CHECK(decoded.code_point < 0xD800u || decoded.code_point > 0xDFFFu);
      SEQ_CHECK(offset + decoded.length <= input.len);
    }
  }

  if (valid) {
    /* Properties 3 and 4. */
    size_t offset = 0u;
    size_t steps = 0u;
    while (offset < input.len) {
      const size_t length = seq_utf8_sequence_length(input, offset);
      SEQ_CHECK(length != 0u);
      SEQ_CHECK(length <= input.len - offset);
      offset += length;
      ++steps;
    }
    SEQ_CHECK(offset == input.len);
    SEQ_CHECK(seq_utf8_count(input) == steps);
  }

  /* Exercise the slice searches on arbitrary bytes too: they index and
   * compare, so ASan has something to check. */
  size_t at = 0u;
  (void)seq_str_find_byte(input, 0u, &at);
  (void)seq_str_find(input, SEQ_STR_LIT("/"), &at);
  (void)seq_str_trim(input);
  (void)seq_str_is_printable_ascii(input);

  return 0;
}
