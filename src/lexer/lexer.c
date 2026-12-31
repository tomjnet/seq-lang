#include "lexer/lexer.h"

#include <stdio.h>

#include "core/panic.h"
#include "core/str.h"
#include "seq/ast.h"

SEQ_VEC_CHECK_LAYOUT(SeqTokenVec);
SEQ_VEC_CHECK_LAYOUT(SeqSourceLineVec);

static bool is_identifier_start(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static bool is_identifier_part(unsigned char c) {
  return is_identifier_start(c) || is_digit(c);
}

bool seq_is_reserved_word(SeqStr word) {
  /* Sorted, so the binary search in str.h applies. Kept here rather than in a
   * map because the set is fixed at compile time. */
  static const SeqStr kReserved[] = {
      SEQ_STR_INIT("ask"),  SEQ_STR_INIT("backend"), SEQ_STR_INIT("model"),
      SEQ_STR_INIT("name"), SEQ_STR_INIT("step"),
  };
  return seq_str_sorted_contains(kReserved, SEQ_ARRAY_COUNT(kReserved), word);
}

/* "0x1F", for a diagnostic naming an offending byte. */
static void describe_byte(unsigned char c, char out[static 8]) {
  (void)snprintf(out, 8u, "0x%02X", (unsigned)c);
}

/* True when a diagnostic has already been reported on `line`. A line carrying
 * a normalization error is reported once and then not tokenized, so that a
 * single stray tab does not also produce a cascade of token errors. */
static bool line_has_error(const SeqDiagnostics *d, size_t line) {
  for (size_t i = 0u; i < d->items.len; ++i) {
    if (d->items.items[i].location.line == line) {
      return true;
    }
  }
  return false;
}

SeqStatus seq_normalize_source(SeqArena *arena, SeqStr raw,
                               SeqStr display_path, SeqSourceText *out,
                               SeqDiagnostics *d) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(d != nullptr);

  SEQ_TRY(seq_str_dup(arena, display_path, &out->path));
  out->text = SEQ_STR_EMPTY;

  if (raw.len > SEQ_MAX_SOURCE_BYTES) {
    char size_text[32];
    (void)seq_format_bytes(SEQ_MAX_SOURCE_BYTES, size_text, sizeof size_text);
    SeqStrBuf message;
    SEQ_TRY(seq_strbuf_init(&message, arena, 64u));
    SEQ_TRY(seq_strbuf_append_cstr(&message, "source file is larger than "));
    SEQ_TRY(seq_strbuf_append_cstr(&message, size_text));
    SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0109"),
                                  SEQ_SOURCE_LOCATION_START,
                                  seq_strbuf_str(&message), SEQ_STR_EMPTY));
    return kSeqErrMalformed;
  }

  /* One leading byte-order mark only. A second is content. */
  if (seq_str_starts_with(raw, SEQ_STR_LIT("\xEF\xBB\xBF"))) {
    raw = seq_str_from(raw, 3u);
  }

  SeqStrBuf text;
  SEQ_TRY(seq_strbuf_init(&text, arena, raw.len + 1u));

  size_t line = 1u;
  size_t column = 1u;
  size_t pos = 0u;
  while (pos < raw.len) {
    const unsigned char c = raw.ptr[pos];

    if (c == '\r') {
      if (pos + 1u < raw.len && raw.ptr[pos + 1u] == '\n') {
        ++pos; /* CRLF: keep only the LF, handled on the next pass. */
        continue;
      }
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0104"),
          (SeqSourceLocation){.line = line, .column = column},
          SEQ_STR_LIT("carriage return without a following line feed"),
          SEQ_STR_LIT("use LF or CRLF line endings")));
      SEQ_TRY(seq_strbuf_push(&text, '\n'));
      ++line;
      column = 1u;
      ++pos;
      continue;
    }
    if (c == '\n') {
      SEQ_TRY(seq_strbuf_push(&text, '\n'));
      ++line;
      column = 1u;
      ++pos;
      continue;
    }
    if (c == '\t') {
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0103"),
          (SeqSourceLocation){.line = line, .column = column},
          SEQ_STR_LIT("tabs are not allowed"),
          SEQ_STR_LIT("indent with four spaces; write \\t inside a string")));
      /* Replaced with a space so that column arithmetic on the rest of the
       * line stays meaningful for later diagnostics. */
      SEQ_TRY(seq_strbuf_push(&text, ' '));
      ++column;
      ++pos;
      continue;
    }
    if (c < 0x20u || c == 0x7Fu) {
      SeqStrBuf message;
      SEQ_TRY(seq_strbuf_init(&message, arena, 64u));
      if (c == 0u) {
        SEQ_TRY(seq_strbuf_append_cstr(&message, "NUL byte in source file"));
      } else {
        char hex[8];
        describe_byte(c, hex);
        SEQ_TRY(seq_strbuf_append_cstr(&message, "control character "));
        SEQ_TRY(seq_strbuf_append_cstr(&message, hex));
        SEQ_TRY(seq_strbuf_append_cstr(&message, " in source file"));
      }
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0102"),
          (SeqSourceLocation){.line = line, .column = column},
          seq_strbuf_str(&message), SEQ_STR_EMPTY));
      SEQ_TRY(seq_strbuf_push(&text, ' '));
      ++column;
      ++pos;
      continue;
    }

    const size_t length = seq_utf8_sequence_length(raw, pos);
    if (length == 0u) {
      char hex[8];
      describe_byte(c, hex);
      SeqStrBuf message;
      SEQ_TRY(seq_strbuf_init(&message, arena, 64u));
      SEQ_TRY(seq_strbuf_append_cstr(&message,
                                     "source file is not valid UTF-8 (byte "));
      SEQ_TRY(seq_strbuf_append_cstr(&message, hex));
      SEQ_TRY(seq_strbuf_push(&message, ')'));
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0101"),
          (SeqSourceLocation){.line = line, .column = column},
          seq_strbuf_str(&message), SEQ_STR_EMPTY));
      /* Unlike the others this stops normalization: past an invalid sequence
       * the byte offsets mean nothing, so every later column would be wrong. */
      return kSeqErrMalformed;
    }

    SEQ_TRY(seq_strbuf_append(&text, seq_str_slice(raw, pos, length)));
    ++column; /* one column per code point, not per byte */
    pos += length;
  }

  out->text = seq_strbuf_str(&text);
  return kSeqOk;
}

/* Tokenizer state for one line, so the helpers below need fewer parameters. */
typedef struct LineScanner {
  SeqArena *arena;
  SeqDiagnostics *d;
  SeqStr line;
  size_t line_number;
  size_t pos;
  size_t column;
  SeqSourceLine *current;
} LineScanner;

/* Advances by `bytes`, moving the column by the number of code points those
 * bytes contain. This is the single place the byte-versus-column distinction
 * lives. */
static void advance(LineScanner *s, size_t bytes) {
  const SeqStr span = seq_str_slice(s->line, s->pos, bytes);
  s->column += seq_utf8_count(span);
  s->pos += bytes;
}

/* Byte length of the sequence at `at`, or 1 when it is not valid UTF-8, so a
 * diagnostic can quote something rather than nothing. */
static size_t sequence_or_one(SeqStr text, size_t at) {
  const size_t length = seq_utf8_sequence_length(text, at);
  return length == 0u ? 1u : length;
}

SEQ_NODISCARD static SeqStatus scan_string(LineScanner *s, SeqToken *token) {
  token->kind = kSeqTokenString;
  const SeqSourceLocation opening = token->location;
  advance(s, 1u); /* opening quote */

  SeqStrBuf value;
  SEQ_TRY(seq_strbuf_init(&value, s->arena, 32u));

  bool closed = false;
  while (s->pos < s->line.len) {
    const unsigned char c = s->line.ptr[s->pos];
    if (c == '"') {
      advance(s, 1u);
      closed = true;
      break;
    }
    if (c == '\\') {
      const SeqSourceLocation escape_location = {.line = s->line_number,
                                                 .column = s->column};
      if (s->pos + 1u >= s->line.len) {
        advance(s, 1u);
        break; /* reported as unterminated below */
      }
      const unsigned char escape = s->line.ptr[s->pos + 1u];
      if (escape == '"') {
        SEQ_TRY(seq_strbuf_push(&value, '"'));
      } else if (escape == '\\') {
        SEQ_TRY(seq_strbuf_push(&value, '\\'));
      } else if (escape == 'n') {
        SEQ_TRY(seq_strbuf_push(&value, '\n'));
      } else if (escape == 't') {
        SEQ_TRY(seq_strbuf_push(&value, '\t'));
      } else {
        const size_t length = sequence_or_one(s->line, s->pos + 1u);
        SeqStrBuf message;
        SEQ_TRY(seq_strbuf_init(&message, s->arena, 64u));
        SEQ_TRY(seq_strbuf_append_cstr(&message, "unknown escape sequence '\\"));
        SEQ_TRY(seq_strbuf_append(&message,
                                  seq_str_slice(s->line, s->pos + 1u, length)));
        SEQ_TRY(seq_strbuf_push(&message, '\''));
        SEQ_TRY(seq_diagnostics_error(
            s->d, SEQ_STR_LIT("E0106"), escape_location,
            seq_strbuf_str(&message),
            SEQ_STR_LIT("supported escapes are \\\" \\\\ \\n and \\t")));
        s->current->has_error = true;
        advance(s, 1u + length);
        continue;
      }
      advance(s, 2u);
      continue;
    }

    const size_t length = sequence_or_one(s->line, s->pos);
    SEQ_TRY(seq_strbuf_append(&value, seq_str_slice(s->line, s->pos, length)));
    advance(s, length);
  }

  if (!closed) {
    SEQ_TRY(seq_diagnostics_error(
        s->d, SEQ_STR_LIT("E0105"), opening,
        SEQ_STR_LIT("unterminated string literal"),
        SEQ_STR_LIT("strings are single-line and end with \"")));
    s->current->has_error = true;
    return kSeqOk;
  }
  token->text = seq_strbuf_str(&value);
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus scan_punctuation(LineScanner *s,
                                                SeqToken *token) {
  const unsigned char c = s->line.ptr[s->pos];
  switch (c) {
    case '(':
      token->kind = kSeqTokenLeftParen;
      break;
    case ')':
      token->kind = kSeqTokenRightParen;
      break;
    case ':':
      token->kind = kSeqTokenColon;
      break;
    case '=':
      token->kind = kSeqTokenEquals;
      break;
    case '.':
      token->kind = kSeqTokenDot;
      break;
    case ',':
      token->kind = kSeqTokenComma;
      break;
    default: {
      const size_t length = sequence_or_one(s->line, s->pos);
      SeqStrBuf message;
      SEQ_TRY(seq_strbuf_init(&message, s->arena, 48u));
      SEQ_TRY(seq_strbuf_append_cstr(&message, "unexpected character '"));
      SEQ_TRY(seq_strbuf_append(&message,
                                seq_str_slice(s->line, s->pos, length)));
      SEQ_TRY(seq_strbuf_push(&message, '\''));
      SEQ_TRY(seq_diagnostics_error(s->d, SEQ_STR_LIT("E0107"),
                                    token->location, seq_strbuf_str(&message),
                                    SEQ_STR_EMPTY));
      s->current->has_error = true;
      return kSeqOk;
    }
  }
  token->text = seq_str_slice(s->line, s->pos, 1u);
  advance(s, 1u);
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus scan_line(LineScanner *s) {
  while (!s->current->has_error && s->pos < s->line.len) {
    const unsigned char c = s->line.ptr[s->pos];
    if (c == ' ') {
      advance(s, 1u);
      continue;
    }
    if (c == '#') {
      break;
    }

    SeqToken token = {0};
    token.location = (SeqSourceLocation){.line = s->line_number,
                                        .column = s->column};

    if (is_identifier_start(c)) {
      size_t end = s->pos;
      while (end < s->line.len && is_identifier_part(s->line.ptr[end])) {
        ++end;
      }
      token.kind = kSeqTokenIdentifier;
      token.text = seq_str_slice(s->line, s->pos, end - s->pos);
      advance(s, end - s->pos);
    } else if (is_digit(c)) {
      /* A number swallows following identifier characters and dots so that
       * "1.2.3" or "4px" is one bad token rather than several, which gives a
       * single clear diagnostic from the parser. */
      size_t end = s->pos;
      while (end < s->line.len &&
             (is_identifier_part(s->line.ptr[end]) ||
              s->line.ptr[end] == '.')) {
        ++end;
      }
      token.kind = kSeqTokenNumber;
      token.text = seq_str_slice(s->line, s->pos, end - s->pos);
      advance(s, end - s->pos);
    } else if (c == '"') {
      SEQ_TRY(scan_string(s, &token));
      if (s->current->has_error) {
        break;
      }
    } else {
      SEQ_TRY(scan_punctuation(s, &token));
      if (s->current->has_error) {
        break;
      }
    }

    SeqToken *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(&s->current->tokens, &slot));
    *slot = token;
    s->current->end = (SeqSourceLocation){.line = s->line_number,
                                         .column = s->column};
  }
  return kSeqOk;
}

SeqStatus seq_lex(SeqArena *arena, SeqSourceText source, SeqDiagnostics *d,
                  SeqSourceLineVec *out) {
  SEQ_REQUIRE(d != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_vec_init(out, arena, 0u));

  const SeqStr text = source.text;
  size_t line_number = 0u;
  size_t line_start = 0u;

  while (line_start <= text.len) {
    size_t line_end;
    const SeqStr rest = seq_str_from(text, line_start);
    size_t newline;
    const bool last = !seq_str_find_byte(rest, '\n', &newline);
    line_end = last ? text.len : line_start + newline;

    const SeqStr line = seq_str_slice(text, line_start, line_end - line_start);
    ++line_number;
    line_start = line_end + 1u;

    size_t pos = 0u;
    while (pos < line.len && line.ptr[pos] == ' ') {
      ++pos;
    }
    const size_t indent = pos;
    /* Blank and comment-only lines carry no indentation meaning and are not
     * reported, so the parser never sees them. */
    if (pos == line.len || line.ptr[pos] == '#') {
      if (last) {
        break;
      }
      continue;
    }

    SeqSourceLine *current = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &current));
    current->number = line_number;
    current->indent = indent;
    current->has_error = line_has_error(d, line_number);
    SEQ_TRY(seq_vec_init(&current->tokens, arena, 0u));

    if (!current->has_error) {
      LineScanner scanner = {.arena = arena,
                             .d = d,
                             .line = line,
                             .line_number = line_number,
                             .pos = pos,
                             .column = indent + 1u,
                             .current = current};
      SEQ_TRY(scan_line(&scanner));
    }

    if (current->tokens.len == 0u && !current->has_error) {
      current->end = (SeqSourceLocation){.line = line_number,
                                        .column = indent + 1u};
    }
    if (last) {
      break;
    }
  }
  return kSeqOk;
}
