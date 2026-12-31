/* The smaller commands: new, check, doctor, model pull, and clean. */
#define _POSIX_C_SOURCE 200809L

#include "cli/commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "project/project.h"
#include "seq/exit_codes.h"
#include "seq/model.h"
#include "support/config.h"
#include "support/process.h"
#include "toolchain/toolchain.h"
#include "validation/validator.h"

/* --- Reporting --------------------------------------------------------------
 *
 * stdout is flushed before anything goes to stderr, so an error never appears
 * above the stage lines it followed. */

int seq_fail(int code, const char *format, ...) {
  (void)fflush(stdout);
  (void)fputs("seqc: error: ", stderr);
  va_list args;
  va_start(args, format);
  (void)vfprintf(stderr, format, args);
  va_end(args);
  (void)fputc('\n', stderr);
  return code;
}

void seq_hint(const char *format, ...) {
  (void)fputs("  ", stderr);
  va_list args;
  va_start(args, format);
  (void)vfprintf(stderr, format, args);
  va_end(args);
  (void)fputc('\n', stderr);
}

bool seq_use_color(void) {
  const char *const no_color = getenv("NO_COLOR");
  if (no_color != nullptr && no_color[0] != '\0') {
    return false;
  }
  return isatty(fileno(stderr)) != 0;
}

/* --- Shared helpers ----------------------------------------------------------- */

int seq_cli_load_config(SeqArena *arena, const SeqStrVec *overrides,
                        SeqConfig *out) {
  SeqStr config_text = SEQ_STR_EMPTY;
  SeqStr path = SEQ_STR_EMPTY;
  bool have_file = false;
  if (seq_config_file_path(arena, &path) == kSeqOk &&
      !seq_str_is_empty(path)) {
    const SeqStr directory = seq_path_parent(path);
    const char *directory_text = nullptr;
    if (seq_str_to_cstr(arena, directory, &directory_text) == kSeqOk) {
      SeqDir dir;
      if (seq_dir_open_root(directory_text, &dir) == kSeqOk) {
        have_file = seq_io_read_file(arena, dir, seq_path_basename(path),
                                     1024u * 1024u, &config_text) == kSeqOk;
        seq_dir_close(&dir);
      }
    }
  }

  SeqStr error = SEQ_STR_EMPTY;
  if (seq_config_load(out, arena, overrides, config_text, seq_config_env_getenv,
                      nullptr, &error) == kSeqOk) {
    return kSeqExitOk;
  }
  /* A parse error names the file it came from. "line 1: expected key = value"
   * on its own does not say which file, and the configuration file is the one
   * input to seqc the user did not pass on the command line. */
  if (have_file && seq_str_starts_with(error, SEQ_STR_LIT("line "))) {
    return seq_fail(kSeqExitUsage, "%" SEQ_STR_FMT ": %" SEQ_STR_FMT,
                    SEQ_STR_ARG(path), SEQ_STR_ARG(error));
  }
  return seq_fail(kSeqExitUsage, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
}

SeqStatus seq_current_project(SeqArena *arena, SeqProjectPaths *out_paths,
                              SeqStr *error, bool *out_found) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out_paths != nullptr);
  SEQ_REQUIRE(error != nullptr);
  SEQ_REQUIRE(out_found != nullptr);

  *out_found = false;
  *error = SEQ_STR_EMPTY;

  SeqDir cwd;
  if (seq_dir_open_root(".", &cwd) != kSeqOk) {
    SEQ_TRY(seq_str_dup(arena,
                        SEQ_STR_LIT("cannot read the current directory"),
                        error));
    return kSeqErrIo;
  }
  SeqFileKind kind = kSeqFileMissing;
  const SeqStatus checked =
      seq_path_kind_at(cwd, SEQ_STR_LIT(SEQ_REL_SOURCE), arena, &kind);
  seq_dir_close(&cwd);
  SEQ_TRY(checked);
  if (kind != kSeqFileRegular) {
    SEQ_TRY(seq_str_dup(
        arena,
        SEQ_STR_LIT("no Seq project here: src/main.seq was not found in the "
                    "current directory"),
        error));
    return kSeqOk;
  }

  SeqStr absolute = SEQ_STR_EMPTY;
  SEQ_TRY(seq_path_absolute(arena, SEQ_STR_LIT(SEQ_REL_SOURCE), &absolute));
  SEQ_TRY(seq_project_resolve(arena, absolute, out_paths, error));
  *out_found = true;
  return kSeqOk;
}

/* --- seqc new ------------------------------------------------------------------ */

int seq_command_new(SeqStr name, const SeqStrVec *overrides) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  int code = kSeqExitOk;

  SeqConfig config;
  code = seq_cli_load_config(&arena, overrides, &config);
  if (code != kSeqExitOk) {
    goto done;
  }

  SeqInstallation install;
  if (seq_installation_locate(&arena, &config, &install) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "cannot resolve the seqc installation");
    goto done;
  }

  SeqStr parent = SEQ_STR_EMPTY;
  if (seq_path_absolute(&arena, SEQ_STR_LIT("."), &parent) != kSeqOk) {
    code = seq_fail(kSeqExitFilesystem, "cannot read the current directory");
    goto done;
  }

  SeqStrBuf report;
  if (seq_strbuf_init(&report, &arena, 2048u) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto done;
  }
  SeqStr error = SEQ_STR_EMPTY;
  const SeqStatus status =
      seq_project_scaffold(&arena, name, parent, &install, &report, &error);
  (void)fwrite(report.ptr, 1u, report.len, stdout);
  (void)fflush(stdout);
  if (status != kSeqOk) {
    /* An unacceptable name is the user's mistake; anything else happened on
     * the filesystem. */
    code = seq_fail(status == kSeqErrInvalidArgument ? kSeqExitUsage
                                                     : kSeqExitFilesystem,
                    "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }

done:
  seq_arena_release(&arena);
  return code;
}

/* --- seqc check ----------------------------------------------------------------- */

/* Parses and validates `source`, printing diagnostics. Returns true when the
 * workflow is usable. */
static bool check_source(SeqArena *arena, SeqStr source_path,
                         SeqSourceText *source, SeqWorkflow *workflow) {
  SeqDiagnostics diagnostics;
  if (seq_diagnostics_init(&diagnostics, arena) != kSeqOk) {
    (void)seq_fail(kSeqExitInternal, "out of memory");
    return false;
  }

  /* The file is opened relative to its own directory, so the path the user
   * typed is resolved once. */
  const SeqStr directory = seq_path_parent(source_path);
  const char *directory_text = nullptr;
  if (seq_str_to_cstr(arena,
                      seq_str_is_empty(directory) ? SEQ_STR_LIT(".")
                                                  : directory,
                      &directory_text) != kSeqOk) {
    (void)seq_fail(kSeqExitFilesystem, "cannot open %" SEQ_STR_FMT,
                   SEQ_STR_ARG(source_path));
    return false;
  }
  SeqDir dir;
  bool valid = false;
  if (seq_dir_open_root(directory_text, &dir) != kSeqOk) {
    (void)seq_fail(kSeqExitSource, "file not found: %" SEQ_STR_FMT,
                   SEQ_STR_ARG(source_path));
    return false;
  }
  const SeqStatus status =
      seq_check_source_file(arena, dir, seq_path_basename(source_path), source,
                            &diagnostics, workflow, &valid);
  seq_dir_close(&dir);
  if (status != kSeqOk) {
    (void)seq_fail(kSeqExitInternal, "cannot read %" SEQ_STR_FMT,
                   SEQ_STR_ARG(source_path));
    return false;
  }
  /* The display path is what the user typed, not what the walk resolved. */
  source->path = source_path;
  if (valid) {
    return true;
  }
  (void)fflush(stdout);
  (void)seq_diagnostics_print(&diagnostics, stderr, *source, seq_use_color());
  (void)fprintf(stderr, "seqc: %zu error(s) in %" SEQ_STR_FMT "\n",
                seq_diagnostics_count(&diagnostics), SEQ_STR_ARG(source_path));
  return false;
}

int seq_command_check(SeqStr source_path) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  SeqSourceText source = {0};
  SeqWorkflow workflow = {0};
  int code = kSeqExitOk;
  if (!check_source(&arena, source_path, &source, &workflow)) {
    code = kSeqExitSource;
    goto done;
  }

  size_t requests = 0u;
  for (size_t i = 0u; i < workflow.steps.len; ++i) {
    requests += SEQ_VEC_AT(&workflow.steps, i)->asks.len;
  }
  (void)printf("%" SEQ_STR_FMT ": ok\n", SEQ_STR_ARG(source_path));
  (void)printf("  name:    %" SEQ_STR_FMT "\n", SEQ_STR_ARG(workflow.name));
  (void)printf("  model:   %" SEQ_STR_FMT "\n",
               SEQ_STR_ARG(workflow.model.url));
  (void)printf("  backend: C\n");
  (void)printf("  steps:   %zu (%zu request%s)\n", workflow.steps.len, requests,
               requests == 1u ? "" : "s");
  for (size_t i = 0u; i < workflow.steps.len; ++i) {
    const SeqStepDecl *const step = SEQ_VEC_AT(&workflow.steps, i);
    (void)printf("    %zu. %" SEQ_STR_FMT " (%zu)\n", i + 1u,
                 SEQ_STR_ARG(step->name), step->asks.len);
  }

done:
  seq_arena_release(&arena);
  return code;
}

/* --- seqc doctor ----------------------------------------------------------------- */

typedef struct DoctorReport {
  int failures;
} DoctorReport;

static void doctor_print(const char *mark, const char *what,
                         SeqStr detail) {
  (void)printf("%s %s: %" SEQ_STR_FMT "\n", mark, what, SEQ_STR_ARG(detail));
}

static void doctor_ok(DoctorReport *report, const char *what, SeqStr detail) {
  (void)report;
  doctor_print("[ ok ]", what, detail);
}

static void doctor_warn(DoctorReport *report, const char *what,
                        SeqStr detail) {
  (void)report;
  doctor_print("[warn]", what, detail);
}

static void doctor_failed(DoctorReport *report, const char *what,
                          SeqStr detail) {
  doctor_print("[FAIL]", what, detail);
  ++report->failures;
}

/* First nonblank line of compiler output, for one-line doctor messages. */
static SeqStr first_line(SeqArena *arena, SeqStr text) {
  SeqStrVec lines;
  if (seq_str_split_lines(arena, text, &lines) != kSeqOk) {
    return SEQ_STR_EMPTY;
  }
  for (size_t i = 0u; i < lines.len; ++i) {
    const SeqStr trimmed = seq_str_trim(*SEQ_VEC_AT(&lines, i));
    if (!seq_str_is_empty(trimmed)) {
      return trimmed;
    }
  }
  return SEQ_STR_EMPTY;
}

static SeqStr doctor_format(SeqArena *arena, const char *format, ...)
    SEQ_PRINTF_LIKE(2, 3);

static SeqStr doctor_format(SeqArena *arena, const char *format, ...) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, 256u) != kSeqOk) {
    return SEQ_STR_EMPTY;
  }
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  if (status != kSeqOk) {
    return SEQ_STR_EMPTY;
  }
  return seq_strbuf_str(&buf);
}

/* The compiler probes run in the build sandbox, so they also prove that the
 * compiler works under it on this host, which is the thing a user most wants
 * to know before their first build. */
static void doctor_check_compilers(SeqArena *arena, const SeqConfig *config,
                                   const SeqInstallation *install,
                                   bool sandbox_available,
                                   DoctorReport *report) {
  SeqToolchain toolchain;
  SeqStr error = SEQ_STR_EMPTY;
  if (seq_toolchain_locate(arena, config, &toolchain, &error) != kSeqOk) {
    doctor_failed(report, "compilers", error);
    return;
  }
  doctor_ok(report, "C compiler",
            doctor_format(arena, "%" SEQ_STR_FMT " (%" SEQ_STR_FMT ")",
                          SEQ_STR_ARG(toolchain.cc),
                          SEQ_STR_ARG(toolchain.cc_version)));
  if (!sandbox_available) {
    doctor_warn(report, "static C library",
                SEQ_STR_LIT("not checked: the sandbox is unavailable"));
    doctor_warn(report, "sanitizers",
                SEQ_STR_LIT("not checked: the sandbox is unavailable"));
    return;
  }

  /* A scratch directory no other `seqc doctor` can be using at the same
   * time. */
  SeqStrBuf scratch_name;
  if (seq_strbuf_init(&scratch_name, arena, 64u) != kSeqOk ||
      seq_strbuf_appendf(&scratch_name, "seqc-doctor-%ld", (long)getpid()) !=
          kSeqOk) {
    doctor_failed(report, "static C library",
                  SEQ_STR_LIT("cannot create a scratch directory"));
    return;
  }
  SeqDir tmp;
  if (seq_dir_open_root("/tmp", &tmp) != kSeqOk) {
    doctor_failed(report, "static C library",
                  SEQ_STR_LIT("cannot open /tmp"));
    return;
  }
  const SeqStr relative = seq_strbuf_str(&scratch_name);
  (void)seq_dir_remove_all(tmp, relative, arena);
  if (seq_dir_make_all(tmp, relative, arena) != kSeqOk) {
    seq_dir_close(&tmp);
    doctor_failed(report, "static C library",
                  SEQ_STR_LIT("cannot create a scratch directory in /tmp"));
    return;
  }
  SeqStr scratch = SEQ_STR_EMPTY;
  SeqStrBuf absolute;
  if (seq_strbuf_init(&absolute, arena, 80u) != kSeqOk ||
      seq_strbuf_append_cstr(&absolute, "/tmp/") != kSeqOk ||
      seq_strbuf_append(&absolute, relative) != kSeqOk) {
    seq_dir_close(&tmp);
    doctor_failed(report, "static C library", SEQ_STR_LIT("out of memory"));
    return;
  }
  const char *ignored = nullptr;
  (void)seq_strbuf_to_cstr(&absolute, &ignored);
  scratch = seq_strbuf_str(&absolute);

  SeqCompilerDriver driver;
  seq_compiler_driver_init(&driver, &toolchain, install, config);

  SeqCompileResult static_probe;
  if (seq_compiler_probe_static_link(arena, &driver, scratch,
                                     &static_probe) == kSeqOk &&
      static_probe.ok) {
    doctor_ok(report, "static C library",
              SEQ_STR_LIT("a static program links in the build sandbox"));
  } else {
    doctor_failed(
        report, "static C library",
        doctor_format(arena,
                      "%" SEQ_STR_FMT
                      " (install libc6-dev or glibc-static)",
                      SEQ_STR_ARG(first_line(arena, static_probe.diagnostics))));
  }

  /* The sanitizer acceptance run is what actually catches a use-after-free in
   * generated code, so a host that cannot link it is a host where the gate is
   * off. Reported as a failure, not a warning. */
  SeqCompileResult sanitizer_probe;
  if (seq_compiler_probe_sanitizers(arena, &driver, scratch,
                                    &sanitizer_probe) == kSeqOk &&
      sanitizer_probe.ok) {
    doctor_ok(report, "sanitizers",
              SEQ_STR_LIT("a program links with -fsanitize=address,undefined"));
  } else {
    doctor_failed(
        report, "sanitizers",
        doctor_format(arena,
                      "%" SEQ_STR_FMT
                      " (install libasan and libubsan, or turn the gate off "
                      "with build.sanitize_acceptance=false)",
                      SEQ_STR_ARG(
                          first_line(arena, sanitizer_probe.diagnostics))));
  }

  (void)seq_dir_remove_all(tmp, relative, arena);
  seq_dir_close(&tmp);
}

static void doctor_check_model(SeqArena *arena, SeqStr adapter,
                               DoctorReport *report) {
  SeqProjectPaths paths;
  SeqStr error = SEQ_STR_EMPTY;
  bool found = false;
  if (seq_current_project(arena, &paths, &error, &found) != kSeqOk || !found) {
    doctor_warn(report, "model",
                SEQ_STR_LIT("not checked: the current directory is not a Seq "
                            "project"));
    return;
  }
  if (seq_str_eq(adapter, SEQ_STR_LIT("fake"))) {
    doctor_warn(report, "model",
                SEQ_STR_LIT("not checked: the fake adapter needs no weights"));
    return;
  }

  SeqDir root;
  if (seq_project_open_root(arena, &paths, &root) != kSeqOk) {
    doctor_failed(report, "model", SEQ_STR_LIT("cannot open the project"));
    return;
  }
  SeqFileKind kind = kSeqFileMissing;
  SeqModelLock lock;
  if (seq_path_kind_at(root, SEQ_STR_LIT(SEQ_REL_LOCK_FILE), arena, &kind) !=
          kSeqOk ||
      kind != kSeqFileRegular) {
    seq_dir_close(&root);
    doctor_failed(report, "model",
                  SEQ_STR_LIT("not locked for this project; run `seqc model "
                              "pull`"));
    return;
  }
  if (seq_model_lock_read(arena, root, SEQ_STR_LIT(SEQ_REL_LOCK_FILE), &lock,
                          &error) != kSeqOk) {
    seq_dir_close(&root);
    doctor_failed(report, "model", error);
    return;
  }
  seq_dir_close(&root);

  SeqStr weights = SEQ_STR_EMPTY;
  if (seq_model_weights_path(arena, &lock, &weights) != kSeqOk) {
    doctor_failed(report, "model",
                  SEQ_STR_LIT("the locked weights path is not usable"));
    return;
  }
  const char *weights_dir = nullptr;
  SeqFileKind weights_kind = kSeqFileMissing;
  if (seq_str_to_cstr(arena, seq_path_parent(weights), &weights_dir) ==
      kSeqOk) {
    SeqDir cache;
    if (seq_dir_open_root(weights_dir, &cache) == kSeqOk) {
      (void)seq_path_kind_at(cache, seq_path_basename(weights), arena,
                             &weights_kind);
      seq_dir_close(&cache);
    }
  }
  if (weights_kind != kSeqFileRegular) {
    doctor_failed(report, "model",
                  doctor_format(arena,
                                "locked to %" SEQ_STR_FMT
                                " but the weights are not downloaded; run "
                                "`seqc model pull`",
                                SEQ_STR_ARG(lock.file)));
    return;
  }
  doctor_ok(report, "model",
            doctor_format(arena,
                          "%" SEQ_STR_FMT " / %" SEQ_STR_FMT
                          " at %" SEQ_STR_FMT,
                          SEQ_STR_ARG(lock.repo), SEQ_STR_ARG(lock.file),
                          SEQ_STR_ARG(seq_str_take(lock.revision, 12u))));
}

int seq_command_doctor(const SeqStrVec *overrides) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  int code = kSeqExitOk;

  SeqConfig config;
  code = seq_cli_load_config(&arena, overrides, &config);
  if (code != kSeqExitOk) {
    goto done;
  }

  (void)printf("Seq Compiler doctor\n\n");
  DoctorReport report = {0};

  SeqSandboxSupport sandbox;
  if (seq_sandbox_detect(&arena, &sandbox) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "cannot inspect the sandbox");
    goto done;
  }
#if defined(__linux__) && defined(__x86_64__)
  doctor_ok(&report, "platform",
            doctor_format(&arena, "Linux x86_64 (%" SEQ_STR_FMT ")",
                          SEQ_STR_ARG(sandbox.kernel)));
#else
  doctor_failed(&report, "platform",
                SEQ_STR_LIT("Seq builds and runs programs on Linux x86_64 "
                            "only; this host can scaffold, check, and clean "
                            "projects"));
#endif
  if (sandbox.available) {
    doctor_ok(&report, "sandbox", sandbox.detail);
  } else {
    doctor_failed(&report, "sandbox", sandbox.detail);
  }

  SeqInstallation install;
  if (seq_installation_locate(&arena, &config, &install) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "cannot resolve the seqc installation");
    goto done;
  }
  SeqStr error = SEQ_STR_EMPTY;
  if (seq_installation_has_templates(&arena, &install, &error) == kSeqOk) {
    doctor_ok(&report, "templates", install.templates_dir);
  } else {
    doctor_failed(&report, "templates", error);
  }
  if (seq_installation_has_runtime(&arena, &install, &error) == kSeqOk) {
    doctor_ok(&report, "runtime",
              doctor_format(&arena,
                            "%" SEQ_STR_FMT
                            " (include/seq_runtime.h, lib/libseqrt.a)",
                            SEQ_STR_ARG(install.home)));
  } else {
    doctor_failed(&report, "runtime", error);
  }

  doctor_check_compilers(&arena, &config, &install, sandbox.available,
                         &report);

  const SeqStr adapter = seq_config_get(&config, SEQ_STR_LIT("model.adapter"));
  const SeqStr endpoint =
      seq_config_get(&config, SEQ_STR_LIT("model.endpoint"));
  const SeqStr server_name =
      seq_config_get(&config, SEQ_STR_LIT("model.llama_server"));
  SeqStr server = SEQ_STR_EMPTY;
  if (seq_str_eq(adapter, SEQ_STR_LIT("fake"))) {
    doctor_warn(&report, "inference runtime",
                SEQ_STR_LIT("the fake adapter is selected; it replays scripted "
                            "responses and is meant for tests"));
  } else if (!seq_str_is_empty(endpoint)) {
    doctor_ok(&report, "inference runtime",
              doctor_format(&arena, "using the running server at %" SEQ_STR_FMT,
                            SEQ_STR_ARG(endpoint)));
  } else if (seq_find_program(&arena, server_name, &server) == kSeqOk) {
    doctor_ok(&report, "inference runtime", server);
  } else {
    doctor_failed(&report, "inference runtime",
                  doctor_format(&arena,
                                "'%" SEQ_STR_FMT
                                "' was not found; install llama.cpp or set "
                                "model.llama_server or model.endpoint",
                                SEQ_STR_ARG(server_name)));
  }

  doctor_check_model(&arena, adapter, &report);

  SeqStr curl = SEQ_STR_EMPTY;
  if (seq_find_program(&arena, SEQ_STR_LIT("curl"), &curl) == kSeqOk) {
    doctor_ok(&report, "curl",
              doctor_format(&arena,
                            "%" SEQ_STR_FMT " (used only by `seqc model pull`)",
                            SEQ_STR_ARG(curl)));
  } else {
    doctor_warn(&report, "curl",
                SEQ_STR_LIT("not found; `seqc model pull` needs it"));
  }

  (void)printf("\n");
  if (report.failures == 0) {
    (void)printf("Execution is possible on this host.\n");
    code = kSeqExitOk;
  } else {
    (void)printf("Execution is not possible on this host yet: %d item(s) "
                 "marked FAIL need attention.\n",
                 report.failures);
    code = kSeqExitPrerequisite;
  }

done:
  seq_arena_release(&arena);
  return code;
}

/* --- seqc model pull ------------------------------------------------------------- */

int seq_command_model_pull(bool update, const SeqStrVec *overrides) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  int code = kSeqExitOk;

  SeqConfig config;
  code = seq_cli_load_config(&arena, overrides, &config);
  if (code != kSeqExitOk) {
    goto done;
  }

  SeqProjectPaths paths;
  SeqStr error = SEQ_STR_EMPTY;
  bool found = false;
  if (seq_current_project(&arena, &paths, &error, &found) != kSeqOk ||
      !found) {
    code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto done;
  }

  /* The source must be valid before anything is downloaded: the model to pull
   * is the one the workflow declares. */
  SeqSourceText source = {0};
  SeqWorkflow workflow = {0};
  if (!check_source(&arena, SEQ_STR_LIT(SEQ_REL_SOURCE), &source, &workflow)) {
    code = kSeqExitSource;
    goto done;
  }

  SeqDir root;
  if (seq_project_open_root(&arena, &paths, &root) != kSeqOk) {
    code = seq_fail(kSeqExitFilesystem, "cannot open the project");
    goto done;
  }
  SeqStrBuf out_text;
  SeqStrBuf err_text;
  if (seq_strbuf_init(&out_text, &arena, 2048u) != kSeqOk ||
      seq_strbuf_init(&err_text, &arena, 1024u) != kSeqOk) {
    seq_dir_close(&root);
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto done;
  }
  code = seq_model_pull(&arena, &workflow.model, &config, root,
                        SEQ_STR_LIT(SEQ_REL_LOCK_FILE), update, &out_text,
                        &err_text);
  seq_dir_close(&root);
  (void)fwrite(out_text.ptr, 1u, out_text.len, stdout);
  (void)fflush(stdout);
  (void)fwrite(err_text.ptr, 1u, err_text.len, stderr);

done:
  seq_arena_release(&arena);
  return code;
}

/* --- seqc clean -------------------------------------------------------------------- */

int seq_command_clean(bool all) {
  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  int code = kSeqExitOk;

  SeqProjectPaths paths;
  SeqStr error = SEQ_STR_EMPTY;
  bool found = false;
  if (seq_current_project(&arena, &paths, &error, &found) != kSeqOk ||
      !found) {
    code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto done;
  }

  /* Removing artifacts while another seqc is building them would delete files
   * out from under it. */
  SeqFileKind temp_kind = kSeqFileMissing;
  SeqDir root;
  if (seq_project_open_root(&arena, &paths, &root) == kSeqOk) {
    (void)seq_path_kind_at(root, SEQ_STR_LIT(SEQ_REL_TEMP), &arena,
                           &temp_kind);
    seq_dir_close(&root);
  }
  SeqFileLock busy_lock = SEQ_FILE_LOCK_INVALID;
  if (temp_kind == kSeqFileDirectory) {
    bool busy = false;
    if (seq_file_lock_acquire(&arena, paths.busy_lock, &busy_lock, &busy,
                              &error) != kSeqOk) {
      code = busy ? seq_fail(kSeqExitFilesystem,
                             "another seqc is building or running this project")
                  : seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT,
                             SEQ_STR_ARG(error));
      goto done;
    }
  }

  SeqStrBuf report;
  if (seq_strbuf_init(&report, &arena, 1024u) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto release;
  }
  if (seq_project_clean(&arena, &paths, all, &report, &error) != kSeqOk) {
    (void)fwrite(report.ptr, 1u, report.len, stdout);
    code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto release;
  }
  (void)fwrite(report.ptr, 1u, report.len, stdout);
  (void)printf(
      "Clean complete. Published outputs and input/ were not touched.\n");

release:
  if (seq_file_lock_is_held(busy_lock)) {
    seq_file_lock_release(&busy_lock);
  }
done:
  seq_arena_release(&arena);
  return code;
}
