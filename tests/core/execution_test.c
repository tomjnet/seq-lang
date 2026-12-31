/* Tests for the ported execution module: step records, test-output parsing,
 * abnormal-end descriptions, the run policy, and publishing.
 *
 * Publishing gets the most attention. It is the only part of seqc that writes
 * into a directory the user cares about, so every rule that keeps it from
 * overwriting something has a case here: a file seqc did not create, a file
 * somebody edited since, a directory in the way, a link in a parent, and an
 * output the plan did not declare.
 *
 * Takes the work directory as argv[1].
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/arena.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "execution/execution.h"
#include "planner/planner.h"
#include "project/project.h"
#include "support/config.h"
#include "support/sha256.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    ++checks;                                                          \
    if (!(cond)) {                                                     \
      (void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                            \
      ++failures;                                                      \
    }                                                                  \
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

#define CHECK_STR(actual, expected)                                   \
  do {                                                                \
    const SeqStr seq_a_ = (actual);                                   \
    const SeqStr seq_b_ = (expected);                                 \
    ++checks;                                                         \
    if (!seq_str_eq(seq_a_, seq_b_)) {                                \
      (void)fprintf(stderr,                                           \
                    "%s:%d: %s\n  expected: %" SEQ_STR_FMT            \
                    "\n  actual:   %" SEQ_STR_FMT "\n",               \
                    __FILE__, __LINE__, #actual, SEQ_STR_ARG(seq_b_), \
                    SEQ_STR_ARG(seq_a_));                             \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

#define FATAL(message) seq_panic(__FILE__, __LINE__, __func__, "%s", (message))

static SeqStr g_work = {.ptr = nullptr, .len = 0u};

/* --- Fixture plumbing ------------------------------------------------------ */

static const char *cstr(SeqArena *arena, SeqStr s) {
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, s, &text) != kSeqOk) {
    FATAL("execution_test: interior NUL in a path");
  }
  return text;
}

static SeqStr join(SeqArena *arena, SeqStr base, const char *relative) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, base.len + strlen(relative) + 2u) !=
          kSeqOk ||
      seq_strbuf_append(&buf, base) != kSeqOk ||
      seq_strbuf_push(&buf, '/') != kSeqOk ||
      seq_strbuf_append_cstr(&buf, relative) != kSeqOk) {
    FATAL("execution_test: out of memory");
  }
  const char *ignored = nullptr;
  if (seq_strbuf_to_cstr(&buf, &ignored) != kSeqOk) {
    FATAL("execution_test: out of memory");
  }
  return seq_strbuf_str(&buf);
}

static void make_dirs(SeqArena *arena, SeqStr path) {
  char buffer[4096];
  if (path.len + 1u > sizeof(buffer)) {
    FATAL("execution_test: fixture path too long");
  }
  memcpy(buffer, path.ptr, path.len);
  buffer[path.len] = '\0';
  for (size_t i = 1u; i <= path.len; ++i) {
    if (buffer[i] != '/' && buffer[i] != '\0') {
      continue;
    }
    const char saved = buffer[i];
    buffer[i] = '\0';
    if (mkdir(buffer, 0700) != 0 && errno != EEXIST) {
      (void)fprintf(stderr, "execution_test: mkdir %s failed\n", buffer);
      ++failures;
    }
    buffer[i] = saved;
  }
  (void)arena;
}

static void write_bytes(SeqArena *arena, SeqStr path, const char *text,
                        size_t len) {
  const int fd = open(cstr(arena, path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    (void)fprintf(stderr, "execution_test: cannot write %s\n",
                  cstr(arena, path));
    ++failures;
    return;
  }
  const ssize_t wrote = write(fd, text, len);
  if (wrote < 0 || (size_t)wrote != len) {
    ++failures;
  }
  (void)close(fd);
}

static void write_text(SeqArena *arena, SeqStr path, const char *text) {
  write_bytes(arena, path, text, strlen(text));
}

static bool exists(SeqArena *arena, SeqStr path) {
  struct stat info;
  return lstat(cstr(arena, path), &info) == 0;
}

static bool contents_equal(SeqArena *arena, SeqStr path, const char *expected) {
  char buffer[4096];
  const int fd = open(cstr(arena, path), O_RDONLY);
  if (fd < 0) {
    return false;
  }
  const ssize_t got = read(fd, buffer, sizeof(buffer));
  (void)close(fd);
  return got >= 0 && seq_str_eq(seq_str_from_bytes(buffer, (size_t)got),
                                seq_str_from_cstr(expected));
}

static void remove_tree(SeqArena *arena, SeqStr path) {
  SeqDir parent;
  if (seq_dir_open_root(cstr(arena, seq_path_parent(path)), &parent) !=
      kSeqOk) {
    return;
  }
  (void)seq_dir_remove_all(parent, seq_path_basename(path), arena);
  seq_dir_close(&parent);
}

/* --- Step records ----------------------------------------------------------- */

static void test_step_records(SeqArena *arena) {
  SeqStepRecordVec records;
  CHECK_STATUS(
      seq_parse_step_records(
          arena,
          SEQ_STR_LIT("begin 1 collect\n"
                      "message 1 read 12 rows\n"
                      "ok 1 collect\n"
                      "begin 2 report\n"
                      "fail 2 report 7\n"),
          &records),
      kSeqOk);
  CHECK(records.len == 2u);
  if (records.len == 2u) {
    CHECK(records.items[0].index == 1);
    CHECK_STR(records.items[0].name, SEQ_STR_LIT("collect"));
    CHECK_STR(records.items[0].status, SEQ_STR_LIT("ok"));
    CHECK_STR(records.items[0].message, SEQ_STR_LIT("read 12 rows"));
    CHECK(records.items[1].index == 2);
    CHECK_STR(records.items[1].status, SEQ_STR_LIT("failed"));
    CHECK(records.items[1].code == 7);
  }

  /* A step that began and never reported again is "running", which is how a
   * crash mid-step is distinguished from a clean failure. */
  CHECK_STATUS(seq_parse_step_records(arena, SEQ_STR_LIT("begin 1 collect\n"),
                                      &records),
               kSeqOk);
  CHECK(records.len == 1u);
  if (records.len == 1u) {
    CHECK_STR(records.items[0].status, SEQ_STR_LIT("running"));
  }

  /* The report comes from model-written code's runtime, so it is parsed
   * defensively: a short line, a bad index, an unknown verb, and a record for a
   * step that never began are all ignored rather than trusted. */
  CHECK_STATUS(
      seq_parse_step_records(arena,
                             SEQ_STR_LIT("garbage\n"
                                         "begin\n"
                                         "begin x collect\n"
                                         "begin 0 collect\n"
                                         "begin -1 collect\n"
                                         "ok 9 nothing\n"
                                         "whatever 1 collect\n"
                                         "\n"),
                             &records),
      kSeqOk);
  CHECK(records.len == 0u);

  /* A fail record with no code reports 0 rather than refusing the record. */
  CHECK_STATUS(seq_parse_step_records(
                   arena, SEQ_STR_LIT("begin 1 a\nfail 1 a\n"), &records),
               kSeqOk);
  CHECK(records.len == 1u);
  if (records.len == 1u) {
    CHECK_STR(records.items[0].status, SEQ_STR_LIT("failed"));
    CHECK(records.items[0].code == 0);
  }
}

static void test_google_test_output(SeqArena *arena) {
  SeqTestCaseResultVec cases;
  CHECK_STATUS(
      seq_parse_test_output(
          arena,
          SEQ_STR_LIT("[==========] Running 3 tests.\n"
                      "[ RUN      ] Suite.First\n"
                      "[       OK ] Suite.First (0 ms)\n"
                      "[ RUN      ] Suite.Second\n"
                      "[  FAILED  ] Suite.Second (1 ms)\n"
                      "[ RUN      ] Suite.Third\n"
                      "[       OK ] Suite.Third (0 ms)\n"
                      "[  FAILED  ] Suite.Second\n"
                      "\n1 FAILED TEST\n"),
          &cases),
      kSeqOk);
  /* The summary repeats the failed names; only the first result per test is
   * kept, so the count is the number of tests, not of lines. */
  CHECK(cases.len == 3u);
  if (cases.len == 3u) {
    CHECK_STR(cases.items[0].name, SEQ_STR_LIT("Suite.First"));
    CHECK(cases.items[0].passed);
    CHECK_STR(cases.items[1].name, SEQ_STR_LIT("Suite.Second"));
    CHECK(!cases.items[1].passed);
    CHECK(cases.items[2].passed);
  }

  /* A bracketed line that is not a result is not one. */
  CHECK_STATUS(
      seq_parse_test_output(
          arena, SEQ_STR_LIT("[  PASSED  ] 3 tests.\n[       OK ] nodot\n"),
          &cases),
      kSeqOk);
  CHECK(cases.len == 0u);

  CHECK_STATUS(seq_parse_test_output(arena, SEQ_STR_EMPTY, &cases),
               kSeqOk);
  CHECK(cases.len == 0u);
}

/* --- Abnormal endings --------------------------------------------------------- */

static void test_abnormal_end(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  SeqProcessResult result = {0};
  SeqStr text = SEQ_STR_EMPTY;

  /* A process that ran to completion is not abnormal, whatever its exit
   * status: a nonzero exit is the program's own answer. */
  result.launched = true;
  result.exit_code = 3;
  CHECK_STATUS(seq_describe_abnormal_end(arena, &result, &config, &text),
               kSeqOk);
  CHECK(seq_str_is_empty(text));

  result = (SeqProcessResult){0};
  result.launch_error = SEQ_STR_LIT("no such file");
  CHECK_STATUS(seq_describe_abnormal_end(arena, &result, &config, &text),
               kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("could not be started")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("no such file")));

  /* Every limit names the setting that governs it: "it was killed" on its own
   * is unactionable. */
  static const struct {
    bool timed_out;
    bool output_limit;
    int signal;
    const char *expect;
  } kCases[] = {
      {true, false, 0, "limits.wall_seconds"},
      {false, true, 0, "limits.output_mb"},
      {false, false, 24, "limits.cpu_seconds"},
      {false, false, 25, "limits.file_mb"},
      {false, false, 9, "SIGKILL"},
      {false, false, 11, "segmentation fault"},
      {false, false, 6, "aborted"},
      {false, false, 8, "arithmetic error"},
      {false, false, 31, "forbidden system call"},
      {false, false, 15, "terminated by signal 15"},
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kCases); ++i) {
    result = (SeqProcessResult){0};
    result.launched = true;
    result.timed_out = kCases[i].timed_out;
    result.output_limit_exceeded = kCases[i].output_limit;
    result.signal = kCases[i].signal;
    CHECK_STATUS(seq_describe_abnormal_end(arena, &result, &config, &text),
                 kSeqOk);
    ++checks;
    if (!seq_str_contains(text, seq_str_from_cstr(kCases[i].expect))) {
      (void)fprintf(stderr,
                    "%s:%d: signal %d: expected \"%s\", got %" SEQ_STR_FMT "\n",
                    __FILE__, __LINE__, kCases[i].signal, kCases[i].expect,
                    SEQ_STR_ARG(text));
      ++failures;
    }
  }

  result = (SeqProcessResult){0};
  result.launched = true;
  result.cancelled = true;
  CHECK_STATUS(seq_describe_abnormal_end(arena, &result, &config, &text),
               kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("cancelled")));
}

/* --- The run policy -------------------------------------------------------------- */

static void test_run_policy(SeqArena *arena) {
  const SeqStr root = join(arena, g_work, "policy");
  remove_tree(arena, root);
  make_dirs(arena, join(arena, root, "input"));
  make_dirs(arena, join(arena, root, "staging"));
  const SeqStr binary = join(arena, root, "demo.bin");
  const SeqStr staging = join(arena, root, "staging");
  const SeqStr input = join(arena, root, "input");
  write_text(arena, binary, "not really a binary\n");

  SeqSandboxPolicy policy;
  CHECK_STATUS(
      seq_run_sandbox_policy(arena, binary, staging, input, &policy), kSeqOk);
  /* A generated program never needs a subprocess. */
  CHECK(!policy.allow_process_creation);
  CHECK(policy.read_exec.len == 1u);
  CHECK(policy.read_write.len == 1u);
  CHECK(policy.read_only.len == 1u);
  if (policy.read_exec.len == 1u) {
    CHECK_STR(policy.read_exec.items[0], binary);
  }
  if (policy.read_write.len == 1u) {
    CHECK_STR(policy.read_write.items[0], staging);
  }

  /* A missing input/ grants nothing rather than failing: a workflow may have no
   * inputs, and granting a path that does not exist would be the wrong
   * direction anyway. */
  CHECK_STATUS(seq_run_sandbox_policy(arena, binary, staging,
                                      join(arena, root, "absent"), &policy),
               kSeqOk);
  CHECK(policy.read_only.len == 0u);

  remove_tree(arena, root);
}

/* --- Publishing -------------------------------------------------------------------
 *
 * The fixtures build a project with a staging directory under
 * output/temp/runs/r1/staging, which is where a real run puts it. */

typedef struct Fixture {
  SeqStr root;
  SeqStr staging;
  SeqProjectPaths paths;
} Fixture;

static Fixture make_fixture(SeqArena *arena, const char *name) {
  Fixture fixture;
  fixture.root = join(arena, g_work, name);
  remove_tree(arena, fixture.root);
  make_dirs(arena, join(arena, fixture.root, "src"));
  make_dirs(arena, join(arena, fixture.root, "input"));
  make_dirs(arena, join(arena, fixture.root, "output/temp/runs/r1/staging"));
  write_text(arena, join(arena, fixture.root, "src/main.seq"),
             "name = \"demo\"\n");
  fixture.staging = SEQ_STR_LIT("output/temp/runs/r1/staging");
  if (seq_project_paths_for_root(arena, fixture.root, &fixture.paths) !=
      kSeqOk) {
    FATAL("execution_test: out of memory");
  }
  return fixture;
}

static SeqStr staged_path(SeqArena *arena, const Fixture *fixture,
                          const char *relative) {
  return join(arena, join(arena, fixture->root,
                          "output/temp/runs/r1/staging"),
              relative);
}

/* A plan declaring the given outputs. `kinds` and `finals` run in parallel. */
static SeqPlan make_plan(SeqArena *arena, const char *const *paths,
                         const char *const *kinds, const bool *finals,
                         size_t count) {
  SeqPlan plan;
  if (seq_plan_init(&plan, arena) != kSeqOk) {
    FATAL("execution_test: out of memory");
  }
  for (size_t i = 0u; i < count; ++i) {
    SeqPlanOutput *slot = nullptr;
    if (SEQ_VEC_PUSH(&plan.outputs, &slot) != kSeqOk) {
      FATAL("execution_test: out of memory");
    }
    slot->path = seq_str_from_cstr(paths[i]);
    slot->kind = seq_str_from_cstr(kinds[i]);
    slot->final_artifact = finals[i];
  }
  return plan;
}

static void test_publish_happy_path(SeqArena *arena) {
  Fixture fixture = make_fixture(arena, "publish");
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  write_text(arena, staged_path(arena, &fixture, "report.txt"), "total 42\n");
  make_dirs(arena, staged_path(arena, &fixture, "charts"));
  write_bytes(arena, staged_path(arena, &fixture, "charts/top.png"),
              "\x89PNG\r\n\x1a\n\x00\x01", 10u);
  /* A file the plan did not declare stays in staging. */
  write_text(arena, staged_path(arena, &fixture, "scratch.tmp"), "junk\n");

  static const char *const kPaths[2] = {"report.txt", "charts/top.png"};
  static const char *const kKinds[2] = {"text", "png"};
  static const bool kFinals[2] = {true, true};
  const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 2u);

  SeqPublishOutcome outcome;
  CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                        &fixture.paths, false, &config,
                                        &outcome),
               kSeqOk);
  CHECK(outcome.ok);
  CHECK(seq_str_is_empty(outcome.error));
  CHECK(outcome.published.len == 2u);
  CHECK(outcome.undeclared.len == 1u);
  if (outcome.undeclared.len == 1u) {
    CHECK_STR(outcome.undeclared.items[0], SEQ_STR_LIT("scratch.tmp"));
  }
  CHECK(exists(arena, join(arena, fixture.root, "output/report.txt")));
  CHECK(exists(arena, join(arena, fixture.root, "output/charts/top.png")));
  /* Undeclared files are kept, not published. */
  CHECK(!exists(arena, join(arena, fixture.root, "output/scratch.tmp")));
  CHECK(exists(arena, staged_path(arena, &fixture, "scratch.tmp")));
  /* The record of what seqc published is what makes a rerun decidable. */
  CHECK(exists(arena, join(arena, fixture.root, "output/temp/published.json")));
  if (outcome.published.len == 2u) {
    CHECK(outcome.published.items[0].size == 9u);
    CHECK(seq_sha256_is_hex(outcome.published.items[0].sha256));
    CHECK(outcome.published.items[0].final_artifact);
  }

  /* A rerun may replace what seqc published while the hash still matches. */
  write_text(arena, staged_path(arena, &fixture, "report.txt"), "total 43\n");
  write_bytes(arena, staged_path(arena, &fixture, "charts/top.png"),
              "\x89PNG\r\n\x1a\n\x00\x02", 10u);
  CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                        &fixture.paths, false, &config,
                                        &outcome),
               kSeqOk);
  CHECK(outcome.ok);
  CHECK(contents_equal(arena, join(arena, fixture.root, "output/report.txt"),
                       "total 43\n"));

  remove_tree(arena, fixture.root);
}

static void test_publish_validates_outputs(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  static const char *const kKinds[1] = {"text"};
  static const bool kFinals[1] = {true};

  /* A declared output that was not produced. */
  {
    Fixture fixture = make_fixture(arena, "missing-output");
    static const char *const kPaths[1] = {"report.txt"};
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(!outcome.filesystem_failure);
    CHECK(seq_str_contains(outcome.error, SEQ_STR_LIT("was not produced")));
    remove_tree(arena, fixture.root);
  }

  /* An empty one: a zero-byte result is almost always a bug, and publishing it
   * would look like success. */
  {
    Fixture fixture = make_fixture(arena, "empty-output");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "");
    static const char *const kPaths[1] = {"report.txt"};
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(seq_str_contains(outcome.error, SEQ_STR_LIT("is empty")));
    remove_tree(arena, fixture.root);
  }

  /* A declared PNG that is not a PNG. */
  {
    Fixture fixture = make_fixture(arena, "bad-png");
    write_text(arena, staged_path(arena, &fixture, "chart.png"), "not a png\n");
    static const char *const kPaths[1] = {"chart.png"};
    static const char *const kPngKinds[1] = {"png"};
    const SeqPlan plan = make_plan(arena, kPaths, kPngKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(seq_str_contains(outcome.error, SEQ_STR_LIT("is not a PNG file")));
    remove_tree(arena, fixture.root);
  }

  /* A declared text output that is not valid UTF-8. */
  {
    Fixture fixture = make_fixture(arena, "bad-text");
    write_bytes(arena, staged_path(arena, &fixture, "report.txt"),
                "bad \xff\xfe\n", 7u);
    static const char *const kPaths[1] = {"report.txt"};
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(seq_str_contains(outcome.error, SEQ_STR_LIT("not valid UTF-8")));
    remove_tree(arena, fixture.root);
  }

  /* Anything that is not a regular file or a directory. A symlink in staging
   * would be published as whatever it points at. */
  {
    Fixture fixture = make_fixture(arena, "staged-link");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "ok\n");
    if (symlink("/etc/passwd",
                cstr(arena, staged_path(arena, &fixture, "link"))) != 0) {
      FATAL("execution_test: cannot create the fixture symlink");
    }
    static const char *const kPaths[1] = {"report.txt"};
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("not a regular file")));
    CHECK(!exists(arena, join(arena, fixture.root, "output/report.txt")));
    remove_tree(arena, fixture.root);
  }

  /* The staging size limit. */
  {
    Fixture fixture = make_fixture(arena, "too-big");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "ok\n");
    SeqConfig small;
    CHECK_STATUS(seq_config_defaults(&small, arena), kSeqOk);
    CHECK_STATUS(seq_config_set(&small, SEQ_STR_LIT("limits.staging_mb"),
                                SEQ_STR_LIT("0")),
                 kSeqOk);
    static const char *const kPaths[1] = {"report.txt"};
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &small,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("limits.staging_mb")));
    remove_tree(arena, fixture.root);
  }
}

static void test_publish_collision_rules(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  static const char *const kPaths[1] = {"report.txt"};
  static const char *const kKinds[1] = {"text"};
  static const bool kFinals[1] = {true};

  /* A file seqc did not create is never overwritten without --force. */
  {
    Fixture fixture = make_fixture(arena, "collide-foreign");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "new\n");
    make_dirs(arena, join(arena, fixture.root, "output"));
    write_text(arena, join(arena, fixture.root, "output/report.txt"),
               "the user's own file\n");
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);

    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(outcome.filesystem_failure);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("was not created by seqc")));
    CHECK(seq_str_contains(outcome.error, SEQ_STR_LIT("--force")));
    CHECK(contents_equal(arena,
                         join(arena, fixture.root, "output/report.txt"),
                         "the user's own file\n"));

    /* --force replaces it, which is the user saying they meant to. */
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, true, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(outcome.ok);
    CHECK(contents_equal(arena,
                         join(arena, fixture.root, "output/report.txt"),
                         "new\n"));
    remove_tree(arena, fixture.root);
  }

  /* A file seqc published and somebody then edited is refused too: the record
   * says seqc wrote it, but the hash says it is no longer what seqc wrote. */
  {
    Fixture fixture = make_fixture(arena, "collide-edited");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "first\n");
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(outcome.ok);

    write_text(arena, join(arena, fixture.root, "output/report.txt"),
               "edited by hand\n");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "second\n");
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(outcome.filesystem_failure);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("was modified after seqc created it")));
    CHECK(contents_equal(arena,
                         join(arena, fixture.root, "output/report.txt"),
                         "edited by hand\n"));
    remove_tree(arena, fixture.root);
  }

  /* A directory where a file should go. */
  {
    Fixture fixture = make_fixture(arena, "collide-dir");
    write_text(arena, staged_path(arena, &fixture, "report.txt"), "new\n");
    make_dirs(arena, join(arena, fixture.root, "output/report.txt"));
    const SeqPlan plan = make_plan(arena, kPaths, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(outcome.filesystem_failure);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("a directory with that name exists")));
    remove_tree(arena, fixture.root);
  }

  /* A parent component in output/ that is a file, not a directory: publishing
   * must stay inside output/, and a link or a file in the way is how it would
   * not. */
  {
    Fixture fixture = make_fixture(arena, "collide-parent");
    make_dirs(arena, staged_path(arena, &fixture, "charts"));
    write_text(arena, staged_path(arena, &fixture, "charts/top.txt"), "new\n");
    make_dirs(arena, join(arena, fixture.root, "output"));
    write_text(arena, join(arena, fixture.root, "output/charts"), "not a dir\n");
    static const char *const kNested[1] = {"charts/top.txt"};
    const SeqPlan plan = make_plan(arena, kNested, kKinds, kFinals, 1u);
    SeqPublishOutcome outcome;
    CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                          &fixture.paths, false, &config,
                                          &outcome),
                 kSeqOk);
    CHECK(!outcome.ok);
    CHECK(outcome.filesystem_failure);
    CHECK(seq_str_contains(outcome.error,
                           SEQ_STR_LIT("is not a directory")));
    remove_tree(arena, fixture.root);
  }
}

/* A console-only workflow declares no outputs, and that is not a failure. */
static void test_publish_console_only(SeqArena *arena) {
  Fixture fixture = make_fixture(arena, "console-only");
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  SeqPlan plan;
  CHECK_STATUS(seq_plan_init(&plan, arena), kSeqOk);

  SeqPublishOutcome outcome;
  CHECK_STATUS(seq_validate_and_publish(arena, &plan, fixture.staging,
                                        &fixture.paths, false, &config,
                                        &outcome),
               kSeqOk);
  CHECK(outcome.ok);
  CHECK(outcome.published.len == 0u);
  CHECK(outcome.undeclared.len == 0u);
  /* No published file means no record to write. */
  CHECK(!exists(arena, join(arena, fixture.root, "output/temp/published.json")));

  remove_tree(arena, fixture.root);
}

int main(int argc, char *argv[]) {
  if (argc < 2) {
    (void)fprintf(stderr, "usage: %s <work-directory>\n", argv[0]);
    return 2;
  }

  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "execution_test: cannot create an arena\n");
    return 1;
  }
  g_work = seq_str_from_cstr(argv[1]);

  test_step_records(&arena);
  test_google_test_output(&arena);
  test_abnormal_end(&arena);
  test_run_policy(&arena);
  test_publish_happy_path(&arena);
  test_publish_validates_outputs(&arena);
  test_publish_collision_rules(&arena);
  test_publish_console_only(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "%d of %d checks failed\n", failures, checks);
    return 1;
  }
  (void)printf("all %d checks passed\n", checks);
  return 0;
}
