#include "core/str.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "core/checked.h"
#include "core/panic.h"

/* --- UTF-8 ---------------------------------------------------------------- */

static bool is_continuation(SeqStr s, size_t offset) {
  unsigned char byte;
  return seq_str_try_at(s, offset, &byte) && (byte & 0xC0u) == 0x80u;
}

size_t seq_utf8_sequence_length(SeqStr s, size_t offset) {
  unsigned char lead;
  if (!seq_str_try_at(s, offset, &lead)) {
    return 0u;
  }
  if (lead < 0x80u) {
    return 1u;
  }
  /* 0xC0 and 0xC1 are missing on purpose: they can only encode an overlong
   * form of a character that fits in one byte. */
  if (lead >= 0xC2u && lead <= 0xDFu) {
    return is_continuation(s, offset + 1u) ? 2u : 0u;
  }
  if (lead >= 0xE0u && lead <= 0xEFu) {
    if (!is_continuation(s, offset + 1u) || !is_continuation(s, offset + 2u)) {
      return 0u;
    }
    const unsigned char second = seq_str_at(s, offset + 1u);
    if (lead == 0xE0u && second < 0xA0u) {
      return 0u; /* overlong */
    }
    if (lead == 0xEDu && second >= 0xA0u) {
      return 0u; /* UTF-16 surrogate half */
    }
    return 3u;
  }
  if (lead >= 0xF0u && lead <= 0xF4u) {
    if (!is_continuation(s, offset + 1u) || !is_continuation(s, offset + 2u) ||
        !is_continuation(s, offset + 3u)) {
      return 0u;
    }
    const unsigned char second = seq_str_at(s, offset + 1u);
    if (lead == 0xF0u && second < 0x90u) {
      return 0u; /* overlong */
    }
    if (lead == 0xF4u && second >= 0x90u) {
      return 0u; /* above U+10FFFF */
    }
    return 4u;
  }
  return 0u;
}

bool seq_str_is_valid_utf8(SeqStr s) {
  size_t offset = 0u;
  while (offset < s.len) {
    const size_t length = seq_utf8_sequence_length(s, offset);
    if (length == 0u) {
      return false;
    }
    offset += length;
  }
  return true;
}

size_t seq_utf8_count(SeqStr s) {
  size_t count = 0u;
  size_t offset = 0u;
  while (offset < s.len) {
    const size_t length = seq_utf8_sequence_length(s, offset);
    /* The contract says the input is already valid; a zero here means the
     * caller skipped seq_str_is_valid_utf8, which is a bug in seqc. */
    SEQ_CHECK_MSG(length != 0u, "invalid UTF-8 at offset %zu", offset);
    offset += length;
    ++count;
  }
  return count;
}

SeqUtf8Decoded seq_utf8_decode(SeqStr s, size_t offset) {
  const size_t length = seq_utf8_sequence_length(s, offset);
  if (length == 0u) {
    return (SeqUtf8Decoded){.code_point = 0u, .length = 0u};
  }
  const unsigned char lead = seq_str_at(s, offset);
  uint32_t code_point;
  switch (length) {
    case 1u:
      code_point = lead;
      break;
    case 2u:
      code_point = (uint32_t)(lead & 0x1Fu);
      break;
    case 3u:
      code_point = (uint32_t)(lead & 0x0Fu);
      break;
    case 4u:
      code_point = (uint32_t)(lead & 0x07u);
      break;
    default:
      SEQ_UNREACHABLE();
  }
  for (size_t i = 1u; i < length; ++i) {
    const unsigned char next = seq_str_at(s, offset + i);
    code_point = (code_point << 6) | (uint32_t)(next & 0x3Fu);
  }
  return (SeqUtf8Decoded){.code_point = code_point, .length = length};
}

void seq_str_write_display(FILE *stream, SeqStr text) {
  size_t run = 0u;
  for (size_t i = 0u; i < text.len; ++i) {
    const unsigned char byte = text.ptr[i];
    const bool safe =
        byte >= 0x20u ? byte != 0x7Fu : (byte == '\n' || byte == '\t');
    if (safe) {
      ++run;
      continue;
    }
    /* Written in runs so that ordinary text costs one fwrite, not one per
     * byte. */
    if (run != 0u) {
      (void)fwrite(text.ptr + i - run, 1u, run, stream);
      run = 0u;
    }
    (void)fprintf(stream, "<%02x>", (unsigned)byte);
  }
  if (run != 0u) {
    (void)fwrite(text.ptr + text.len - run, 1u, run, stream);
  }
}

bool seq_str_is_printable_ascii(SeqStr s) {
  for (size_t i = 0u; i < s.len; ++i) {
    const unsigned char byte = s.ptr[i];
    if (byte >= 0x80u) {
      return false;
    }
    if (byte < 0x20u && !seq_is_ascii_space(byte)) {
      return false;
    }
    if (byte == 0x7Fu) {
      return false;
    }
  }
  return true;
}

/* --- Copying -------------------------------------------------------------- */

SeqStatus seq_str_dup(SeqArena *arena, SeqStr s, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  void *copy;
  SEQ_TRY(seq_arena_dup(arena, s.ptr, s.len, &copy));
  *out = (SeqStr){.ptr = (const unsigned char *)copy, .len = s.len};
  return kSeqOk;
}

SeqStatus seq_str_to_cstr(SeqArena *arena, SeqStr s, const char **out) {
  SEQ_REQUIRE(out != nullptr);

  /* An interior NUL would make the C string shorter than the slice, which is
   * how a path check gets bypassed: the checker sees "safe/../../etc" and
   * open() sees "safe". Refuse instead of truncating. */
  size_t nul_at;
  if (seq_str_find_byte(s, 0u, &nul_at)) {
    return kSeqErrMalformed;
  }

  size_t size;
  SEQ_TRY(seq_checked_add(s.len, 1u, &size));
  void *buffer;
  SEQ_TRY(seq_arena_alloc(arena, size, &buffer));
  if (s.len != 0u) {
    memcpy(buffer, s.ptr, s.len);
  }
  ((unsigned char *)buffer)[s.len] = 0u;
  *out = (const char *)buffer;
  return kSeqOk;
}

SeqStatus seq_str_ascii_lower(SeqArena *arena, SeqStr s, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  void *buffer;
  SEQ_TRY(seq_arena_alloc(arena, s.len == 0u ? 1u : s.len, &buffer));
  unsigned char *const bytes = buffer;
  for (size_t i = 0u; i < s.len; ++i) {
    const unsigned char byte = s.ptr[i];
    bytes[i] = (byte >= 'A' && byte <= 'Z')
                   ? (unsigned char)(byte - 'A' + 'a')
                   : byte;
  }
  *out = (SeqStr){.ptr = bytes, .len = s.len};
  return kSeqOk;
}

/* --- SeqStrBuf ------------------------------------------------------------ */

SeqStatus seq_strbuf_init(SeqStrBuf *buf, SeqArena *arena,
                          size_t initial_capacity) {
  SEQ_REQUIRE(buf != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  buf->arena = arena;
  buf->ptr = nullptr;
  buf->len = 0u;
  buf->capacity = 0u;
  if (initial_capacity != 0u) {
    SEQ_TRY(seq_strbuf_reserve(buf, initial_capacity));
  }
  return kSeqOk;
}

SeqStatus seq_strbuf_reserve(SeqStrBuf *buf, size_t additional) {
  SEQ_REQUIRE(buf != nullptr && buf->arena != nullptr);

  size_t needed;
  SEQ_TRY(seq_checked_add(buf->len, additional, &needed));
  /* One spare byte so seq_strbuf_to_cstr never has to grow. */
  SEQ_TRY(seq_checked_add(needed, 1u, &needed));
  if (needed <= buf->capacity) {
    return kSeqOk;
  }

  const size_t capacity = seq_grow_capacity(buf->capacity, needed);
  void *fresh;
  SEQ_TRY(seq_arena_alloc(buf->arena, capacity, &fresh));
  if (buf->len != 0u) {
    memcpy(fresh, buf->ptr, buf->len);
  }
  buf->ptr = fresh;
  buf->capacity = capacity;
  return kSeqOk;
}

SeqStatus seq_strbuf_push(SeqStrBuf *buf, unsigned char byte) {
  SEQ_TRY(seq_strbuf_reserve(buf, 1u));
  buf->ptr[buf->len] = byte;
  buf->len += 1u;
  return kSeqOk;
}

SeqStatus seq_strbuf_append(SeqStrBuf *buf, SeqStr s) {
  if (s.len == 0u) {
    return kSeqOk;
  }
  SEQ_TRY(seq_strbuf_reserve(buf, s.len));
  memcpy(buf->ptr + buf->len, s.ptr, s.len);
  buf->len += s.len;
  return kSeqOk;
}

SeqStatus seq_strbuf_append_cstr(SeqStrBuf *buf, const char *text) {
  return seq_strbuf_append(buf, seq_str_from_cstr(text));
}

SeqStatus seq_strbuf_append_u64(SeqStrBuf *buf, uint64_t value) {
  /* 20 digits is the most a uint64_t needs. Built back to front so there is
   * no reverse step and no sprintf. */
  char digits[20];
  size_t count = 0u;
  do {
    digits[count] = (char)('0' + (value % 10u));
    ++count;
    value /= 10u;
  } while (value != 0u);

  SEQ_TRY(seq_strbuf_reserve(buf, count));
  for (size_t i = 0u; i < count; ++i) {
    buf->ptr[buf->len + i] = (unsigned char)digits[count - 1u - i];
  }
  buf->len += count;
  return kSeqOk;
}

SeqStatus seq_strbuf_append_i64(SeqStrBuf *buf, int64_t value) {
  if (value < 0) {
    SEQ_TRY(seq_strbuf_push(buf, '-'));
    /* Negating INT64_MIN overflows. Convert through uint64_t, where the
     * magnitude is representable. */
    const uint64_t magnitude = (uint64_t)(-(value + 1)) + 1u;
    return seq_strbuf_append_u64(buf, magnitude);
  }
  return seq_strbuf_append_u64(buf, (uint64_t)value);
}

SeqStatus seq_strbuf_vappendf(SeqStrBuf *buf, const char *format,
                              va_list args) {
  SEQ_REQUIRE(buf != nullptr && format != nullptr);

  /* A va_list may be read only once, so the sizing pass gets a copy. */
  va_list probe;
  va_copy(probe, args);
  const int needed = vsnprintf(nullptr, 0u, format, probe);
  va_end(probe);
  if (needed < 0) {
    return kSeqErrInvalidArgument;
  }

  const size_t length = (size_t)needed;
  SEQ_TRY(seq_strbuf_reserve(buf, length));

  /* capacity is at least len + length + 1 after the reserve above, so this
   * cannot truncate. */
  const int written = vsnprintf((char *)(buf->ptr + buf->len),
                                buf->capacity - buf->len, format, args);
  if (written < 0 || (size_t)written != length) {
    return kSeqErrInvalidArgument;
  }
  buf->len += length;
  return kSeqOk;
}

SeqStatus seq_strbuf_appendf(SeqStrBuf *buf, const char *format, ...) {
  SEQ_REQUIRE(buf != nullptr && format != nullptr);

  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(buf, format, args);
  va_end(args);
  return status;
}

SeqStatus seq_strbuf_to_cstr(SeqStrBuf *buf, const char **out) {
  SEQ_REQUIRE(buf != nullptr && out != nullptr);

  SEQ_TRY(seq_strbuf_reserve(buf, 0u));
  SEQ_CHECK(buf->capacity > buf->len);
  buf->ptr[buf->len] = 0u;
  *out = (const char *)buf->ptr;
  return kSeqOk;
}

/* --- Parsing -------------------------------------------------------------- */

SeqStatus seq_str_parse_u64(SeqStr s, uint64_t *out) {
  SEQ_REQUIRE(out != nullptr);
  if (s.len == 0u) {
    return kSeqErrMalformed;
  }

  uint64_t value = 0u;
  for (size_t i = 0u; i < s.len; ++i) {
    const unsigned char byte = s.ptr[i];
    if (byte < '0' || byte > '9') {
      return kSeqErrMalformed;
    }
    const uint64_t digit = (uint64_t)(byte - '0');
    /* Checked at every step rather than once at the end: the intermediate is
     * what overflows. */
    if (value > (UINT64_MAX - digit) / 10u) {
      return kSeqErrLimit;
    }
    value = value * 10u + digit;
  }
  *out = value;
  return kSeqOk;
}

SeqStatus seq_str_parse_i64(SeqStr s, int64_t *out) {
  SEQ_REQUIRE(out != nullptr);
  if (s.len == 0u) {
    return kSeqErrMalformed;
  }

  bool negative = false;
  SeqStr digits = s;
  const unsigned char first = seq_str_at(s, 0u);
  if (first == '-' || first == '+') {
    negative = first == '-';
    digits = seq_str_from(s, 1u);
    if (digits.len == 0u) {
      return kSeqErrMalformed;
    }
  }

  uint64_t magnitude;
  SEQ_TRY(seq_str_parse_u64(digits, &magnitude));

  if (negative) {
    /* INT64_MIN's magnitude is one more than INT64_MAX's. */
    if (magnitude > (uint64_t)INT64_MAX + 1u) {
      return kSeqErrLimit;
    }
    *out = magnitude == (uint64_t)INT64_MAX + 1u
               ? INT64_MIN
               : -(int64_t)magnitude;
    return kSeqOk;
  }
  if (magnitude > (uint64_t)INT64_MAX) {
    return kSeqErrLimit;
  }
  *out = (int64_t)magnitude;
  return kSeqOk;
}

SeqStatus seq_str_parse_size(SeqStr s, size_t *out) {
  SEQ_REQUIRE(out != nullptr);

  uint64_t value;
  SEQ_TRY(seq_str_parse_u64(s, &value));
  if (value > (uint64_t)SIZE_MAX) {
    return kSeqErrLimit;
  }
  *out = (size_t)value;
  return kSeqOk;
}

/* --- Static tables -------------------------------------------------------- */

bool seq_str_sorted_contains(const SeqStr *sorted, size_t count,
                             SeqStr needle) {
  SEQ_ASSERT(sorted != nullptr || count == 0u);

  size_t low = 0u;
  size_t high = count;
  while (low < high) {
    /* low + (high - low) / 2, not (low + high) / 2: the latter overflows once
     * the indices are large. Neither table here is anywhere near that, but a
     * binary search written the wrong way is a thing that gets copied. */
    const size_t middle = low + (high - low) / 2u;
    const int order = seq_str_compare(sorted[middle], needle);
    if (order == 0) {
      return true;
    }
    if (order < 0) {
      low = middle + 1u;
    } else {
      high = middle;
    }
  }
  return false;
}

bool seq_str_sorted_is_ordered(const SeqStr *sorted, size_t count) {
  for (size_t i = 1u; i < count; ++i) {
    if (seq_str_compare(sorted[i - 1u], sorted[i]) >= 0) {
      return false;
    }
  }
  return true;
}

/* --- Formatting ----------------------------------------------------------- */

size_t seq_format_bytes(uint64_t bytes, char *out, size_t out_size) {
  SEQ_CHECK(out != nullptr && out_size >= 32u);

  static const char *const kUnits[] = {"bytes", "KiB", "MiB", "GiB", "TiB"};
  const size_t kUnitCount = sizeof(kUnits) / sizeof(kUnits[0]);

  if (bytes < 1024u) {
    const int written =
        snprintf(out, out_size, "%llu %s", (unsigned long long)bytes,
                 bytes == 1u ? "byte" : "bytes");
    return written < 0 ? 0u : (size_t)written;
  }

  double scaled = (double)bytes;
  size_t unit = 0u;
  while (scaled >= 1024.0 && unit + 1u < kUnitCount) {
    scaled /= 1024.0;
    ++unit;
  }
  const int written =
      snprintf(out, out_size, "%.1f %s", scaled, kUnits[unit]);
  return written < 0 ? 0u : (size_t)written;
}
