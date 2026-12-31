/* Validator tests, checked against the E03xx codes in docs/language.md, plus
 * the end-to-end check entry points.
 *
 * Two behaviours get particular attention. The model URL parser is a security
 * check, not a convenience: it is what stops a model declaration pointing at
 * an arbitrary location, and its value becomes part of a cache directory
 * name. And the structural-finding suppression after a syntax error is what
 * keeps one typo from producing four extra "missing X" diagnostics.
 */
#include <stdio.h>

#include "core/arena.h"
#include "core/str.h"
#include "seq/ast.h"
#include "validation/validator.h"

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

static bool has_code(const SeqDiagnostics *d, const char *code) {
  for (size_t i = 0u; i < d->items.len; ++i) {
    if (seq_str_eq_cstr(d->items.items[i].code, code)) {
      return true;
    }
  }
  return false;
}

/* Runs the whole front end over `text`. */
static bool check_text(SeqArena *arena, const char *text, SeqDiagnostics *d,
                       SeqWorkflow *workflow, bool *valid) {
  if (seq_diagnostics_init(d, arena) != kSeqOk) {
    return false;
  }
  SeqSourceText source = {0};
  *workflow = (SeqWorkflow){0};
  return seq_check_source_text(arena, seq_str_from_cstr(text),
                               SEQ_STR_LIT("t.seq"), &source, d, workflow,
                               valid) == kSeqOk;
}

static void expect_code(SeqArena *arena, const char *text, const char *code) {
  SeqDiagnostics d;
  SeqWorkflow workflow;
  bool valid = false;
  if (!check_text(arena, text, &d, &workflow, &valid)) {
    ++checks;
    ++failures;
    (void)fprintf(stderr, "check failed for: %s\n", text);
    return;
  }
  ++checks;
  if (!has_code(&d, code)) {
    (void)fprintf(stderr, "expected %s for <<%s>>\n  got:", code, text);
    for (size_t i = 0u; i < d.items.len; ++i) {
      (void)fprintf(stderr, " %" SEQ_STR_FMT, SEQ_STR_ARG(d.items.items[i].code));
    }
    (void)fprintf(stderr, "\n");
    ++failures;
  }
}

/* A complete, valid workflow with the given body spliced in. */
#define VALID_HEADER                            \
  "model(\"https://huggingface.co/o/r\")\n"     \
  "backend.C()\n"                               \
  "name = \"proj\"\n"

static void test_project_names(void) {
  SeqStr reason = SEQ_STR_EMPTY;
  CHECK(seq_is_valid_project_name(SEQ_STR_LIT("a"), &reason));
  CHECK(seq_is_valid_project_name(SEQ_STR_LIT("_x"), &reason));
  CHECK(seq_is_valid_project_name(SEQ_STR_LIT("top3Company"), &reason));
  CHECK(seq_is_valid_project_name(SEQ_STR_LIT("a-b_c9"), &reason));

  CHECK(!seq_is_valid_project_name(SEQ_STR_EMPTY, &reason));
  CHECK(reason.len > 0u);
  /* Must not start with a digit or a hyphen: the name becomes a C identifier
   * prefix and a directory name. */
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("9lives"), &reason));
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("-x"), &reason));
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("a b"), &reason));
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("a/b"), &reason));
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("a.b"), &reason));
  CHECK(!seq_is_valid_project_name(SEQ_STR_LIT("caf\xC3\xA9"), &reason));
}

static void test_model_url(SeqArena *arena) {
  SeqModelRef model = {0};

  CHECK(seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o/r"),
                            &model));
  CHECK(seq_str_eq(model.owner, SEQ_STR_LIT("o")));
  CHECK(seq_str_eq(model.repo, SEQ_STR_LIT("r")));
  CHECK(model.revision.len == 0u);
  CHECK(model.server.len == 0u);

  CHECK(seq_parse_model_url(
      arena, SEQ_STR_LIT("https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B"),
      &model));
  CHECK(seq_str_eq(model.repo, SEQ_STR_LIT("Qwen2.5-Coder-1.5B")));

  /* The pinned-revision form. */
  CHECK(seq_parse_model_url(
      arena, SEQ_STR_LIT("https://huggingface.co/o/r/tree/abc123"), &model));
  CHECK(seq_str_eq(model.revision, SEQ_STR_LIT("abc123")));

  /* Everything else is refused. These are the cases that matter: each would
   * otherwise let a declaration name something other than a repository. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_EMPTY, &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/"),
                             &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o"),
                             &model));
  /* A trailing slash leaves an empty segment. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o/r/"),
                             &model));
  /* A doubled slash likewise. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o//r"),
                             &model));
  /* Extra segments, even with the right prefix. */
  CHECK(!seq_parse_model_url(
      arena, SEQ_STR_LIT("https://huggingface.co/o/r/blob/main"), &model));
  CHECK(!seq_parse_model_url(
      arena, SEQ_STR_LIT("https://huggingface.co/o/r/tree/a/b"), &model));
  /* "tree" is the only accepted third segment. */
  CHECK(!seq_parse_model_url(
      arena, SEQ_STR_LIT("https://huggingface.co/o/r/branch/main"), &model));
  /* Traversal in a segment: this value becomes part of a cache path. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/../r"),
                             &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o/.."),
                             &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/./r"),
                             &model));
  /* A different host, including one that merely starts the same way. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("http://huggingface.co/o/r"),
                             &model));
  CHECK(!seq_parse_model_url(arena,
                             SEQ_STR_LIT("https://huggingface.co.evil.com/o/r"),
                             &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://example.com/o/r"),
                             &model));
  /* Characters outside the segment set. */
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o/r?x"),
                             &model));
  CHECK(!seq_parse_model_url(arena, SEQ_STR_LIT("https://huggingface.co/o /r"),
                             &model));
}

static void test_valid_workflow(SeqArena *arena) {
  SeqDiagnostics d;
  SeqWorkflow workflow;
  bool valid = false;

  CHECK(check_text(arena,
                   VALID_HEADER
                   "step first():\n"
                   "    ask(\"do a\")\n",
                   &d, &workflow, &valid));
  CHECK(valid);
  CHECK(!seq_diagnostics_has_errors(&d));
  CHECK(seq_str_eq(workflow.name, SEQ_STR_LIT("proj")));
  CHECK(workflow.backend == kSeqBackendC);
  CHECK(seq_str_eq(workflow.model.owner, SEQ_STR_LIT("o")));
  CHECK(workflow.steps.len == 1u);
  CHECK(workflow.steps.items[0].asks.len == 1u);

  /* A pinned revision survives into the workflow. */
  CHECK(check_text(arena,
                   "model(\"https://huggingface.co/o/r/tree/v1\")\n"
                   "backend.C()\n"
                   "name = \"proj\"\n"
                   "step s():\n"
                   "    ask(\"x\")\n",
                   &d, &workflow, &valid));
  CHECK(valid);
  CHECK(seq_str_eq(workflow.model.revision, SEQ_STR_LIT("v1")));
}

static void test_rejects(SeqArena *arena) {
  /* Missing declarations. */
  expect_code(arena, "backend.C()\nname = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0301");
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nname = \"a\"\n"
              "step s():\n    ask(\"x\")\n",
              "E0302");
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nbackend.C()\n"
              "step s():\n    ask(\"x\")\n",
              "E0303");

  /* Duplicates, one diagnostic per extra declaration. */
  expect_code(arena,
              VALID_HEADER "model(\"https://huggingface.co/o/r\")\n"
                           "step s():\n    ask(\"x\")\n",
              "E0304");
  expect_code(arena,
              VALID_HEADER "backend.C()\nstep s():\n    ask(\"x\")\n",
              "E0304");
  expect_code(arena, VALID_HEADER "name = \"b\"\nstep s():\n    ask(\"x\")\n",
              "E0304");

  /* Backend support. Rust is planned, so it gets its own code. */
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nbackend.Rust()\n"
              "name = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0305");
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nbackend.Go()\n"
              "name = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0306");
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nbackend.C(fast)\n"
              "name = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0320");

  /* model() arity and argument type. */
  expect_code(arena,
              "model()\nbackend.C()\nname = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0307");
  expect_code(arena,
              "model(\"a\", \"b\", \"c\")\nbackend.C()\nname = \"a\"\n"
              "step s():\n    ask(\"x\")\n",
              "E0307");
  expect_code(arena,
              "model(repo)\nbackend.C()\nname = \"a\"\nstep s():\n"
              "    ask(\"x\")\n",
              "E0308");
  expect_code(arena,
              "model(\"   \")\nbackend.C()\nname = \"a\"\nstep s():\n"
              "    ask(\"x\")\n",
              "E0309");
  /* The reserved second argument. */
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\", \"http://x\")\n"
              "backend.C()\nname = \"a\"\nstep s():\n    ask(\"x\")\n",
              "E0310");
  expect_code(arena,
              "model(\"https://example.com/o/r\")\nbackend.C()\nname = \"a\"\n"
              "step s():\n    ask(\"x\")\n",
              "E0311");

  /* Name validity, with the too-long case separated out. */
  expect_code(arena,
              "model(\"https://huggingface.co/o/r\")\nbackend.C()\n"
              "name = \"9bad\"\nstep s():\n    ask(\"x\")\n",
              "E0312");
  {
    SeqStrBuf buf;
    SeqArena *a = arena;
    CHECK(seq_strbuf_init(&buf, a, 256u) == kSeqOk);
    CHECK(seq_strbuf_append_cstr(&buf,
                                 "model(\"https://huggingface.co/o/r\")\n"
                                 "backend.C()\nname = \"") == kSeqOk);
    for (size_t i = 0u; i <= SEQ_MAX_NAME_LENGTH; ++i) {
      CHECK(seq_strbuf_push(&buf, 'a') == kSeqOk);
    }
    CHECK(seq_strbuf_append_cstr(&buf, "\"\nstep s():\n    ask(\"x\")\n") ==
          kSeqOk);
    const char *text = nullptr;
    CHECK(seq_strbuf_to_cstr(&buf, &text) == kSeqOk);
    expect_code(arena, text, "E0313");
  }

  /* No steps, but only when the file has headers; a blank file is reported by
   * its missing headers alone. */
  expect_code(arena, VALID_HEADER, "E0314");

  /* Duplicate step names. */
  expect_code(arena,
              VALID_HEADER "step s():\n    ask(\"x\")\n"
                           "step s():\n    ask(\"y\")\n",
              "E0315");

  /* Prompt content and size. */
  expect_code(arena, VALID_HEADER "step s():\n    ask(\"   \")\n", "E0316");
  {
    SeqStrBuf buf;
    CHECK(seq_strbuf_init(&buf, arena, SEQ_MAX_PROMPT_BYTES + 256u) == kSeqOk);
    CHECK(seq_strbuf_append_cstr(&buf, VALID_HEADER
                                 "step s():\n    ask(\"") == kSeqOk);
    for (size_t i = 0u; i <= SEQ_MAX_PROMPT_BYTES; ++i) {
      CHECK(seq_strbuf_push(&buf, 'p') == kSeqOk);
    }
    CHECK(seq_strbuf_append_cstr(&buf, "\")\n") == kSeqOk);
    const char *text = nullptr;
    CHECK(seq_strbuf_to_cstr(&buf, &text) == kSeqOk);
    expect_code(arena, text, "E0317");
  }
}

static void test_limits(SeqArena *arena) {
  /* One step over the limit. */
  SeqStrBuf buf;
  CHECK(seq_strbuf_init(&buf, arena, 8192u) == kSeqOk);
  CHECK(seq_strbuf_append_cstr(&buf, VALID_HEADER) == kSeqOk);
  for (size_t i = 0u; i <= SEQ_MAX_STEPS; ++i) {
    CHECK(seq_strbuf_append_cstr(&buf, "step s") == kSeqOk);
    CHECK(seq_strbuf_append_u64(&buf, i) == kSeqOk);
    CHECK(seq_strbuf_append_cstr(&buf, "():\n    ask(\"x\")\n") == kSeqOk);
  }
  const char *text = nullptr;
  CHECK(seq_strbuf_to_cstr(&buf, &text) == kSeqOk);
  expect_code(arena, text, "E0318");

  /* Exactly at the limit is accepted. */
  CHECK(seq_strbuf_init(&buf, arena, 8192u) == kSeqOk);
  CHECK(seq_strbuf_append_cstr(&buf, VALID_HEADER) == kSeqOk);
  for (size_t i = 0u; i < SEQ_MAX_STEPS; ++i) {
    CHECK(seq_strbuf_append_cstr(&buf, "step s") == kSeqOk);
    CHECK(seq_strbuf_append_u64(&buf, i) == kSeqOk);
    CHECK(seq_strbuf_append_cstr(&buf, "():\n    ask(\"x\")\n") == kSeqOk);
  }
  CHECK(seq_strbuf_to_cstr(&buf, &text) == kSeqOk);
  {
    SeqDiagnostics d;
    SeqWorkflow workflow;
    bool valid = false;
    CHECK(check_text(arena, text, &d, &workflow, &valid));
    CHECK(valid);
    CHECK(workflow.steps.len == SEQ_MAX_STEPS);
  }

  /* One ask over the per-step limit. */
  CHECK(seq_strbuf_init(&buf, arena, 2048u) == kSeqOk);
  CHECK(seq_strbuf_append_cstr(&buf, VALID_HEADER "step s():\n") == kSeqOk);
  for (size_t i = 0u; i <= SEQ_MAX_ASKS_PER_STEP; ++i) {
    CHECK(seq_strbuf_append_cstr(&buf, "    ask(\"x\")\n") == kSeqOk);
  }
  CHECK(seq_strbuf_to_cstr(&buf, &text) == kSeqOk);
  expect_code(arena, text, "E0319");
}

static void test_structural_suppression(SeqArena *arena) {
  SeqDiagnostics d;
  SeqWorkflow workflow;
  bool valid = false;

  /* A syntax error leaves the tree incomplete. The four structural findings
   * would only restate it, so they are dropped; one typo, not five errors. */
  CHECK(check_text(arena, "step s(\n", &d, &workflow, &valid));
  CHECK(!valid);
  CHECK(!has_code(&d, "E0301"));
  CHECK(!has_code(&d, "E0302"));
  CHECK(!has_code(&d, "E0303"));
  CHECK(!has_code(&d, "E0314"));

  /* Non-structural findings still surface after a syntax error, so a bad name
   * is reported even though the file also failed to parse. */
  CHECK(check_text(arena,
                   "model(\"https://huggingface.co/o/r\")\n"
                   "backend.C()\n"
                   "name = \"9bad\"\n"
                   "step s(\n",
                   &d, &workflow, &valid));
  CHECK(!valid);
  CHECK(has_code(&d, "E0312"));

  /* With no syntax error the structural findings are reported normally. */
  CHECK(check_text(arena, "name = \"a\"\nstep s():\n    ask(\"x\")\n", &d,
                   &workflow, &valid));
  CHECK(!valid);
  CHECK(has_code(&d, "E0301"));
  CHECK(has_code(&d, "E0302"));

  /* A blank file reports its missing headers but not "no steps". */
  CHECK(check_text(arena, "", &d, &workflow, &valid));
  CHECK(!valid);
  CHECK(has_code(&d, "E0301"));
  CHECK(!has_code(&d, "E0314"));

  /* Unlexable input reports its lexical error and nothing structural. */
  CHECK(check_text(arena, "name = \"a\xFF\"\n", &d, &workflow, &valid));
  CHECK(!valid);
  CHECK(has_code(&d, "E0101"));
}

int main(void) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "validator_test: arena init failed\n");
    return 1;
  }

  test_project_names();
  test_model_url(&arena);
  test_valid_workflow(&arena);
  test_rejects(&arena);
  test_limits(&arena);
  test_structural_suppression(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "validator_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("validator_test: all %d checks passed\n", checks);
  return 0;
}
