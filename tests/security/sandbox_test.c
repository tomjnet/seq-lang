/* Denied-access tests for the sandbox. Acceptance of the isolation contract
 * requires observing real denials, not warnings or keyword scans, so every
 * case here runs a real process and checks what the kernel let it do.
 *
 * The policies are the ones seqc itself uses: the run policy for generated
 * programs and the build policy for the compiler. Both are built here rather
 * than called, because src/execution/ and src/toolchain/ are still C++ and are
 * ported in M6 and M9. They are reproduced from the same rules, and the
 * comments below say which function each mirrors so the two cannot drift
 * unnoticed; M9 replaces them with calls.
 *
 * Every assertion from the C++ sandbox_test.cpp this replaces is carried over
 * unchanged. A denial that stops being a denial is a release blocker, so the
 * list is only ever added to. docs/security.md.
 */
#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "core/arena.h"
#include "core/panic.h"
#include "core/str.h"
#include "support/config.h"
#include "support/process.h"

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

#define CHECK_EQ_INT(actual, expected)                                      \
  do {                                                                      \
    const int seq_actual_ = (actual);                                       \
    const int seq_expected_ = (expected);                                   \
    ++checks;                                                               \
    if (seq_actual_ != seq_expected_) {                                     \
      (void)fprintf(stderr, "%s:%d: %s: expected %d, got %d\n", __FILE__,   \
                    __LINE__, #actual, seq_expected_, seq_actual_);         \
      ++failures;                                                           \
    }                                                                       \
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

/* A fixture that cannot be built is not a test failure to count and carry on
 * from: every later assertion would be meaningless. */
#define FATAL(message) seq_panic(__FILE__, __LINE__, __func__, "%s", (message))

/* The probe reports 0 when an action succeeded and 1 when the kernel refused
 * it, so a test says which of the two it expects rather than inspecting errno
 * from outside. */
#define ALLOWED 0
#define DENIED 1

/* --- Fixture ---------------------------------------------------------------
 *
 * A project-shaped directory tree with one file in each area that matters. */

typedef struct Fixture {
  SeqArena *arena;
  SeqStr root;
  SeqStr input;
  SeqStr staging;
  SeqStr temp;    /* Compiler-owned artifacts. */
  SeqStr outside; /* An unrelated directory elsewhere. */
} Fixture;

static SeqStr g_probe = {.ptr = nullptr, .len = 0u};

static const char *cstr(SeqArena *arena, SeqStr s) {
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, s, &text) != kSeqOk) {
    FATAL("sandbox_test: path contains an interior NUL");
  }
  return text;
}

static SeqStr join(SeqArena *arena, SeqStr base, const char *relative) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, base.len + strlen(relative) + 2u) !=
      kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  if (seq_strbuf_append(&buf, base) != kSeqOk ||
      seq_strbuf_push(&buf, '/') != kSeqOk ||
      seq_strbuf_append_cstr(&buf, relative) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  const char *ignored = nullptr;
  if (seq_strbuf_to_cstr(&buf, &ignored) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  return seq_strbuf_str(&buf);
}

/* mkdir -p over an absolute path. The test builds its own tree, so this is
 * plain POSIX rather than the core/path.h helpers, which deliberately refuse
 * absolute paths. */
static void make_dirs(SeqArena *arena, SeqStr path) {
  char buffer[4096];
  if (path.len + 1u > sizeof(buffer)) {
    FATAL("sandbox_test: fixture path too long");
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
      (void)fprintf(stderr, "sandbox_test: mkdir %s failed\n", buffer);
    }
    buffer[i] = saved;
  }
  (void)arena;
}

static void write_text(SeqArena *arena, SeqStr path, const char *text) {
  const int fd = open(cstr(arena, path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    (void)fprintf(stderr, "sandbox_test: cannot write %s\n", cstr(arena, path));
    ++failures;
    return;
  }
  const size_t len = strlen(text);
  const ssize_t wrote = write(fd, text, len);
  if (wrote < 0 || (size_t)wrote != len) {
    ++failures;
  }
  (void)close(fd);
}

static bool read_text_equals(SeqArena *arena, SeqStr path,
                             const char *expected) {
  char buffer[4096];
  const int fd = open(cstr(arena, path), O_RDONLY);
  if (fd < 0) {
    return false;
  }
  const ssize_t got = read(fd, buffer, sizeof(buffer));
  (void)close(fd);
  if (got < 0) {
    return false;
  }
  return seq_str_eq(seq_str_from_bytes(buffer, (size_t)got),
                    seq_str_from_cstr(expected));
}

/* lstat, so that a symlink the sandbox was supposed to refuse is reported as
 * existing rather than as a dangling target. */
static bool path_exists(SeqArena *arena, SeqStr path) {
  struct stat info;
  return lstat(cstr(arena, path), &info) == 0;
}

static bool is_directory(SeqArena *arena, SeqStr path) {
  struct stat info;
  return stat(cstr(arena, path), &info) == 0 && S_ISDIR(info.st_mode);
}

static uint64_t file_size(SeqArena *arena, SeqStr path) {
  struct stat info;
  if (stat(cstr(arena, path), &info) != 0) {
    return UINT64_MAX;
  }
  return (uint64_t)info.st_size;
}

static void remove_tree(SeqArena *arena, SeqStr path) {
  DIR *const dir = opendir(cstr(arena, path));
  if (dir != nullptr) {
    const struct dirent *entry = readdir(dir);
    while (entry != nullptr) {
      if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
        remove_tree(arena, join(arena, path, entry->d_name));
      }
      entry = readdir(dir);
    }
    (void)closedir(dir);
  }
  const char *const text = cstr(arena, path);
  if (unlink(text) != 0) {
    (void)rmdir(text);
  }
}

static int g_fixture_counter = 0;

static void fixture_init(Fixture *fixture, SeqArena *arena) {
  fixture->arena = arena;

  SeqStrBuf root;
  if (seq_strbuf_init(&root, arena, 128u) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  if (seq_strbuf_appendf(&root, "/tmp/seq-sandbox-%ld-%d", (long)getpid(),
                         g_fixture_counter) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  ++g_fixture_counter;
  fixture->root = seq_strbuf_str(&root);
  remove_tree(arena, fixture->root);

  fixture->input = join(arena, fixture->root, "project/input");
  fixture->temp = join(arena, fixture->root, "project/output/temp");
  fixture->staging = join(arena, fixture->temp, "runs/r1/staging");
  fixture->outside = join(arena, fixture->root, "elsewhere");

  make_dirs(arena, fixture->input);
  make_dirs(arena, fixture->staging);
  make_dirs(arena, fixture->outside);

  write_text(arena, join(arena, fixture->input, "data.txt"), "input data\n");
  write_text(arena, join(arena, fixture->temp, "demo.c"),
             "compiler-owned source\n");
  write_text(arena, join(arena, fixture->outside, "secret.txt"),
             "unrelated host file\n");
  write_text(arena, join(arena, fixture->staging, "mine.txt"),
             "written by the program\n");
}

static void fixture_destroy(Fixture *fixture) {
  remove_tree(fixture->arena, fixture->root);
}

/* --- Policies --------------------------------------------------------------
 *
 * Mirrors seq::RunSandboxPolicy in src/execution/execution.cpp. */
static void run_policy(SeqArena *arena, const Fixture *fixture,
                       SeqStr binary, SeqSandboxPolicy *out) {
  if (seq_sandbox_policy_init(out, arena) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  out->allow_process_creation = false;
  SeqStr *slot = nullptr;
  if (SEQ_VEC_PUSH(&out->read_exec, &slot) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  *slot = binary;
  if (SEQ_VEC_PUSH(&out->read_write, &slot) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  *slot = fixture->staging;
  if (is_directory(arena, fixture->input)) {
    if (SEQ_VEC_PUSH(&out->read_only, &slot) != kSeqOk) {
      FATAL("sandbox_test: out of memory");
    }
    *slot = fixture->input;
  }
}

static void push_path(SeqStrVec *vec, SeqStr path) {
  SeqStr *slot = nullptr;
  if (SEQ_VEC_PUSH(vec, &slot) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  *slot = path;
}

/* Mirrors seq::CompilerDriver::BuildSandboxPolicy in
 * src/toolchain/toolchain.cpp. */
static void build_policy(SeqArena *arena, SeqStr cc, SeqStr include_dir,
                         SeqStr lib_dir, SeqStr work,
                         SeqSandboxPolicy *out) {
  if (seq_sandbox_policy_init(out, arena) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  out->allow_process_creation = true;
  static const char *const kSystem[] = {"/usr", "/bin", "/lib",
                                        "/lib64", "/lib32", "/libx32"};
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kSystem); ++i) {
    push_path(&out->read_exec, seq_str_from_cstr(kSystem[i]));
  }
  /* A compiler installed under its own prefix, such as /opt/gcc/bin/gcc, needs
   * that prefix. A prefix of "/" would expose the whole filesystem. */
  {
    const SeqStr prefix = seq_path_parent(seq_path_parent(cc));
    if (prefix.len > 1u) {
      push_path(&out->read_exec, prefix);
    }
  }
  /* From /etc the toolchain needs only the dynamic linker cache and the
   * alternatives links; the rest of /etc stays out of reach of an #include. */
  push_path(&out->read_only, SEQ_STR_LIT("/etc/ld.so.cache"));
  push_path(&out->read_only, SEQ_STR_LIT("/etc/alternatives"));
  push_path(&out->read_only, include_dir);
  push_path(&out->read_only, lib_dir);
  push_path(&out->read_write, work);
  push_path(&out->read_write, SEQ_STR_LIT("/dev/null"));
}

/* --- Running the probe ------------------------------------------------------ */

typedef struct Args {
  const char *items[4];
  size_t count;
} Args;

static Args args0(void) { return (Args){.items = {nullptr}, .count = 0u}; }

static Args args1(const char *a) {
  return (Args){.items = {a, nullptr}, .count = 1u};
}

static Args args2(const char *a, const char *b) {
  return (Args){.items = {a, b, nullptr}, .count = 2u};
}

static Args args3(const char *a, const char *b, const char *c) {
  return (Args){.items = {a, b, c, nullptr}, .count = 3u};
}

static void probe_spec(SeqArena *arena, const Fixture *fixture, Args args,
                       SeqProcessSpec *spec) {
  if (seq_process_spec_init(spec, arena) != kSeqOk) {
    FATAL("sandbox_test: out of memory");
  }
  push_path(&spec->argv, g_probe);
  for (size_t i = 0u; i < args.count; ++i) {
    push_path(&spec->argv, seq_str_from_cstr(args.items[i]));
  }
  push_path(&spec->env, SEQ_STR_LIT("LC_ALL=C"));
  push_path(&spec->env, SEQ_STR_LIT("TZ=UTC"));
  spec->cwd = fixture->staging;
  spec->limits.wall_seconds = 20u;
}

static SeqProcessResult run(SeqArena *arena, const SeqProcessSpec *spec) {
  SeqProcessResult result;
  const SeqStatus status = seq_process_run(arena, spec, &result);
  if (status != kSeqOk) {
    (void)fprintf(stderr, "sandbox_test: seq_process_run failed: %s\n",
                  seq_status_name(status));
    ++failures;
    result = (SeqProcessResult){0};
    result.exit_code = -1;
  }
  return result;
}

/* Runs the probe under the policy of a generated program. */
static SeqProcessResult sandboxed(SeqArena *arena, const Fixture *fixture,
                                  Args args) {
  SeqProcessSpec spec;
  probe_spec(arena, fixture, args, &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, fixture, g_probe, &policy);
  spec.sandbox = &policy;
  return run(arena, &spec);
}

/* Runs the probe with no sandbox, as the control for each denial. */
static SeqProcessResult unrestricted(SeqArena *arena, const Fixture *fixture,
                                     Args args) {
  SeqProcessSpec spec;
  probe_spec(arena, fixture, args, &spec);
  return run(arena, &spec);
}

static int exit_of(const SeqProcessResult *result) {
  if (!result->launched) {
    (void)fprintf(stderr, "  not launched: %" SEQ_STR_FMT "\n",
                  SEQ_STR_ARG(result->launch_error));
    return -100;
  }
  if (result->signal != 0) {
    return -result->signal;
  }
  return result->exit_code;
}

/* Checks that the action works without the sandbox and is denied inside it.
 * The control run is what separates "the sandbox stopped it" from "the action
 * never worked here anyway", which is the failure mode a denial test is most
 * likely to drift into. */
static void expect_denied_only_in_sandbox(SeqArena *arena,
                                          const Fixture *fixture, Args args,
                                          int line) {
  const SeqProcessResult outside_result = unrestricted(arena, fixture, args);
  const int outside = exit_of(&outside_result);
  const SeqProcessResult inside_result = sandboxed(arena, fixture, args);
  const int inside = exit_of(&inside_result);
  ++checks;
  if (outside == ALLOWED && inside == DENIED) {
    return;
  }
  (void)fprintf(stderr, "%s:%d:", __FILE__, line);
  for (size_t i = 0u; i < args.count; ++i) {
    (void)fprintf(stderr, " %s", args.items[i]);
  }
  (void)fprintf(stderr,
                ": expected allowed (0) without the sandbox and denied (1) "
                "inside it, got %d and %d\n",
                outside, inside);
  ++failures;
}

#define EXPECT_DENIED_ONLY_IN_SANDBOX(arena, fixture, args) \
  expect_denied_only_in_sandbox((arena), (fixture), (args), __LINE__)

/* --- Tests ------------------------------------------------------------------ */

static void test_available_on_this_host(SeqArena *arena) {
  SeqSandboxSupport support;
  CHECK_STATUS(seq_sandbox_detect(arena, &support), kSeqOk);
  CHECK(support.available);
  CHECK(support.landlock_abi >= SEQ_MIN_LANDLOCK_ABI);
  CHECK(support.seccomp);
  if (!support.available) {
    (void)fprintf(stderr, "sandbox unavailable: %" SEQ_STR_FMT "\n",
                  SEQ_STR_ARG(support.detail));
  }
}

static void test_program_can_use_its_own_areas(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessResult r = sandboxed(arena, &fixture, args2("read", "mine.txt"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("write", "new.txt"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("mkdir", "sub"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("write", "sub/nested.txt"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("truncate", "new.txt"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("unlink", "new.txt"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("readdir", "."));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);

  /* Inputs are readable. */
  const SeqStr data = join(arena, fixture.input, "data.txt");
  r = sandboxed(arena, &fixture, args2("read", cstr(arena, data)));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture,
                args2("readdir", cstr(arena, fixture.input)));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args1("signal-self"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  CHECK(path_exists(arena, join(arena, fixture.staging, "sub/nested.txt")));

  fixture_destroy(&fixture);
}

static void test_denies_reading_unrelated_files(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture,
                                args2("read", "/etc/passwd"));
  EXPECT_DENIED_ONLY_IN_SANDBOX(
      arena, &fixture,
      args2("read", cstr(arena, join(arena, fixture.outside, "secret.txt"))));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("readdir", "/"));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("readdir", "/etc"));
  EXPECT_DENIED_ONLY_IN_SANDBOX(
      arena, &fixture, args2("readdir", cstr(arena, fixture.outside)));
  /* Relative escapes out of staging are denied as well. */
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("readdir", ".."));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture,
                                args2("read", "/proc/self/environ"));

  fixture_destroy(&fixture);
}

static void test_denies_compiler_owned_artifacts(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);
  const SeqStr demo = join(arena, fixture.temp, "demo.c");
  const char *const source = cstr(arena, demo);

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("read", source));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("write", source));
  /* The control run above appended to the file; restore it. */
  write_text(arena, demo, "compiler-owned source\n");

  SeqProcessResult r = sandboxed(arena, &fixture, args2("truncate", source));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  r = sandboxed(arena, &fixture, args2("unlink", source));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  const SeqStr planted = join(arena, fixture.temp, "planted.txt");
  r = sandboxed(arena, &fixture, args2("write", cstr(arena, planted)));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  CHECK(read_text_equals(arena, demo, "compiler-owned source\n"));
  CHECK(!path_exists(arena, planted));

  fixture_destroy(&fixture);
}

static void test_inputs_are_read_only(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);
  const SeqStr data_path = join(arena, fixture.input, "data.txt");
  const char *const data = cstr(arena, data_path);

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args2("write", data));
  /* The control run above appended to the file; restore it. */
  write_text(arena, data_path, "input data\n");

  SeqProcessResult r = sandboxed(arena, &fixture, args2("truncate", data));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  r = sandboxed(arena, &fixture, args2("unlink", data));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  const SeqStr fresh = join(arena, fixture.input, "new.txt");
  r = sandboxed(arena, &fixture, args2("write", cstr(arena, fresh)));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  r = sandboxed(arena, &fixture, args3("rename", data, "stolen.txt"));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  CHECK(read_text_equals(arena, data_path, "input data\n"));
  CHECK(!path_exists(arena, fresh));

  fixture_destroy(&fixture);
}

static void test_denies_writes_outside_staging(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);
  const SeqStr planted = join(arena, fixture.outside, "planted.txt");

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture,
                                args2("write", cstr(arena, planted)));
  (void)unlink(cstr(arena, planted));

  SeqProcessResult r =
      sandboxed(arena, &fixture, args2("write", "../../escaped.txt"));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  r = sandboxed(arena, &fixture, args2("mkdir", "/tmp/seq-sandbox-escape"));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  CHECK(!path_exists(arena, planted));
  CHECK(!path_exists(arena, SEQ_STR_LIT("/tmp/seq-sandbox-escape")));

  fixture_destroy(&fixture);
}

static void test_denies_links_in_staging(SeqArena *arena) {
  /* Staging may only ever hold regular files and directories. */
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessResult r =
      unrestricted(arena, &fixture, args3("symlink", "/etc/passwd", "control"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args3("symlink", "/etc/passwd", "link"));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  CHECK(!path_exists(arena, join(arena, fixture.staging, "link")));

  /* A hard link to an input would let the program publish the input itself.
   * The kernel refuses it (as a cross-directory link, EXDEV). */
  const SeqStr data = join(arena, fixture.input, "data.txt");
  r = sandboxed(arena, &fixture, args3("link", cstr(arena, data), "hard"));
  CHECK(exit_of(&r) != ALLOWED);
  CHECK(!path_exists(arena, join(arena, fixture.staging, "hard")));

  fixture_destroy(&fixture);
}

static void test_denies_network(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args1("socket"));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args1("socket-udp"));
  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args1("socket-unix"));
  fixture_destroy(&fixture);
}

static void test_denies_process_creation(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args1("fork"));
  /* /bin/true exists and runs outside the sandbox; inside, nothing but the
   * program's own executable may be executed. */
  SeqProcessResult r =
      unrestricted(arena, &fixture, args2("exec", "/bin/true"));
  CHECK_EQ_INT(exit_of(&r), ALLOWED);
  r = sandboxed(arena, &fixture, args2("exec", "/bin/true"));
  CHECK_EQ_INT(exit_of(&r), DENIED);
  r = sandboxed(arena, &fixture, args2("exec", "/bin/sh"));
  CHECK_EQ_INT(exit_of(&r), DENIED);

  fixture_destroy(&fixture);
}

static void test_denies_signals_to_other_processes(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  EXPECT_DENIED_ONLY_IN_SANDBOX(arena, &fixture, args1("signal-parent"));
  /* abort() still terminates the program itself. */
  const SeqProcessResult aborted = sandboxed(arena, &fixture, args1("abort"));
  CHECK(aborted.launched);
  CHECK(aborted.signal != 0);

  fixture_destroy(&fixture);
}

static void test_enforces_cpu_limit(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("spin"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.limits.cpu_seconds = 1u;
  spec.limits.wall_seconds = 30u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.launched);
  CHECK(!result.timed_out);
  CHECK(result.signal == SIGXCPU || result.signal == SIGKILL);
  CHECK(result.seconds < 10.0);

  fixture_destroy(&fixture);
}

static void test_enforces_wall_clock_limit(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("sleep"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.limits.wall_seconds = 1u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.timed_out);
  CHECK_EQ_INT(result.signal, SIGKILL);
  CHECK(result.seconds < 10.0);
  CHECK(!seq_process_succeeded(&result));

  fixture_destroy(&fixture);
}

static void test_enforces_output_limit(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("flood"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.limits.output_bytes = 1024u * 1024u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.output_limit_exceeded);
  CHECK(!result.timed_out);
  CHECK(result.out.len < 64u * 1024u * 1024u);
  CHECK(result.seconds < 10.0);

  fixture_destroy(&fixture);
}

static void test_enforces_file_size_limit(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args2("bigfile", "huge.bin"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.limits.file_bytes = 2u * 1024u * 1024u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.launched);
  CHECK(!seq_process_succeeded(&result));
  CHECK(file_size(arena, join(arena, fixture.staging, "huge.bin")) <=
        2u * 1024u * 1024u);

  fixture_destroy(&fixture);
}

static void test_enforces_memory_limit(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("alloc"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.limits.memory_bytes = 256u * 1024u * 1024u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.launched);
  CHECK_EQ_INT(result.exit_code, 1);

  fixture_destroy(&fixture);
}

/* Mirrors seq::RunIsolated: the complete environment a generated program sees.
 * Nothing is inherited, so a secret in the compiler's own environment and a
 * descriptor it happened to hold open are both absent. */
static void test_process_environment_is_fixed(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  /* Something the child must not inherit. */
  const int leaked = open("/dev/null", O_RDONLY);
  (void)setenv("SEQ_TEST_SECRET", "must-not-leak", 1);

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  const uint64_t mib = 1024u * 1024u;

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args0(), &spec);
  spec.report_pipe = true;
  spec.limits.cpu_seconds =
      (uint64_t)seq_config_get_int(&config, SEQ_STR_LIT("limits.cpu_seconds"));
  spec.limits.wall_seconds =
      (uint64_t)seq_config_get_int(&config, SEQ_STR_LIT("limits.wall_seconds"));
  spec.limits.memory_bytes =
      (uint64_t)seq_config_get_int(&config, SEQ_STR_LIT("limits.memory_mb")) *
      mib;
  spec.limits.file_bytes =
      (uint64_t)seq_config_get_int(&config, SEQ_STR_LIT("limits.file_mb")) *
      mib;
  spec.limits.output_bytes =
      (uint64_t)seq_config_get_int(&config, SEQ_STR_LIT("limits.output_mb")) *
      mib;
  spec.input_dir = fixture.input;
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;

  const SeqProcessResult result = run(arena, &spec);
  (void)close(leaked);
  (void)unsetenv("SEQ_TEST_SECRET");

  CHECK(seq_process_succeeded(&result));

  /* The probe reports its working directory as the kernel resolved it, so the
   * expectation is the resolved form too; /tmp is a symlink on some hosts. */
  char resolved[4096];
  const char *const real = realpath(cstr(arena, fixture.staging), resolved);
  SeqStrBuf expected;
  CHECK_STATUS(seq_strbuf_init(&expected, arena, 256u), kSeqOk);
  CHECK_STATUS(seq_strbuf_append_cstr(&expected,
                                      "argc=1\n"
                                      "env=LC_ALL=C\n"
                                      "env=TZ=UTC\n"
                                      "cwd="),
               kSeqOk);
  CHECK_STATUS(seq_strbuf_append_cstr(
                   &expected, real != nullptr ? real
                                              : cstr(arena, fixture.staging)),
               kSeqOk);
  CHECK_STATUS(seq_strbuf_append_cstr(&expected,
                                      "\n"
                                      "stdin=eof\n"
                                      "fd3=fifo\n"
                                      "fd4=dir\n"
                                      "open=0 1 2 3 4 \n"),
               kSeqOk);
  ++checks;
  if (!seq_str_eq(result.out, seq_strbuf_str(&expected))) {
    (void)fprintf(stderr,
                  "%s:%d: environment mismatch\n  expected: %" SEQ_STR_FMT
                  "\n  actual:   %" SEQ_STR_FMT "\n",
                  __FILE__, __LINE__, SEQ_STR_ARG(seq_strbuf_str(&expected)),
                  SEQ_STR_ARG(result.out));
    ++failures;
  }

  fixture_destroy(&fixture);
}

static void test_collects_step_records(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("report"), &spec);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, g_probe, &policy);
  spec.sandbox = &policy;
  spec.report_pipe = true;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(seq_process_succeeded(&result));
  CHECK(seq_str_eq(result.report, SEQ_STR_LIT("begin 1 probe\nok 1 probe\n")));
  CHECK(seq_str_is_empty(result.out));

  fixture_destroy(&fixture);
}

static void test_missing_program_is_a_launch_error(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  const SeqStr missing = join(arena, fixture.root, "no-such-program");
  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args0(), &spec);
  SEQ_VEC_CLEAR(&spec.argv);
  push_path(&spec.argv, missing);
  SeqSandboxPolicy policy;
  run_policy(arena, &fixture, missing, &policy);
  spec.sandbox = &policy;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(!result.launched);
  CHECK(!seq_process_succeeded(&result));
  CHECK(!seq_str_is_empty(result.launch_error));

  /* A relative argv[0] is refused before anything is forked: PATH is never
   * searched for a program seqc is about to isolate. */
  SeqProcessSpec relative;
  CHECK_STATUS(seq_process_spec_init(&relative, arena), kSeqOk);
  push_path(&relative.argv, SEQ_STR_LIT("sandbox_probe"));
  const SeqProcessResult relative_result = run(arena, &relative);
  CHECK(!relative_result.launched);

  fixture_destroy(&fixture);
}

static void test_build_sandbox_allows_compiler_needs_only(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  SeqStr cc = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_find_program(
                   arena, seq_config_get(&config, SEQ_STR_LIT("toolchain.cc")),
                   &cc),
               kSeqOk);

  const SeqStr home = SEQ_STR_LIT(SEQ_TEST_HOME_DIR);
  const SeqStr include_dir = join(arena, home, "include");
  const SeqStr lib_dir = join(arena, home, "lib");
  const SeqStr work = join(arena, fixture.temp, "runs/r1/attempts");
  make_dirs(arena, work);

  SeqSandboxPolicy policy;
  build_policy(arena, cc, include_dir, lib_dir, work, &policy);
  /* The probe stands in for the compiler binary itself. */
  push_path(&policy.read_exec, g_probe);

  /* The compiler starts subprocesses, reads the system, and writes its
   * working directory. */
  static const struct {
    const char *action;
    const char *argument;
    int expected;
  } kAbsolute[] = {
      {"fork", nullptr, ALLOWED},
      {"exec", "/bin/true", ALLOWED},
      {"read", "/usr/include/stdio.h", ALLOWED},
      {"write", "object.o", ALLOWED},
      {"write", "/dev/null", ALLOWED},
      /* It has no network and cannot touch anything else: a malicious source
       * file cannot make it read the user's files or write outside its
       * attempt. */
      {"socket", nullptr, DENIED},
      {"socket-unix", nullptr, DENIED},
      {"read", "/etc/passwd", DENIED},
      {"read", "/proc/self/environ", DENIED},
      {"write", "/etc/seq-planted", DENIED},
      {"signal-parent", nullptr, DENIED},
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kAbsolute); ++i) {
    SeqProcessSpec spec;
    const Args args = kAbsolute[i].argument == nullptr
                          ? args1(kAbsolute[i].action)
                          : args2(kAbsolute[i].action, kAbsolute[i].argument);
    probe_spec(arena, &fixture, args, &spec);
    spec.cwd = work;
    spec.sandbox = &policy;
    const SeqProcessResult result = run(arena, &spec);
    ++checks;
    if (exit_of(&result) != kAbsolute[i].expected) {
      (void)fprintf(stderr, "%s:%d: build sandbox: %s %s: expected %d, got %d\n",
                    __FILE__, __LINE__, kAbsolute[i].action,
                    kAbsolute[i].argument != nullptr ? kAbsolute[i].argument
                                                     : "",
                    kAbsolute[i].expected, exit_of(&result));
      ++failures;
    }
  }

  /* The fixture paths are not compile-time constants, so they are checked
   * separately from the table above. */
  const SeqStr fixture_cases[4] = {
      join(arena, fixture.outside, "secret.txt"),
      join(arena, fixture.input, "data.txt"),
      join(arena, fixture.outside, "planted.txt"),
      join(arena, fixture.temp, "demo.c"),
  };
  static const char *const kFixtureActions[4] = {"read", "read", "write",
                                                 "write"};
  for (size_t i = 0u; i < 4u; ++i) {
    SeqProcessSpec spec;
    probe_spec(arena, &fixture,
               args2(kFixtureActions[i], cstr(arena, fixture_cases[i])), &spec);
    spec.cwd = work;
    spec.sandbox = &policy;
    const SeqProcessResult result = run(arena, &spec);
    CHECK_EQ_INT(exit_of(&result), DENIED);
  }

  fixture_destroy(&fixture);
}

static void test_kills_leftover_process_group(SeqArena *arena) {
  /* The probe exits at once but leaves a child that would hold the output
   * pipe open forever. seq_process_run must not wait for it. */
  Fixture fixture;
  fixture_init(&fixture, arena);

  SeqProcessSpec spec;
  probe_spec(arena, &fixture, args1("orphan"), &spec);
  spec.limits.wall_seconds = 60u;
  const SeqProcessResult result = run(arena, &spec);
  CHECK(result.launched);
  CHECK_EQ_INT(result.exit_code, 0);
  CHECK(result.seconds < 10.0);

  fixture_destroy(&fixture);
}

/* --- Unit coverage of the non-sandbox entry points -------------------------- */

static void test_find_program(SeqArena *arena) {
  SeqStr found = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_find_program(arena, SEQ_STR_LIT("sh"), &found), kSeqOk);
  CHECK(seq_path_is_absolute(found));
  CHECK(seq_str_ends_with(found, SEQ_STR_LIT("/sh")));

  CHECK_STATUS(
      seq_find_program(arena, SEQ_STR_LIT("seq-no-such-program"), &found),
      kSeqErrNotFound);
  CHECK_STATUS(seq_find_program(arena, SEQ_STR_EMPTY, &found),
               kSeqErrNotFound);
  /* A name with a slash is taken as written and is not searched for on PATH. */
  CHECK_STATUS(seq_find_program(arena, SEQ_STR_LIT("/bin/sh"), &found), kSeqOk);
  CHECK(seq_str_eq(found, SEQ_STR_LIT("/bin/sh")));
  CHECK_STATUS(seq_find_program(arena, SEQ_STR_LIT("/etc/passwd"), &found),
               kSeqErrNotFound);
  CHECK_STATUS(seq_find_program(arena, SEQ_STR_LIT("/bin"), &found),
               kSeqErrNotFound);
}

static void test_file_lock(SeqArena *arena) {
  Fixture fixture;
  fixture_init(&fixture, arena);
  const SeqStr path = join(arena, fixture.root, "lock");

  SeqFileLock first = SEQ_FILE_LOCK_INVALID;
  bool busy = true;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_file_lock_acquire(arena, path, &first, &busy, &error),
               kSeqOk);
  CHECK(seq_file_lock_is_held(first));
  CHECK(!busy);
  seq_file_lock_release(&first);
  CHECK(!seq_file_lock_is_held(first));

  /* A directory cannot be opened for writing, which is the "cannot open"
   * branch rather than the "held by another process" one. */
  SeqFileLock refused = SEQ_FILE_LOCK_INVALID;
  CHECK_STATUS(
      seq_file_lock_acquire(arena, fixture.root, &refused, &busy, &error),
      kSeqErrIo);
  CHECK(!busy);
  CHECK(!seq_str_is_empty(error));

  fixture_destroy(&fixture);
}

static void test_free_loopback_port(void) {
  const int port = seq_find_free_loopback_port();
  CHECK(port > 0);
  CHECK(port <= 65535);
}

static void test_http_refuses_unreachable_host(SeqArena *arena) {
  /* Port 1 on loopback has nothing listening, so this exercises the connect
   * failure path without needing a server. */
  SeqHttpResponse response;
  CHECK_STATUS(seq_http_request(arena, SEQ_STR_LIT("127.0.0.1"), 1,
                                SEQ_STR_LIT("GET"), SEQ_STR_LIT("/health"),
                                SEQ_STR_EMPTY, 5, &response),
               kSeqOk);
  CHECK(!response.ok);
  CHECK(!seq_str_is_empty(response.error));
}

int main(int argc, char *argv[]) {
  (void)argc;
  (void)argv;

  g_probe = SEQ_STR_LIT(SEQ_PROBE_PATH);

  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "sandbox_test: cannot create an arena\n");
    return 1;
  }

  test_available_on_this_host(&arena);
  test_program_can_use_its_own_areas(&arena);
  test_denies_reading_unrelated_files(&arena);
  test_denies_compiler_owned_artifacts(&arena);
  test_inputs_are_read_only(&arena);
  test_denies_writes_outside_staging(&arena);
  test_denies_links_in_staging(&arena);
  test_denies_network(&arena);
  test_denies_process_creation(&arena);
  test_denies_signals_to_other_processes(&arena);
  test_enforces_cpu_limit(&arena);
  test_enforces_wall_clock_limit(&arena);
  test_enforces_output_limit(&arena);
  test_enforces_file_size_limit(&arena);
  test_enforces_memory_limit(&arena);
  test_process_environment_is_fixed(&arena);
  test_collects_step_records(&arena);
  test_missing_program_is_a_launch_error(&arena);
  test_build_sandbox_allows_compiler_needs_only(&arena);
  test_kills_leftover_process_group(&arena);
  test_find_program(&arena);
  test_file_lock(&arena);
  test_free_loopback_port();
  test_http_refuses_unreachable_host(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "%d of %d checks failed\n", failures, checks);
    return 1;
  }
  (void)printf("all %d checks passed\n", checks);
  return 0;
}
