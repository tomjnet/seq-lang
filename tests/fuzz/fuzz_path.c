/* libFuzzer target for path validation and normalization.
 *
 * Why this one: seq_path_check_relative is the gate that stands between a
 * model-chosen output name and the host filesystem. A unit test lists the
 * bypasses that are known; this looks for the ones that are not.
 *
 * The central property is the one an attacker would try to break:
 *
 *   If seq_path_check_relative accepts a path, then the path contains no
 *   "..", no ".", no empty component, no backslash, no control byte, is not
 *   absolute, and is valid UTF-8 -- verified here independently of the
 *   implementation, so the two have to agree.
 *
 * Plus:
 *
 *   - Normalization never produces a ".." component from input that had none.
 *   - A normalized safe path is itself safe, so normalizing cannot be the
 *     step that makes something acceptable.
 *   - Joining onto a base never escapes: the result always starts with the
 *     base.
 *   - Component iteration terminates and never yields an empty component.
 *
 * Build and run:
 *   cmake --preset fuzz && cmake --build --preset fuzz
 *   ./build/fuzz/bin/seq_fuzz_path -max_total_time=300
 */
#include <stddef.h>
#include <stdint.h>

#include "core/arena.h"
#include "core/panic.h"
#include "core/path.h"
#include "core/slice.h"
#include "core/str.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* An independent re-check of what "safe" means, written from the rules rather
 * than from the implementation. If this and seq_path_check_relative ever
 * disagree, one of them is wrong and the fuzzer says so. */
static bool independently_safe(SeqStr path) {
  if (path.len == 0u || path.len > SEQ_PATH_MAX) {
    return false;
  }
  if (path.ptr[0] == '/') {
    return false;
  }
  if (!seq_str_is_valid_utf8(path)) {
    return false;
  }
  for (size_t i = 0u; i < path.len; ++i) {
    const unsigned char byte = path.ptr[i];
    if (byte < 0x20u || byte == 0x7Fu || byte == '\\') {
      return false;
    }
  }
  /* Split on '/' and check each field, including the empty ones a leading or
   * trailing separator produces. */
  size_t start = 0u;
  for (size_t i = 0u; i <= path.len; ++i) {
    if (i == path.len || path.ptr[i] == '/') {
      const SeqStr field = seq_str_slice(path, start, i - start);
      if (field.len == 0u) {
        return false;
      }
      if (seq_str_eq(field, SEQ_STR_LIT(".")) ||
          seq_str_eq(field, SEQ_STR_LIT(".."))) {
        return false;
      }
      start = i + 1u;
    }
  }
  return true;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SeqArena arena;
  if (seq_arena_init_capped(&arena, 16u * 1024u, 8u * 1024u * 1024u) !=
      kSeqOk) {
    return 0;
  }

  const SeqStr input = seq_str_from_bytes(data, size);
  const bool accepted = seq_path_is_safe_relative(input);

  /* The central property. */
  SEQ_CHECK(accepted == independently_safe(input));

  /* Component iteration must terminate and never yield an empty component. */
  size_t components = 0u;
  SeqPathComponents it = seq_path_components(input);
  SeqStr component = SEQ_STR_EMPTY;
  while (seq_path_components_next(&it, &component)) {
    SEQ_CHECK(component.len != 0u);
    SEQ_CHECK(!seq_str_contains(component, SEQ_STR_LIT("/")));
    ++components;
    /* A bound, so a bug that fails to advance shows up as a check failure
     * rather than as a fuzzer timeout. */
    SEQ_CHECK(components <= input.len + 1u);
  }

  SeqStr normalized = SEQ_STR_EMPTY;
  if (seq_path_normalize(&arena, input, &normalized) == kSeqOk) {
    /* The result is never empty: a path that reduces to nothing normalizes to
     * "." so that the output is always a usable path. */
    SEQ_CHECK(normalized.len != 0u);

    /* Normalization must never introduce a "..", and must not leave a "."
     * component except as the whole result, which is that documented case. */
    const bool whole_is_dot = seq_str_eq(normalized, SEQ_STR_LIT("."));
    SeqPathComponents walk = seq_path_components(normalized);
    SeqStr part = SEQ_STR_EMPTY;
    while (seq_path_components_next(&walk, &part)) {
      SEQ_CHECK(!seq_str_eq(part, SEQ_STR_LIT("..")));
      SEQ_CHECK(whole_is_dot || !seq_str_eq(part, SEQ_STR_LIT(".")));
    }
    /* Normalizing a safe path keeps it safe, so normalization can never be
     * the step that makes an unsafe path acceptable. */
    if (accepted) {
      SEQ_CHECK(seq_path_is_safe_relative(normalized));
    }
  }

  /* A join onto a base must stay under the base. */
  SeqStr joined = SEQ_STR_EMPTY;
  const SeqStr base = SEQ_STR_LIT("output");
  if (seq_path_join(&arena, base, input, &joined) == kSeqOk) {
    SEQ_CHECK(accepted);
    SEQ_CHECK(seq_str_starts_with(joined, SEQ_STR_LIT("output/")));
    SEQ_CHECK(!seq_str_contains(joined, SEQ_STR_LIT("/../")));
  } else {
    /* The only reason a join of an accepted path may fail is the length cap. */
    SEQ_CHECK(!accepted || base.len + 1u + input.len > SEQ_PATH_MAX);
  }

  /* The textual helpers must not read outside the slice; ASan checks that. */
  (void)seq_path_parent(input);
  (void)seq_path_basename(input);
  (void)seq_path_extension(input);

  seq_arena_release(&arena);
  return 0;
}
