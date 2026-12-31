/* Project layout, scaffolding, input enumeration, and housekeeping.
 *
 * Ported from src/project/project.cpp in M6. Two behaviours changed, both
 * toward refusing more:
 *
 *   - The input walk descends through directory descriptors rather than
 *     through std::filesystem::recursive_directory_iterator, so a directory
 *     component cannot be replaced by a symlink between being listed and being
 *     read. The C++ version checked the link status of each entry, which
 *     closes the obvious case but not the race.
 *
 *   - `seqc clean` removes through unlinkat relative to a descriptor on the
 *     project root instead of fs::remove_all on a rebuilt absolute path, for
 *     the same reason. The set of things it removes is unchanged.
 */
#define _POSIX_C_SOURCE 200809L

#include "project/project.h"

#include <stdlib.h>
#include <string.h>

#include "core/checked.h"
#include "core/io.h"
#include "core/str.h"
#include "seq/ast.h"
#include "support/sha256.h"
#include "support/util.h"
#include "validation/validator.h"

SEQ_VEC_CHECK_LAYOUT(SeqInputFileVec);
SEQ_VEC_CHECK_LAYOUT(SeqExcludedInputVec);

static const SeqStr kEmptyMarker = SEQ_STR_INIT(
    "Files placed in this directory are read-only input for the workflow.\n"
    "The generated program can open them with seq_input_open(). This marker\n"
    "file itself is ignored.\n");

/* --- Helpers --------------------------------------------------------------- */

/* base + "/" + relative, NUL-terminated.
 *
 * This does not make the safety check seq_path_join does, because `base` is an
 * absolute root and `relative` here is either a compile-time constant or a
 * name that seq_path_is_safe_relative has already accepted. Every caller that
 * handles an untrusted name checks it first; see collect_input_paths. */
static SeqStatus join_path(SeqArena *arena, SeqStr base, SeqStr relative,
                           SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, base.len + relative.len + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, base));
  if (base.len != 0u && base.ptr[base.len - 1u] != '/') {
    SEQ_TRY(seq_strbuf_push(&buf, '/'));
  }
  SEQ_TRY(seq_strbuf_append(&buf, relative));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus join_fixed(SeqArena *arena, SeqStr base, const char *relative,
                            SeqStr *out) {
  return join_path(arena, base, seq_str_from_cstr(relative), out);
}

/* An arena copy with a NUL after it, for paths that are handed to open() and
 * to argv as well as printed. */
static SeqStatus dup_terminated(SeqArena *arena, SeqStr s, SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, s.len + 1u));
  SEQ_TRY(seq_strbuf_append(&buf, s));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus format_error(SeqArena *arena, SeqStr *out, const char *format,
                              ...) SEQ_PRINTF_LIKE(3, 4);

static SeqStatus format_error(SeqArena *arena, SeqStr *out, const char *format,
                              ...) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 192u));
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  SEQ_TRY(status);
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* One transcript line. `directory` appends the trailing slash the C++ version
 * printed, which the integration tests match on. */
static SeqStatus report_line(SeqStrBuf *report, const char *prefix, SeqStr path,
                             bool directory) {
  if (report == nullptr) {
    return kSeqOk;
  }
  SEQ_TRY(seq_strbuf_append_cstr(report, prefix));
  SEQ_TRY(seq_strbuf_append(report, path));
  if (directory) {
    SEQ_TRY(seq_strbuf_push(report, '/'));
  }
  SEQ_TRY(seq_strbuf_push(report, '\n'));
  return kSeqOk;
}

/* kSeqFileRegular when `relative` under the absolute directory `base` is a
 * regular file. A directory that cannot be opened reports Missing, which is
 * what the caller wants to say about it anyway. */
static SeqStatus kind_under(SeqArena *arena, SeqStr base, SeqStr relative,
                            SeqFileKind *out) {
  *out = kSeqFileMissing;
  if (seq_str_is_empty(base)) {
    return kSeqOk;
  }
  const char *text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, base, &text));
  SeqDir dir;
  if (seq_dir_open_root(text, &dir) != kSeqOk) {
    return kSeqOk;
  }
  const SeqStatus status = seq_path_kind_at(dir, relative, arena, out);
  seq_dir_close(&dir);
  return status;
}

/* --- Installation ---------------------------------------------------------- */

SeqStatus seq_installation_locate(SeqArena *arena, const SeqConfig *config,
                                  SeqInstallation *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqInstallation){0};
  SeqStr home = SEQ_STR_EMPTY;

  const SeqStr configured = seq_config_get(config, SEQ_STR_LIT("paths.home"));
  if (!seq_str_is_empty(configured)) {
    SEQ_TRY(seq_path_absolute(arena, configured, &home));
  } else {
    SeqStr executable = SEQ_STR_EMPTY;
    SEQ_TRY(seq_executable_path(arena, &executable));
    if (!seq_str_is_empty(executable)) {
      /* <prefix>/bin/seqc becomes <prefix>/lib/seqc. */
      SEQ_TRY(join_fixed(arena, seq_path_parent(seq_path_parent(executable)),
                         "lib/seqc", &home));
    }
  }

  /* Resolved when it exists, left as written when it does not: `seqc doctor`
   * has to be able to name a home directory that is absent, which is the whole
   * point of the check it performs. */
  if (!seq_str_is_empty(home)) {
    SeqStr resolved = SEQ_STR_EMPTY;
    if (seq_path_canonical(arena, home, &resolved) == kSeqOk) {
      home = resolved;
    }
  }

  out->home = home;
  SEQ_TRY(join_fixed(arena, home, "include", &out->include_dir));
  SEQ_TRY(join_fixed(arena, home, "lib", &out->lib_dir));
  SEQ_TRY(join_fixed(arena, home, "templates", &out->templates_dir));
  return kSeqOk;
}

/* Shared by the template and runtime checks: both report the first missing
 * file with the same "set SEQC_HOME" hint. */
static SeqStatus require_files(SeqArena *arena, SeqStr directory,
                               const char *const *names, size_t count,
                               const char *what, SeqStr *error) {
  for (size_t i = 0u; i < count; ++i) {
    const SeqStr name = seq_str_from_cstr(names[i]);
    SeqFileKind kind = kSeqFileMissing;
    SEQ_TRY(kind_under(arena, directory, name, &kind));
    if (kind != kSeqFileRegular) {
      SeqStr path = SEQ_STR_EMPTY;
      SEQ_TRY(join_path(arena, directory, name, &path));
      SEQ_TRY(format_error(arena, error,
                           "%s not found: %" SEQ_STR_FMT
                           " (set SEQC_HOME to the seqc installation "
                           "directory)",
                           what, SEQ_STR_ARG(path)));
      return kSeqErrNotFound;
    }
  }
  return kSeqOk;
}

SeqStatus seq_installation_has_templates(SeqArena *arena,
                                         const SeqInstallation *install,
                                         SeqStr *error) {
  SEQ_REQUIRE(install != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  static const char *const kNames[] = {SEQ_GITIGNORE_TEMPLATE,
                                       SEQ_MAKEFILE_TEMPLATE};
  return require_files(arena, install->templates_dir, kNames,
                       SEQ_ARRAY_COUNT(kNames), "seqc template", error);
}

SeqStatus seq_installation_has_runtime(SeqArena *arena,
                                       const SeqInstallation *install,
                                       SeqStr *error) {
  SEQ_REQUIRE(install != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  static const char *const kHeader[] = {"seq_runtime.h"};
  static const char *const kLibrary[] = {"libseqrt.a"};
  SEQ_TRY(require_files(arena, install->include_dir, kHeader, 1u,
                        "seqc runtime", error));
  return require_files(arena, install->lib_dir, kLibrary, 1u, "seqc runtime",
                       error);
}

/* --- Project paths ---------------------------------------------------------- */

SeqStatus seq_project_paths_for_root(SeqArena *arena, SeqStr root,
                                     SeqProjectPaths *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqProjectPaths){0};
  /* An arena copy rather than a borrow: the caller's `root` may be a slice of
   * something shorter-lived, and these paths outlive this call. */
  SEQ_TRY(dup_terminated(arena, root, &out->root));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_SOURCE, &out->source));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_INPUT, &out->input));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_OUTPUT, &out->output));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_TEMP, &out->temp));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_TEST, &out->test));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_RUNS, &out->runs));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_LOCK_FILE, &out->lock_file));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_BUILD_FILE, &out->build_file));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_PUBLISHED, &out->published));
  SEQ_TRY(join_fixed(arena, root, SEQ_REL_BUSY_LOCK, &out->busy_lock));
  return kSeqOk;
}

SeqStatus seq_project_resolve(SeqArena *arena, SeqStr source_file,
                              SeqProjectPaths *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SeqStr canonical = SEQ_STR_EMPTY;
  const SeqStatus resolved = seq_path_canonical(arena, source_file, &canonical);
  if (resolved == kSeqErrNotFound) {
    SEQ_TRY(format_error(arena, error, "file not found: %" SEQ_STR_FMT,
                         SEQ_STR_ARG(source_file)));
    return kSeqErrNotFound;
  }
  SEQ_TRY(resolved);

  /* The layout is a hard requirement rather than a convention: the whole
   * project is derived from this one path, so accepting src/other.seq would
   * silently place output/ somewhere the user did not expect. */
  const SeqStr parent = seq_path_parent(canonical);
  if (!seq_str_eq(seq_path_basename(canonical), SEQ_STR_LIT("main.seq")) ||
      !seq_str_eq(seq_path_basename(parent), SEQ_STR_LIT("src"))) {
    SEQ_TRY(format_error(arena, error,
                         "the entry point must be <project>/src/main.seq, got "
                         "%" SEQ_STR_FMT,
                         SEQ_STR_ARG(source_file)));
    return kSeqErrInvalidArgument;
  }

  SEQ_TRY(seq_project_paths_for_root(arena, seq_path_parent(parent), out));
  out->source = canonical;
  return kSeqOk;
}

SeqStatus seq_project_open_root(SeqArena *arena, const SeqProjectPaths *paths,
                                SeqDir *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(out != nullptr);

  const char *text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, paths->root, &text));
  return seq_dir_open_root(text, out);
}

SeqStatus seq_project_starter_source(SeqArena *arena, SeqStr name,
                                     SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "model(\"" SEQ_REFERENCE_MODEL_URL
                                       "\")\nbackend.C()\nname = \""));
  SEQ_TRY(seq_strbuf_append(&buf, name));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf, "\"\n\nstep step1():\n    ask(\"print Hello from Seq\")\n"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* --- Scaffolding ------------------------------------------------------------ */

static SeqStatus copy_template(SeqArena *arena, SeqDir templates_dir,
                               const char *name, SeqDir target_dir,
                               SeqStr target_relative, SeqStr *error) {
  SeqStr data = SEQ_STR_EMPTY;
  const SeqStatus read = seq_io_read_file(arena, templates_dir,
                                          seq_str_from_cstr(name), 0u, &data);
  if (read != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot read seqc template %s", name));
    return read;
  }
  /* 0644: these are copied into a user's project and are theirs to read with an
   * ordinary editor, unlike the 0600 run records. */
  const SeqStatus written =
      seq_io_write_file_atomic(arena, target_dir, target_relative, data, 0644u);
  if (written != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot write %" SEQ_STR_FMT,
                         SEQ_STR_ARG(target_relative)));
  }
  return written;
}

/* The tree `seqc new` creates, in the order the C++ version printed it. */
typedef struct ScaffoldStep {
  const char *relative;
  bool directory;
  /* nullptr for a directory, SEQ_GITIGNORE_TEMPLATE or SEQ_MAKEFILE_TEMPLATE
   * for a copied template, and otherwise the file's contents are taken from
   * `data`. */
  const char *template_name;
  SeqStr data;
} ScaffoldStep;

SeqStatus seq_project_scaffold(SeqArena *arena, SeqStr name, SeqStr parent,
                               const SeqInstallation *install,
                               SeqStrBuf *report, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(install != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SeqStr reason = SEQ_STR_EMPTY;
  if (!seq_is_valid_project_name(name, &reason)) {
    SEQ_TRY(format_error(arena, error,
                         "invalid project name '%" SEQ_STR_FMT
                         "': %" SEQ_STR_FMT,
                         SEQ_STR_ARG(name), SEQ_STR_ARG(reason)));
    return kSeqErrInvalidArgument;
  }
  SEQ_TRY(seq_installation_has_templates(arena, install, error));

  const char *parent_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, parent, &parent_text));
  SeqDir parent_dir;
  if (seq_dir_open_root(parent_text, &parent_dir) != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot open %s", parent_text));
    return kSeqErrIo;
  }

  SeqStatus status = kSeqOk;
  SeqDir root_dir = SEQ_DIR_INVALID;
  SeqDir templates_dir = SEQ_DIR_INVALID;
  bool created_root = false;
  SeqStr starter = SEQ_STR_EMPTY;
  SeqFileKind kind = kSeqFileMissing;
  const char *templates_text = nullptr;

  /* A destination that already exists is refused rather than merged into: the
   * cleanup path below removes the whole tree, and it must never be able to
   * remove something this call did not make. seq_path_kind_at does not follow
   * links, so an existing symlink counts as existing. */
  SEQ_TRY_GOTO(seq_path_kind_at(parent_dir, name, arena, &kind), status,
               cleanup);
  if (kind != kSeqFileMissing) {
    SeqStr shown = SEQ_STR_EMPTY;
    SEQ_TRY_GOTO(join_path(arena, parent, name, &shown), status, cleanup);
    SEQ_TRY_GOTO(format_error(arena, error,
                              "destination already exists: %" SEQ_STR_FMT,
                              SEQ_STR_ARG(shown)),
                 status, cleanup);
    status = kSeqErrDenied;
    goto cleanup;
  }

  SEQ_TRY_GOTO(seq_dir_make_all(parent_dir, name, arena), status, cleanup);
  created_root = true;
  SEQ_TRY_GOTO(seq_dir_open_at(parent_dir, name, arena, &root_dir), status,
               cleanup);
  SEQ_TRY_GOTO(seq_str_to_cstr(arena, install->templates_dir, &templates_text),
               status, cleanup);
  SEQ_TRY_GOTO(seq_dir_open_root(templates_text, &templates_dir), status,
               cleanup);
  SEQ_TRY_GOTO(seq_project_starter_source(arena, name, &starter), status,
               cleanup);

  if (report != nullptr) {
    SEQ_TRY_GOTO(seq_strbuf_append_cstr(report,
                                        "Seq Compiler\n\nCreating project: "),
                 status, cleanup);
    SEQ_TRY_GOTO(seq_strbuf_append(report, name), status, cleanup);
    SEQ_TRY_GOTO(seq_strbuf_append_cstr(report, "\n\n"), status, cleanup);
  }
  SEQ_TRY_GOTO(report_line(report, "[create] ", name, true), status, cleanup);

  const ScaffoldStep steps[] = {
      {"src", true, nullptr, SEQ_STR_EMPTY},
      {SEQ_REL_SOURCE, false, nullptr, starter},
      {SEQ_REL_INPUT, true, nullptr, SEQ_STR_EMPTY},
      {"input/.empty", false, nullptr, kEmptyMarker},
      {SEQ_REL_OUTPUT, true, nullptr, SEQ_STR_EMPTY},
      {SEQ_REL_TEMP, true, nullptr, SEQ_STR_EMPTY},
      {"output/temp/.gitignore", false, SEQ_GITIGNORE_TEMPLATE, SEQ_STR_EMPTY},
      {"output/temp/Makefile", false, SEQ_MAKEFILE_TEMPLATE, SEQ_STR_EMPTY},
      {SEQ_REL_TEST, true, nullptr, SEQ_STR_EMPTY},
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(steps); ++i) {
    const SeqStr relative = seq_str_from_cstr(steps[i].relative);
    if (steps[i].directory) {
      SEQ_TRY_GOTO(seq_dir_make_all(root_dir, relative, arena), status,
                   cleanup);
    } else if (steps[i].template_name != nullptr) {
      SEQ_TRY_GOTO(copy_template(arena, templates_dir, steps[i].template_name,
                                 root_dir, relative, error),
                   status, cleanup);
    } else {
      SEQ_TRY_GOTO(seq_io_write_file_atomic(arena, root_dir, relative,
                                            steps[i].data, 0644u),
                   status, cleanup);
    }
    SeqStr shown = SEQ_STR_EMPTY;
    SEQ_TRY_GOTO(join_path(arena, name, relative, &shown), status, cleanup);
    SEQ_TRY_GOTO(report_line(report, "[create] ", shown, steps[i].directory),
                 status, cleanup);
  }

  if (report != nullptr) {
    SEQ_TRY_GOTO(
        seq_strbuf_append_cstr(report, "\nModel: " SEQ_REFERENCE_MODEL_URL
                                       "\nBackend: C\nTarget: Linux x86_64\n\n"
                                       "Project created successfully.\n\n"
                                       "Next:\n  cd "),
        status, cleanup);
    SEQ_TRY_GOTO(seq_strbuf_append(report, name), status, cleanup);
    SEQ_TRY_GOTO(
        seq_strbuf_append_cstr(
            report,
            "\n  seqc doctor\n  seqc model pull\n  seqc src/main.seq\n\n"
            "Execution requires a configured model runtime and GCC with the "
            "static C library.\n"),
        status, cleanup);
  }

cleanup:
  if (seq_dir_is_open(templates_dir)) {
    seq_dir_close(&templates_dir);
  }
  if (seq_dir_is_open(root_dir)) {
    seq_dir_close(&root_dir);
  }
  if (status != kSeqOk && created_root) {
    /* Only this call created the directory, so removing it cannot touch user
     * data. A failure of the removal is deliberately dropped: the caller is
     * already being told why the scaffold failed, and a second message about
     * the cleanup would bury it. */
    (void)seq_dir_remove_all(parent_dir, name, arena);
  }
  seq_dir_close(&parent_dir);
  return status;
}

SeqStatus seq_project_ensure_layout(SeqArena *arena,
                                    const SeqProjectPaths *paths,
                                    const SeqInstallation *install,
                                    SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(install != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SEQ_TRY(seq_installation_has_templates(arena, install, error));

  SeqDir root_dir;
  if (seq_project_open_root(arena, paths, &root_dir) != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot open %" SEQ_STR_FMT,
                         SEQ_STR_ARG(paths->root)));
    return kSeqErrIo;
  }

  static const struct {
    const char *source;
    const char *target;
  } kTemplates[] = {
      {SEQ_GITIGNORE_TEMPLATE, "output/temp/.gitignore"},
      {SEQ_MAKEFILE_TEMPLATE, "output/temp/Makefile"},
  };

  SeqStatus status = kSeqOk;
  SeqDir templates_dir = SEQ_DIR_INVALID;
  const char *templates_text = nullptr;
  SEQ_TRY_GOTO(seq_dir_make_all(root_dir, SEQ_STR_LIT(SEQ_REL_TEMP), arena),
               status, cleanup);
  SEQ_TRY_GOTO(seq_dir_make_all(root_dir, SEQ_STR_LIT(SEQ_REL_TEST), arena),
               status, cleanup);
  SEQ_TRY_GOTO(seq_str_to_cstr(arena, install->templates_dir, &templates_text),
               status, cleanup);
  SEQ_TRY_GOTO(seq_dir_open_root(templates_text, &templates_dir), status,
               cleanup);

  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kTemplates); ++i) {
    const SeqStr target = seq_str_from_cstr(kTemplates[i].target);
    SeqFileKind kind = kSeqFileMissing;
    SEQ_TRY_GOTO(seq_path_kind_at(root_dir, target, arena, &kind), status,
                 cleanup);
    /* Anything already there, including a link, is left alone: the user may
     * have edited the Makefile, and overwriting it would discard their work. */
    if (kind != kSeqFileMissing) {
      continue;
    }
    SEQ_TRY_GOTO(copy_template(arena, templates_dir, kTemplates[i].source,
                               root_dir, target, error),
                 status, cleanup);
  }

cleanup:
  if (seq_dir_is_open(templates_dir)) {
    seq_dir_close(&templates_dir);
  }
  seq_dir_close(&root_dir);
  return status;
}

/* --- Input enumeration ------------------------------------------------------- */

static SeqStr classify_content(SeqStr data) {
  static const SeqStr kPngSignature = SEQ_STR_INIT("\x89PNG\r\n\x1a\n");
  if (seq_str_starts_with(data, kPngSignature)) {
    return SEQ_STR_LIT("png");
  }
  size_t nul_at = 0u;
  if (!seq_str_find_byte(data, 0u, &nul_at) && seq_str_is_valid_utf8(data)) {
    return SEQ_STR_LIT("text");
  }
  return SEQ_STR_LIT("binary");
}

/* One entry of the pending walk: a directory handle and the path that reaches
 * it, relative to input/. */
typedef struct PendingDir {
  SeqDir dir;
  SeqStr relative;
} PendingDir;

SEQ_VEC_DECLARE(PendingDirVec, PendingDir);
SEQ_VEC_CHECK_LAYOUT(PendingDirVec);

/* Breadth-first over descriptors. Paths are collected first and contents read
 * afterwards, so the file-count limit is enforced before anything is hashed. */
static SeqStatus collect_input_paths(SeqArena *arena, SeqDir input_dir,
                                     SeqStrVec *found,
                                     SeqExcludedInputVec *excluded,
                                     SeqStr *error) {
  PendingDirVec pending;
  SEQ_TRY(seq_vec_init(&pending, arena, 8u));
  PendingDir *first = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(&pending, &first));
  first->dir = input_dir;
  first->relative = SEQ_STR_EMPTY;

  SeqStatus status = kSeqOk;
  size_t next = 0u;
  while (next < pending.len && status == kSeqOk) {
    const PendingDir current = *SEQ_VEC_AT(&pending, next);
    ++next;

    SeqDirEntryVec entries;
    status = seq_dir_list(current.dir, arena, &entries);
    if (status != kSeqOk) {
      const SeqStatus reported =
          format_error(arena, error, "cannot read input/%" SEQ_STR_FMT,
                       SEQ_STR_ARG(current.relative));
      if (reported != kSeqOk) {
        status = reported;
      }
      break;
    }

    for (size_t i = 0u; i < entries.len && status == kSeqOk; ++i) {
      const SeqDirEntry *const entry = SEQ_VEC_AT(&entries, i);
      SeqStr relative = entry->name;
      if (!seq_str_is_empty(current.relative)) {
        status = join_path(arena, current.relative, entry->name, &relative);
        if (status != kSeqOk) {
          break;
        }
      }

      /* A name that is not a safe relative path is refused before it reaches a
       * manifest, a prompt, or a terminal. */
      if (!seq_path_is_safe_relative(relative)) {
        status = format_error(arena, error,
                              "input file name is not acceptable (control "
                              "characters, backslashes, or invalid UTF-8): "
                              "input/%" SEQ_STR_FMT,
                              SEQ_STR_ARG(relative));
        if (status == kSeqOk) {
          status = kSeqErrDenied;
        }
        break;
      }

      if (entry->kind == kSeqFileDirectory) {
        PendingDir *slot = nullptr;
        status = SEQ_VEC_PUSH(&pending, &slot);
        if (status != kSeqOk) {
          break;
        }
        status = seq_dir_open_at(current.dir, entry->name, arena, &slot->dir);
        if (status != kSeqOk) {
          SEQ_VEC_POP(&pending);
          const SeqStatus reported =
              format_error(arena, error, "cannot read input/%" SEQ_STR_FMT,
                           SEQ_STR_ARG(relative));
          if (reported != kSeqOk) {
            status = reported;
          }
          break;
        }
        slot->relative = relative;
      } else if (entry->kind == kSeqFileRegular) {
        if (seq_str_eq(relative, SEQ_STR_LIT(".empty"))) {
          SeqExcludedInput *slot = nullptr;
          status = SEQ_VEC_PUSH(excluded, &slot);
          if (status != kSeqOk) {
            break;
          }
          slot->path = relative;
          slot->reason = SEQ_STR_LIT("placeholder marker");
          continue;
        }
        SeqStr *slot = nullptr;
        status = SEQ_VEC_PUSH(found, &slot);
        if (status == kSeqOk) {
          *slot = relative;
        }
      } else if (entry->kind == kSeqFileOther) {
        /* seq_dir_list does not follow links, so a link reports as Other, as
         * do devices, sockets, and fifos. Opening a fifo would block the
         * compiler indefinitely and a device could return unbounded data, so
         * none of them is accepted. */
        status = format_error(
            arena, error,
            "input/%" SEQ_STR_FMT
            " is a symbolic link or not a regular file; links, devices, "
            "sockets, and pipes are not accepted as input",
            SEQ_STR_ARG(relative));
        if (status == kSeqOk) {
          status = kSeqErrDenied;
        }
        break;
      }
      /* kSeqFileMissing: listed and then gone. Nothing to read, nothing to
       * report. */
    }
  }

  /* The root handle is the caller's; everything opened here is closed here. */
  for (size_t i = 1u; i < pending.len; ++i) {
    PendingDir *const item = SEQ_VEC_AT(&pending, i);
    if (seq_dir_is_open(item->dir)) {
      seq_dir_close(&item->dir);
    }
  }
  return status;
}

static int compare_paths(const void *a, const void *b) {
  return seq_str_compare(*(const SeqStr *)a, *(const SeqStr *)b);
}

SeqStatus seq_inputs_enumerate(SeqArena *arena, const SeqProjectPaths *paths,
                               const SeqConfig *config, SeqInputManifest *out,
                               SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  *out = (SeqInputManifest){0};
  SEQ_TRY(seq_vec_init(&out->files, arena, 8u));
  SEQ_TRY(seq_vec_init(&out->excluded, arena, 2u));

  const uint64_t mib = 1024u * 1024u;
  const uint64_t max_file =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("inputs.max_file_mb")) *
      mib;
  const uint64_t max_total =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("inputs.max_total_mb")) *
      mib;
  const uint64_t max_files =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("inputs.max_files"));
  out->preview_bytes =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("inputs.preview_bytes"));

  SeqDir root_dir;
  if (seq_project_open_root(arena, paths, &root_dir) != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot open %" SEQ_STR_FMT,
                         SEQ_STR_ARG(paths->root)));
    return kSeqErrIo;
  }

  SeqStatus status = kSeqOk;
  SeqDir input_dir = SEQ_DIR_INVALID;
  SeqStrVec found;
  SeqFileKind kind = kSeqFileMissing;

  SEQ_TRY_GOTO(
      seq_path_kind_at(root_dir, SEQ_STR_LIT(SEQ_REL_INPUT), arena, &kind),
      status, cleanup);
  if (kind == kSeqFileMissing) {
    goto cleanup; /* No input directory: no inputs. */
  }
  if (kind != kSeqFileDirectory) {
    SEQ_TRY_GOTO(format_error(arena, error,
                              "input/ must be a real directory, not a link or "
                              "a file"),
                 status, cleanup);
    status = kSeqErrDenied;
    goto cleanup;
  }
  SEQ_TRY_GOTO(
      seq_dir_open_at(root_dir, SEQ_STR_LIT(SEQ_REL_INPUT), arena, &input_dir),
      status, cleanup);

  SEQ_TRY_GOTO(seq_vec_init(&found, arena, 16u), status, cleanup);
  SEQ_TRY_GOTO(
      collect_input_paths(arena, input_dir, &found, &out->excluded, error),
      status, cleanup);

  /* Byte order of the relative path: the same on every machine and locale, and
   * the cache key depends on it. */
  if (found.len > 1u) {
    qsort(found.items, found.len, sizeof(*found.items), compare_paths);
  }
  if ((uint64_t)found.len > max_files) {
    SEQ_TRY_GOTO(format_error(arena, error,
                              "input/ holds %zu files: the limit is %llu "
                              "(setting inputs.max_files)",
                              found.len, (unsigned long long)max_files),
                 status, cleanup);
    status = kSeqErrLimit;
    goto cleanup;
  }

  for (size_t i = 0u; i < found.len; ++i) {
    const SeqStr relative = *SEQ_VEC_AT(&found, i);

    uint64_t size = 0u;
    status = seq_io_file_size(input_dir, relative, arena, &size);
    if (status != kSeqOk) {
      SEQ_TRY_GOTO(format_error(arena, error,
                                "cannot read input/%" SEQ_STR_FMT,
                                SEQ_STR_ARG(relative)),
                   status, cleanup);
      goto cleanup;
    }
    if (size > max_file) {
      char actual[32];
      char limit[32];
      (void)seq_format_bytes(size, actual, sizeof(actual));
      (void)seq_format_bytes(max_file, limit, sizeof(limit));
      SEQ_TRY_GOTO(format_error(arena, error,
                                "input/%" SEQ_STR_FMT
                                " is %s: the limit is %s (setting "
                                "inputs.max_file_mb)",
                                SEQ_STR_ARG(relative), actual, limit),
                   status, cleanup);
      status = kSeqErrLimit;
      goto cleanup;
    }
    out->total_bytes += size;
    if (out->total_bytes > max_total) {
      char limit[32];
      (void)seq_format_bytes(max_total, limit, sizeof(limit));
      SEQ_TRY_GOTO(format_error(arena, error,
                                "input/ is larger than %s in total (setting "
                                "inputs.max_total_mb)",
                                limit),
                   status, cleanup);
      status = kSeqErrLimit;
      goto cleanup;
    }

    SeqStr data = SEQ_STR_EMPTY;
    status =
        seq_io_read_file(arena, input_dir, relative, (size_t)max_file, &data);
    if (status != kSeqOk) {
      SEQ_TRY_GOTO(format_error(arena, error,
                                "cannot read input/%" SEQ_STR_FMT,
                                SEQ_STR_ARG(relative)),
                   status, cleanup);
      goto cleanup;
    }

    SeqInputFile *slot = nullptr;
    SEQ_TRY_GOTO(SEQ_VEC_PUSH(&out->files, &slot), status, cleanup);
    slot->path = relative;
    slot->size = size;
    slot->type = classify_content(data);
    slot->preview = SEQ_STR_EMPTY;

    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    seq_sha256_hex(data, hex);
    SEQ_TRY_GOTO(seq_str_dup(arena, seq_str_from_cstr(hex), &slot->sha256),
                 status, cleanup);

    if (seq_str_eq(slot->type, SEQ_STR_LIT("text"))) {
      size_t length = data.len < (size_t)out->preview_bytes
                          ? data.len
                          : (size_t)out->preview_bytes;
      /* Do not cut a multi-byte character in half: a truncated sequence in a
       * prompt is invalid UTF-8 the model has to guess at. */
      while (length > 0u && length < data.len &&
             (data.ptr[length] & 0xC0u) == 0x80u) {
        --length;
      }
      slot->preview = seq_str_take(data, length);
      slot->preview_truncated = length < data.len;
    }
  }

cleanup:
  if (seq_dir_is_open(input_dir)) {
    seq_dir_close(&input_dir);
  }
  seq_dir_close(&root_dir);
  return status;
}

SeqStatus seq_input_manifest_to_json(SeqArena *arena,
                                     const SeqInputManifest *manifest,
                                     SeqJson **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(manifest != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqJson *json = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &json));
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_int(arena, 1, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("schema_version"), value));

  SeqJson *list = nullptr;
  SEQ_TRY(seq_json_new_array(arena, &list));
  for (size_t i = 0u; i < manifest->files.len; ++i) {
    const SeqInputFile *const file = SEQ_VEC_AT(&manifest->files, i);
    SeqJson *entry = nullptr;
    SEQ_TRY(seq_json_new_object(arena, &entry));
    SEQ_TRY(seq_json_new_string(arena, file->path, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("path"), value));
    SEQ_TRY(seq_json_new_int(arena, (int64_t)file->size, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("size"), value));
    SEQ_TRY(seq_json_new_string(arena, file->type, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("type"), value));
    SEQ_TRY(seq_json_new_string(arena, file->sha256, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("sha256"), value));
    /* What is shown to the model, as opposed to what the generated program can
     * read (the whole file). */
    SEQ_TRY(seq_json_new_int(arena, (int64_t)file->preview.len, &value));
    SEQ_TRY(
        seq_json_set(arena, entry, SEQ_STR_LIT("bytes_shown_to_model"), value));
    SEQ_TRY(seq_json_new_bool(arena, file->preview_truncated, &value));
    SEQ_TRY(
        seq_json_set(arena, entry, SEQ_STR_LIT("preview_truncated"), value));
    SEQ_TRY(seq_json_push(arena, list, entry));
  }
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("files"), list));

  SeqJson *skipped = nullptr;
  SEQ_TRY(seq_json_new_array(arena, &skipped));
  for (size_t i = 0u; i < manifest->excluded.len; ++i) {
    const SeqExcludedInput *const item = SEQ_VEC_AT(&manifest->excluded, i);
    SeqJson *entry = nullptr;
    SEQ_TRY(seq_json_new_object(arena, &entry));
    SEQ_TRY(seq_json_new_string(arena, item->path, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("path"), value));
    SEQ_TRY(seq_json_new_string(arena, item->reason, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("reason"), value));
    SEQ_TRY(seq_json_push(arena, skipped, entry));
  }
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("excluded"), skipped));

  SEQ_TRY(seq_json_new_int(arena, (int64_t)manifest->total_bytes, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("total_bytes"), value));

  SeqStrBuf policy;
  SEQ_TRY(seq_strbuf_init(&policy, arena, 192u));
  SEQ_TRY(seq_strbuf_append_cstr(
      &policy,
      "The model sees each file's path, size, type, and hash, and at most the "
      "first "));
  SEQ_TRY(seq_strbuf_append_u64(&policy, manifest->preview_bytes));
  SEQ_TRY(seq_strbuf_append_cstr(
      &policy, " bytes of each text file. Binary files are never shown."));
  SEQ_TRY(seq_json_new_string(arena, seq_strbuf_str(&policy), &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("preview_policy"), value));

  *out = json;
  return kSeqOk;
}

SeqStatus seq_input_manifest_identity(SeqArena *arena,
                                      const SeqInputManifest *manifest,
                                      SeqJson **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(manifest != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqJson *list = nullptr;
  SEQ_TRY(seq_json_new_array(arena, &list));
  for (size_t i = 0u; i < manifest->files.len; ++i) {
    const SeqInputFile *const file = SEQ_VEC_AT(&manifest->files, i);
    SeqJson *entry = nullptr;
    SeqJson *value = nullptr;
    SEQ_TRY(seq_json_new_object(arena, &entry));
    SEQ_TRY(seq_json_new_string(arena, file->path, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("path"), value));
    SEQ_TRY(seq_json_new_string(arena, file->sha256, &value));
    SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("sha256"), value));
    SEQ_TRY(seq_json_push(arena, list, entry));
  }
  *out = list;
  return kSeqOk;
}

/* --- Housekeeping ------------------------------------------------------------ */

/* Removes the entries of `relative` whose names end in one of `suffixes`.
 *
 * Artifacts are recognized by extension rather than the directory being
 * emptied, so that the templates, the published-file record, and anything the
 * user put there stay in place. */
static SeqStatus remove_matching(SeqArena *arena, SeqDir root, SeqStr relative,
                                 const char *const *suffixes, size_t count,
                                 SeqStrBuf *report, SeqStr *error) {
  SeqFileKind kind = kSeqFileMissing;
  SEQ_TRY(seq_path_kind_at(root, relative, arena, &kind));
  if (kind != kSeqFileDirectory) {
    return kSeqOk;
  }

  SeqDir dir;
  const SeqStatus opened = seq_dir_open_at(root, relative, arena, &dir);
  if (opened == kSeqErrNotFound) {
    return kSeqOk;
  }
  SEQ_TRY(opened);

  SeqDirEntryVec entries;
  SeqStatus status = seq_dir_list(dir, arena, &entries);
  for (size_t i = 0u; i < entries.len && status == kSeqOk; ++i) {
    const SeqDirEntry *const entry = SEQ_VEC_AT(&entries, i);
    if (entry->kind != kSeqFileRegular) {
      continue;
    }
    bool matched = false;
    for (size_t s = 0u; s < count && !matched; ++s) {
      matched = seq_str_ends_with(entry->name, seq_str_from_cstr(suffixes[s]));
    }
    if (!matched) {
      continue;
    }
    status = seq_dir_remove_file(dir, entry->name, arena);
    if (status != kSeqOk) {
      const SeqStatus reported =
          format_error(arena, error,
                       "cannot remove %" SEQ_STR_FMT "/%" SEQ_STR_FMT,
                       SEQ_STR_ARG(relative), SEQ_STR_ARG(entry->name));
      if (reported != kSeqOk) {
        status = reported;
      }
      break;
    }
    SeqStr shown = SEQ_STR_EMPTY;
    status = join_path(arena, relative, entry->name, &shown);
    if (status == kSeqOk) {
      status = report_line(report, "[remove] ", shown, false);
    }
  }
  seq_dir_close(&dir);
  return status;
}

/* Removes one path and reports it, doing nothing when it is already absent. */
static SeqStatus remove_and_report(SeqArena *arena, SeqDir root,
                                   SeqStr relative, SeqStrBuf *report) {
  SeqFileKind kind = kSeqFileMissing;
  SEQ_TRY(seq_path_kind_at(root, relative, arena, &kind));
  if (kind == kSeqFileMissing) {
    return kSeqOk;
  }
  SEQ_TRY(seq_dir_remove_all(root, relative, arena));
  return report_line(report, "[remove] ", relative, false);
}

SeqStatus seq_project_clean(SeqArena *arena, const SeqProjectPaths *paths,
                            bool all, SeqStrBuf *report, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SeqDir root_dir;
  if (seq_project_open_root(arena, paths, &root_dir) != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot open %" SEQ_STR_FMT,
                         SEQ_STR_ARG(paths->root)));
    return kSeqErrIo;
  }

  static const char *const kTempSuffixes[] = {".c", ".s", ".bin"};
  static const char *const kTestSuffixes[] = {"_test.c", "_test.bin", ".o"};

  SeqStatus status = kSeqOk;
  /* Run records always go. They hold prompts, responses, and input excerpts,
   * which is exactly what someone running `seqc clean` means to discard. */
  SEQ_TRY_GOTO(
      remove_and_report(arena, root_dir, SEQ_STR_LIT(SEQ_REL_RUNS), report),
      status, cleanup);
  if (!all) {
    goto cleanup;
  }
  SEQ_TRY_GOTO(remove_and_report(arena, root_dir,
                                 SEQ_STR_LIT(SEQ_REL_BUILD_FILE), report),
               status, cleanup);
  SEQ_TRY_GOTO(remove_matching(arena, root_dir, SEQ_STR_LIT(SEQ_REL_TEMP),
                               kTempSuffixes, SEQ_ARRAY_COUNT(kTempSuffixes),
                               report, error),
               status, cleanup);
  SEQ_TRY_GOTO(remove_matching(arena, root_dir, SEQ_STR_LIT(SEQ_REL_TEST),
                               kTestSuffixes, SEQ_ARRAY_COUNT(kTestSuffixes),
                               report, error),
               status, cleanup);

cleanup:
  seq_dir_close(&root_dir);
  return status;
}
