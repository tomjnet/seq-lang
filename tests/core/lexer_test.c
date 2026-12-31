/* Lexer tests, checked against the E01xx codes in docs/language.md.
 *
 * The code *and* the column are both contracts. Columns count Unicode code
 * points, so a diagnostic on a line containing non-ASCII must still point at
 * the right character; that is the property a byte-counting implementation
 * breaks silently, and it is why several cases below put a multi-byte
 * character before the offending token.
 */
#include <stdio.h>
#include <string.h>

#include "core/arena.h"
#include "core/str.h"
#include "lexer/lexer.h"
#include "seq/ast.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++checks;                                                           \
    if (!(cond)) {                                                      \
      (void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                             \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

/* Normalizes `text` and asserts that `code` was reported at (line, column). */
static void expect_diagnostic(SeqArena *arena, const char *text,
                              const char *code, size_t line, size_t column) {
  SeqDiagnostics d;
  if (seq_diagnostics_init(&d, arena) != kSeqOk) {
    ++failures;
    return;
  }
  SeqSourceText source = {0};
  (void)seq_normalize_source(arena, seq_str_from_cstr(text),
                             SEQ_STR_LIT("t.seq"), &source, &d);

  ++checks;
  bool found = false;
  for (size_t i = 0u; i < d.items.len; ++i) {
    const SeqDiagnostic *const item = &d.items.items[i];
    if (seq_str_eq_cstr(item->code, code) && item->location.line == line &&
        item->location.column == column) {
      found = true;
      break;
    }
  }
  if (!found) {
    (void)fprintf(stderr, "expected %s at %zu:%zu for %s\n  got:", code, line,
                  column, text);
    for (size_t i = 0u; i < d.items.len; ++i) {
      (void)fprintf(stderr, " %" SEQ_STR_FMT "@%zu:%zu",
                    SEQ_STR_ARG(d.items.items[i].code),
                    d.items.items[i].location.line,
                    d.items.items[i].location.column);
    }
    (void)fprintf(stderr, "\n");
    ++failures;
  }
}

/* Lexes `text` and asserts that `code` was reported at (line, column). */
static void expect_lex_diagnostic(SeqArena *arena, const char *text,
                                  const char *code, size_t line,
                                  size_t column) {
  SeqDiagnostics d;
  if (seq_diagnostics_init(&d, arena) != kSeqOk) {
    ++failures;
    return;
  }
  SeqSourceText source = {0};
  if (seq_normalize_source(arena, seq_str_from_cstr(text),
                           SEQ_STR_LIT("t.seq"), &source, &d) != kSeqOk) {
    ++failures;
    return;
  }
  SeqSourceLineVec lines;
  if (seq_lex(arena, source, &d, &lines) != kSeqOk) {
    ++failures;
    return;
  }

  ++checks;
  bool found = false;
  for (size_t i = 0u; i < d.items.len; ++i) {
    const SeqDiagnostic *const item = &d.items.items[i];
    if (seq_str_eq_cstr(item->code, code) && item->location.line == line &&
        item->location.column == column) {
      found = true;
      break;
    }
  }
  if (!found) {
    (void)fprintf(stderr, "expected %s at %zu:%zu for %s\n  got:", code, line,
                  column, text);
    for (size_t i = 0u; i < d.items.len; ++i) {
      (void)fprintf(stderr, " %" SEQ_STR_FMT "@%zu:%zu",
                    SEQ_STR_ARG(d.items.items[i].code),
                    d.items.items[i].location.line,
                    d.items.items[i].location.column);
    }
    (void)fprintf(stderr, "\n");
    ++failures;
  }
}

static void test_reserved_words(void) {
  CHECK(seq_is_reserved_word(SEQ_STR_LIT("model")));
  CHECK(seq_is_reserved_word(SEQ_STR_LIT("backend")));
  CHECK(seq_is_reserved_word(SEQ_STR_LIT("name")));
  CHECK(seq_is_reserved_word(SEQ_STR_LIT("step")));
  CHECK(seq_is_reserved_word(SEQ_STR_LIT("ask")));
  CHECK(!seq_is_reserved_word(SEQ_STR_LIT("models")));
  CHECK(!seq_is_reserved_word(SEQ_STR_LIT("mode")));
  CHECK(!seq_is_reserved_word(SEQ_STR_EMPTY));
  CHECK(!seq_is_reserved_word(SEQ_STR_LIT("Model")));
}

static void test_normalization(SeqArena *arena) {
  SeqDiagnostics d;
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  SeqSourceText source = {0};

  /* A byte-order mark is dropped, once. */
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("\xEF\xBB\xBFname = \"x\""),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_str_eq(source.text, SEQ_STR_LIT("name = \"x\"")));
  CHECK(seq_str_eq(source.path, SEQ_STR_LIT("t.seq")));
  CHECK(!seq_diagnostics_has_errors(&d));

  /* A second mark is content, not a mark, and is left alone. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena,
                             SEQ_STR_LIT("\xEF\xBB\xBF\xEF\xBB\xBFname"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_str_eq(source.text, SEQ_STR_LIT("\xEF\xBB\xBFname")));

  /* CRLF folds to LF. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("a\r\nb\r\n"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_str_eq(source.text, SEQ_STR_LIT("a\nb\n")));
  CHECK(!seq_diagnostics_has_errors(&d));

  /* Valid UTF-8 survives untouched. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("caf\xC3\xA9"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_str_eq(source.text, SEQ_STR_LIT("caf\xC3\xA9")));

  /* Each rejected byte, with its code and column. */
  expect_diagnostic(arena, "a\rb", "E0104", 1u, 2u);
  expect_diagnostic(arena, "a\tb", "E0103", 1u, 2u);
  expect_diagnostic(arena, "a\x01" "b", "E0102", 1u, 2u);
  expect_diagnostic(arena, "a\x7F" "b", "E0102", 1u, 2u);
  /* A NUL gets its own wording, since "control character 0x00" reads badly. */
  {
    SeqDiagnostics nul_d;
    CHECK(seq_diagnostics_init(&nul_d, arena) == kSeqOk);
    SeqSourceText nul_source = {0};
    (void)seq_normalize_source(arena, seq_str_from_bytes("a\0b", 3u),
                               SEQ_STR_LIT("t.seq"), &nul_source, &nul_d);
    CHECK(nul_d.items.len == 1u);
    CHECK(seq_str_eq(nul_d.items.items[0].code, SEQ_STR_LIT("E0102")));
    CHECK(seq_str_contains(nul_d.items.items[0].message,
                           SEQ_STR_LIT("NUL byte")));
  }
  expect_diagnostic(arena, "a\xFF" "b", "E0101", 1u, 2u);
  expect_diagnostic(arena, "a\xC0\xAF", "E0101", 1u, 2u);

  /* Columns count code points: the bad byte sits after a 2-byte character, so
   * a byte-counting lexer would report column 4 instead of 3. */
  expect_diagnostic(arena, "\xC3\xA9x\tz", "E0103", 1u, 3u);
  expect_diagnostic(arena, "\xF0\x9F\x92\xA9\tz", "E0103", 1u, 2u);

  /* Line numbers advance across newlines, including a lone CR. */
  expect_diagnostic(arena, "ok\nbad\there", "E0103", 2u, 4u);
  expect_diagnostic(arena, "a\rb\tc", "E0103", 2u, 2u);

  /* Over the size limit. The message names the limit, not the actual size. */
  {
    SeqDiagnostics big_d;
    CHECK(seq_diagnostics_init(&big_d, arena) == kSeqOk);
    void *memory = nullptr;
    CHECK(seq_arena_alloc(arena, SEQ_MAX_SOURCE_BYTES + 2u, &memory) == kSeqOk);
    memset(memory, 'a', SEQ_MAX_SOURCE_BYTES + 1u);
    SeqSourceText big_source = {0};
    CHECK(seq_normalize_source(
              arena, seq_str_from_bytes(memory, SEQ_MAX_SOURCE_BYTES + 1u),
              SEQ_STR_LIT("t.seq"), &big_source, &big_d) == kSeqErrMalformed);
    CHECK(big_d.items.len == 1u);
    CHECK(seq_str_eq(big_d.items.items[0].code, SEQ_STR_LIT("E0109")));
  }
  /* Exactly at the limit is accepted. */
  {
    SeqDiagnostics edge_d;
    CHECK(seq_diagnostics_init(&edge_d, arena) == kSeqOk);
    void *memory = nullptr;
    CHECK(seq_arena_alloc(arena, SEQ_MAX_SOURCE_BYTES + 1u, &memory) == kSeqOk);
    memset(memory, 'a', SEQ_MAX_SOURCE_BYTES);
    SeqSourceText edge_source = {0};
    CHECK(seq_normalize_source(
              arena, seq_str_from_bytes(memory, SEQ_MAX_SOURCE_BYTES),
              SEQ_STR_LIT("t.seq"), &edge_source, &edge_d) == kSeqOk);
  }
}

static void test_tokens(SeqArena *arena) {
  SeqDiagnostics d;
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  SeqSourceText source = {0};
  CHECK(seq_normalize_source(
            arena,
            SEQ_STR_LIT("model(\"u\")\n"
                        "\n"
                        "# a comment\n"
                        "name = \"hello\"   # trailing comment\n"
                        "step one():\n"
                        "    ask(\"do it\")\n"),
            SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);

  SeqSourceLineVec lines;
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(!seq_diagnostics_has_errors(&d));
  /* Blank and comment-only lines carry no indentation meaning and are not
   * reported, so four lines of six survive. */
  CHECK(lines.len == 4u);

  CHECK(lines.items[0].number == 1u);
  CHECK(lines.items[0].indent == 0u);
  CHECK(lines.items[0].tokens.len == 4u);
  CHECK(lines.items[0].tokens.items[0].kind == kSeqTokenIdentifier);
  CHECK(seq_str_eq(lines.items[0].tokens.items[0].text, SEQ_STR_LIT("model")));
  CHECK(lines.items[0].tokens.items[1].kind == kSeqTokenLeftParen);
  CHECK(lines.items[0].tokens.items[2].kind == kSeqTokenString);
  CHECK(seq_str_eq(lines.items[0].tokens.items[2].text, SEQ_STR_LIT("u")));
  CHECK(lines.items[0].tokens.items[3].kind == kSeqTokenRightParen);

  /* The line number is the real one, not the index. */
  CHECK(lines.items[1].number == 4u);
  CHECK(lines.items[1].tokens.len == 3u);
  CHECK(seq_str_eq(lines.items[1].tokens.items[2].text, SEQ_STR_LIT("hello")));

  CHECK(lines.items[3].number == 6u);
  CHECK(lines.items[3].indent == 4u);
  /* Indentation shifts the first column. */
  CHECK(lines.items[3].tokens.items[0].location.column == 5u);

  /* Every punctuation kind. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("a.b(c, d):e = 1"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(!seq_diagnostics_has_errors(&d));
  {
    const SeqTokenKind expected[] = {
        kSeqTokenIdentifier, kSeqTokenDot,       kSeqTokenIdentifier,
        kSeqTokenLeftParen,  kSeqTokenIdentifier, kSeqTokenComma,
        kSeqTokenIdentifier, kSeqTokenRightParen, kSeqTokenColon,
        kSeqTokenIdentifier, kSeqTokenEquals,     kSeqTokenNumber};
    CHECK(lines.items[0].tokens.len == SEQ_ARRAY_COUNT(expected));
    for (size_t i = 0u; i < lines.items[0].tokens.len &&
                        i < SEQ_ARRAY_COUNT(expected);
         ++i) {
      CHECK(lines.items[0].tokens.items[i].kind == expected[i]);
    }
  }

  /* String escapes are decoded; the token text is the value, not the
   * spelling. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena,
                             SEQ_STR_LIT("ask(\"a\\\"b\\\\c\\nd\\te\")"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(!seq_diagnostics_has_errors(&d));
  CHECK(seq_str_eq(lines.items[0].tokens.items[2].text,
                   SEQ_STR_LIT("a\"b\\c\nd\te")));

  /* A multi-byte character inside a string does not disturb later columns. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("ask(\"caf\xC3\xA9\") x"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(seq_str_eq(lines.items[0].tokens.items[2].text,
                   SEQ_STR_LIT("caf\xC3\xA9")));
  /* a s k ( " c a f e " ) _ x  puts the trailing x at column 13 when columns
   * count code points. A byte-counting lexer says 14, because the e acute is
   * two bytes, so this value is the discriminator between the two. */
  CHECK(lines.items[0].tokens.len == 5u);
  CHECK(lines.items[0].tokens.items[3].location.column == 11u);
  CHECK(lines.items[0].tokens.items[4].location.column == 13u);

  /* A number swallows trailing identifier characters and dots, so a malformed
   * literal is one bad token rather than several. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("x = 1.2.3abc"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(lines.items[0].tokens.len == 3u);
  CHECK(lines.items[0].tokens.items[2].kind == kSeqTokenNumber);
  CHECK(seq_str_eq(lines.items[0].tokens.items[2].text,
                   SEQ_STR_LIT("1.2.3abc")));

  /* An empty file lexes to no lines rather than failing. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_EMPTY, SEQ_STR_LIT("t.seq"),
                             &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(lines.len == 0u);

  /* So does a file of only blanks and comments. */
  CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
  CHECK(seq_normalize_source(arena, SEQ_STR_LIT("\n   \n# c\n\n"),
                             SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
  CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
  CHECK(lines.len == 0u);
}

static void test_lex_errors(SeqArena *arena) {
  /* Unterminated string, reported at the opening quote. */
  expect_lex_diagnostic(arena, "ask(\"open)", "E0105", 1u, 5u);
  expect_lex_diagnostic(arena, "x = \"a\\", "E0105", 1u, 5u);
  /* Unknown escape, reported at the backslash. */
  expect_lex_diagnostic(arena, "ask(\"a\\qb\")", "E0106", 1u, 7u);
  expect_lex_diagnostic(arena, "ask(\"\\z\")", "E0106", 1u, 6u);
  /* Unexpected character. */
  expect_lex_diagnostic(arena, "a ; b", "E0107", 1u, 3u);
  expect_lex_diagnostic(arena, "a @ b", "E0107", 1u, 3u);
  /* A non-ASCII character outside a string is unexpected, at the right
   * column. */
  expect_lex_diagnostic(arena, "a \xC3\xA9 b", "E0107", 1u, 3u);

  /* A line with a normalization error is reported once and not tokenized, so
   * a stray tab does not also produce token errors after it. */
  {
    SeqDiagnostics d;
    CHECK(seq_diagnostics_init(&d, arena) == kSeqOk);
    SeqSourceText source = {0};
    CHECK(seq_normalize_source(arena, SEQ_STR_LIT("a\t; b"),
                               SEQ_STR_LIT("t.seq"), &source, &d) == kSeqOk);
    SeqSourceLineVec lines;
    CHECK(seq_lex(arena, source, &d, &lines) == kSeqOk);
    CHECK(d.items.len == 1u);
    CHECK(seq_str_eq(d.items.items[0].code, SEQ_STR_LIT("E0103")));
    CHECK(lines.len == 1u);
    CHECK(lines.items[0].has_error);
    CHECK(lines.items[0].tokens.len == 0u);
  }
}

int main(void) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "lexer_test: arena init failed\n");
    return 1;
  }

  test_reserved_words();
  test_normalization(&arena);
  test_tokens(&arena);
  test_lex_errors(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "lexer_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("lexer_test: all %d checks passed\n", checks);
  return 0;
}
