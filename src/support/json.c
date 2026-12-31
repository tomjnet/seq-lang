#include "support/json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/checked.h"
#include "core/panic.h"

/* --- Construction --------------------------------------------------------- */

SEQ_NODISCARD static SeqStatus new_value(SeqArena *arena, SeqJsonType type,
                                         SeqJson **out) {
  SEQ_REQUIRE(out != nullptr);
  void *memory;
  SEQ_TRY(seq_arena_alloc(arena, sizeof(SeqJson), &memory));
  SeqJson *const value = memory; /* arena memory is zeroed */
  value->type = type;
  *out = value;
  return kSeqOk;
}

SeqStatus seq_json_new_null(SeqArena *arena, SeqJson **out) {
  return new_value(arena, kSeqJsonNull, out);
}

SeqStatus seq_json_new_bool(SeqArena *arena, bool value, SeqJson **out) {
  SEQ_TRY(new_value(arena, kSeqJsonBool, out));
  (*out)->boolean = value;
  return kSeqOk;
}

SeqStatus seq_json_new_int(SeqArena *arena, int64_t value, SeqJson **out) {
  SEQ_TRY(new_value(arena, kSeqJsonNumber, out));
  (*out)->is_integer = true;
  (*out)->integer = value;
  (*out)->number = (double)value;
  return kSeqOk;
}

SeqStatus seq_json_new_double(SeqArena *arena, double value, SeqJson **out) {
  SEQ_TRY(new_value(arena, kSeqJsonNumber, out));
  (*out)->number = value;
  return kSeqOk;
}

SeqStatus seq_json_new_string(SeqArena *arena, SeqStr value, SeqJson **out) {
  SEQ_TRY(new_value(arena, kSeqJsonString, out));
  return seq_str_dup(arena, value, &(*out)->string);
}

SeqStatus seq_json_new_array(SeqArena *arena, SeqJson **out) {
  return new_value(arena, kSeqJsonArray, out);
}

SeqStatus seq_json_new_object(SeqArena *arena, SeqJson **out) {
  return new_value(arena, kSeqJsonObject, out);
}

SeqStatus seq_json_push(SeqArena *arena, SeqJson *array, SeqJson *value) {
  SEQ_REQUIRE(array != nullptr && value != nullptr);
  if (array->type != kSeqJsonArray) {
    return kSeqErrInvalidArgument;
  }

  if (array->item_count == array->item_capacity) {
    const size_t capacity =
        seq_grow_capacity(array->item_capacity, array->item_count + 1u);
    void *memory;
    SEQ_TRY(seq_arena_alloc_array(arena, capacity, sizeof(SeqJson *), &memory));
    if (array->item_count != 0u) {
      memcpy(memory, array->items, array->item_count * sizeof(SeqJson *));
    }
    array->items = memory;
    array->item_capacity = capacity;
  }
  array->items[array->item_count] = value;
  array->item_count += 1u;
  return kSeqOk;
}

SeqStatus seq_json_set(SeqArena *arena, SeqJson *object, SeqStr key,
                       SeqJson *value) {
  SEQ_REQUIRE(object != nullptr && value != nullptr);
  if (object->type != kSeqJsonObject) {
    return kSeqErrInvalidArgument;
  }

  /* Replacing in place keeps insertion order, which manifests depend on. */
  for (size_t i = 0u; i < object->member_count; ++i) {
    if (seq_str_eq(object->members[i].key, key)) {
      object->members[i].value = value;
      return kSeqOk;
    }
  }

  if (object->member_count == object->member_capacity) {
    const size_t capacity =
        seq_grow_capacity(object->member_capacity, object->member_count + 1u);
    void *memory;
    SEQ_TRY(seq_arena_alloc_array(arena, capacity, sizeof(SeqJsonMember),
                                  &memory));
    if (object->member_count != 0u) {
      memcpy(memory, object->members,
             object->member_count * sizeof(SeqJsonMember));
    }
    object->members = memory;
    object->member_capacity = capacity;
  }

  SeqStr owned_key;
  SEQ_TRY(seq_str_dup(arena, key, &owned_key));
  object->members[object->member_count].key = owned_key;
  object->members[object->member_count].value = value;
  object->member_count += 1u;
  return kSeqOk;
}

/* --- Access --------------------------------------------------------------- */

const SeqJson *seq_json_find(const SeqJson *object, SeqStr key) {
  if (object == nullptr || object->type != kSeqJsonObject) {
    return nullptr;
  }
  for (size_t i = 0u; i < object->member_count; ++i) {
    if (seq_str_eq(object->members[i].key, key)) {
      return object->members[i].value;
    }
  }
  return nullptr;
}

const SeqJson *seq_json_at(const SeqJson *array, size_t index) {
  if (array == nullptr || array->type != kSeqJsonArray ||
      index >= array->item_count) {
    return nullptr;
  }
  return array->items[index];
}

SeqStr seq_json_get_string(const SeqJson *object, SeqStr key, SeqStr fallback) {
  const SeqJson *const found = seq_json_find(object, key);
  return (found != nullptr && found->type == kSeqJsonString) ? found->string
                                                             : fallback;
}

int64_t seq_json_get_int(const SeqJson *object, SeqStr key, int64_t fallback) {
  const SeqJson *const found = seq_json_find(object, key);
  return (found != nullptr && found->type == kSeqJsonNumber) ? found->integer
                                                             : fallback;
}

bool seq_json_get_bool(const SeqJson *object, SeqStr key, bool fallback) {
  const SeqJson *const found = seq_json_find(object, key);
  return (found != nullptr && found->type == kSeqJsonBool) ? found->boolean
                                                           : fallback;
}

/* --- Parsing --------------------------------------------------------------- */

typedef struct Parser {
  SeqArena *arena;
  SeqStr text;
  size_t pos;
  SeqStr error;
} Parser;

SEQ_NODISCARD static SeqStatus fail(Parser *p, const char *message) {
  char buffer[160];
  const int written = snprintf(buffer, sizeof(buffer), "%s at byte %zu",
                               message, p->pos);
  if (written > 0) {
    /* A failure to record the message must not mask the parse failure, so the
     * status below is returned either way. */
    (void)seq_str_dup(p->arena, seq_str_from_bytes(buffer, (size_t)written),
                      &p->error);
  }
  return kSeqErrMalformed;
}

static bool at_end(const Parser *p) { return p->pos >= p->text.len; }

static unsigned char peek(const Parser *p) {
  return at_end(p) ? 0u : p->text.ptr[p->pos];
}

static void skip_whitespace(Parser *p) {
  while (!at_end(p)) {
    const unsigned char c = p->text.ptr[p->pos];
    if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
      return;
    }
    ++p->pos;
  }
}

static bool consume_literal(Parser *p, SeqStr literal) {
  if (p->text.len - p->pos < literal.len) {
    return false;
  }
  if (!seq_str_eq(seq_str_slice(p->text, p->pos, literal.len), literal)) {
    return false;
  }
  p->pos += literal.len;
  return true;
}

SEQ_NODISCARD static SeqStatus parse_value(Parser *p, size_t depth,
                                           SeqJson **out);

SEQ_NODISCARD static SeqStatus parse_hex4(Parser *p, uint32_t *out) {
  if (p->text.len - p->pos < 4u) {
    return fail(p, "truncated \\u escape");
  }
  uint32_t value = 0u;
  for (size_t i = 0u; i < 4u; ++i) {
    const unsigned char c = p->text.ptr[p->pos];
    uint32_t digit;
    if (c >= '0' && c <= '9') {
      digit = (uint32_t)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = (uint32_t)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      digit = (uint32_t)(c - 'A' + 10);
    } else {
      return fail(p, "invalid hex digit in \\u escape");
    }
    value = (value << 4) | digit;
    ++p->pos;
  }
  *out = value;
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus append_utf8(SeqStrBuf *buf, uint32_t cp) {
  if (cp < 0x80u) {
    return seq_strbuf_push(buf, (unsigned char)cp);
  }
  if (cp < 0x800u) {
    SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0xC0u | (cp >> 6))));
    return seq_strbuf_push(buf, (unsigned char)(0x80u | (cp & 0x3Fu)));
  }
  if (cp < 0x10000u) {
    SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0xE0u | (cp >> 12))));
    SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu))));
    return seq_strbuf_push(buf, (unsigned char)(0x80u | (cp & 0x3Fu)));
  }
  SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0xF0u | (cp >> 18))));
  SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0x80u | ((cp >> 12) & 0x3Fu))));
  SEQ_TRY(seq_strbuf_push(buf, (unsigned char)(0x80u | ((cp >> 6) & 0x3Fu))));
  return seq_strbuf_push(buf, (unsigned char)(0x80u | (cp & 0x3Fu)));
}

SEQ_NODISCARD static SeqStatus parse_string(Parser *p, SeqStr *out) {
  ++p->pos; /* opening quote */

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, p->arena, 32u));

  for (;;) {
    if (at_end(p)) {
      return fail(p, "unterminated string");
    }
    const unsigned char c = p->text.ptr[p->pos];
    if (c == '"') {
      ++p->pos;
      *out = seq_strbuf_str(&buf);
      return kSeqOk;
    }
    /* RFC 8259 forbids a raw control character. Accepting one would let a
     * newline or a NUL into a manifest field. */
    if (c < 0x20u) {
      return fail(p, "control character in string");
    }
    if (c != '\\') {
      SEQ_TRY(seq_strbuf_push(&buf, c));
      ++p->pos;
      continue;
    }

    ++p->pos;
    if (at_end(p)) {
      return fail(p, "unterminated escape");
    }
    const unsigned char escape = p->text.ptr[p->pos];
    ++p->pos;
    switch (escape) {
      case '"':
        SEQ_TRY(seq_strbuf_push(&buf, '"'));
        break;
      case '\\':
        SEQ_TRY(seq_strbuf_push(&buf, '\\'));
        break;
      case '/':
        SEQ_TRY(seq_strbuf_push(&buf, '/'));
        break;
      case 'b':
        SEQ_TRY(seq_strbuf_push(&buf, '\b'));
        break;
      case 'f':
        SEQ_TRY(seq_strbuf_push(&buf, '\f'));
        break;
      case 'n':
        SEQ_TRY(seq_strbuf_push(&buf, '\n'));
        break;
      case 'r':
        SEQ_TRY(seq_strbuf_push(&buf, '\r'));
        break;
      case 't':
        SEQ_TRY(seq_strbuf_push(&buf, '\t'));
        break;
      case 'u': {
        uint32_t cp;
        SEQ_TRY(parse_hex4(p, &cp));
        if (cp >= 0xD800u && cp <= 0xDBFFu) {
          /* A high surrogate must be followed by a low one. Emitting a lone
           * surrogate would produce bytes that are not valid UTF-8, which
           * every later validator would reject, far from the cause. */
          if (!consume_literal(p, SEQ_STR_LIT("\\u"))) {
            return fail(p, "unpaired surrogate");
          }
          uint32_t low;
          SEQ_TRY(parse_hex4(p, &low));
          if (low < 0xDC00u || low > 0xDFFFu) {
            return fail(p, "unpaired surrogate");
          }
          cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
        } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
          return fail(p, "unpaired surrogate");
        }
        SEQ_TRY(append_utf8(&buf, cp));
        break;
      }
      default:
        return fail(p, "invalid escape");
    }
  }
}

SEQ_NODISCARD static SeqStatus parse_number(Parser *p, SeqJson **out) {
  const size_t start = p->pos;
  bool integral = true;

  if (peek(p) == '-') {
    ++p->pos;
  }
  if (at_end(p)) {
    return fail(p, "truncated number");
  }
  /* RFC 8259 allows a single leading zero only. "01" is not a number. */
  if (peek(p) == '0') {
    ++p->pos;
  } else if (peek(p) >= '1' && peek(p) <= '9') {
    while (!at_end(p) && peek(p) >= '0' && peek(p) <= '9') {
      ++p->pos;
    }
  } else {
    return fail(p, "invalid number");
  }
  if (!at_end(p) && peek(p) == '.') {
    integral = false;
    ++p->pos;
    if (at_end(p) || peek(p) < '0' || peek(p) > '9') {
      return fail(p, "missing digits after decimal point");
    }
    while (!at_end(p) && peek(p) >= '0' && peek(p) <= '9') {
      ++p->pos;
    }
  }
  if (!at_end(p) && (peek(p) == 'e' || peek(p) == 'E')) {
    integral = false;
    ++p->pos;
    if (!at_end(p) && (peek(p) == '+' || peek(p) == '-')) {
      ++p->pos;
    }
    if (at_end(p) || peek(p) < '0' || peek(p) > '9') {
      return fail(p, "missing digits in exponent");
    }
    while (!at_end(p) && peek(p) >= '0' && peek(p) <= '9') {
      ++p->pos;
    }
  }

  const SeqStr token = seq_str_slice(p->text, start, p->pos - start);

  if (integral) {
    int64_t value;
    if (seq_str_parse_i64(token, &value) == kSeqOk) {
      return seq_json_new_int(p->arena, value, out);
    }
    /* Too large for int64: keep it as a double rather than refusing, matching
     * the C++ behaviour. Precision is lost, which is why is_integer stays
     * false and a caller reading it as an integer gets the fallback. */
  }

  /* strtod needs a terminated string; the token is a slice. */
  const char *text;
  SEQ_TRY(seq_str_to_cstr(p->arena, token, &text));
  char *end = nullptr;
  const double value = strtod(text, &end);
  if (end == text) {
    return fail(p, "invalid number");
  }
  /* JSON has no spelling for an infinity, so a magnitude that overflows to one
   * could be read and never written back: the writer would emit "inf" and this
   * parser would reject it, which is a manifest that cannot be re-read. Found
   * in M12 by fuzz_json's round-trip property, on the input "1e400". */
  if (!isfinite(value)) {
    return fail(p, "number out of range");
  }
  return seq_json_new_double(p->arena, value, out);
}

SEQ_NODISCARD static SeqStatus parse_object(Parser *p, size_t depth,
                                            SeqJson **out) {
  ++p->pos; /* '{' */
  SEQ_TRY(seq_json_new_object(p->arena, out));

  skip_whitespace(p);
  if (peek(p) == '}') {
    ++p->pos;
    return kSeqOk;
  }

  for (;;) {
    skip_whitespace(p);
    if (peek(p) != '"') {
      return fail(p, "expected a member name");
    }
    SeqStr key;
    SEQ_TRY(parse_string(p, &key));

    skip_whitespace(p);
    if (peek(p) != ':') {
      return fail(p, "expected ':'");
    }
    ++p->pos;

    SeqJson *value = nullptr;
    SEQ_TRY(parse_value(p, depth + 1u, &value));
    SEQ_TRY(seq_json_set(p->arena, *out, key, value));

    skip_whitespace(p);
    if (peek(p) == ',') {
      ++p->pos;
      continue;
    }
    if (peek(p) == '}') {
      ++p->pos;
      return kSeqOk;
    }
    return fail(p, "expected ',' or '}'");
  }
}

SEQ_NODISCARD static SeqStatus parse_array(Parser *p, size_t depth,
                                           SeqJson **out) {
  ++p->pos; /* '[' */
  SEQ_TRY(seq_json_new_array(p->arena, out));

  skip_whitespace(p);
  if (peek(p) == ']') {
    ++p->pos;
    return kSeqOk;
  }

  for (;;) {
    SeqJson *value = nullptr;
    SEQ_TRY(parse_value(p, depth + 1u, &value));
    SEQ_TRY(seq_json_push(p->arena, *out, value));

    skip_whitespace(p);
    if (peek(p) == ',') {
      ++p->pos;
      continue;
    }
    if (peek(p) == ']') {
      ++p->pos;
      return kSeqOk;
    }
    return fail(p, "expected ',' or ']'");
  }
}

static SeqStatus parse_value(Parser *p, size_t depth, SeqJson **out) {
  /* The depth bound is what stops "[[[[..." from exhausting the stack. It is
   * checked on entry, before any recursion. */
  if (depth > SEQ_JSON_MAX_DEPTH) {
    return fail(p, "nesting too deep");
  }

  skip_whitespace(p);
  if (at_end(p)) {
    return fail(p, "unexpected end of input");
  }

  const unsigned char c = peek(p);
  if (c == '{') {
    return parse_object(p, depth, out);
  }
  if (c == '[') {
    return parse_array(p, depth, out);
  }
  if (c == '"') {
    SeqStr text;
    SEQ_TRY(parse_string(p, &text));
    SEQ_TRY(new_value(p->arena, kSeqJsonString, out));
    (*out)->string = text;
    return kSeqOk;
  }
  if (consume_literal(p, SEQ_STR_LIT("true"))) {
    return seq_json_new_bool(p->arena, true, out);
  }
  if (consume_literal(p, SEQ_STR_LIT("false"))) {
    return seq_json_new_bool(p->arena, false, out);
  }
  if (consume_literal(p, SEQ_STR_LIT("null"))) {
    return seq_json_new_null(p->arena, out);
  }
  if (c == '-' || (c >= '0' && c <= '9')) {
    return parse_number(p, out);
  }
  return fail(p, "unexpected character");
}

SeqStatus seq_json_parse(SeqArena *arena, SeqStr text, size_t max_bytes,
                         SeqJson **out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = nullptr;
  if (error != nullptr) {
    *error = SEQ_STR_EMPTY;
  }

  const size_t limit = max_bytes == 0u ? SEQ_JSON_DEFAULT_MAX_BYTES : max_bytes;
  if (text.len > limit) {
    if (error != nullptr) {
      *error = SEQ_STR_LIT("JSON document exceeds the size limit");
    }
    return kSeqErrLimit;
  }

  Parser parser = {
      .arena = arena, .text = text, .pos = 0u, .error = SEQ_STR_EMPTY};

  SeqJson *value = nullptr;
  SeqStatus status = parse_value(&parser, 1u, &value);
  if (status == kSeqOk) {
    skip_whitespace(&parser);
    if (!at_end(&parser)) {
      status = fail(&parser, "trailing content after the document");
    }
  }

  if (status != kSeqOk) {
    if (error != nullptr) {
      *error = parser.error;
    }
    return status;
  }
  *out = value;
  return kSeqOk;
}

/* --- Serialization --------------------------------------------------------- */

SeqStatus seq_json_append_quoted(SeqStrBuf *buf, SeqStr text) {
  static const char kHex[] = "0123456789abcdef";

  SEQ_TRY(seq_strbuf_push(buf, '"'));
  for (size_t i = 0u; i < text.len; ++i) {
    const unsigned char c = text.ptr[i];
    switch (c) {
      case '"':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\\"")));
        break;
      case '\\':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\\\")));
        break;
      case '\b':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\b")));
        break;
      case '\f':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\f")));
        break;
      case '\n':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\n")));
        break;
      case '\r':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\r")));
        break;
      case '\t':
        SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\t")));
        break;
      default:
        if (c < 0x20u) {
          /* Every other control byte as \u00XX. Leaving one raw would produce
           * a document this parser would then refuse to read back. */
          SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT("\\u00")));
          SEQ_TRY(seq_strbuf_push(buf, (unsigned char)kHex[(c >> 4) & 0xFu]));
          SEQ_TRY(seq_strbuf_push(buf, (unsigned char)kHex[c & 0xFu]));
        } else {
          SEQ_TRY(seq_strbuf_push(buf, c));
        }
        break;
    }
  }
  return seq_strbuf_push(buf, '"');
}

SEQ_NODISCARD static SeqStatus append_indent(SeqStrBuf *buf, unsigned indent,
                                             size_t depth) {
  if (indent == 0u) {
    return kSeqOk;
  }
  SEQ_TRY(seq_strbuf_push(buf, '\n'));
  const size_t spaces = (size_t)indent * depth;
  for (size_t i = 0u; i < spaces; ++i) {
    SEQ_TRY(seq_strbuf_push(buf, ' '));
  }
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus dump_to(SeqStrBuf *buf, const SeqJson *value,
                                       unsigned indent, size_t depth) {
  if (value == nullptr) {
    return seq_strbuf_append(buf, SEQ_STR_LIT("null"));
  }

  switch (value->type) {
    case kSeqJsonNull:
      return seq_strbuf_append(buf, SEQ_STR_LIT("null"));
    case kSeqJsonBool:
      return seq_strbuf_append(
          buf, value->boolean ? SEQ_STR_LIT("true") : SEQ_STR_LIT("false"));
    case kSeqJsonNumber:
      if (value->is_integer) {
        return seq_strbuf_append_i64(buf, value->integer);
      }
      /* %.17g round-trips a double exactly. Shorter formats lose bits, which
       * would make a re-serialized manifest differ from the original and
       * invalidate the build cache. */
      {
        const size_t before = buf->len;
        SEQ_TRY(seq_strbuf_appendf(buf, "%.17g", value->number));
        /* %g drops the decimal point from an integral value, so 0.0 would come
         * out as "0" and read back as an integer. The manifest records
         * temperature as a double and the cache key is the serialized text, so
         * the point is restored. Found in M9, when the C path first wrote a
         * build manifest that tests/integration/hello.sh reads. */
        bool fractional = false;
        for (size_t i = before; i < buf->len && !fractional; ++i) {
          const unsigned char c = buf->ptr[i];
          fractional = c == '.' || c == 'e' || c == 'E' || c == 'n' || c == 'i';
        }
        if (!fractional) {
          SEQ_TRY(seq_strbuf_append(buf, SEQ_STR_LIT(".0")));
        }
        return kSeqOk;
      }
    case kSeqJsonString:
      return seq_json_append_quoted(buf, value->string);
    case kSeqJsonArray: {
      if (value->item_count == 0u) {
        return seq_strbuf_append(buf, SEQ_STR_LIT("[]"));
      }
      SEQ_TRY(seq_strbuf_push(buf, '['));
      for (size_t i = 0u; i < value->item_count; ++i) {
        if (i != 0u) {
          SEQ_TRY(seq_strbuf_push(buf, ','));
        }
        SEQ_TRY(append_indent(buf, indent, depth + 1u));
        SEQ_TRY(dump_to(buf, value->items[i], indent, depth + 1u));
      }
      SEQ_TRY(append_indent(buf, indent, depth));
      return seq_strbuf_push(buf, ']');
    }
    case kSeqJsonObject: {
      if (value->member_count == 0u) {
        return seq_strbuf_append(buf, SEQ_STR_LIT("{}"));
      }
      SEQ_TRY(seq_strbuf_push(buf, '{'));
      for (size_t i = 0u; i < value->member_count; ++i) {
        if (i != 0u) {
          SEQ_TRY(seq_strbuf_push(buf, ','));
        }
        SEQ_TRY(append_indent(buf, indent, depth + 1u));
        SEQ_TRY(seq_json_append_quoted(buf, value->members[i].key));
        SEQ_TRY(seq_strbuf_push(buf, ':'));
        if (indent != 0u) {
          SEQ_TRY(seq_strbuf_push(buf, ' '));
        }
        SEQ_TRY(dump_to(buf, value->members[i].value, indent, depth + 1u));
      }
      SEQ_TRY(append_indent(buf, indent, depth));
      return seq_strbuf_push(buf, '}');
    }
  }
  SEQ_UNREACHABLE();
}

SeqStatus seq_json_dump(SeqArena *arena, const SeqJson *value, unsigned indent,
                        SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
  SEQ_TRY(dump_to(&buf, value, indent, 0u));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}
