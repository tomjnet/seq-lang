/* Tests for the ported project, cache, and toolchain modules.
 *
 * Between M6 and M9 the shipping `seqc` still runs the C++ path, so the
 * integration suite does not exercise any of this. These tests are what proves
 * it, and they are weighted accordingly: the input walk and `seqc clean` get
 * the most attention, because the first reads a directory the user controls
 * and feeds it to a model, and the second deletes.
 *
 * Takes the work directory as argv[1].
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cache/cache.h"
#include "core/arena.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "project/project.h"
#include "support/config.h"
#include "support/sha256.h"
#include "toolchain/toolchain.h"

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

#define CHECK_STR(actual, expected)                                        \
  do {                                                                     \
    const SeqStr seq_a_ = (actual);                                        \
    const SeqStr seq_b_ = (expected);                                      \
    ++checks;                                                              \
    if (!seq_str_eq(seq_a_, seq_b_)) {                                     \
      (void)fprintf(stderr,                                                \
                    "%s:%d: %s\n  expected: %" SEQ_STR_FMT                 \
                    "\n  actual:   %" SEQ_STR_FMT "\n",                    \
                    __FILE__, __LINE__, #actual, SEQ_STR_ARG(seq_b_),      \
                    SEQ_STR_ARG(seq_a_));                                  \
      ++failures;                                                          \
    }                                                                      \
  } while (0)

#define FATAL(message) seq_panic(__FILE__, __LINE__, __func__, "%s", (message))

static SeqStr g_work = {.ptr = nullptr, .len = 0u};

/* --- Fixture plumbing ------------------------------------------------------ */

static const char *cstr(SeqArena *arena, SeqStr s) {
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, s, &text) != kSeqOk) {
    FATAL("project_test: interior NUL in a path");
  }
  return text;
}

static SeqStr join(SeqArena *arena, SeqStr base, const char *relative) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, base.len + strlen(relative) + 2u) != kSeqOk ||
      seq_strbuf_append(&buf, base) != kSeqOk ||
      seq_strbuf_push(&buf, '/') != kSeqOk ||
      seq_strbuf_append_cstr(&buf, relative) != kSeqOk) {
    FATAL("project_test: out of memory");
  }
  const char *ignored = nullptr;
  if (seq_strbuf_to_cstr(&buf, &ignored) != kSeqOk) {
    FATAL("project_test: out of memory");
  }
  return seq_strbuf_str(&buf);
}

static void make_dirs(SeqArena *arena, SeqStr path) {
  char buffer[4096];
  if (path.len + 1u > sizeof(buffer)) {
    FATAL("project_test: fixture path too long");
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
      (void)fprintf(stderr, "project_test: mkdir %s failed\n", buffer);
      ++failures;
    }
    buffer[i] = saved;
  }
  (void)arena;
}

/* An explicit length, for content with an embedded NUL. */
static void write_bytes(SeqArena *arena, SeqStr path, const char *text,
                        size_t len) {
  const int fd = open(cstr(arena, path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    (void)fprintf(stderr, "project_test: cannot write %s\n", cstr(arena, path));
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

static void remove_tree(SeqArena *arena, SeqStr path) {
  SeqDir parent;
  const SeqStr base = seq_path_parent(path);
  if (seq_dir_open_root(cstr(arena, base), &parent) != kSeqOk) {
    return;
  }
  (void)seq_dir_remove_all(parent, seq_path_basename(path), arena);
  seq_dir_close(&parent);
}

/* A project tree with a source file, two inputs and a nested one. */
static SeqStr make_project(SeqArena *arena, const char *name) {
  const SeqStr root = join(arena, g_work, name);
  remove_tree(arena, root);
  make_dirs(arena, join(arena, root, "src"));
  make_dirs(arena, join(arena, root, "input/nested"));
  make_dirs(arena, join(arena, root, "output/temp/test"));
  make_dirs(arena, join(arena, root, "output/temp/runs/r1"));
  write_text(arena, join(arena, root, "src/main.seq"), "name = \"demo\"\n");
  write_text(arena, join(arena, root, "input/b.txt"), "beta\n");
  write_text(arena, join(arena, root, "input/a.txt"), "alpha\n");
  write_text(arena, join(arena, root, "input/nested/c.txt"), "gamma\n");
  write_text(arena, join(arena, root, "input/.empty"), "marker\n");
  return root;
}

/* --- Paths ------------------------------------------------------------------ */

static void test_project_paths(SeqArena *arena) {
  SeqProjectPaths paths;
  CHECK_STATUS(
      seq_project_paths_for_root(arena, SEQ_STR_LIT("/tmp/demo"), &paths),
      kSeqOk);
  CHECK_STR(paths.root, SEQ_STR_LIT("/tmp/demo"));
  CHECK_STR(paths.source, SEQ_STR_LIT("/tmp/demo/src/main.seq"));
  CHECK_STR(paths.input, SEQ_STR_LIT("/tmp/demo/input"));
  CHECK_STR(paths.temp, SEQ_STR_LIT("/tmp/demo/output/temp"));
  CHECK_STR(paths.test, SEQ_STR_LIT("/tmp/demo/output/temp/test"));
  CHECK_STR(paths.runs, SEQ_STR_LIT("/tmp/demo/output/temp/runs"));
  CHECK_STR(paths.lock_file, SEQ_STR_LIT("/tmp/demo/seq.lock"));
  CHECK_STR(paths.build_file, SEQ_STR_LIT("/tmp/demo/output/temp/build.json"));
  CHECK_STR(paths.published,
            SEQ_STR_LIT("/tmp/demo/output/temp/published.json"));
  CHECK_STR(paths.busy_lock, SEQ_STR_LIT("/tmp/demo/output/temp/.seqc.lock"));
  /* Every path is NUL-terminated, because they are handed to open() and to
   * argv as well as printed. */
  CHECK(paths.root.ptr[paths.root.len] == 0u);
  CHECK(paths.source.ptr[paths.source.len] == 0u);
}

static void test_project_resolve(SeqArena *arena) {
  const SeqStr root = make_project(arena, "resolve");
  SeqProjectPaths paths;
  SeqStr error = SEQ_STR_EMPTY;

  CHECK_STATUS(seq_project_resolve(arena, join(arena, root, "src/main.seq"),
                                   &paths, &error),
               kSeqOk);
  CHECK(seq_str_ends_with(paths.root, SEQ_STR_LIT("/resolve")));
  CHECK(seq_str_is_empty(error));

  /* Anything but <project>/src/main.seq is refused, because the whole layout
   * is derived from this one path. */
  write_text(arena, join(arena, root, "src/other.seq"), "x\n");
  CHECK_STATUS(seq_project_resolve(arena, join(arena, root, "src/other.seq"),
                                   &paths, &error),
               kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("must be <project>/src/main.seq")));

  CHECK_STATUS(seq_project_resolve(arena, join(arena, root, "src/absent.seq"),
                                   &paths, &error),
               kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("file not found")));

  remove_tree(arena, root);
}

static void test_starter_source(SeqArena *arena) {
  SeqStr source = SEQ_STR_EMPTY;
  CHECK_STATUS(
      seq_project_starter_source(arena, SEQ_STR_LIT("demo"), &source), kSeqOk);
  CHECK(seq_str_contains(source, SEQ_STR_LIT("name = \"demo\"")));
  CHECK(seq_str_contains(source, SEQ_STR_LIT("backend.C()")));
  CHECK(seq_str_contains(source, SEQ_STR_LIT("step step1():")));
}

/* --- Installation ------------------------------------------------------------ */

static void test_installation(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("paths.home"),
                              SEQ_STR_LIT(SEQ_TEST_HOME_DIR)),
               kSeqOk);

  SeqInstallation install;
  CHECK_STATUS(seq_installation_locate(arena, &config, &install), kSeqOk);
  CHECK(seq_str_ends_with(install.include_dir, SEQ_STR_LIT("/include")));
  CHECK(seq_str_ends_with(install.lib_dir, SEQ_STR_LIT("/lib")));
  CHECK(seq_str_ends_with(install.templates_dir, SEQ_STR_LIT("/templates")));

  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_installation_has_templates(arena, &install, &error), kSeqOk);
  CHECK(seq_str_is_empty(error));
  CHECK_STATUS(seq_installation_has_runtime(arena, &install, &error), kSeqOk);

  /* A home that does not exist is reported, not crashed on: `seqc doctor` has
   * to be able to name one. */
  SeqConfig absent;
  CHECK_STATUS(seq_config_defaults(&absent, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&absent, SEQ_STR_LIT("paths.home"),
                              join(arena, g_work, "no-such-home")),
               kSeqOk);
  SeqInstallation missing;
  CHECK_STATUS(seq_installation_locate(arena, &absent, &missing), kSeqOk);
  CHECK_STATUS(seq_installation_has_templates(arena, &missing, &error),
               kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("seqc template not found")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("SEQC_HOME")));
}

/* --- Scaffolding -------------------------------------------------------------- */

static void test_scaffold(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("paths.home"),
                              SEQ_STR_LIT(SEQ_TEST_HOME_DIR)),
               kSeqOk);
  SeqInstallation install;
  CHECK_STATUS(seq_installation_locate(arena, &config, &install), kSeqOk);

  const SeqStr parent = join(arena, g_work, "scaffold");
  remove_tree(arena, parent);
  make_dirs(arena, parent);

  SeqStrBuf report;
  CHECK_STATUS(seq_strbuf_init(&report, arena, 1024u), kSeqOk);
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_project_scaffold(arena, SEQ_STR_LIT("demo"), parent,
                                    &install, &report, &error),
               kSeqOk);
  CHECK(seq_str_is_empty(error));

  const SeqStr root = join(arena, parent, "demo");
  CHECK(exists(arena, join(arena, root, "src/main.seq")));
  CHECK(exists(arena, join(arena, root, "input/.empty")));
  CHECK(exists(arena, join(arena, root, "output/temp/.gitignore")));
  CHECK(exists(arena, join(arena, root, "output/temp/Makefile")));
  CHECK(exists(arena, join(arena, root, "output/temp/test")));

  const SeqStr transcript = seq_strbuf_str(&report);
  CHECK(seq_str_contains(transcript, SEQ_STR_LIT("Creating project: demo")));
  CHECK(seq_str_contains(transcript, SEQ_STR_LIT("[create] demo/\n")));
  CHECK(seq_str_contains(transcript, SEQ_STR_LIT("[create] demo/src/\n")));
  CHECK(
      seq_str_contains(transcript, SEQ_STR_LIT("[create] demo/src/main.seq\n")));
  CHECK(seq_str_contains(transcript,
                         SEQ_STR_LIT("[create] demo/output/temp/test/\n")));
  CHECK(seq_str_contains(transcript,
                         SEQ_STR_LIT("Project created successfully.")));

  /* The templates are copied byte for byte: `seqc new` puts them in user
   * projects and docs/decisions.md commits to that. */
  SeqDir home;
  CHECK_STATUS(seq_dir_open_root(SEQ_TEST_HOME_DIR "/templates", &home),
               kSeqOk);
  SeqStr source_bytes = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_io_read_file(arena, home,
                                SEQ_STR_LIT(SEQ_MAKEFILE_TEMPLATE), 0u,
                                &source_bytes),
               kSeqOk);
  seq_dir_close(&home);
  SeqDir project;
  CHECK_STATUS(seq_dir_open_root(cstr(arena, root), &project), kSeqOk);
  SeqStr copied = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_io_read_file(arena, project,
                                SEQ_STR_LIT("output/temp/Makefile"), 0u,
                                &copied),
               kSeqOk);
  seq_dir_close(&project);
  CHECK_STR(copied, source_bytes);

  /* An existing destination is refused and left untouched. */
  CHECK_STATUS(seq_project_scaffold(arena, SEQ_STR_LIT("demo"), parent,
                                    &install, nullptr, &error),
               kSeqErrDenied);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("destination already exists")));
  CHECK(exists(arena, join(arena, root, "src/main.seq")));

  /* An unacceptable name never reaches the filesystem. */
  CHECK_STATUS(seq_project_scaffold(arena, SEQ_STR_LIT("../escape"), parent,
                                    &install, nullptr, &error),
               kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("invalid project name")));
  CHECK(!exists(arena, join(arena, g_work, "escape")));

  remove_tree(arena, parent);
}

static void test_ensure_layout(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("paths.home"),
                              SEQ_STR_LIT(SEQ_TEST_HOME_DIR)),
               kSeqOk);
  SeqInstallation install;
  CHECK_STATUS(seq_installation_locate(arena, &config, &install), kSeqOk);

  const SeqStr root = make_project(arena, "layout");
  SeqProjectPaths paths;
  CHECK_STATUS(seq_project_paths_for_root(arena, root, &paths), kSeqOk);

  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_project_ensure_layout(arena, &paths, &install, &error),
               kSeqOk);
  CHECK(exists(arena, join(arena, root, "output/temp/.gitignore")));
  CHECK(exists(arena, join(arena, root, "output/temp/Makefile")));

  /* An edited Makefile is never overwritten: it is the user's. */
  write_text(arena, join(arena, root, "output/temp/Makefile"), "mine\n");
  CHECK_STATUS(seq_project_ensure_layout(arena, &paths, &install, &error),
               kSeqOk);
  SeqDir dir;
  CHECK_STATUS(seq_dir_open_root(cstr(arena, root), &dir), kSeqOk);
  SeqStr contents = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("output/temp/Makefile"),
                                0u, &contents),
               kSeqOk);
  seq_dir_close(&dir);
  CHECK_STR(contents, SEQ_STR_LIT("mine\n"));

  remove_tree(arena, root);
}

/* --- Input enumeration --------------------------------------------------------- */

static SeqStatus enumerate(SeqArena *arena, SeqStr root, SeqConfig *config,
                           SeqInputManifest *manifest, SeqStr *error) {
  SeqProjectPaths paths;
  SEQ_TRY(seq_project_paths_for_root(arena, root, &paths));
  return seq_inputs_enumerate(arena, &paths, config, manifest, error);
}

static void test_inputs(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  const SeqStr root = make_project(arena, "inputs");
  SeqInputManifest manifest;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error), kSeqOk);
  CHECK(seq_str_is_empty(error));

  /* Sorted by relative path, byte order, because the cache key depends on it
   * and readdir order varies by filesystem. */
  CHECK(manifest.files.len == 3u);
  if (manifest.files.len == 3u) {
    CHECK_STR(manifest.files.items[0].path, SEQ_STR_LIT("a.txt"));
    CHECK_STR(manifest.files.items[1].path, SEQ_STR_LIT("b.txt"));
    CHECK_STR(manifest.files.items[2].path, SEQ_STR_LIT("nested/c.txt"));
    CHECK_STR(manifest.files.items[0].type, SEQ_STR_LIT("text"));
    CHECK_STR(manifest.files.items[0].preview, SEQ_STR_LIT("alpha\n"));
    CHECK(!manifest.files.items[0].preview_truncated);
    CHECK(manifest.files.items[0].size == 6u);
    /* sha256 of "alpha\n". */
    CHECK_STR(manifest.files.items[0].sha256,
              SEQ_STR_LIT("b6a98d9ce9a2d9149288fa3df42d377c3e42737afdcdaf71"
                          "4e33c0a100b51060"));
  }
  /* The marker is recorded as excluded rather than silently dropped, so the
   * run manifest can say why a file the user can see is not in the list. */
  CHECK(manifest.excluded.len == 1u);
  if (manifest.excluded.len == 1u) {
    CHECK_STR(manifest.excluded.items[0].path, SEQ_STR_LIT(".empty"));
    CHECK_STR(manifest.excluded.items[0].reason,
              SEQ_STR_LIT("placeholder marker"));
  }
  CHECK(manifest.total_bytes == 17u);

  /* A binary file is classified and never previewed. */
  write_bytes(arena, join(arena, root, "input/raw.bin"), "a\0b\0c", 5u);
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error), kSeqOk);
  CHECK(manifest.files.len == 4u);
  bool found_binary = false;
  for (size_t i = 0u; i < manifest.files.len; ++i) {
    if (seq_str_eq(manifest.files.items[i].path, SEQ_STR_LIT("raw.bin"))) {
      found_binary = true;
      CHECK_STR(manifest.files.items[i].type, SEQ_STR_LIT("binary"));
      CHECK(seq_str_is_empty(manifest.files.items[i].preview));
    }
  }
  CHECK(found_binary);

  /* A PNG signature is recognized before the UTF-8 test, so an image is "png"
   * rather than "binary". */
  write_bytes(arena, join(arena, root, "input/i.png"),
             "\x89PNG\r\n\x1a\n\x00", 9u);
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error), kSeqOk);
  for (size_t i = 0u; i < manifest.files.len; ++i) {
    if (seq_str_eq(manifest.files.items[i].path, SEQ_STR_LIT("i.png"))) {
      CHECK_STR(manifest.files.items[i].type, SEQ_STR_LIT("png"));
    }
  }

  remove_tree(arena, root);
}

static void test_input_limits(SeqArena *arena) {
  const SeqStr root = make_project(arena, "limits");
  SeqInputManifest manifest;
  SeqStr error = SEQ_STR_EMPTY;

  SeqConfig few;
  CHECK_STATUS(seq_config_defaults(&few, arena), kSeqOk);
  CHECK_STATUS(
      seq_config_set(&few, SEQ_STR_LIT("inputs.max_files"), SEQ_STR_LIT("2")),
      kSeqOk);
  CHECK_STATUS(enumerate(arena, root, &few, &manifest, &error), kSeqErrLimit);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("inputs.max_files")));

  SeqConfig small;
  CHECK_STATUS(seq_config_defaults(&small, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&small, SEQ_STR_LIT("inputs.max_total_mb"),
                              SEQ_STR_LIT("0")),
               kSeqOk);
  CHECK_STATUS(enumerate(arena, root, &small, &manifest, &error),
               kSeqErrLimit);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("inputs.max_total_mb")));

  /* The preview stops at a code-point boundary rather than mid-sequence: a
   * truncated UTF-8 sequence in a prompt is something the model has to guess
   * at. "é" is two bytes, so a four-byte preview of "abcé" yields three. */
  const SeqStr accented = join(arena, root, "input/u.txt");
  write_text(arena, accented, "abc\xc3\xa9zz");
  SeqConfig preview;
  CHECK_STATUS(seq_config_defaults(&preview, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&preview, SEQ_STR_LIT("inputs.preview_bytes"),
                              SEQ_STR_LIT("4")),
               kSeqOk);
  CHECK_STATUS(enumerate(arena, root, &preview, &manifest, &error), kSeqOk);
  for (size_t i = 0u; i < manifest.files.len; ++i) {
    if (seq_str_eq(manifest.files.items[i].path, SEQ_STR_LIT("u.txt"))) {
      CHECK_STR(manifest.files.items[i].preview, SEQ_STR_LIT("abc"));
      CHECK(manifest.files.items[i].preview_truncated);
    }
  }

  remove_tree(arena, root);
}

static void test_inputs_reject_links(SeqArena *arena) {
  const SeqStr root = make_project(arena, "links");
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  /* A symbolic link is refused rather than followed. Without this a project
   * could hand the model, and the generated program, a file from anywhere on
   * the host. */
  if (symlink("/etc/passwd", cstr(arena, join(arena, root, "input/link"))) !=
      0) {
    FATAL("project_test: cannot create the fixture symlink");
  }
  SeqInputManifest manifest;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error),
               kSeqErrDenied);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("input/link")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("not accepted as input")));

  remove_tree(arena, root);
}

static void test_inputs_absent_directory(SeqArena *arena) {
  const SeqStr root = join(arena, g_work, "noinput");
  remove_tree(arena, root);
  make_dirs(arena, join(arena, root, "src"));

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  SeqInputManifest manifest;
  SeqStr error = SEQ_STR_EMPTY;
  /* No input/ is not an error: a workflow may have no inputs. */
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error), kSeqOk);
  CHECK(manifest.files.len == 0u);
  CHECK(manifest.total_bytes == 0u);

  /* input/ as a regular file is an error, and says so. */
  write_text(arena, join(arena, root, "input"), "not a directory\n");
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error),
               kSeqErrDenied);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("must be a real directory")));

  remove_tree(arena, root);
}

static void test_input_manifest_json(SeqArena *arena) {
  const SeqStr root = make_project(arena, "manifest");
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  SeqInputManifest manifest;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(enumerate(arena, root, &config, &manifest, &error), kSeqOk);

  SeqJson *json = nullptr;
  CHECK_STATUS(seq_input_manifest_to_json(arena, &manifest, &json), kSeqOk);
  SeqStr text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, json, 0u, &text), kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"schema_version\":1")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"path\":\"a.txt\"")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"bytes_shown_to_model\":6")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"reason\":\"placeholder marker\"")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"total_bytes\":17")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("Binary files are never shown")));

  /* The identity form carries only what fixes the inputs, so that editing a
   * preview policy or a size field cannot invalidate a cache entry. */
  SeqJson *identity = nullptr;
  CHECK_STATUS(seq_input_manifest_identity(arena, &manifest, &identity),
               kSeqOk);
  CHECK_STATUS(seq_json_dump(arena, identity, 0u, &text), kSeqOk);
  CHECK(seq_str_starts_with(text, SEQ_STR_LIT("[{\"path\":\"a.txt\"")));
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("size")));
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("preview")));

  remove_tree(arena, root);
}

/* --- Housekeeping --------------------------------------------------------------- */

static void test_clean(SeqArena *arena) {
  const SeqStr root = make_project(arena, "clean");
  write_text(arena, join(arena, root, "output/temp/runs/r1/prompt.txt"), "p\n");
  write_text(arena, join(arena, root, "output/temp/demo.c"), "c\n");
  write_text(arena, join(arena, root, "output/temp/demo.s"), "s\n");
  write_text(arena, join(arena, root, "output/temp/demo.bin"), "b\n");
  write_text(arena, join(arena, root, "output/temp/build.json"), "{}\n");
  write_text(arena, join(arena, root, "output/temp/published.json"), "{}\n");
  write_text(arena, join(arena, root, "output/temp/Makefile"), "m\n");
  write_text(arena, join(arena, root, "output/temp/test/demo_test.c"), "t\n");
  write_text(arena, join(arena, root, "output/temp/test/demo_test.bin"), "t\n");
  write_text(arena, join(arena, root, "output/temp/keep.txt"), "k\n");
  make_dirs(arena, join(arena, root, "output/charts"));
  write_text(arena, join(arena, root, "output/charts/top.png"), "p\n");

  SeqProjectPaths paths;
  CHECK_STATUS(seq_project_paths_for_root(arena, root, &paths), kSeqOk);
  SeqStrBuf report;
  CHECK_STATUS(seq_strbuf_init(&report, arena, 512u), kSeqOk);
  SeqStr error = SEQ_STR_EMPTY;

  /* Without `all`, only the run records go. */
  CHECK_STATUS(seq_project_clean(arena, &paths, false, &report, &error),
               kSeqOk);
  CHECK(!exists(arena, join(arena, root, "output/temp/runs")));
  CHECK(exists(arena, join(arena, root, "output/temp/demo.bin")));
  CHECK(exists(arena, join(arena, root, "output/temp/build.json")));
  CHECK(seq_str_contains(seq_strbuf_str(&report),
                         SEQ_STR_LIT("[remove] output/temp/runs\n")));

  /* With `all`, the artifacts go too, and nothing else does. */
  seq_strbuf_clear(&report);
  CHECK_STATUS(seq_project_clean(arena, &paths, true, &report, &error), kSeqOk);
  CHECK(!exists(arena, join(arena, root, "output/temp/demo.c")));
  CHECK(!exists(arena, join(arena, root, "output/temp/demo.s")));
  CHECK(!exists(arena, join(arena, root, "output/temp/demo.bin")));
  CHECK(!exists(arena, join(arena, root, "output/temp/build.json")));
  CHECK(!exists(arena, join(arena, root, "output/temp/test/demo_test.c")));
  CHECK(!exists(arena, join(arena, root, "output/temp/test/demo_test.bin")));
  /* Published outputs, the record of them, the templates, input/, and anything
   * the user put in temp/ are never touched. */
  CHECK(exists(arena, join(arena, root, "output/temp/published.json")));
  CHECK(exists(arena, join(arena, root, "output/temp/Makefile")));
  CHECK(exists(arena, join(arena, root, "output/temp/keep.txt")));
  CHECK(exists(arena, join(arena, root, "output/charts/top.png")));
  CHECK(exists(arena, join(arena, root, "input/a.txt")));
  CHECK(exists(arena, join(arena, root, "src/main.seq")));

  /* Clean is idempotent, so it can run on a project that was never built. */
  seq_strbuf_clear(&report);
  CHECK_STATUS(seq_project_clean(arena, &paths, true, &report, &error), kSeqOk);
  CHECK(seq_str_is_empty(seq_strbuf_str(&report)));

  remove_tree(arena, root);
}

static void test_clean_does_not_follow_links(SeqArena *arena) {
  /* A link inside runs/ that points at something outside the project must be
   * unlinked, not descended into. This is the case that would otherwise make
   * `seqc clean` delete a user's files. */
  const SeqStr root = make_project(arena, "cleanlinks");
  const SeqStr outside = join(arena, g_work, "cleanlinks-outside");
  remove_tree(arena, outside);
  make_dirs(arena, outside);
  write_text(arena, join(arena, outside, "precious.txt"), "keep me\n");

  if (symlink(cstr(arena, outside),
              cstr(arena, join(arena, root, "output/temp/runs/r1/escape"))) !=
      0) {
    FATAL("project_test: cannot create the fixture symlink");
  }

  SeqProjectPaths paths;
  CHECK_STATUS(seq_project_paths_for_root(arena, root, &paths), kSeqOk);
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_project_clean(arena, &paths, true, nullptr, &error), kSeqOk);
  CHECK(!exists(arena, join(arena, root, "output/temp/runs")));
  CHECK(exists(arena, join(arena, outside, "precious.txt")));

  remove_tree(arena, outside);
  remove_tree(arena, root);
}

/* --- Cache -------------------------------------------------------------------- */

static void test_cache_key(SeqArena *arena) {
  SeqJson *components = nullptr;
  SeqJson *value = nullptr;
  CHECK_STATUS(seq_json_new_object(arena, &components), kSeqOk);
  CHECK_STATUS(seq_json_new_string(arena, SEQ_STR_LIT("abc"), &value), kSeqOk);
  CHECK_STATUS(seq_json_set(arena, components, SEQ_STR_LIT("source"), value),
               kSeqOk);

  SeqStr first = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_cache_key(arena, components, &first), kSeqOk);
  CHECK(first.len == 64u);
  CHECK(seq_sha256_is_hex(first));

  /* The same document gives the same key; a changed one does not. */
  SeqStr again = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_cache_key(arena, components, &again), kSeqOk);
  CHECK_STR(again, first);
  CHECK_STATUS(seq_json_new_string(arena, SEQ_STR_LIT("abd"), &value), kSeqOk);
  CHECK_STATUS(seq_json_set(arena, components, SEQ_STR_LIT("source"), value),
               kSeqOk);
  SeqStr changed = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_cache_key(arena, components, &changed), kSeqOk);
  CHECK(!seq_str_eq(changed, first));
}

static void test_artifact_paths(SeqArena *arena) {
  SeqProjectPaths paths;
  CHECK_STATUS(
      seq_project_paths_for_root(arena, SEQ_STR_LIT("/tmp/demo"), &paths),
      kSeqOk);
  SeqArtifactPaths artifacts;
  CHECK_STATUS(
      seq_artifact_paths_for(arena, &paths, SEQ_STR_LIT("top3"), &artifacts),
      kSeqOk);
  CHECK_STR(artifacts.source, SEQ_STR_LIT("/tmp/demo/output/temp/top3.c"));
  CHECK_STR(artifacts.assembly, SEQ_STR_LIT("/tmp/demo/output/temp/top3.s"));
  CHECK_STR(artifacts.binary, SEQ_STR_LIT("/tmp/demo/output/temp/top3.bin"));
  CHECK_STR(artifacts.test_source,
            SEQ_STR_LIT("/tmp/demo/output/temp/test/top3_test.c"));
  CHECK_STR(artifacts.test_binary,
            SEQ_STR_LIT("/tmp/demo/output/temp/test/top3_test.bin"));
  CHECK_STR(artifacts.rel_source, SEQ_STR_LIT("output/temp/top3.c"));
  CHECK_STR(artifacts.rel_test_binary,
            SEQ_STR_LIT("output/temp/test/top3_test.bin"));
}

/* Builds an accepted build in `root` whose manifest matches its artifacts. */
static SeqStr write_accepted_build(SeqArena *arena, SeqStr root,
                                   SeqStr cache_key) {
  static const struct {
    const char *relative;
    const char *key;
    const char *contents;
  } kArtifacts[] = {
      {"output/temp/demo.c", "source", "int main(void){return 0;}\n"},
      {"output/temp/demo.s", "assembly", ".text\n"},
      {"output/temp/demo.bin", "binary", "ELF\n"},
      {"output/temp/test/demo_test.c", "test_source", "// test\n"},
      {"output/temp/test/demo_test.bin", "test_binary", "ELF\n"},
  };

  SeqJson *manifest = nullptr;
  SeqJson *hashes = nullptr;
  SeqJson *value = nullptr;
  if (seq_json_new_object(arena, &manifest) != kSeqOk ||
      seq_json_new_object(arena, &hashes) != kSeqOk) {
    FATAL("project_test: out of memory");
  }
  SeqDir dir;
  if (seq_dir_open_root(cstr(arena, root), &dir) != kSeqOk) {
    FATAL("project_test: cannot open the fixture project");
  }
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kArtifacts); ++i) {
    write_text(arena, join(arena, root, kArtifacts[i].relative),
               kArtifacts[i].contents);
    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    if (seq_sha256_file(dir, seq_str_from_cstr(kArtifacts[i].relative), arena,
                        hex) != kSeqOk ||
        seq_json_new_string(arena, seq_str_from_cstr(hex), &value) != kSeqOk ||
        seq_json_set(arena, hashes, seq_str_from_cstr(kArtifacts[i].key),
                     value) != kSeqOk) {
      FATAL("project_test: cannot hash a fixture artifact");
    }
  }
  seq_dir_close(&dir);

  SeqJson *plan = nullptr;
  if (seq_json_new_string(arena, cache_key, &value) != kSeqOk ||
      seq_json_set(arena, manifest, SEQ_STR_LIT("cache_key"), value) !=
          kSeqOk ||
      seq_json_set(arena, manifest, SEQ_STR_LIT("artifacts"), hashes) !=
          kSeqOk ||
      seq_json_new_object(arena, &plan) != kSeqOk ||
      seq_json_new_string(arena, SEQ_STR_LIT("demo"), &value) != kSeqOk ||
      seq_json_set(arena, plan, SEQ_STR_LIT("workflow"), value) != kSeqOk ||
      seq_json_set(arena, manifest, SEQ_STR_LIT("plan"), plan) != kSeqOk) {
    FATAL("project_test: out of memory");
  }

  SeqStr text = SEQ_STR_EMPTY;
  if (seq_json_dump(arena, manifest, 2u, &text) != kSeqOk) {
    FATAL("project_test: out of memory");
  }
  write_bytes(arena, join(arena, root, "output/temp/build.json"),
              (const char *)text.ptr, text.len);
  return text;
}

static void test_cache_load(SeqArena *arena) {
  const SeqStr root = make_project(arena, "cache");
  const SeqStr key = SEQ_STR_LIT(
      "0000000000000000000000000000000000000000000000000000000000000001");
  (void)write_accepted_build(arena, root, key);

  SeqProjectPaths paths;
  CHECK_STATUS(seq_project_paths_for_root(arena, root, &paths), kSeqOk);
  SeqJson *manifest = nullptr;
  const SeqJson *plan = nullptr;
  SeqStr reason = SEQ_STR_EMPTY;

  CHECK_STATUS(seq_cache_load_accepted(arena, &paths, SEQ_STR_LIT("demo"), key,
                                       &manifest, &plan, &reason),
               kSeqOk);
  CHECK(manifest != nullptr);
  CHECK(plan != nullptr);
  CHECK(seq_str_is_empty(reason));

  /* A different key is a miss, and says which category changed. */
  CHECK_STATUS(
      seq_cache_load_accepted(
          arena, &paths, SEQ_STR_LIT("demo"),
          SEQ_STR_LIT(
              "0000000000000000000000000000000000000000000000000000000000000002"),
          &manifest, &plan, &reason),
      kSeqErrNotFound);
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("the workflow, its inputs")));

  /* An edited binary is a miss: a stale or tampered executable is never run,
   * and the thing being cached is a binary compiled from model-written code. */
  write_text(arena, join(arena, root, "output/temp/demo.bin"), "TAMPERED\n");
  CHECK_STATUS(seq_cache_load_accepted(arena, &paths, SEQ_STR_LIT("demo"), key,
                                       &manifest, &plan, &reason),
               kSeqErrNotFound);
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("changed since it was accepted")));
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("output/temp/demo.bin")));

  /* A removed artifact is a miss that names the file. */
  (void)write_accepted_build(arena, root, key);
  (void)unlink(cstr(arena, join(arena, root, "output/temp/demo.s")));
  CHECK_STATUS(seq_cache_load_accepted(arena, &paths, SEQ_STR_LIT("demo"), key,
                                       &manifest, &plan, &reason),
               kSeqErrNotFound);
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("build artifact is missing")));
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("output/temp/demo.s")));

  /* An unreadable manifest is a miss, never a parse error that escapes. */
  write_text(arena, join(arena, root, "output/temp/build.json"), "{not json");
  CHECK_STATUS(seq_cache_load_accepted(arena, &paths, SEQ_STR_LIT("demo"), key,
                                       &manifest, &plan, &reason),
               kSeqErrNotFound);
  CHECK(seq_str_contains(reason, SEQ_STR_LIT("unreadable")));

  /* No manifest at all is the first-build case. */
  (void)unlink(cstr(arena, join(arena, root, "output/temp/build.json")));
  CHECK_STATUS(seq_cache_load_accepted(arena, &paths, SEQ_STR_LIT("demo"), key,
                                       &manifest, &plan, &reason),
               kSeqErrNotFound);
  CHECK_STR(reason, SEQ_STR_LIT("no accepted build yet"));

  remove_tree(arena, root);
}

/* --- Toolchain ------------------------------------------------------------------ */

static void test_toolchain(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  SeqToolchain toolchain;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_toolchain_locate(arena, &config, &toolchain, &error),
               kSeqOk);
  CHECK(seq_path_is_absolute(toolchain.cc));
  CHECK(!seq_str_is_empty(toolchain.cc_version));
  /* The first line only: `gcc --version` prints four, and the rest would make
   * the cache key churn on a distribution packaging change. */
  CHECK(!seq_str_contains(toolchain.cc_version, SEQ_STR_LIT("\n")));

  SeqJson *json = nullptr;
  CHECK_STATUS(seq_toolchain_to_json(arena, &toolchain, &json), kSeqOk);
  SeqStr text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, json, 0u, &text), kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"cc\":")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"cc_version\":")));
  /* The C++ compiler and the Google Test prefix went away in M10. */
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("cxx")));
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("gtest_root")));

  /* A compiler that is not installed is a prerequisite error naming the
   * setting, never a generated-code error. */
  SeqConfig absent;
  CHECK_STATUS(seq_config_defaults(&absent, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&absent, SEQ_STR_LIT("toolchain.cc"),
                              SEQ_STR_LIT("seq-no-such-compiler")),
               kSeqOk);
  CHECK_STATUS(seq_toolchain_locate(arena, &absent, &toolchain, &error),
               kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("toolchain.cc")));

}

static void test_build_sandbox_policy(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("paths.home"),
                              SEQ_STR_LIT(SEQ_TEST_HOME_DIR)),
               kSeqOk);
  SeqInstallation install;
  CHECK_STATUS(seq_installation_locate(arena, &config, &install), kSeqOk);
  SeqToolchain toolchain;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_toolchain_locate(arena, &config, &toolchain, &error),
               kSeqOk);

  SeqCompilerDriver driver;
  seq_compiler_driver_init(&driver, &toolchain, &install, &config);
  CHECK(driver.timeout_seconds != 0u);
  CHECK(driver.memory_bytes != 0u);

  SeqSandboxPolicy policy;
  CHECK_STATUS(seq_build_sandbox_policy(arena, &driver,
                                        join(arena, g_work, "attempt"),
                                        &policy),
               kSeqOk);
  /* The compiler needs subprocesses for cc1 and as. */
  CHECK(policy.allow_process_creation);

  bool has_usr = false;
  bool has_root = false;
  for (size_t i = 0u; i < policy.read_exec.len; ++i) {
    const SeqStr entry = *SEQ_VEC_AT(&policy.read_exec, i);
    has_usr = has_usr || seq_str_eq(entry, SEQ_STR_LIT("/usr"));
    /* A compiler prefix of "/" would expose the whole filesystem, so it is
     * never granted. */
    has_root = has_root || seq_str_eq(entry, SEQ_STR_LIT("/"));
  }
  CHECK(has_usr);
  CHECK(!has_root);

  bool has_ld_cache = false;
  bool has_include = false;
  bool has_etc = false;
  for (size_t i = 0u; i < policy.read_only.len; ++i) {
    const SeqStr entry = *SEQ_VEC_AT(&policy.read_only, i);
    has_ld_cache =
        has_ld_cache || seq_str_eq(entry, SEQ_STR_LIT("/etc/ld.so.cache"));
    has_include = has_include || seq_str_eq(entry, install.include_dir);
    /* Only the linker cache and the alternatives links from /etc; the rest
     * stays out of reach of an #include. */
    has_etc = has_etc || seq_str_eq(entry, SEQ_STR_LIT("/etc"));
  }
  CHECK(has_ld_cache);
  CHECK(has_include);
  CHECK(!has_etc);

  CHECK(policy.read_write.len == 2u);
  if (policy.read_write.len == 2u) {
    CHECK_STR(*SEQ_VEC_AT(&policy.read_write, 1u), SEQ_STR_LIT("/dev/null"));
  }
}

static void test_compiler_invocations(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("paths.home"),
                              SEQ_STR_LIT(SEQ_TEST_HOME_DIR)),
               kSeqOk);
  SeqInstallation install;
  CHECK_STATUS(seq_installation_locate(arena, &config, &install), kSeqOk);
  SeqToolchain toolchain;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_toolchain_locate(arena, &config, &toolchain, &error),
               kSeqOk);
  SeqCompilerDriver driver;
  seq_compiler_driver_init(&driver, &toolchain, &install, &config);

  const SeqStr work = join(arena, g_work, "compile");
  remove_tree(arena, work);
  make_dirs(arena, work);

  /* A real compile, in the real build sandbox. This is the end-to-end check
   * that the policy grants what gcc needs: if it did not, the compile would
   * fail with a denial rather than a diagnostic. */
  write_text(arena, join(arena, work, "unit.c"),
             "#include <stdio.h>\nint main(void){puts(\"hi\");return 0;}\n");
  SeqCompileResult result;
  CHECK_STATUS(seq_compiler_emit_assembly(arena, &driver, work,
                                          SEQ_STR_LIT("unit.c"),
                                          SEQ_STR_LIT("unit.s"), &result),
               kSeqOk);
  CHECK(result.ok);
  CHECK(!result.infrastructure_failure);
  CHECK(!result.isolation_failure);
  CHECK(exists(arena, join(arena, work, "unit.s")));
  CHECK(seq_str_contains(result.command, SEQ_STR_LIT("-std=c17")));
  CHECK(seq_str_contains(result.command, SEQ_STR_LIT("-fdiagnostics-color=never")));
  /* The private TMPDIR is removed afterwards rather than left in the attempt
   * directory, which the cache would otherwise hash. */
  CHECK(!exists(arena, join(arena, work, "tmp")));

  /* A compile error is a normal outcome, not an infrastructure failure: it is
   * what becomes a repair request. */
  write_text(arena, join(arena, work, "broken.c"), "int main(void){ return\n");
  CHECK_STATUS(seq_compiler_emit_assembly(arena, &driver, work,
                                          SEQ_STR_LIT("broken.c"),
                                          SEQ_STR_LIT("broken.s"), &result),
               kSeqOk);
  CHECK(!result.ok);
  CHECK(!result.infrastructure_failure);
  CHECK(!seq_str_is_empty(result.diagnostics));

  /* A source file outside the working directory is denied by the sandbox, not
   * read. This is the case the policy exists for. */
  write_text(arena, join(arena, g_work, "outside.c"),
             "int main(void){return 0;}\n");
  CHECK_STATUS(seq_compiler_emit_assembly(arena, &driver, work,
                                          join(arena, g_work, "outside.c"),
                                          SEQ_STR_LIT("outside.s"), &result),
               kSeqOk);
  CHECK(!result.ok);
  CHECK(!exists(arena, join(arena, work, "outside.s")));

  /* The static-link probe is what turns a missing libc.a into a prerequisite
   * message instead of a failure on every build. */
  CHECK_STATUS(
      seq_compiler_probe_static_link(arena, &driver, work, &result), kSeqOk);
  CHECK(!result.infrastructure_failure);

  remove_tree(arena, work);
}

int main(int argc, char *argv[]) {
  if (argc < 2) {
    (void)fprintf(stderr, "usage: %s <work-directory>\n", argv[0]);
    return 2;
  }

  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "project_test: cannot create an arena\n");
    return 1;
  }
  g_work = seq_str_from_cstr(argv[1]);

  test_project_paths(&arena);
  test_project_resolve(&arena);
  test_starter_source(&arena);
  test_installation(&arena);
  test_scaffold(&arena);
  test_ensure_layout(&arena);
  test_inputs(&arena);
  test_input_limits(&arena);
  test_inputs_reject_links(&arena);
  test_inputs_absent_directory(&arena);
  test_input_manifest_json(&arena);
  test_clean(&arena);
  test_clean_does_not_follow_links(&arena);
  test_cache_key(&arena);
  test_artifact_paths(&arena);
  test_cache_load(&arena);
  test_toolchain(&arena);
  test_build_sandbox_policy(&arena);
  test_compiler_invocations(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "%d of %d checks failed\n", failures, checks);
    return 1;
  }
  (void)printf("all %d checks passed\n", checks);
  return 0;
}
