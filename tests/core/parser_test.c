/* Parser tests, checked against the E02xx codes in docs/language.md.
 *
 * The recovery behaviour matters as much as the codes. One mistake must
 * produce one diagnostic: a step whose body failed to parse is not also
 * reported as empty, and indented lines after a broken header are not also
 * reported as stray indentation. Those rules are what keep a single typo from
 * producing a page of errors, and they are easy to break while refactoring.
 */
#include <stdio.h>

#include "core/arena.h"
#include "core/str.h"
#include "lexer/lexer.h"
#include "parser/parser.h"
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

/* Lexes and parses `text`, returning the diagnostics and the program. */
static bool run(SeqArena *arena, const char *text, SeqDiagnostics *d,
                SeqProgram *program) {
  if (seq_diagnostics_init(d, arena) != kSeqOk) {
    return false;
  }
  SeqSourceText source = {0};
  if (seq_normalize_source(arena, seq_str_from_cstr(text),
                           SEQ_STR_LIT("t.seq"), &source, d) != kSeqOk) {
    return false;
  }
  SeqSourceLineVec lines;
  if (seq_lex(arena, source, d, &lines) != kSeqOk) {
    return false;
  }
  return seq_parse(arena, &lines, d, program) == kSeqOk;
}

static bool has_code(const SeqDiagnostics *d, const char *code) {
  for (size_t i = 0u; i < d->items.len; ++i) {
    if (seq_str_eq_cstr(d->items.items[i].code, code)) {
      return true;
    }
  }
  return false;
}

/* Asserts that `code` is reported for `text`, and prints what was actually
 * reported when it is not. */
static void expect_code(SeqArena *arena, const char *text, const char *code) {
  SeqDiagnostics d;
  SeqProgram program = {0};
  if (!run(arena, text, &d, &program)) {
    ++checks;
    ++failures;
    (void)fprintf(stderr, "run failed for: %s\n", text);
    return;
  }
  ++checks;
  if (!has_code(&d, code)) {
    (void)fprintf(stderr, "expected %s for <<%s>>\n  got:", code, text);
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

static void test_accepts(SeqArena *arena) {
  SeqDiagnostics d;
  SeqProgram program = {0};
  CHECK(run(arena,
            "model(\"https://huggingface.co/o/r\")\n"
            "backend.C()\n"
            "name = \"hello\"\n"
            "\n"
            "step first():\n"
            "    ask(\"do a\")\n"
            "    ask(\"do b\")\n"
            "\n"
            "step second():\n"
            "    ask(\"do c\")\n",
            &d, &program));
  CHECK(!seq_diagnostics_has_errors(&d));
  CHECK(program.models.len == 1u);
  CHECK(program.backends.len == 1u);
  CHECK(program.names.len == 1u);
  CHECK(program.steps.len == 2u);

  CHECK(program.models.items[0].arguments.len == 1u);
  CHECK(program.models.items[0].arguments.items[0].kind == kSeqArgumentString);
  CHECK(seq_str_eq(program.models.items[0].arguments.items[0].value,
                   SEQ_STR_LIT("https://huggingface.co/o/r")));
  CHECK(seq_str_eq(program.backends.items[0].selector, SEQ_STR_LIT("C")));
  CHECK(program.backends.items[0].arguments.len == 0u);
  CHECK(seq_str_eq(program.names.items[0].value, SEQ_STR_LIT("hello")));

  CHECK(seq_str_eq(program.steps.items[0].name, SEQ_STR_LIT("first")));
  CHECK(program.steps.items[0].asks.len == 2u);
  CHECK(seq_str_eq(program.steps.items[0].asks.items[0].prompt,
                   SEQ_STR_LIT("do a")));
  CHECK(seq_str_eq(program.steps.items[1].name, SEQ_STR_LIT("second")));
  CHECK(program.steps.items[1].asks.len == 1u);

  /* Locations are recorded for the validator's diagnostics. */
  CHECK(program.steps.items[0].location.line == 5u);
  CHECK(program.steps.items[0].name_location.column == 6u);
  CHECK(program.steps.items[1].location.line == 9u);

  /* The parser records duplicates rather than suppressing them, so the
   * validator can report each one at its own location. */
  CHECK(run(arena,
            "name = \"a\"\n"
            "name = \"b\"\n"
            "step s():\n"
            "    ask(\"x\")\n",
            &d, &program));
  CHECK(program.names.len == 2u);
  CHECK(!has_code(&d, "E0201"));

  /* Arguments that are not strings are recorded as kSeqArgumentOther, for the
   * validator to reject with a precise message. */
  CHECK(run(arena,
            "backend.C(fast, 3)\n"
            "step s():\n"
            "    ask(\"x\")\n",
            &d, &program));
  CHECK(program.backends.items[0].arguments.len == 2u);
  CHECK(program.backends.items[0].arguments.items[0].kind ==
        kSeqArgumentOther);
  CHECK(program.backends.items[0].arguments.items[1].kind ==
        kSeqArgumentOther);
}

static void test_rejects(SeqArena *arena) {
  /* E0201 expected/unknown declaration. */
  expect_code(arena, "wat\n", "E0201");
  expect_code(arena, "\"a string\"\n", "E0201");
  expect_code(arena, "model\n", "E0201");
  expect_code(arena, "model(\"a\" extra)\n", "E0201");
  expect_code(arena, "name = \"a\" extra\n", "E0201");

  /* E0202/E0203: a call written as an assignment. */
  expect_code(arena, "model = \"u\"\n", "E0202");
  expect_code(arena, "backend = \"C\"\n", "E0203");

  /* E0204: ask without parentheses. */
  expect_code(arena,
              "step s():\n"
              "    ask \"x\"\n",
              "E0204");

  /* E0205: a header after the first step. */
  expect_code(arena,
              "step s():\n"
              "    ask(\"x\")\n"
              "name = \"late\"\n",
              "E0205");
  expect_code(arena,
              "step s():\n"
              "    ask(\"x\")\n"
              "model(\"u\")\n",
              "E0205");

  /* E0206: ask at the top level. */
  expect_code(arena, "ask(\"x\")\n", "E0206");

  /* E0207: indentation with no step open. */
  expect_code(arena, "    ask(\"x\")\n", "E0207");
  expect_code(arena,
              "name = \"a\"\n"
              "    ask(\"x\")\n",
              "E0207");

  /* E0208: a reserved word as a step name. */
  expect_code(arena, "step model():\n", "E0208");
  expect_code(arena, "step ask():\n", "E0208");

  /* E0209: a step with no ask. */
  expect_code(arena, "step s():\n", "E0209");
  expect_code(arena,
              "step s():\n"
              "step t():\n"
              "    ask(\"x\")\n",
              "E0209");

  /* E0108: indentation that is neither 0 nor 4. */
  expect_code(arena,
              "step s():\n"
              "  ask(\"x\")\n",
              "E0108");
  expect_code(arena,
              "step s():\n"
              "        ask(\"x\")\n",
              "E0108");

  /* E0211: a step with parameters. */
  expect_code(arena, "step s(x):\n", "E0211");

  /* E0212: a non-ask statement inside a step. */
  expect_code(arena,
              "step s():\n"
              "    name = \"x\"\n",
              "E0212");

  /* E0213: ask arity and argument type. */
  expect_code(arena,
              "step s():\n"
              "    ask()\n",
              "E0213");
  expect_code(arena,
              "step s():\n"
              "    ask(\"a\", \"b\")\n",
              "E0213");
  expect_code(arena,
              "step s():\n"
              "    ask(3)\n",
              "E0213");

  /* Missing punctuation in a step header. */
  expect_code(arena, "step s()\n", "E0201");
  expect_code(arena, "step s(\n", "E0201");
  expect_code(arena, "step ():\n", "E0201");
}

static void test_recovery(SeqArena *arena) {
  SeqDiagnostics d;
  SeqProgram program = {0};

  /* A step whose body failed to parse is not also reported as empty: one
   * mistake, one diagnostic. */
  CHECK(run(arena,
            "step s():\n"
            "    ask()\n",
            &d, &program));
  CHECK(has_code(&d, "E0213"));
  CHECK(!has_code(&d, "E0209"));

  /* Same for a body line with a lexical error. */
  CHECK(run(arena,
            "step s():\n"
            "    ask(\"unterminated)\n",
            &d, &program));
  CHECK(has_code(&d, "E0105"));
  CHECK(!has_code(&d, "E0209"));

  /* Same for a body line with bad indentation. */
  CHECK(run(arena,
            "step s():\n"
            "  ask(\"x\")\n",
            &d, &program));
  CHECK(has_code(&d, "E0108"));
  CHECK(!has_code(&d, "E0209"));

  /* Indented lines after a broken header are not reported as stray
   * indentation, because the header is the real mistake. */
  CHECK(run(arena,
            "step s(\n"
            "    ask(\"x\")\n",
            &d, &program));
  CHECK(!has_code(&d, "E0207"));

  /* A good step after a bad one still parses, so one bad step does not hide
   * the rest of the file. */
  CHECK(run(arena,
            "step bad(\n"
            "step good():\n"
            "    ask(\"x\")\n",
            &d, &program));
  CHECK(program.steps.len == 1u);
  CHECK(seq_str_eq(program.steps.items[0].name, SEQ_STR_LIT("good")));
  CHECK(program.steps.items[0].asks.len == 1u);

  /* A top-level line closes an open step, so a later indented line is stray. */
  CHECK(run(arena,
            "step s():\n"
            "    ask(\"x\")\n"
            "name = \"a\"\n"
            "    ask(\"y\")\n",
            &d, &program));
  CHECK(has_code(&d, "E0207"));
  CHECK(program.steps.items[0].asks.len == 1u);

  /* An empty file parses to an empty program without diagnostics; the
   * validator is what reports the missing declarations. */
  CHECK(run(arena, "", &d, &program));
  CHECK(!seq_diagnostics_has_errors(&d));
  CHECK(program.steps.len == 0u);
  CHECK(program.models.len == 0u);

  /* Comments and blank lines never reach the parser. */
  CHECK(run(arena,
            "# just a comment\n"
            "\n"
            "   \n",
            &d, &program));
  CHECK(!seq_diagnostics_has_errors(&d));
  CHECK(program.steps.len == 0u);
}

int main(void) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "parser_test: arena init failed\n");
    return 1;
  }

  test_accepts(&arena);
  test_rejects(&arena);
  test_recovery(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "parser_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("parser_test: all %d checks passed\n", checks);
  return 0;
}
