#define _POSIX_C_SOURCE 200809L

#include "support/util.h"

#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"

SEQ_VEC_CHECK_LAYOUT(SeqStrVec);

SeqStatus seq_str_join(SeqArena *arena, const SeqStrVec *parts,
                       SeqStr separator, SeqStr *out) {
  SEQ_REQUIRE(parts != nullptr);
  SEQ_REQUIRE(out != nullptr);

  if (parts->len == 0u) {
    *out = SEQ_STR_EMPTY;
    return kSeqOk;
  }

  /* Size the buffer up front so the append loop never reallocates. */
  size_t total = 0u;
  for (size_t i = 0u; i < parts->len; ++i) {
    SEQ_TRY(seq_checked_add(total, parts->items[i].len, &total));
  }
  size_t separators;
  SEQ_TRY(seq_checked_mul(parts->len - 1u, separator.len, &separators));
  SEQ_TRY(seq_checked_add(total, separators, &total));

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, total + 1u));
  for (size_t i = 0u; i < parts->len; ++i) {
    if (i != 0u) {
      SEQ_TRY(seq_strbuf_append(&buf, separator));
    }
    SEQ_TRY(seq_strbuf_append(&buf, parts->items[i]));
  }
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

SeqStatus seq_str_ascii_upper(SeqArena *arena, SeqStr s, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  void *buffer;
  SEQ_TRY(seq_arena_alloc(arena, s.len == 0u ? 1u : s.len, &buffer));
  unsigned char *const bytes = buffer;
  for (size_t i = 0u; i < s.len; ++i) {
    const unsigned char byte = s.ptr[i];
    bytes[i] =
        (byte >= 'a' && byte <= 'z') ? (unsigned char)(byte - 'a' + 'A') : byte;
  }
  *out = (SeqStr){.ptr = bytes, .len = s.len};
  return kSeqOk;
}

SeqStatus seq_str_split_lines(SeqArena *arena, SeqStr s, SeqStrVec *out) {
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_vec_init(out, arena, 0u));
  if (s.len == 0u) {
    return kSeqOk;
  }

  /* A trailing newline terminates the last line rather than starting an empty
   * one, so a file ending in "\n" has the line count a reader expects. */
  SeqStr text = s;
  if (text.ptr[text.len - 1u] == '\n') {
    text = seq_str_take(text, text.len - 1u);
  }

  SeqStrSplit it = seq_str_split(text, SEQ_STR_LIT("\n"));
  SeqStr line;
  while (seq_str_split_next(&it, &line)) {
    SeqStr *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
    *slot = line;
  }
  return kSeqOk;
}

SeqStatus seq_executable_path(SeqArena *arena, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  *out = SEQ_STR_EMPTY;

  /* readlink does not terminate, and reports truncation only by filling the
   * buffer, so one byte of headroom distinguishes "fit" from "truncated". */
  char buffer[SEQ_PATH_MAX + 1u];
  const ssize_t length = readlink("/proc/self/exe", buffer, sizeof(buffer));
  if (length < 0 || (size_t)length >= sizeof(buffer)) {
    /* Not an error the caller must handle: an empty path means "fall back to
     * SEQC_HOME", which is what the C++ version did too. */
    return kSeqOk;
  }
  return seq_str_dup(arena, seq_str_from_bytes(buffer, (size_t)length), out);
}

size_t seq_timestamp_utc(char *out, size_t out_size) {
  SEQ_CHECK(out != nullptr && out_size >= 21u);

  const time_t now = time(nullptr);
  struct tm parts;
  if (gmtime_r(&now, &parts) == nullptr) {
    out[0] = '\0';
    return 0u;
  }
  /* strftime rather than snprintf: it handles the field widths and is the
   * documented way to get this format. Always UTC, because run identifiers
   * have to sort by start time. */
  const size_t written = strftime(out, out_size, "%Y-%m-%dT%H:%M:%SZ", &parts);
  if (written == 0u) {
    out[0] = '\0';
  }
  return written;
}

SeqStatus seq_path_relative_to(SeqArena *arena, SeqStr path, SeqStr base,
                               SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  if (base.len == 0u) {
    return seq_str_dup(arena, path, out);
  }

  /* Trim a trailing separator on base so "out/" and "out" behave alike. */
  SeqStr root = base;
  while (root.len > 1u && root.ptr[root.len - 1u] == '/') {
    root = seq_str_take(root, root.len - 1u);
  }

  if (!seq_str_starts_with(path, root)) {
    return seq_str_dup(arena, path, out);
  }
  SeqStr rest = seq_str_from(path, root.len);
  /* The remainder has to begin at a component boundary. Without this check
   * "output2/x" would be reported as relative to "output", yielding "2/x". */
  if (rest.len != 0u && rest.ptr[0] != '/') {
    return seq_str_dup(arena, path, out);
  }
  while (rest.len != 0u && rest.ptr[0] == '/') {
    rest = seq_str_from(rest, 1u);
  }
  if (rest.len == 0u) {
    return seq_str_dup(arena, path, out);
  }
  return seq_str_dup(arena, rest, out);
}
