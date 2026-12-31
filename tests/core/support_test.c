/* Tests for the ported support layer: util, diagnostics, json, config.
 *
 * The JSON rejection cases carry the most weight. That parser reads model
 * output, which is the most hostile input seqc handles, and a parser that is
 * lenient in the wrong place disagrees with the schema validator about what a
 * response says.
 */
#include <stdio.h>
#include <string.h>

#include "core/arena.h"
#include "support/config.h"
#include "support/diagnostics.h"
#include "support/json.h"
#include "support/util.h"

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

#define CHECK_STATUS(expr, expected)                                      \
  do {                                                                    \
    const SeqStatus seq_actual_ = (expr);                                 \
    ++checks;                                                             \
    if (seq_actual_ != (expected)) {                                      \
      (void)fprintf(stderr, "%s:%d: %s: expected %s, got %s\n", __FILE__, \
                    __LINE__, #expr, seq_status_name(expected),           \
                    seq_status_name(seq_actual_));                        \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

/* --- util ----------------------------------------------------------------- */

static void test_util(SeqArena *arena) {
  SeqStrVec parts;
  CHECK_STATUS(seq_vec_init(&parts, arena, 0u), kSeqOk);
  SeqStr joined = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_str_join(arena, &parts, SEQ_STR_LIT(", "), &joined), kSeqOk);
  CHECK(joined.len == 0u);

  const char *const words[] = {"a", "bb", "ccc"};
  for (size_t i = 0u; i < 3u; ++i) {
    SeqStr *slot = nullptr;
    CHECK_STATUS(SEQ_VEC_PUSH(&parts, &slot), kSeqOk);
    *slot = seq_str_from_cstr(words[i]);
  }
  CHECK_STATUS(seq_str_join(arena, &parts, SEQ_STR_LIT(", "), &joined), kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("a, bb, ccc")));
  CHECK_STATUS(seq_str_join(arena, &parts, SEQ_STR_EMPTY, &joined), kSeqOk);
  CHECK(seq_str_eq(joined, SEQ_STR_LIT("abbccc")));

  SeqStr upper = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_str_ascii_upper(arena, SEQ_STR_LIT("aB9_\xC3\xA9"), &upper),
               kSeqOk);
  CHECK(seq_str_eq(upper, SEQ_STR_LIT("AB9_\xC3\xA9")));

  SeqStrVec lines;
  CHECK_STATUS(seq_str_split_lines(arena, SEQ_STR_LIT("a\nb\nc"), &lines),
               kSeqOk);
  CHECK(lines.len == 3u);
  /* A trailing newline terminates the last line rather than starting an empty
   * one, so a file ending in "\n" has the count a reader expects. */
  CHECK_STATUS(seq_str_split_lines(arena, SEQ_STR_LIT("a\nb\n"), &lines),
               kSeqOk);
  CHECK(lines.len == 2u);
  CHECK_STATUS(seq_str_split_lines(arena, SEQ_STR_EMPTY, &lines), kSeqOk);
  CHECK(lines.len == 0u);
  CHECK_STATUS(seq_str_split_lines(arena, SEQ_STR_LIT("\n"), &lines), kSeqOk);
  CHECK(lines.len == 1u);

  char stamp[32];
  const size_t written = seq_timestamp_utc(stamp, sizeof stamp);
  CHECK(written == 20u);
  /* 2026-12-31T12:34:56Z: fixed width, fixed separators, always Z. Run
   * identifiers sort by this, so the shape is load-bearing. */
  CHECK(stamp[4] == '-' && stamp[7] == '-' && stamp[10] == 'T');
  CHECK(stamp[13] == ':' && stamp[16] == ':' && stamp[19] == 'Z');

  SeqStr relative = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_path_relative_to(arena, SEQ_STR_LIT("output/temp/a.c"),
                                    SEQ_STR_LIT("output"), &relative),
               kSeqOk);
  CHECK(seq_str_eq(relative, SEQ_STR_LIT("temp/a.c")));
  CHECK_STATUS(seq_path_relative_to(arena, SEQ_STR_LIT("output/a"),
                                    SEQ_STR_LIT("output/"), &relative),
               kSeqOk);
  CHECK(seq_str_eq(relative, SEQ_STR_LIT("a")));
  /* A shared prefix that is not a component boundary must not match, or
   * "output2/x" would be reported as "2/x". */
  CHECK_STATUS(seq_path_relative_to(arena, SEQ_STR_LIT("output2/x"),
                                    SEQ_STR_LIT("output"), &relative),
               kSeqOk);
  CHECK(seq_str_eq(relative, SEQ_STR_LIT("output2/x")));
  CHECK_STATUS(seq_path_relative_to(arena, SEQ_STR_LIT("elsewhere/x"),
                                    SEQ_STR_LIT("output"), &relative),
               kSeqOk);
  CHECK(seq_str_eq(relative, SEQ_STR_LIT("elsewhere/x")));

  SeqStr exe = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_executable_path(arena, &exe), kSeqOk);
  CHECK(exe.len > 0u);
}

/* --- diagnostics ---------------------------------------------------------- */

static void test_diagnostics(SeqArena *arena) {
  const SeqSourceText source = {.path = SEQ_STR_LIT("src/main.seq"),
                                .text = SEQ_STR_LIT("line one\nline two\nthree")};

  CHECK(seq_str_eq(seq_source_line(source, 1u), SEQ_STR_LIT("line one")));
  CHECK(seq_str_eq(seq_source_line(source, 2u), SEQ_STR_LIT("line two")));
  CHECK(seq_str_eq(seq_source_line(source, 3u), SEQ_STR_LIT("three")));
  CHECK(seq_source_line(source, 0u).len == 0u);
  CHECK(seq_source_line(source, 4u).len == 0u);

  SeqDiagnostics d;
  CHECK_STATUS(seq_diagnostics_init(&d, arena), kSeqOk);
  CHECK(!seq_diagnostics_has_errors(&d));

  /* Recorded out of order on purpose: printing must sort by position. */
  CHECK_STATUS(seq_diagnostics_error(&d, SEQ_STR_LIT("E0302"),
                                     (SeqSourceLocation){.line = 2u,
                                                         .column = 3u},
                                     SEQ_STR_LIT("second"), SEQ_STR_EMPTY),
               kSeqOk);
  CHECK_STATUS(seq_diagnostics_error(&d, SEQ_STR_LIT("E0301"),
                                     (SeqSourceLocation){.line = 1u,
                                                         .column = 1u},
                                     SEQ_STR_LIT("first"),
                                     SEQ_STR_LIT("try this")),
               kSeqOk);
  CHECK(seq_diagnostics_has_errors(&d));
  CHECK(seq_diagnostics_count(&d) == 2u);

  /* The message is copied, so a caller may reuse its buffer. */
  {
    unsigned char scratch[16];
    memcpy(scratch, "transient", 9u);
    CHECK_STATUS(seq_diagnostics_error(&d, SEQ_STR_LIT("E0303"),
                                       (SeqSourceLocation){.line = 3u,
                                                           .column = 1u},
                                       seq_str_from_bytes(scratch, 9u),
                                       SEQ_STR_EMPTY),
                 kSeqOk);
    memset(scratch, 'X', sizeof scratch);
    CHECK(seq_str_eq(d.items.items[2].message, SEQ_STR_LIT("transient")));
  }

  FILE *const sink = fopen("/dev/null", "w");
  if (sink != nullptr) {
    CHECK_STATUS(seq_diagnostics_print(&d, sink, source, false), kSeqOk);
    CHECK_STATUS(seq_diagnostics_print(&d, sink, source, true), kSeqOk);
    (void)fclose(sink);
  }
  /* Printing must not reorder what the caller recorded. */
  CHECK(seq_str_eq(d.items.items[0].code, SEQ_STR_LIT("E0302")));
}

/* --- json ----------------------------------------------------------------- */

static void expect_json_error(SeqArena *arena, const char *text,
                              const char *label) {
  SeqJson *value = nullptr;
  SeqStr error = SEQ_STR_EMPTY;
  const SeqStatus status =
      seq_json_parse(arena, seq_str_from_cstr(text), 0u, &value, &error);
  ++checks;
  if (status == kSeqOk) {
    (void)fprintf(stderr, "json: expected a rejection for %s: %s\n", label,
                  text);
    ++failures;
  }
}

static void test_json(SeqArena *arena) {
  SeqJson *value = nullptr;
  SeqStr error = SEQ_STR_EMPTY;

  /* Accepted. */
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("null"), 0u, &value, &error),
               kSeqOk);
  CHECK(value->type == kSeqJsonNull);
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT(" true "), 0u, &value, &error),
               kSeqOk);
  CHECK(value->type == kSeqJsonBool && value->boolean);
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("-42"), 0u, &value, &error),
               kSeqOk);
  CHECK(value->is_integer && value->integer == -42);
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("1.5e3"), 0u, &value, &error),
               kSeqOk);
  CHECK(!value->is_integer && value->number > 1499.0 && value->number < 1501.0);
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("[]"), 0u, &value, &error),
               kSeqOk);
  CHECK(value->type == kSeqJsonArray && seq_json_length(value) == 0u);
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("{}"), 0u, &value, &error),
               kSeqOk);
  CHECK(value->type == kSeqJsonObject);

  CHECK_STATUS(
      seq_json_parse(arena,
                     SEQ_STR_LIT("{\"a\":1,\"b\":[true,null],\"c\":\"x\"}"), 0u,
                     &value, &error),
      kSeqOk);
  CHECK(seq_json_length(value) == 3u);
  CHECK(seq_json_get_int(value, SEQ_STR_LIT("a"), -1) == 1);
  CHECK(seq_str_eq(seq_json_get_string(value, SEQ_STR_LIT("c"), SEQ_STR_EMPTY),
                   SEQ_STR_LIT("x")));
  /* A wrong type yields the fallback, not a wrong value. */
  CHECK(seq_json_get_int(value, SEQ_STR_LIT("c"), -1) == -1);
  CHECK(seq_json_get_int(value, SEQ_STR_LIT("absent"), -1) == -1);
  CHECK(seq_json_find(value, SEQ_STR_LIT("absent")) == nullptr);
  {
    const SeqJson *const array = seq_json_find(value, SEQ_STR_LIT("b"));
    CHECK(seq_json_length(array) == 2u);
    CHECK(seq_json_at(array, 0u)->boolean);
    /* Out of range reports absence instead of reading past the end. */
    CHECK(seq_json_at(array, 2u) == nullptr);
  }

  /* Escapes, including a surrogate pair. */
  CHECK_STATUS(seq_json_parse(arena,
                              SEQ_STR_LIT("\"a\\\"b\\\\c\\n\\t\\u00e9\""), 0u,
                              &value, &error),
               kSeqOk);
  CHECK(seq_str_eq(value->string, SEQ_STR_LIT("a\"b\\c\n\t\xC3\xA9")));
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("\"\\ud83d\\udca9\""), 0u,
                              &value, &error),
               kSeqOk);
  CHECK(seq_str_eq(value->string, SEQ_STR_LIT("\xF0\x9F\x92\xA9")));
  /* Whatever comes out of a \u escape must be valid UTF-8. */
  CHECK(seq_str_is_valid_utf8(value->string));

  /* Rejected. Each of these is something a lenient parser would wave through
   * and the schema validator would then disagree about. */
  expect_json_error(arena, "", "empty document");
  expect_json_error(arena, "{", "unterminated object");
  expect_json_error(arena, "[1,]", "trailing comma in array");
  expect_json_error(arena, "{\"a\":1,}", "trailing comma in object");
  expect_json_error(arena, "{a:1}", "unquoted key");
  expect_json_error(arena, "{'a':1}", "single quotes");
  expect_json_error(arena, "01", "leading zero");
  expect_json_error(arena, "1.", "missing fraction digits");
  expect_json_error(arena, ".5", "missing integer part");
  expect_json_error(arena, "1e", "missing exponent digits");
  expect_json_error(arena, "+1", "leading plus");
  expect_json_error(arena, "NaN", "NaN");
  expect_json_error(arena, "Infinity", "Infinity");
  /* A magnitude that overflows a double would be written back as "inf", which
   * this parser rejects, so a manifest holding one could not be re-read.
   * Found in M12 by the round-trip property in tests/fuzz/fuzz_json.c. */
  expect_json_error(arena, "1e400", "overflows to infinity");
  expect_json_error(arena, "-1e400", "underflows to minus infinity");
  expect_json_error(arena, "nul", "truncated literal");
  expect_json_error(arena, "true false", "trailing content");
  expect_json_error(arena, "// comment\n1", "comment");
  expect_json_error(arena, "\"unterminated", "unterminated string");
  expect_json_error(arena, "\"a\\qb\"", "invalid escape");
  expect_json_error(arena, "\"\\u00\"", "truncated \\u escape");
  expect_json_error(arena, "\"\\uzzzz\"", "non-hex \\u escape");
  /* A lone surrogate would decode to bytes that are not valid UTF-8. */
  expect_json_error(arena, "\"\\ud83d\"", "lone high surrogate");
  expect_json_error(arena, "\"\\udca9\"", "lone low surrogate");
  expect_json_error(arena, "\"\\ud83dx\"", "high surrogate not followed by \\u");
  expect_json_error(arena, "\"a\nb\"", "raw newline in string");
  expect_json_error(arena, "{\"a\" 1}", "missing colon");

  /* The depth limit is what stops a nested document exhausting the stack. */
  {
    SeqStrBuf deep;
    CHECK_STATUS(seq_strbuf_init(&deep, arena, 512u), kSeqOk);
    for (size_t i = 0u; i < 200u; ++i) {
      CHECK_STATUS(seq_strbuf_push(&deep, '['), kSeqOk);
    }
    for (size_t i = 0u; i < 200u; ++i) {
      CHECK_STATUS(seq_strbuf_push(&deep, ']'), kSeqOk);
    }
    CHECK_STATUS(
        seq_json_parse(arena, seq_strbuf_str(&deep), 0u, &value, &error),
        kSeqErrMalformed);
    CHECK(error.len > 0u);
  }
  /* Just inside the limit still parses. */
  {
    SeqStrBuf ok;
    CHECK_STATUS(seq_strbuf_init(&ok, arena, 256u), kSeqOk);
    for (size_t i = 0u; i < SEQ_JSON_MAX_DEPTH; ++i) {
      CHECK_STATUS(seq_strbuf_push(&ok, '['), kSeqOk);
    }
    for (size_t i = 0u; i < SEQ_JSON_MAX_DEPTH; ++i) {
      CHECK_STATUS(seq_strbuf_push(&ok, ']'), kSeqOk);
    }
    CHECK_STATUS(seq_json_parse(arena, seq_strbuf_str(&ok), 0u, &value, &error),
                 kSeqOk);
  }

  /* The size limit is checked before parsing starts. */
  CHECK_STATUS(seq_json_parse(arena, SEQ_STR_LIT("[1,2,3]"), 4u, &value,
                              &error),
               kSeqErrLimit);

  /* Round-trip, including the control-character escaping the writer owes the
   * reader: anything it emits must parse back. */
  {
    SeqJson *object = nullptr;
    CHECK_STATUS(seq_json_new_object(arena, &object), kSeqOk);
    SeqJson *child = nullptr;
    CHECK_STATUS(seq_json_new_string(arena, SEQ_STR_LIT("tab\there\nand\x01"),
                                     &child),
                 kSeqOk);
    CHECK_STATUS(seq_json_set(arena, object, SEQ_STR_LIT("text"), child),
                 kSeqOk);
    CHECK_STATUS(seq_json_new_int(arena, -7, &child), kSeqOk);
    CHECK_STATUS(seq_json_set(arena, object, SEQ_STR_LIT("n"), child), kSeqOk);

    SeqStr dumped = SEQ_STR_EMPTY;
    CHECK_STATUS(seq_json_dump(arena, object, 0u, &dumped), kSeqOk);
    SeqJson *reparsed = nullptr;
    CHECK_STATUS(seq_json_parse(arena, dumped, 0u, &reparsed, &error), kSeqOk);
    CHECK(seq_str_eq(
        seq_json_get_string(reparsed, SEQ_STR_LIT("text"), SEQ_STR_EMPTY),
        SEQ_STR_LIT("tab\there\nand\x01")));
    CHECK(seq_json_get_int(reparsed, SEQ_STR_LIT("n"), 0) == -7);

    /* Indented output must parse back the same. */
    CHECK_STATUS(seq_json_dump(arena, object, 2u, &dumped), kSeqOk);
    CHECK_STATUS(seq_json_parse(arena, dumped, 0u, &reparsed, &error), kSeqOk);
    CHECK(seq_json_get_int(reparsed, SEQ_STR_LIT("n"), 0) == -7);

    /* Setting an existing key replaces in place, preserving insertion order,
     * which manifests and the build cache depend on. */
    CHECK_STATUS(seq_json_new_int(arena, 9, &child), kSeqOk);
    CHECK_STATUS(seq_json_set(arena, object, SEQ_STR_LIT("text"), child),
                 kSeqOk);
    CHECK(seq_json_length(object) == 2u);
    CHECK(seq_str_eq(object->members[0].key, SEQ_STR_LIT("text")));
  }

  /* Pushing to a non-array and setting on a non-object are caller errors. */
  {
    SeqJson *scalar = nullptr;
    CHECK_STATUS(seq_json_new_int(arena, 1, &scalar), kSeqOk);
    SeqJson *other = nullptr;
    CHECK_STATUS(seq_json_new_int(arena, 2, &other), kSeqOk);
    CHECK_STATUS(seq_json_push(arena, scalar, other), kSeqErrInvalidArgument);
    CHECK_STATUS(seq_json_set(arena, scalar, SEQ_STR_LIT("k"), other),
                 kSeqErrInvalidArgument);
  }
}

/* --- config --------------------------------------------------------------- */

static void test_config(SeqArena *arena) {
  size_t count = 0u;
  const SeqSetting *const settings = seq_settings_all(&count);
  CHECK(count > 30u);
  CHECK(settings != nullptr);
  CHECK(seq_settings_find(SEQ_STR_LIT("limits.cpu_seconds")) != nullptr);
  CHECK(seq_settings_find(SEQ_STR_LIT("model.adapter")) != nullptr);
  CHECK(seq_settings_find(SEQ_STR_LIT("no.such.setting")) == nullptr);
  /* Every description must be present, or `seqc --settings` prints a blank. */
  for (size_t i = 0u; i < count; ++i) {
    CHECK(settings[i].key != nullptr && settings[i].key[0] != '\0');
    CHECK(settings[i].description != nullptr &&
          settings[i].description[0] != '\0');
  }

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK(seq_str_eq(seq_config_get(&config, SEQ_STR_LIT("model.adapter")),
                   SEQ_STR_LIT("llama-server")));
  CHECK(seq_config_get_int(&config, SEQ_STR_LIT("limits.cpu_seconds")) == 30);
  CHECK(seq_config_get(&config, SEQ_STR_LIT("no.such.setting")).len == 0u);

  SeqStr env = SEQ_STR_EMPTY;
  CHECK_STATUS(
      seq_config_env_name(arena, SEQ_STR_LIT("limits.cpu_seconds"), &env),
      kSeqOk);
  CHECK(seq_str_eq(env, SEQ_STR_LIT("SEQC_LIMITS_CPU_SECONDS")));

  /* The TOML subset. */
  SeqConfigMap parsed;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_config_parse_toml(
                   arena,
                   SEQ_STR_LIT("# a comment\n"
                               "[model]\n"
                               "adapter = \"fake\"\n"
                               "seed = 7   # trailing comment\n"
                               "\n"
                               "[limits]\n"
                               "cpu_seconds = 5\n"),
                   &parsed, &error),
               kSeqOk);
  CHECK(SEQ_MAP_LEN(&parsed) == 3u);
  {
    const SeqStr *const adapter =
        SEQ_MAP_GET(&parsed, SEQ_STR_LIT("model.adapter"));
    CHECK(adapter != nullptr && seq_str_eq(*adapter, SEQ_STR_LIT("fake")));
    const SeqStr *const seed = SEQ_MAP_GET(&parsed, SEQ_STR_LIT("model.seed"));
    CHECK(seed != nullptr && seq_str_eq(*seed, SEQ_STR_LIT("7")));
  }

  /* Escapes inside a quoted value. */
  CHECK_STATUS(seq_config_parse_toml(
                   arena, SEQ_STR_LIT("[a]\nk = \"x\\ty\\nz\\\"q\\\\\"\n"),
                   &parsed, &error),
               kSeqOk);
  {
    const SeqStr *const v = SEQ_MAP_GET(&parsed, SEQ_STR_LIT("a.k"));
    CHECK(v != nullptr && seq_str_eq(*v, SEQ_STR_LIT("x\ty\nz\"q\\")));
  }

  /* Rejected, each with a line number in the message. */
  const char *const bad[] = {
      "[model\n",                 /* unterminated header */
      "[]\n",                     /* empty section name */
      "[a]\nnovalue\n",           /* no equals */
      "[a]\n = 1\n",              /* missing key */
      "[a]\nk =\n",               /* missing value */
      "[a]\nk = \"unterminated\n",
      "[a]\nk = \"bad\\qescape\"\n",
      "[a]\nk = \"x\" junk\n",
      "[a]\nk = notanumber\n",
      "[a]\nk = 1.5\n",           /* the subset has no floats */
      /* Not valid UTF-8: an unpaired surrogate in a quoted value. A setting
       * reaches diagnostics and the build manifest, and a manifest is JSON,
       * which has to be UTF-8. Found in M12 by tests/fuzz/fuzz_config.c. */
      "[a]\nk = \"\xED\xA0\x80\"\n",
      "[\xFF]\nk = 1\n",
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(bad); ++i) {
    error = SEQ_STR_EMPTY;
    ++checks;
    if (seq_config_parse_toml(arena, seq_str_from_cstr(bad[i]), &parsed,
                              &error) == kSeqOk) {
      (void)fprintf(stderr, "config: expected a rejection for: %s", bad[i]);
      ++failures;
    } else if (error.len == 0u) {
      (void)fprintf(stderr, "config: no message for: %s", bad[i]);
      ++failures;
    }
  }

  /* Resolution order: file below --set. The environment layer is skipped by
   * passing no lookup, so a stray SEQC_* variable cannot change the result. */
  {
    SeqStrVec overrides;
    CHECK_STATUS(seq_vec_init(&overrides, arena, 0u), kSeqOk);
    SeqStr *slot = nullptr;
    CHECK_STATUS(SEQ_VEC_PUSH(&overrides, &slot), kSeqOk);
    *slot = SEQ_STR_LIT("model.seed=99");

    SeqConfig resolved;
    CHECK_STATUS(seq_config_load(&resolved, arena, &overrides,
                                 SEQ_STR_LIT("[model]\nseed = 7\n"
                                             "adapter = \"fake\"\n"),
                                 nullptr, nullptr, &error),
                 kSeqOk);
    /* --set wins over the file. */
    CHECK(seq_config_get_int(&resolved, SEQ_STR_LIT("model.seed")) == 99);
    /* The file wins over the default. */
    CHECK(seq_str_eq(seq_config_get(&resolved, SEQ_STR_LIT("model.adapter")),
                     SEQ_STR_LIT("fake")));
    /* Untouched settings keep their default. */
    CHECK(seq_config_get_int(&resolved, SEQ_STR_LIT("limits.cpu_seconds")) ==
          30);
  }

  /* An unknown key is an error, never ignored: a typo that silently did
   * nothing would leave the user believing a limit was raised. */
  {
    SeqStrVec overrides;
    CHECK_STATUS(seq_vec_init(&overrides, arena, 0u), kSeqOk);
    SeqStr *slot = nullptr;
    CHECK_STATUS(SEQ_VEC_PUSH(&overrides, &slot), kSeqOk);
    *slot = SEQ_STR_LIT("limits.cpu_second=5");

    SeqConfig resolved;
    error = SEQ_STR_EMPTY;
    CHECK_STATUS(seq_config_load(&resolved, arena, &overrides, SEQ_STR_EMPTY,
                                 nullptr, nullptr, &error),
                 kSeqErrInvalidArgument);
    CHECK(error.len > 0u);

    *SEQ_VEC_AT(&overrides, 0u) = SEQ_STR_LIT("no-equals-here");
    CHECK_STATUS(seq_config_load(&resolved, arena, &overrides, SEQ_STR_EMPTY,
                                 nullptr, nullptr, &error),
                 kSeqErrInvalidArgument);

    SeqConfig from_file;
    CHECK_STATUS(seq_config_load(&from_file, arena, nullptr,
                                 SEQ_STR_LIT("[model]\nnope = 1\n"), nullptr,
                                 nullptr, &error),
                 kSeqErrInvalidArgument);
  }

  SeqStr path = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_config_file_path(arena, &path), kSeqOk);
  CHECK(seq_str_ends_with(path, SEQ_STR_LIT("seqc/config.toml")));
  CHECK_STATUS(seq_config_cache_dir(arena, &path), kSeqOk);
  CHECK(seq_str_ends_with(path, SEQ_STR_LIT("seqc")));
}

int main(void) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "support_test: arena init failed\n");
    return 1;
  }

  test_util(&arena);
  test_diagnostics(&arena);
  test_json(&arena);
  test_config(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "support_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("support_test: all %d checks passed\n", checks);
  return 0;
}
