/* `seqc <file.seq>`: the whole pipeline from source to published outputs.
 *
 *   validate -> inputs -> cache check -> plan -> step functions -> policy
 *   -> gcc (bounded repair) -> assembly -> binary -> test synthesis, build,
 *   isolated run -> accept -> isolated execution -> validate outputs
 *   -> publish
 *
 * Nothing is inferred or compiled before the source and inputs are valid, and
 * nothing is executed unless a complete build was accepted. Two ordering rules
 * in here are load-bearing rather than tidy:
 *
 *   - The toolchain prerequisites are probed before any inference, so that a
 *     missing static C library is reported as a missing library rather than as
 *     a generated-code failure the model is then asked to repair three times.
 *   - build.json is deleted before the artifact set is replaced and written
 *     after, because it is the marker of a complete set. An interrupted
 *     replacement must not look like an accepted build.
 *
 * Ported from src/cli/build.cpp in M9.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "cache/cache.h"
#include "cli/commands.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "execution/execution.h"
#include "planner/planner.h"
#include "project/project.h"
#include "seq/backend.h"
#include "seq/exit_codes.h"
#include "seq/model.h"
#include "seq/version.h"
#include "support/config.h"
#include "support/process.h"
#include "support/sha256.h"
#include "toolchain/toolchain.h"
#include "validation/validator.h"

/* Not in seq/exit_codes.h: 130 is the shell's convention for a process ended
 * by SIGINT, and seqc follows it so that a cancelled build looks to a script
 * like any other interrupted command. */
#define SEQ_EXIT_CANCELLED 130

/* --- Console ------------------------------------------------------------------ */

typedef struct Console {
  bool quiet;
} Console;

/* "[tag]      message", shown unless --quiet. */
static void stage(const Console *console, const char *tag, SeqStr message) {
  if (console->quiet) {
    return;
  }
  char label[16];
  const int written = snprintf(label, sizeof(label), "[%s]", tag);
  (void)printf("%-11.11s", written > 0 ? label : "[?]");
  /* Escaped at the funnel rather than per call site. Most messages are seqc's
   * own text and pass through unchanged; the ones that are not, such as a test
   * case name read back from a generated program, are the reason this is here
   * and are easy to miss one at a time. */
  seq_str_write_display(stdout, message);
  (void)fputc('\n', stdout);
  (void)fflush(stdout);
}

static void stage_text(const Console *console, const char *tag,
                       const char *message) {
  stage(console, tag, seq_str_from_cstr(message));
}

/* Indented detail under a stage line. */
static void detail(const Console *console, SeqArena *arena, SeqStr text) {
  if (console->quiet || seq_str_is_empty(text)) {
    return;
  }
  SeqStrVec lines;
  if (seq_str_split_lines(arena, text, &lines) != kSeqOk) {
    return;
  }
  for (size_t i = 0u; i < lines.len; ++i) {
    (void)fputs("           ", stdout);
    seq_str_write_display(stdout, *SEQ_VEC_AT(&lines, i));
    (void)fputc('\n', stdout);
  }
  (void)fflush(stdout);
}

static void print_line(const Console *console, const char *text) {
  if (!console->quiet) {
    (void)printf("%s\n", text);
    (void)fflush(stdout);
  }
}

/* Shown even with --quiet: the result list is the point of the command. */
static void always(const char *format, ...) SEQ_PRINTF_LIKE(1, 2);

static void always(const char *format, ...) {
  va_list args;
  va_start(args, format);
  (void)vprintf(format, args);
  va_end(args);
  (void)fputc('\n', stdout);
  (void)fflush(stdout);
}

/* --- Small helpers -------------------------------------------------------------- */

static SeqStatus format_str(SeqArena *arena, SeqStr *out, const char *format,
                            ...) SEQ_PRINTF_LIKE(3, 4);

static SeqStatus format_str(SeqArena *arena, SeqStr *out, const char *format,
                            ...) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  SEQ_TRY(status);
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStr format_or_empty(SeqArena *arena, const char *format, ...)
    SEQ_PRINTF_LIKE(2, 3);

static SeqStr format_or_empty(SeqArena *arena, const char *format, ...) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, 256u) != kSeqOk) {
    return SEQ_STR_EMPTY;
  }
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  return status == kSeqOk ? seq_strbuf_str(&buf) : SEQ_STR_EMPTY;
}

static SeqStatus join_rel(SeqArena *arena, SeqStr base, const char *relative,
                          SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, base.len + strlen(relative) + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, base));
  if (base.len != 0u && base.ptr[base.len - 1u] != '/') {
    SEQ_TRY(seq_strbuf_push(&buf, '/'));
  }
  SEQ_TRY(seq_strbuf_append_cstr(&buf, relative));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStr seconds_text(SeqArena *arena, double seconds) {
  return format_or_empty(arena, "%.1f s", seconds);
}

static SeqStr bytes_text(SeqArena *arena, uint64_t bytes) {
  char buffer[32];
  (void)seq_format_bytes(bytes, buffer, sizeof(buffer));
  return format_or_empty(arena, "%s", buffer);
}

/* Run identifiers sort by start time: a UTC timestamp with milliseconds,
 * followed by a random suffix that keeps simultaneous runs apart. */
static SeqStatus new_run_id(SeqArena *arena, SeqStr *out) {
  struct timespec now;
  (void)clock_gettime(CLOCK_REALTIME, &now);
  struct tm parts;
  char stamp[32];
  stamp[0] = '\0';
  if (gmtime_r(&now.tv_sec, &parts) != nullptr) {
    (void)strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%S", &parts);
  }
  /* The suffix comes from the clock and the pid rather than from rand():
   * nothing here needs to be unpredictable, only distinct. */
  const long milliseconds = now.tv_nsec / 1000000L;
  return format_str(arena, out, "%s.%03ldZ-%06lx", stamp, milliseconds,
                    (unsigned long)getpid() & 0xFFFFFFUL);
}

/* Creates a directory under `root` that only the owner can enter: run records
 * hold generated text and input excerpts. seq_dir_make_all already uses
 * 0700. */
static SeqStatus make_private_directory(SeqArena *arena, SeqDir root,
                                        SeqStr relative, SeqStr *error) {
  const SeqStatus status = seq_dir_make_all(root, relative, arena);
  if (status != kSeqOk) {
    SEQ_TRY(format_str(arena, error, "cannot create %" SEQ_STR_FMT,
                       SEQ_STR_ARG(relative)));
  }
  return status;
}

/* Best-effort record of what happened, for the run directory. A failure to
 * write one is not a build failure: the build itself already succeeded or
 * failed on its own terms. */
static void write_record(SeqArena *arena, SeqDir root, SeqStr relative,
                         SeqStr data) {
  (void)seq_io_write_file_atomic(arena, root, relative, data, 0600u);
}

/* --- The session ----------------------------------------------------------------
 *
 * Everything one build needs, gathered before any inference. */
typedef struct Session {
  SeqArena *arena;
  const SeqBuildOptions *options;
  Console console;
  SeqSourceText source;
  SeqWorkflow workflow;
  SeqProjectPaths paths;
  SeqDir root;
  SeqConfig config;
  SeqInstallation install;
  SeqInputManifest inputs;
  SeqToolchain toolchain;
  SeqModelAdapter adapter;
  bool adapter_created;
  SeqBackend backend;
  SeqGenerationSettings settings;
  SeqStr run_id;
  /* All relative to the project root. */
  SeqStr run_dir;
  SeqStr attempts_dir;
  SeqStr logs_dir;
  SeqStr cache_key;
  bool adapter_started;
  int total_attempts;
} Session;

typedef struct ProgramBuild {
  /* Relative to the project root; holds <name>.c, <name>.s and <name>.bin. */
  SeqStr dir;
  SeqStr step_functions;
  SeqStr unit;
  SeqStr warnings;
  int attempts;
} ProgramBuild;

typedef struct TestBuild {
  SeqStr dir;
  int attempts;
  SeqJson *results;
} TestBuild;

/* A compiler that could not run is an infrastructure problem, and which kind
 * decides the exit status: an isolation failure is the host's, anything else is
 * a missing prerequisite. */
static int compile_failure_code(const SeqCompileResult *result) {
  return result->isolation_failure ? kSeqExitFilesystem : kSeqExitPrerequisite;
}

/* --- Inference ------------------------------------------------------------------- */

/* One bounded inference call. Checks the context budget first, and records the
 * request and the response in the run directory. */
static int infer(Session *session, const SeqInferenceRequest *request,
                 const char *label, SeqStr *out_content) {
  SeqArena *const arena = session->arena;
  SeqStr error = SEQ_STR_EMPTY;

  if (!session->adapter_started) {
    stage(&session->console, "model",
          format_or_empty(arena, "starting %" SEQ_STR_FMT,
                          SEQ_STR_ARG(seq_model_name(&session->adapter))));
    if (seq_model_start(&session->adapter, arena, &error) != kSeqOk) {
      return seq_fail(kSeqExitModel, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    }
    session->adapter_started = true;
  }

  SeqStrBuf prompt;
  if (seq_strbuf_init(&prompt, arena,
                      request->system.len + request->user.len + 2u) != kSeqOk ||
      seq_strbuf_append(&prompt, request->system) != kSeqOk ||
      seq_strbuf_push(&prompt, '\n') != kSeqOk ||
      seq_strbuf_append(&prompt, request->user) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  int prompt_tokens = 0;
  if (seq_model_count_tokens(&session->adapter, arena,
                             seq_strbuf_str(&prompt), &prompt_tokens,
                             &error) != kSeqOk) {
    return seq_fail(kSeqExitModel, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }
  /* Checked before the call, not after: an over-budget prompt would come back
   * silently truncated, and a program built from half a prompt is worse than
   * no program. */
  if (prompt_tokens + session->settings.max_output_tokens >
      session->settings.context_tokens) {
    const int code = seq_fail(
        kSeqExitModel,
        "the %" SEQ_STR_FMT
        " prompt needs %d tokens plus %d reserved for output, which exceeds "
        "the model window of %d",
        SEQ_STR_ARG(request->kind), prompt_tokens,
        session->settings.max_output_tokens, session->settings.context_tokens);
    seq_hint("shorten the prompts, reduce input/ or inputs.preview_bytes, or "
             "lower model.max_output_tokens; nothing is truncated silently");
    return code;
  }

  SeqJson *record = nullptr;
  SeqJson *value = nullptr;
  SeqStr record_text = SEQ_STR_EMPTY;
  if (seq_json_new_object(arena, &record) == kSeqOk &&
      seq_json_new_string(arena, request->kind, &value) == kSeqOk &&
      seq_json_set(arena, record, SEQ_STR_LIT("kind"), value) == kSeqOk &&
      seq_json_new_int(arena, prompt_tokens, &value) == kSeqOk &&
      seq_json_set(arena, record, SEQ_STR_LIT("prompt_tokens"), value) ==
          kSeqOk &&
      seq_json_new_string(arena, request->system, &value) == kSeqOk &&
      seq_json_set(arena, record, SEQ_STR_LIT("system"), value) == kSeqOk &&
      seq_json_new_string(arena, request->user, &value) == kSeqOk &&
      seq_json_set(arena, record, SEQ_STR_LIT("user"), value) == kSeqOk &&
      seq_json_dump(arena, record, 2u, &record_text) == kSeqOk) {
    SeqStr path = SEQ_STR_EMPTY;
    if (join_rel(arena, session->attempts_dir, label, &path) == kSeqOk) {
      SeqStr full = SEQ_STR_EMPTY;
      if (format_str(arena, &full, "%" SEQ_STR_FMT ".request.json",
                     SEQ_STR_ARG(path)) == kSeqOk) {
        write_record(arena, session->root, full, record_text);
      }
    }
  }

  SeqInferenceResult result;
  if (seq_model_complete(&session->adapter, arena, request,
                         &session->settings, &result) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  SeqStr response_path = SEQ_STR_EMPTY;
  if (join_rel(arena, session->attempts_dir, label, &response_path) == kSeqOk) {
    SeqStr full = SEQ_STR_EMPTY;
    if (format_str(arena, &full, "%" SEQ_STR_FMT ".response.txt",
                   SEQ_STR_ARG(response_path)) == kSeqOk) {
      write_record(arena, session->root, full,
                   result.ok ? result.content
                             : format_or_empty(arena,
                                               "error: %" SEQ_STR_FMT "\n",
                                               SEQ_STR_ARG(result.error)));
    }
  }

  if (seq_cancellation_requested()) {
    return seq_fail(SEQ_EXIT_CANCELLED, "cancelled");
  }
  if (!result.ok) {
    return seq_fail(kSeqExitModel, "inference failed (%" SEQ_STR_FMT
                                   "): %" SEQ_STR_FMT,
                    SEQ_STR_ARG(request->kind), SEQ_STR_ARG(result.error));
  }
  if (result.content.len > session->settings.max_response_bytes) {
    return seq_fail(kSeqExitModel,
                    "the %" SEQ_STR_FMT " response is %" SEQ_STR_FMT
                    ", larger than the limit of %" SEQ_STR_FMT
                    " (setting model.max_response_kib)",
                    SEQ_STR_ARG(request->kind),
                    SEQ_STR_ARG(bytes_text(arena, result.content.len)),
                    SEQ_STR_ARG(bytes_text(
                        arena, session->settings.max_response_bytes)));
  }
  *out_content = result.content;
  return kSeqExitOk;
}

/* --- Planning ---------------------------------------------------------------------- */

static int synthesize_plan(Session *session, SeqPlan *plan) {
  SeqArena *const arena = session->arena;
  stage(&session->console, "plan",
        format_or_empty(arena, "requesting a plan for %zu step(s)",
                        session->workflow.steps.len));

  SeqInferenceRequest request;
  if (seq_make_plan_request(arena, &session->workflow, &session->inputs,
                            &session->backend, &request) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqStr content = SEQ_STR_EMPTY;
  const int status = infer(session, &request, "plan", &content);
  if (status != kSeqExitOk) {
    return status;
  }

  size_t dependency_count = 0u;
  const SeqStr *const dependencies =
      seq_backend_allowed_dependencies(&session->backend, &dependency_count);
  SeqPlanError kind = kSeqPlanOk;
  SeqStr error = SEQ_STR_EMPTY;
  if (seq_plan_parse(arena, content, &session->workflow, dependencies,
                     dependency_count, plan, &kind, &error) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (kind == kSeqPlanUnsupportedDependency) {
    const int code = seq_fail(kSeqExitModel, "%" SEQ_STR_FMT,
                              SEQ_STR_ARG(error));
    seq_hint("seqc links only the C library, libm, and its own runtime; it "
             "never installs packages a model asks for");
    return code;
  }
  if (kind != kSeqPlanOk) {
    return seq_fail(kSeqExitModel,
                    "the model returned an unusable plan: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(error));
  }

  SeqJson *json = nullptr;
  SeqStr text = SEQ_STR_EMPTY;
  SeqStr path = SEQ_STR_EMPTY;
  if (seq_plan_to_json(arena, plan, &json) == kSeqOk &&
      seq_json_dump(arena, json, 2u, &text) == kSeqOk &&
      join_rel(arena, session->run_dir, "plan.json", &path) == kSeqOk) {
    write_record(arena, session->root, path, text);
  }

  size_t final_count = 0u;
  for (size_t i = 0u; i < plan->outputs.len; ++i) {
    if (SEQ_VEC_AT(&plan->outputs, i)->final_artifact) {
      ++final_count;
    }
  }
  stage(&session->console, "plan",
        format_or_empty(arena,
                        "accepted: %zu step(s), %zu declared output(s), %zu "
                        "final",
                        plan->steps.len, plan->outputs.len, final_count));
  return kSeqExitOk;
}

/* 1-based line of the unit on which the model-written text starts. The repair
 * prompt needs it so the model can map a compiler line number back onto its own
 * code. */
static size_t first_model_line(SeqStr unit, SeqStr model_text) {
  size_t at = 0u;
  if (!seq_str_find(unit, model_text, &at)) {
    return 1u;
  }
  size_t line = 1u;
  for (size_t i = 0u; i < at; ++i) {
    if (unit.ptr[i] == '\n') {
      ++line;
    }
  }
  return line;
}

/* --- The sanitizer acceptance run -------------------------------------------
 *
 * The same source, built a second time with the address and undefined-behaviour
 * sanitizers and run once in the sandbox. This is the only layer of the
 * generated-code gate that can see a memory error: the prompt, the policy scan,
 * and the hardened compile are all syntactic, and a program that indexes past
 * the end of an array satisfies every one of them.
 *
 * Two things about the run differ from the ordinary one, and both are recorded
 * in docs/security.md. ASan calls fork, so the run uses the build-style policy
 * with process creation permitted rather than the run policy; the network stays
 * denied either way. And the limits are the compiler's rather than the
 * program's, because an instrumented binary is several times slower than the
 * one that will be published.
 */
#define SEQ_ACCEPTANCE_RETRY (-1)

static int run_sanitizer_acceptance(Session *session, SeqStr work,
                                    SeqStr work_absolute, SeqStr source_name,
                                    SeqStr *problems) {
  SeqArena *const arena = session->arena;
  SeqCompilerDriver driver;
  seq_compiler_driver_init(&driver, &session->toolchain, &session->install,
                           &session->config);

  SeqStr binary_name = SEQ_STR_LIT("sanitized.bin");
  SeqCompileResult built;
  if (seq_compiler_build_sanitized(arena, &driver, work_absolute, source_name,
                                   binary_name, &built) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqStr log_path = SEQ_STR_EMPTY;
  if (join_rel(arena, work, "sanitize-build.log", &log_path) == kSeqOk) {
    write_record(arena, session->root, log_path,
                 format_or_empty(arena, "%" SEQ_STR_FMT "\n%" SEQ_STR_FMT,
                                 SEQ_STR_ARG(built.command),
                                 SEQ_STR_ARG(built.diagnostics)));
  }
  if (built.infrastructure_failure) {
    return seq_fail(compile_failure_code(&built),
                    "the sanitizer build could not run: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(built.diagnostics));
  }
  if (!built.ok) {
    /* The optimized build already succeeded, so a failure here is a
     * construct the sanitizers reject outright - a variable length array under
     * -Werror=vla, most often. It is the model's to fix. */
    stage_text(&session->console, "sanitize",
               "the instrumented build was rejected");
    detail(&session->console, arena, built.diagnostics);
    if (format_str(arena, problems,
                   "The program compiled normally but not with the address and "
                   "undefined-behaviour sanitizers, which every accepted "
                   "program must pass.\n%" SEQ_STR_FMT,
                   SEQ_STR_ARG(built.diagnostics)) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    return SEQ_ACCEPTANCE_RETRY;
  }

  /* Its own staging directory: the acceptance run is a real execution of the
   * program and leaves real files, which must not be mistaken for the output
   * of the run that counts. */
  SeqStr staging = SEQ_STR_EMPTY;
  SeqStr staging_absolute = SEQ_STR_EMPTY;
  SeqStr binary_absolute = SEQ_STR_EMPTY;
  SeqStr error = SEQ_STR_EMPTY;
  if (join_rel(arena, work, "sanitize-staging", &staging) != kSeqOk ||
      make_private_directory(arena, session->root, staging, &error) != kSeqOk ||
      join_rel(arena, session->paths.root, (const char *)staging.ptr,
               &staging_absolute) != kSeqOk ||
      join_rel(arena, work_absolute, "sanitized.bin", &binary_absolute) !=
          kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "cannot prepare the acceptance run");
  }

  SeqProcessSpec spec;
  if (seq_process_spec_init(&spec, arena) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqStr *slot = nullptr;
  if (SEQ_VEC_PUSH(&spec.argv, &slot) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  *slot = binary_absolute;
  static const char *const kEnvironment[] = {
      "LC_ALL=C", "TZ=UTC",
      /* abort_on_error so the first finding ends the process with a signal the
       * supervisor already reports, and detect_leaks off because a program that
       * is about to exit has not leaked anything a user can act on. */
      "ASAN_OPTIONS=abort_on_error=1:detect_leaks=0",
      "LSAN_OPTIONS=detect_leaks=0",
      "UBSAN_OPTIONS=abort_on_error=1:print_stacktrace=1",
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kEnvironment); ++i) {
    if (SEQ_VEC_PUSH(&spec.env, &slot) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    *slot = seq_str_from_cstr(kEnvironment[i]);
  }
  spec.cwd = staging_absolute;
  spec.report_pipe = true;
  spec.input_dir = session->paths.input;
  spec.limits.wall_seconds = driver.timeout_seconds;
  /* No address-space limit. ASan reserves roughly 20 TiB of shadow memory at
   * startup and fails outright under RLIMIT_AS; the limit would turn every
   * acceptance run into "AddressSanitizer failed to allocate" rather than a
   * verdict on the program. The wall-clock limit still bounds the run, and the
   * ordinary run of the published binary keeps its memory limit.
   * docs/security.md. */
  spec.limits.memory_bytes = 0u;
  spec.limits.output_bytes = 4u * 1024u * 1024u;
  spec.limits.file_bytes = 512u * 1024u * 1024u;

  /* The build-style policy, because ASan forks. Reaching for the run policy
   * here would make every acceptance run fail with a denial that has nothing
   * to do with the program. */
  SeqSandboxPolicy policy;
  if (seq_build_sandbox_policy(arena, &driver, staging_absolute, &policy) !=
      kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (SEQ_VEC_PUSH(&policy.read_exec, &slot) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  *slot = work_absolute;
  /* /proc, read only. The sanitizer runtime reads /proc/self/maps to place its
   * shadow and /proc/<pid>/task to stop the world for the leak check, and
   * without them it fails at startup rather than reporting on the program.
   * This is the second relaxation the acceptance run needs, alongside process
   * creation, and it applies only to this run: the published binary never gets
   * it, and tests/security/ still proves that a generated program cannot read
   * /proc/self/environ. docs/security.md. */
  if (SEQ_VEC_PUSH(&policy.read_only, &slot) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  *slot = SEQ_STR_LIT("/proc");
  if (!seq_str_is_empty(session->paths.input) &&
      SEQ_VEC_PUSH(&policy.read_only, &slot) == kSeqOk) {
    *slot = session->paths.input;
  }
  spec.sandbox = &policy;

  SeqProcessResult result;
  if (seq_process_run(arena, &spec, &result) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (join_rel(arena, work, "sanitize-run.log", &log_path) == kSeqOk) {
    write_record(arena, session->root, log_path,
                 format_or_empty(arena, "%" SEQ_STR_FMT "%" SEQ_STR_FMT,
                                 SEQ_STR_ARG(result.err),
                                 SEQ_STR_ARG(result.out)));
  }
  if (!result.launched) {
    return seq_fail(result.isolation_failure ? kSeqExitFilesystem
                                             : kSeqExitExecution,
                    "the acceptance run could not be started: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(result.launch_error));
  }

  /* The sanitizer runtime failing to start is not a finding about the program.
   * It is reported as an infrastructure failure so that a host which cannot run
   * it says so, rather than rejecting every build as unsafe. */
  if (seq_str_contains(result.err,
                       SEQ_STR_LIT("failed to allocate")) ||
      seq_str_contains(result.err,
                       SEQ_STR_LIT("ReserveShadowMemoryRange"))) {
    return seq_fail(kSeqExitPrerequisite,
                    "the sanitizer runtime could not start: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(seq_str_trim(result.err)));
  }

  /* A sanitizer report prints to stderr and then aborts, so either a nonzero
   * status or a signal means something was found. A clean nonzero exit from
   * the program's own logic is not a memory error, which is why the report
   * text is what decides. */
  const bool reported =
      seq_str_contains(result.err, SEQ_STR_LIT("AddressSanitizer")) ||
      seq_str_contains(result.err, SEQ_STR_LIT("runtime error:")) ||
      seq_str_contains(result.err, SEQ_STR_LIT("UndefinedBehaviorSanitizer")) ||
      seq_str_contains(result.out, SEQ_STR_LIT("AddressSanitizer")) ||
      seq_str_contains(result.out, SEQ_STR_LIT("runtime error:"));
  if (reported) {
    stage_text(&session->console, "sanitize",
               "a memory error was reported; the build is not accepted");
    detail(&session->console, arena, result.err);
    if (format_str(arena, problems,
                   "The program was built with the address and "
                   "undefined-behaviour sanitizers and run against the "
                   "project's inputs. It reported this, which means the "
                   "program has a memory error even though it compiled and "
                   "may appear to work:\n%" SEQ_STR_FMT "%" SEQ_STR_FMT,
                   SEQ_STR_ARG(result.err), SEQ_STR_ARG(result.out)) !=
        kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    return SEQ_ACCEPTANCE_RETRY;
  }
  if (result.timed_out) {
    /* Not a memory error, and not the model's fault either: an instrumented
     * binary is several times slower than the one that will be published. */
    stage_text(&session->console, "sanitize",
               "the instrumented run did not finish in time; treated as "
               "inconclusive");
    return kSeqExitOk;
  }

  stage(&session->console, "sanitize",
        format_or_empty(arena,
                        "ok (%" SEQ_STR_FMT
                        ", address and undefined-behaviour sanitizers)",
                        SEQ_STR_ARG(seconds_text(arena, result.seconds))));
  return kSeqExitOk;
}

/* --- Program synthesis ------------------------------------------------------------- */

static int synthesize_program(Session *session, const SeqPlan *plan,
                              const SeqCompilerDriver *driver,
                              ProgramBuild *build) {
  SeqArena *const arena = session->arena;
  const SeqStr name = session->workflow.name;
  SeqStr source_name = SEQ_STR_EMPTY;
  SeqStr assembly_name = SEQ_STR_EMPTY;
  SeqStr binary_name = SEQ_STR_EMPTY;
  if (format_str(arena, &source_name, "%" SEQ_STR_FMT ".c", SEQ_STR_ARG(name)) !=
          kSeqOk ||
      format_str(arena, &assembly_name, "%" SEQ_STR_FMT ".s",
                 SEQ_STR_ARG(name)) != kSeqOk ||
      format_str(arena, &binary_name, "%" SEQ_STR_FMT ".bin",
                 SEQ_STR_ARG(name)) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  SeqStr previous_source = SEQ_STR_EMPTY;
  SeqStr problems = SEQ_STR_EMPTY;
  for (int attempt = 1; attempt <= session->total_attempts; ++attempt) {
    SeqStr label = SEQ_STR_EMPTY;
    if (format_str(arena, &label, "generate-%d", attempt) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    const char *label_text = nullptr;
    if (seq_str_to_cstr(arena, label, &label_text) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    stage(&session->console, attempt == 1 ? "generate" : "repair",
          format_or_empty(arena, "attempt %d of %d", attempt,
                          session->total_attempts));

    SeqInferenceRequest request;
    const SeqStatus made =
        attempt == 1
            ? seq_make_generate_request(arena, &session->workflow,
                                        &session->inputs, plan,
                                        &session->backend, &request)
            : seq_make_repair_request(arena, &session->workflow,
                                      &session->inputs, plan,
                                      &session->backend, previous_source,
                                      problems, &request);
    if (made != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }

    SeqStr content = SEQ_STR_EMPTY;
    const int status = infer(session, &request, label_text, &content);
    if (status != kSeqExitOk) {
      return status;
    }

    SeqStr step_functions = SEQ_STR_EMPTY;
    bool extracted = false;
    SeqStr error = SEQ_STR_EMPTY;
    if (seq_extract_source_field(arena, content, SEQ_STEP_FUNCTIONS_FIELD,
                                 &step_functions, &extracted,
                                 &error) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (!extracted) {
      return seq_fail(kSeqExitModel,
                      "the model returned an unusable response: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(error));
    }

    SeqStr work = SEQ_STR_EMPTY;
    if (join_rel(arena, session->attempts_dir, label_text, &work) != kSeqOk ||
        make_private_directory(arena, session->root, work, &error) != kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    }
    SeqStr unit = SEQ_STR_EMPTY;
    if (seq_backend_compose_unit(&session->backend, arena, &session->workflow,
                                 step_functions, &unit) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SeqStr source_path = SEQ_STR_EMPTY;
    if (join_rel(arena, work, (const char *)source_name.ptr, &source_path) !=
            kSeqOk ||
        seq_io_write_file_atomic(arena, session->root, source_path, unit,
                                 0600u) != kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "cannot write %" SEQ_STR_FMT,
                      SEQ_STR_ARG(source_path));
    }
    previous_source = step_functions;
    build->attempts = attempt;

    SeqPolicyViolationVec violations;
    if (seq_backend_check_step_functions(&session->backend, arena,
                                         &session->workflow, step_functions,
                                         &violations) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (violations.len != 0u) {
      if (seq_backend_describe_violations(arena, &violations, step_functions,
                                          &problems) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      SeqStr log = SEQ_STR_EMPTY;
      if (join_rel(arena, work, "policy.log", &log) == kSeqOk) {
        write_record(arena, session->root, log, problems);
      }
      stage_text(&session->console, "policy", "rejected the generated source");
      detail(&session->console, arena, problems);
      continue;
    }
    stage_text(&session->console, "policy", "ok");

    SeqStr work_absolute = SEQ_STR_EMPTY;
    if (join_rel(arena, session->paths.root, (const char *)work.ptr,
                 &work_absolute) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }

    SeqCompileResult compiled;
    if (seq_compiler_emit_assembly(arena, driver, work_absolute, source_name,
                                   assembly_name, &compiled) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SeqStr log_path = SEQ_STR_EMPTY;
    if (join_rel(arena, work, "gcc.log", &log_path) == kSeqOk) {
      write_record(arena, session->root, log_path,
                   format_or_empty(arena, "%" SEQ_STR_FMT "\n%" SEQ_STR_FMT,
                                   SEQ_STR_ARG(compiled.command),
                                   SEQ_STR_ARG(compiled.diagnostics)));
    }
    if (compiled.infrastructure_failure) {
      return seq_fail(compile_failure_code(&compiled),
                      "the compiler could not run: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(compiled.diagnostics));
    }
    if (!compiled.ok) {
      stage(&session->console, "compile",
            format_or_empty(arena, "failed (%" SEQ_STR_FMT ")",
                            SEQ_STR_ARG(seconds_text(arena, compiled.seconds))));
      detail(&session->console, arena, compiled.diagnostics);
      if (format_str(arena, &problems,
                     "The compiler rejected the program. Line numbers refer to "
                     "the complete file %" SEQ_STR_FMT
                     "; your code starts at line %zu.\n%" SEQ_STR_FMT,
                     SEQ_STR_ARG(source_name),
                     first_model_line(unit, step_functions),
                     SEQ_STR_ARG(compiled.diagnostics)) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      continue;
    }
    stage(&session->console, "compile",
          format_or_empty(arena, "ok (%" SEQ_STR_FMT ", -O3)%s",
                          SEQ_STR_ARG(seconds_text(arena, compiled.seconds)),
                          seq_str_is_empty(compiled.diagnostics)
                              ? ""
                              : ", with warnings"));
    /* Warnings are shown and recorded. They do not fail the build: a warning
     * on model-written code is information for the reader, not a verdict. */
    detail(&session->console, arena, compiled.diagnostics);

    SeqCompileResult linked;
    if (seq_compiler_link_program(arena, driver, work_absolute, assembly_name,
                                  binary_name, &linked) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (join_rel(arena, work, "link.log", &log_path) == kSeqOk) {
      write_record(arena, session->root, log_path,
                   format_or_empty(arena, "%" SEQ_STR_FMT "\n%" SEQ_STR_FMT,
                                   SEQ_STR_ARG(linked.command),
                                   SEQ_STR_ARG(linked.diagnostics)));
    }
    if (linked.infrastructure_failure) {
      return seq_fail(compile_failure_code(&linked),
                      "the linker could not run: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(linked.diagnostics));
    }
    if (!linked.ok) {
      stage_text(&session->console, "link", "failed");
      detail(&session->console, arena, linked.diagnostics);
      if (format_str(arena, &problems,
                     "The program compiled but did not link. Only the C "
                     "standard library, libm, and the Seq runtime are "
                     "available.\n%" SEQ_STR_FMT,
                     SEQ_STR_ARG(linked.diagnostics)) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      continue;
    }
    stage_text(&session->console, "link",
               "ok (built from the emitted assembly)");

    /* The acceptance run. The three checks before this one are syntactic and
     * evadable; this is the only one that can see a buffer overrun or a
     * use-after-free, so a report here is a repair request rather than a
     * warning. docs/decisions.md. */
    if (driver->sanitize_acceptance) {
      const int sanitized =
          run_sanitizer_acceptance(session, work, work_absolute, source_name,
                                   &problems);
      if (sanitized == SEQ_ACCEPTANCE_RETRY) {
        continue;
      }
      if (sanitized != kSeqExitOk) {
        return sanitized;
      }
    }

    build->dir = work;
    build->step_functions = step_functions;
    build->unit = unit;
    build->warnings = compiled.diagnostics;
    return kSeqExitOk;
  }

  const int code = seq_fail(
      kSeqExitCompile,
      "the generated program was not accepted after %d attempt(s) (1 "
      "generation and %d repair(s))",
      session->total_attempts, session->total_attempts - 1);
  seq_hint("the attempts are kept in %" SEQ_STR_FMT
           "; the last accepted build, if any, was left untouched",
           SEQ_STR_ARG(session->attempts_dir));
  return code;
}

/* --- Test synthesis ------------------------------------------------------------------ */

static int synthesize_tests(Session *session, const SeqPlan *plan,
                            const SeqCompilerDriver *driver,
                            const ProgramBuild *program, TestBuild *tests) {
  SeqArena *const arena = session->arena;
  const SeqStr name = session->workflow.name;
  SeqStr source_name = SEQ_STR_EMPTY;
  SeqStr object_name = SEQ_STR_EMPTY;
  SeqStr test_name = SEQ_STR_EMPTY;
  SeqStr binary_name = SEQ_STR_EMPTY;
  if (format_str(arena, &source_name, "%" SEQ_STR_FMT ".c", SEQ_STR_ARG(name)) !=
          kSeqOk ||
      format_str(arena, &object_name, "%" SEQ_STR_FMT ".o", SEQ_STR_ARG(name)) !=
          kSeqOk ||
      format_str(arena, &test_name, "%" SEQ_STR_FMT "_test.c",
                 SEQ_STR_ARG(name)) != kSeqOk ||
      format_str(arena, &binary_name, "%" SEQ_STR_FMT "_test.bin",
                 SEQ_STR_ARG(name)) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  SeqStr previous_tests = SEQ_STR_EMPTY;
  SeqStr problems = SEQ_STR_EMPTY;
  for (int attempt = 1; attempt <= session->total_attempts; ++attempt) {
    SeqStr label = SEQ_STR_EMPTY;
    if (format_str(arena, &label, "test-%d", attempt) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    const char *label_text = nullptr;
    if (seq_str_to_cstr(arena, label, &label_text) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    stage(&session->console, "test",
          format_or_empty(arena, "%s, attempt %d of %d",
                          attempt == 1 ? "generating tests" : "repairing tests",
                          attempt, session->total_attempts));

    SeqInferenceRequest request;
    const SeqStatus made =
        attempt == 1
            ? seq_make_test_request(arena, &session->workflow, plan,
                                    &session->backend,
                                    program->step_functions, &request)
            : seq_make_test_repair_request(
                  arena, &session->workflow, plan, &session->backend,
                  program->step_functions, previous_tests, problems, &request);
    if (made != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }

    SeqStr content = SEQ_STR_EMPTY;
    const int status = infer(session, &request, label_text, &content);
    if (status != kSeqExitOk) {
      return status;
    }

    SeqStr test_cases = SEQ_STR_EMPTY;
    bool extracted = false;
    SeqStr error = SEQ_STR_EMPTY;
    if (seq_extract_source_field(arena, content, SEQ_TEST_CASES_FIELD,
                                 &test_cases, &extracted, &error) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (!extracted) {
      return seq_fail(kSeqExitModel,
                      "the model returned an unusable response: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(error));
    }

    SeqStr work = SEQ_STR_EMPTY;
    if (join_rel(arena, session->attempts_dir, label_text, &work) != kSeqOk ||
        make_private_directory(arena, session->root, work, &error) != kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    }
    SeqStr composed = SEQ_STR_EMPTY;
    if (seq_backend_compose_test(&session->backend, arena, &session->workflow,
                                 test_cases, &composed) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SeqStr source_path = SEQ_STR_EMPTY;
    SeqStr test_path = SEQ_STR_EMPTY;
    if (join_rel(arena, work, (const char *)source_name.ptr, &source_path) !=
            kSeqOk ||
        join_rel(arena, work, (const char *)test_name.ptr, &test_path) !=
            kSeqOk ||
        seq_io_write_file_atomic(arena, session->root, source_path,
                                 program->unit, 0600u) != kSeqOk ||
        seq_io_write_file_atomic(arena, session->root, test_path, composed,
                                 0600u) != kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "cannot write the test attempt");
    }
    previous_tests = test_cases;
    tests->attempts = attempt;

    SeqPolicyViolationVec violations;
    if (seq_backend_check_test_cases(&session->backend, arena, test_cases,
                                     &violations) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (violations.len != 0u) {
      if (seq_backend_describe_violations(arena, &violations, test_cases,
                                          &problems) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      SeqStr log = SEQ_STR_EMPTY;
      if (join_rel(arena, work, "policy.log", &log) == kSeqOk) {
        write_record(arena, session->root, log, problems);
      }
      stage_text(&session->console, "policy", "rejected the generated tests");
      detail(&session->console, arena, problems);
      continue;
    }

    SeqStr work_absolute = SEQ_STR_EMPTY;
    if (join_rel(arena, session->paths.root, (const char *)work.ptr,
                 &work_absolute) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }

    /* The accepted program, compiled without its main() so that the test
     * driver can supply one. A failure here is seqc's: the program already
     * compiled. */
    SeqCompileResult object;
    if (seq_compiler_compile_test_object(arena, driver, work_absolute,
                                         source_name, object_name,
                                         &object) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (!object.ok) {
      return seq_fail(object.infrastructure_failure
                          ? compile_failure_code(&object)
                          : kSeqExitInternal,
                      "the accepted program could not be compiled for testing: "
                      "%" SEQ_STR_FMT,
                      SEQ_STR_ARG(object.diagnostics));
    }

    SeqCompileResult linked;
    if (seq_compiler_link_test(arena, driver, work_absolute, test_name,
                               object_name, binary_name, &linked) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SeqStr log_path = SEQ_STR_EMPTY;
    if (join_rel(arena, work, "test-link.log", &log_path) == kSeqOk) {
      write_record(arena, session->root, log_path,
                   format_or_empty(arena, "%" SEQ_STR_FMT "\n%" SEQ_STR_FMT,
                                   SEQ_STR_ARG(linked.command),
                                   SEQ_STR_ARG(linked.diagnostics)));
    }
    if (linked.infrastructure_failure) {
      return seq_fail(compile_failure_code(&linked),
                      "the C++ compiler could not run: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(linked.diagnostics));
    }
    if (!linked.ok) {
      stage(&session->console, "test",
            format_or_empty(arena, "the test file did not compile (%" SEQ_STR_FMT
                                   ")",
                            SEQ_STR_ARG(seconds_text(arena, linked.seconds))));
      detail(&session->console, arena, linked.diagnostics);
      if (format_str(arena, &problems,
                     "The test file did not compile or link.\n%" SEQ_STR_FMT,
                     SEQ_STR_ARG(linked.diagnostics)) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      continue;
    }
    stage(&session->console, "test",
          format_or_empty(arena, "built %" SEQ_STR_FMT " (%" SEQ_STR_FMT ")",
                          SEQ_STR_ARG(binary_name),
                          SEQ_STR_ARG(seconds_text(arena, linked.seconds))));
    tests->dir = work;
    return kSeqExitOk;
  }

  const int code = seq_fail(
      kSeqExitCompile,
      "the generated tests were not accepted after %d attempt(s); a build "
      "without a compiled test file is not accepted",
      session->total_attempts);
  seq_hint("the attempts are kept in %" SEQ_STR_FMT,
           SEQ_STR_ARG(session->attempts_dir));
  return code;
}

/* Runs the generated tests in their own staging directory, so their file
 * effects never mix with the real run. Failing cases are reported and
 * recorded; they do not block the build, because a model-written test of
 * model-written code can be wrong in either direction. */
static int run_generated_tests(Session *session, TestBuild *tests) {
  SeqArena *const arena = session->arena;
  SeqStr staging = SEQ_STR_EMPTY;
  SeqStr error = SEQ_STR_EMPTY;
  if (join_rel(arena, session->run_dir, "test-staging", &staging) != kSeqOk ||
      make_private_directory(arena, session->root, staging, &error) != kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }

  SeqStr binary = SEQ_STR_EMPTY;
  SeqStr staging_absolute = SEQ_STR_EMPTY;
  if (format_str(arena, &binary, "%" SEQ_STR_FMT "/%" SEQ_STR_FMT
                                 "/%" SEQ_STR_FMT "_test.bin",
                 SEQ_STR_ARG(session->paths.root), SEQ_STR_ARG(tests->dir),
                 SEQ_STR_ARG(session->workflow.name)) != kSeqOk ||
      join_rel(arena, session->paths.root, (const char *)staging.ptr,
               &staging_absolute) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  SeqProcessResult result;
  if (seq_run_isolated(arena, binary, staging_absolute, session->paths.input,
                       &session->config, false, false, &result) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqStr path = SEQ_STR_EMPTY;
  if (join_rel(arena, session->logs_dir, "test-stdout.log", &path) == kSeqOk) {
    write_record(arena, session->root, path, result.out);
  }
  if (join_rel(arena, session->logs_dir, "test-stderr.log", &path) == kSeqOk) {
    write_record(arena, session->root, path, result.err);
  }
  if (!result.launched && result.isolation_failure) {
    const int code =
        seq_fail(kSeqExitFilesystem,
                 "isolation failed for the test binary: %" SEQ_STR_FMT,
                 SEQ_STR_ARG(result.launch_error));
    seq_hint("seqc does not run generated code without isolation");
    return code;
  }

  SeqTestCaseResultVec cases;
  if (seq_parse_test_output(arena, result.out, &cases) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  size_t passed = 0u;
  SeqJson *list = nullptr;
  if (seq_json_new_array(arena, &list) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  for (size_t i = 0u; i < cases.len; ++i) {
    const SeqTestCaseResult *const item = SEQ_VEC_AT(&cases, i);
    if (item->passed) {
      ++passed;
    }
    SeqJson *entry = nullptr;
    SeqJson *value = nullptr;
    if (seq_json_new_object(arena, &entry) != kSeqOk ||
        seq_json_new_string(arena, item->name, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("name"), value) != kSeqOk ||
        seq_json_new_bool(arena, item->passed, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("passed"), value) != kSeqOk ||
        seq_json_push(arena, list, entry) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    stage(&session->console, "test",
          format_or_empty(arena, "%" SEQ_STR_FMT ": %s", SEQ_STR_ARG(item->name),
                          item->passed ? "passed" : "FAILED"));
  }

  SeqStr abnormal = SEQ_STR_EMPTY;
  if (seq_describe_abnormal_end(arena, &result, &session->config, &abnormal) !=
      kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqJson *results = nullptr;
  SeqJson *value = nullptr;
  if (seq_json_new_object(arena, &results) != kSeqOk ||
      seq_json_new_string(arena,
                          seq_str_is_empty(abnormal) ? SEQ_STR_LIT("completed")
                                                     : SEQ_STR_LIT("abnormal"),
                          &value) != kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("status"), value) != kSeqOk ||
      seq_json_new_string(arena, abnormal, &value) != kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("detail"), value) != kSeqOk ||
      seq_json_new_int(arena, result.exit_code, &value) != kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("exit_code"), value) != kSeqOk ||
      seq_json_new_int(arena, (int64_t)passed, &value) != kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("passed"), value) != kSeqOk ||
      seq_json_new_int(arena, (int64_t)(cases.len - passed), &value) !=
          kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("failed"), value) != kSeqOk ||
      seq_json_set(arena, results, SEQ_STR_LIT("cases"), list) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  tests->results = results;

  if (!seq_str_is_empty(abnormal)) {
    stage(&session->console, "test",
          format_or_empty(arena, "the test binary did not finish: %" SEQ_STR_FMT,
                          SEQ_STR_ARG(abnormal)));
  }
  stage(&session->console, "test",
        format_or_empty(arena,
                        "%zu passed, %zu failed (model-written tests are "
                        "reported, not enforced)",
                        passed, cases.len - passed));
  return kSeqExitOk;
}

/* --- Accepting the build ------------------------------------------------------------ */

typedef struct ArtifactMove {
  const char *key;
  SeqStr from;     /* Relative to the project root. */
  SeqStr to;       /* Relative to the project root. */
} ArtifactMove;

static int accept_build(Session *session, const SeqPlan *plan,
                        const ProgramBuild *program, const TestBuild *tests,
                        SeqJson **out_manifest) {
  SeqArena *const arena = session->arena;
  const SeqStr name = session->workflow.name;
  SeqArtifactPaths artifacts;
  if (seq_artifact_paths_for(arena, &session->paths, name, &artifacts) !=
      kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  ArtifactMove moves[5];
  static const char *const kKeys[5] = {"source", "assembly", "binary",
                                       "test_source", "test_binary"};
  static const char *const kSuffixes[5] = {".c", ".s", ".bin", "_test.c",
                                           "_test.bin"};
  const SeqStr targets[5] = {artifacts.rel_source, artifacts.rel_assembly,
                             artifacts.rel_binary, artifacts.rel_test_source,
                             artifacts.rel_test_binary};
  for (size_t i = 0u; i < 5u; ++i) {
    SeqStr file = SEQ_STR_EMPTY;
    if (format_str(arena, &file, "%" SEQ_STR_FMT "%s", SEQ_STR_ARG(name),
                   kSuffixes[i]) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    moves[i].key = kKeys[i];
    moves[i].to = targets[i];
    if (join_rel(arena, i < 3u ? program->dir : tests->dir,
                 (const char *)file.ptr, &moves[i].from) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
  }

  /* Every copy is staged next to its destination before anything is replaced,
   * so a failure halfway through leaves the previous accepted build intact. */
  for (size_t i = 0u; i < 5u; ++i) {
    SeqStr data = SEQ_STR_EMPTY;
    SeqStr staged = SEQ_STR_EMPTY;
    if (seq_io_read_file(arena, session->root, moves[i].from, 0u, &data) !=
            kSeqOk ||
        format_str(arena, &staged, "%" SEQ_STR_FMT ".new",
                   SEQ_STR_ARG(moves[i].to)) != kSeqOk ||
        seq_io_write_file_atomic(arena, session->root, staged, data, 0600u) !=
            kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "cannot stage %" SEQ_STR_FMT,
                      SEQ_STR_ARG(moves[i].to));
    }
  }
  /* build.json goes first: it is the marker of a complete artifact set. */
  (void)seq_dir_remove_file(session->root, SEQ_STR_LIT(SEQ_REL_BUILD_FILE),
                            arena);
  for (size_t i = 0u; i < 5u; ++i) {
    SeqStr staged = SEQ_STR_EMPTY;
    if (format_str(arena, &staged, "%" SEQ_STR_FMT ".new",
                   SEQ_STR_ARG(moves[i].to)) != kSeqOk ||
        seq_dir_rename(session->root, staged, session->root, moves[i].to,
                       arena) != kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "cannot replace %" SEQ_STR_FMT,
                      SEQ_STR_ARG(moves[i].to));
    }
  }
  /* The binary must stay executable: the atomic write above created it 0600. */
  for (size_t i = 2u; i < 5u; i += 2u) {
    const char *text = nullptr;
    SeqStr absolute = SEQ_STR_EMPTY;
    if (join_rel(arena, session->paths.root, (const char *)moves[i].to.ptr,
                 &absolute) == kSeqOk &&
        seq_str_to_cstr(arena, absolute, &text) == kSeqOk) {
      (void)chmod(text, 0700);
    }
  }

  SeqJson *hashes = nullptr;
  if (seq_json_new_object(arena, &hashes) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  for (size_t i = 0u; i < 5u; ++i) {
    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    SeqJson *value = nullptr;
    if (seq_sha256_file(session->root, moves[i].to, arena, hex) != kSeqOk ||
        seq_json_new_string(arena, seq_str_from_cstr(hex), &value) != kSeqOk ||
        seq_json_set(arena, hashes, seq_str_from_cstr(moves[i].key), value) !=
            kSeqOk) {
      return seq_fail(kSeqExitFilesystem, "cannot hash %" SEQ_STR_FMT,
                      SEQ_STR_ARG(moves[i].to));
    }
  }

  char source_hex[SEQ_SHA256_HEX_LENGTH + 1u];
  seq_sha256_hex(session->source.text, source_hex);
  char timestamp[32];
  (void)seq_timestamp_utc(timestamp, sizeof(timestamp));

  SeqJson *manifest = nullptr;
  SeqJson *value = nullptr;
  SeqJson *identity = nullptr;
  SeqJson *generation = nullptr;
  SeqJson *toolchain_json = nullptr;
  SeqJson *inputs_identity = nullptr;
  SeqJson *plan_json = nullptr;
  SeqJson *attempts = nullptr;
  if (seq_json_new_object(arena, &manifest) != kSeqOk ||
      seq_model_identity(&session->adapter, arena, &identity) != kSeqOk ||
      seq_generation_settings_to_json(arena, &session->settings, &generation) !=
          kSeqOk ||
      seq_toolchain_to_json(arena, &session->toolchain, &toolchain_json) !=
          kSeqOk ||
      seq_input_manifest_identity(arena, &session->inputs, &inputs_identity) !=
          kSeqOk ||
      seq_plan_to_json(arena, plan, &plan_json) != kSeqOk ||
      seq_json_new_object(arena, &attempts) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

#define SET_INT(object, key, number)                                     \
  do {                                                                   \
    if (seq_json_new_int(arena, (number), &value) != kSeqOk ||            \
        seq_json_set(arena, (object), SEQ_STR_LIT(key), value) != kSeqOk) { \
      return seq_fail(kSeqExitInternal, "out of memory");                \
    }                                                                    \
  } while (0)
#define SET_STR(object, key, text)                                        \
  do {                                                                    \
    if (seq_json_new_string(arena, (text), &value) != kSeqOk ||            \
        seq_json_set(arena, (object), SEQ_STR_LIT(key), value) != kSeqOk) { \
      return seq_fail(kSeqExitInternal, "out of memory");                 \
    }                                                                     \
  } while (0)
#define SET_NODE(object, key, node)                                        \
  do {                                                                     \
    if (seq_json_set(arena, (object), SEQ_STR_LIT(key), (node)) != kSeqOk) { \
      return seq_fail(kSeqExitInternal, "out of memory");                  \
    }                                                                      \
  } while (0)

  SET_INT(attempts, "program", program->attempts);
  SET_INT(attempts, "tests", tests->attempts);
  SET_INT(attempts, "limit", session->total_attempts);

  SET_INT(manifest, "schema_version", 1);
  SET_STR(manifest, "cache_key", session->cache_key);
  SET_STR(manifest, "created", seq_str_from_cstr(timestamp));
  SET_STR(manifest, "run_id", session->run_id);
  SET_STR(manifest, "workflow", name);
  SET_STR(manifest, "seqc_version", SEQ_STR_LIT(SEQ_VERSION));
  SET_STR(manifest, "seqc_commit", SEQ_STR_LIT(SEQ_GIT_COMMIT));
  SET_INT(manifest, "grammar_version", SEQ_GRAMMAR_VERSION);
  SET_INT(manifest, "prompt_version", SEQ_PROMPT_VERSION);
  SET_STR(manifest, "source_sha256", seq_str_from_cstr(source_hex));
  SET_NODE(manifest, "inputs", inputs_identity);
  SET_NODE(manifest, "model", identity);
  SET_NODE(manifest, "generation", generation);
  SET_NODE(manifest, "toolchain", toolchain_json);
  SET_NODE(manifest, "attempts", attempts);
  SET_STR(manifest, "warnings", program->warnings);
  SET_NODE(manifest, "plan", plan_json);
  SET_NODE(manifest, "tests", tests->results);
  SET_NODE(manifest, "artifacts", hashes);

  SeqStr text = SEQ_STR_EMPTY;
  SeqStrBuf buf;
  if (seq_json_dump(arena, manifest, 2u, &text) != kSeqOk ||
      seq_strbuf_init(&buf, arena, text.len + 2u) != kSeqOk ||
      seq_strbuf_append(&buf, text) != kSeqOk ||
      seq_strbuf_push(&buf, '\n') != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  const SeqStr document = seq_strbuf_str(&buf);
  if (seq_io_write_file_atomic(arena, session->root,
                               SEQ_STR_LIT(SEQ_REL_BUILD_FILE), document,
                               0600u) != kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "cannot write %s", SEQ_REL_BUILD_FILE);
  }
  SeqStr record_path = SEQ_STR_EMPTY;
  if (join_rel(arena, session->run_dir, "build-manifest.json", &record_path) ==
      kSeqOk) {
    write_record(arena, session->root, record_path, document);
  }
  stage_text(&session->console, "build", "accepted");
  *out_manifest = manifest;
  return kSeqExitOk;
}

static void report_artifacts(const Session *session) {
  SeqArena *const arena = session->arena;
  SeqArtifactPaths artifacts;
  if (seq_artifact_paths_for(arena, &session->paths, session->workflow.name,
                             &artifacts) != kSeqOk) {
    return;
  }
  print_line(&session->console, "\nBuild artifacts:");
  const SeqStr paths[5] = {artifacts.rel_source, artifacts.rel_assembly,
                           artifacts.rel_binary, artifacts.rel_test_source,
                           artifacts.rel_test_binary};
  for (size_t i = 0u; i < 5u; ++i) {
    if (!session->console.quiet) {
      (void)printf("  %" SEQ_STR_FMT "\n", SEQ_STR_ARG(paths[i]));
    }
  }
  if (!session->console.quiet) {
    (void)printf("Run records:\n  %" SEQ_STR_FMT "/\n",
                 SEQ_STR_ARG(session->run_dir));
    (void)fflush(stdout);
  }
}

/* --- Execution --------------------------------------------------------------------- */

static int execute(Session *session, const SeqPlan *plan, bool cached) {
  SeqArena *const arena = session->arena;
  SeqArtifactPaths artifacts;
  SeqStr staging = SEQ_STR_EMPTY;
  SeqStr error = SEQ_STR_EMPTY;
  if (seq_artifact_paths_for(arena, &session->paths, session->workflow.name,
                             &artifacts) != kSeqOk ||
      join_rel(arena, session->run_dir, "staging", &staging) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (make_private_directory(arena, session->root, staging, &error) != kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }
  SeqStr staging_absolute = SEQ_STR_EMPTY;
  if (join_rel(arena, session->paths.root, (const char *)staging.ptr,
               &staging_absolute) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  stage(&session->console, "run",
        format_or_empty(arena,
                        "%" SEQ_STR_FMT
                        " (isolated: no network, no processes, writes only to "
                        "staging)",
                        SEQ_STR_ARG(artifacts.rel_binary)));
  print_line(&session->console, "---- program output ----");
  SeqProcessResult result;
  if (seq_run_isolated(arena, artifacts.binary, staging_absolute,
                       session->paths.input, &session->config, true, true,
                       &result) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  (void)fflush(stdout);
  (void)fflush(stderr);
  if (!seq_str_is_empty(result.out) &&
      result.out.ptr[result.out.len - 1u] != '\n') {
    print_line(&session->console, "");
  }
  print_line(&session->console, "---- end of program output ----");

  SeqStr path = SEQ_STR_EMPTY;
  if (join_rel(arena, session->logs_dir, "stdout.log", &path) == kSeqOk) {
    write_record(arena, session->root, path, result.out);
  }
  if (join_rel(arena, session->logs_dir, "stderr.log", &path) == kSeqOk) {
    write_record(arena, session->root, path, result.err);
  }
  if (join_rel(arena, session->logs_dir, "steps.log", &path) == kSeqOk) {
    write_record(arena, session->root, path, result.report);
  }

  SeqStepRecordVec steps;
  if (seq_parse_step_records(arena, result.report, &steps) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqJson *step_list = nullptr;
  if (seq_json_new_array(arena, &step_list) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  const SeqStepRecord *stopped_at = nullptr;
  for (size_t i = 0u; i < steps.len; ++i) {
    const SeqStepRecord *const step = SEQ_VEC_AT(&steps, i);
    SeqJson *entry = nullptr;
    SeqJson *value = nullptr;
    if (seq_json_new_object(arena, &entry) != kSeqOk ||
        seq_json_new_int(arena, step->index, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("index"), value) != kSeqOk ||
        seq_json_new_string(arena, step->name, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("name"), value) != kSeqOk ||
        seq_json_new_string(arena, step->status, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("status"), value) != kSeqOk ||
        seq_json_new_int(arena, step->code, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("code"), value) != kSeqOk ||
        seq_json_new_string(arena, step->message, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("message"), value) != kSeqOk ||
        seq_json_push(arena, step_list, entry) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    if (!seq_str_eq(step->status, SEQ_STR_LIT("ok")) && stopped_at == nullptr) {
      stopped_at = step;
    }
    stage(&session->console, "run",
          format_or_empty(arena, "step %d (%" SEQ_STR_FMT "): %" SEQ_STR_FMT,
                          step->index, SEQ_STR_ARG(step->name),
                          SEQ_STR_ARG(step->status)));
  }

  char timestamp[32];
  (void)seq_timestamp_utc(timestamp, sizeof(timestamp));
  SeqJson *manifest = nullptr;
  SeqJson *value = nullptr;
  if (seq_json_new_object(arena, &manifest) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SET_INT(manifest, "schema_version", 1);
  SET_STR(manifest, "run_id", session->run_id);
  SET_STR(manifest, "finished", seq_str_from_cstr(timestamp));
  SET_STR(manifest, "cache_key", session->cache_key);
  if (seq_json_new_bool(arena, cached, &value) != kSeqOk ||
      seq_json_set(arena, manifest, SEQ_STR_LIT("reused_cached_build"),
                   value) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SET_INT(manifest, "exit_code", result.exit_code);
  SET_INT(manifest, "signal", result.signal);
  if (seq_json_new_double(arena, result.seconds, &value) != kSeqOk ||
      seq_json_set(arena, manifest, SEQ_STR_LIT("seconds"), value) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SET_NODE(manifest, "steps", step_list);

  /* Writes the run manifest and returns `code`, so that every exit from here
   * leaves a record of what happened. */
#define FINISH(status_text, code)                                           \
  do {                                                                      \
    SeqJson *status_value = nullptr;                                        \
    SeqStr manifest_text = SEQ_STR_EMPTY;                                   \
    SeqStr manifest_path = SEQ_STR_EMPTY;                                   \
    if (seq_json_new_string(arena, SEQ_STR_LIT(status_text),                \
                            &status_value) == kSeqOk &&                     \
        seq_json_set(arena, manifest, SEQ_STR_LIT("status"), status_value) == \
            kSeqOk &&                                                       \
        seq_json_dump(arena, manifest, 2u, &manifest_text) == kSeqOk &&     \
        join_rel(arena, session->run_dir, "run-manifest.json",              \
                 &manifest_path) == kSeqOk) {                               \
      write_record(arena, session->root, manifest_path, manifest_text);     \
    }                                                                       \
    return (code);                                                          \
  } while (0)

  if (!result.launched) {
    if (result.isolation_failure) {
      const int code = seq_fail(kSeqExitFilesystem,
                                "isolation failed: %" SEQ_STR_FMT,
                                SEQ_STR_ARG(result.launch_error));
      seq_hint("seqc does not run generated code without isolation");
      FINISH("isolation-failure", code);
    }
    FINISH("not-started",
           seq_fail(kSeqExitExecution,
                    "the program could not be started: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(result.launch_error)));
  }

  SeqStr step_text = SEQ_STR_EMPTY;
  if (stopped_at != nullptr) {
    if (format_str(arena, &step_text, " in step %d (%" SEQ_STR_FMT ")",
                   stopped_at->index, SEQ_STR_ARG(stopped_at->name)) !=
        kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
  }
  SeqStr abnormal = SEQ_STR_EMPTY;
  if (seq_describe_abnormal_end(arena, &result, &session->config, &abnormal) !=
      kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (!seq_str_is_empty(abnormal)) {
    const int code = seq_fail(
        result.cancelled ? SEQ_EXIT_CANCELLED : kSeqExitExecution,
        "the program did not finish%" SEQ_STR_FMT ": %" SEQ_STR_FMT,
        SEQ_STR_ARG(step_text), SEQ_STR_ARG(abnormal));
    seq_hint("nothing was published");
    FINISH("abnormal-end", code);
  }
  if (result.exit_code != 0) {
    SeqStr message = SEQ_STR_EMPTY;
    if (stopped_at != nullptr &&
        seq_str_eq(stopped_at->status, SEQ_STR_LIT("failed"))) {
      if (format_str(arena, &message,
                     "step %d (%" SEQ_STR_FMT ") failed with code %d%s%" SEQ_STR_FMT,
                     stopped_at->index, SEQ_STR_ARG(stopped_at->name),
                     stopped_at->code,
                     seq_str_is_empty(stopped_at->message) ? "" : ": ",
                     SEQ_STR_ARG(stopped_at->message)) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
    } else if (format_str(arena, &message,
                          "the program failed%" SEQ_STR_FMT
                          " with exit status %d",
                          SEQ_STR_ARG(step_text), result.exit_code) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    const int code =
        seq_fail(kSeqExitExecution, "%" SEQ_STR_FMT, SEQ_STR_ARG(message));
    seq_hint("later steps were not run and nothing was published");
    FINISH("step-failed", code);
  }

  SeqPublishOutcome published;
  if (seq_validate_and_publish(arena, plan, staging, &session->paths,
                               session->options->force, &session->config,
                               &published) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  SeqJson *undeclared = nullptr;
  if (seq_json_new_array(arena, &undeclared) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  for (size_t i = 0u; i < published.undeclared.len; ++i) {
    SeqJson *item = nullptr;
    if (seq_json_new_string(arena, *SEQ_VEC_AT(&published.undeclared, i),
                            &item) != kSeqOk ||
        seq_json_push(arena, undeclared, item) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
  }
  SET_NODE(manifest, "undeclared", undeclared);

  if (!published.ok) {
    SeqJson *empty = nullptr;
    if (seq_json_new_array(arena, &empty) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SET_NODE(manifest, "published", empty);
    const int code =
        seq_fail(published.filesystem_failure ? kSeqExitFilesystem
                                              : kSeqExitExecution,
                 "%" SEQ_STR_FMT, SEQ_STR_ARG(published.error));
    seq_hint("nothing was published");
    if (published.filesystem_failure) {
      FINISH("publish-refused", code);
    }
    FINISH("invalid-outputs", code);
  }

  SeqJson *published_list = nullptr;
  if (seq_json_new_array(arena, &published_list) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  for (size_t i = 0u; i < published.published.len; ++i) {
    const SeqPublishedFile *const file = SEQ_VEC_AT(&published.published, i);
    SeqJson *entry = nullptr;
    if (seq_json_new_object(arena, &entry) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
    SET_STR(entry, "path", file->path);
    SET_INT(entry, "size", (int64_t)file->size);
    SET_STR(entry, "sha256", file->sha256);
    SET_STR(entry, "kind", file->kind);
    if (seq_json_new_bool(arena, file->final_artifact, &value) != kSeqOk ||
        seq_json_set(arena, entry, SEQ_STR_LIT("final"), value) != kSeqOk ||
        seq_json_push(arena, published_list, entry) != kSeqOk) {
      return seq_fail(kSeqExitInternal, "out of memory");
    }
  }
  SET_NODE(manifest, "published", published_list);

  {
    SeqJson *status_value = nullptr;
    SeqStr manifest_text = SEQ_STR_EMPTY;
    SeqStr manifest_path = SEQ_STR_EMPTY;
    if (seq_json_new_string(arena, SEQ_STR_LIT("ok"), &status_value) ==
            kSeqOk &&
        seq_json_set(arena, manifest, SEQ_STR_LIT("status"), status_value) ==
            kSeqOk &&
        seq_json_dump(arena, manifest, 2u, &manifest_text) == kSeqOk &&
        join_rel(arena, session->run_dir, "run-manifest.json",
                 &manifest_path) == kSeqOk) {
      write_record(arena, session->root, manifest_path, manifest_text);
    }
  }

  for (size_t i = 0u; i < published.undeclared.len; ++i) {
    stage(&session->console, "publish",
          format_or_empty(arena,
                          "not published (the plan did not declare it): "
                          "%" SEQ_STR_FMT ", kept in %" SEQ_STR_FMT,
                          SEQ_STR_ARG(*SEQ_VEC_AT(&published.undeclared, i)),
                          SEQ_STR_ARG(staging)));
  }

  /* The artifact list is shown even with --quiet. */
  if (published.published.len == 0u) {
    always("\nResults: none (the workflow printed its result to the console)");
  } else {
    always("\nResults:");
    for (size_t i = 0u; i < published.published.len; ++i) {
      const SeqPublishedFile *const file = SEQ_VEC_AT(&published.published, i);
      always("  output/%" SEQ_STR_FMT "  (%" SEQ_STR_FMT ")%s",
             SEQ_STR_ARG(file->path),
             SEQ_STR_ARG(bytes_text(arena, file->size)),
             file->final_artifact ? "  final" : "");
    }
  }
  report_artifacts(session);
  return kSeqExitOk;
}

/* --- The pipeline ------------------------------------------------------------------- */

#if defined(__linux__) && defined(__x86_64__)
static int build_and_run(Session *session) {
  SeqArena *const arena = session->arena;
  const SeqBuildOptions *const options = session->options;
  SeqStr error = SEQ_STR_EMPTY;

  if (seq_project_resolve(arena, options->source, &session->paths, &error) !=
      kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }
  if (seq_installation_locate(arena, &session->config, &session->install) !=
      kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }
  if (seq_installation_has_templates(arena, &session->install, &error) !=
          kSeqOk ||
      seq_installation_has_runtime(arena, &session->install, &error) !=
          kSeqOk) {
    return seq_fail(kSeqExitPrerequisite, "%" SEQ_STR_FMT,
                    SEQ_STR_ARG(error));
  }
  if (seq_project_ensure_layout(arena, &session->paths, &session->install,
                                &error) != kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
  }
  if (seq_project_open_root(arena, &session->paths, &session->root) != kSeqOk) {
    return seq_fail(kSeqExitFilesystem, "cannot open the project");
  }

  /* One build or run per project at a time: two concurrent builds would
   * replace each other's artifacts halfway through. */
  SeqFileLock busy_lock = SEQ_FILE_LOCK_INVALID;
  bool busy = false;
  int code = kSeqExitOk;
  if (seq_file_lock_acquire(arena, session->paths.busy_lock, &busy_lock, &busy,
                            &error) != kSeqOk) {
    if (busy) {
      code = seq_fail(kSeqExitFilesystem,
                      "another seqc is already building or running this "
                      "project");
      seq_hint("wait for it to finish, then run the command again");
    } else {
      code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    }
    goto cleanup;
  }

  if (seq_inputs_enumerate(arena, &session->paths, &session->config,
                           &session->inputs, &error) != kSeqOk) {
    code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto cleanup;
  }
  stage(&session->console, "inputs",
        format_or_empty(arena, "%zu file(s), %" SEQ_STR_FMT,
                        session->inputs.files.len,
                        SEQ_STR_ARG(bytes_text(arena,
                                               session->inputs.total_bytes))));

  /* Isolation is required for compiling and for running. There is no fallback
   * to unrestricted execution. */
  SeqSandboxSupport sandbox;
  if (seq_sandbox_detect(arena, &sandbox) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "cannot inspect the sandbox");
    goto cleanup;
  }
  if (!sandbox.available) {
    code = seq_fail(kSeqExitFilesystem, "isolation is unavailable: %" SEQ_STR_FMT,
                    SEQ_STR_ARG(sandbox.detail));
    seq_hint("seqc does not compile or run generated code without isolation; "
             "run `seqc doctor` for details");
    goto cleanup;
  }

  if (seq_toolchain_locate(arena, &session->config, &session->toolchain,
                           &error) != kSeqOk) {
    code = seq_fail(kSeqExitPrerequisite, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto cleanup;
  }

  if (new_run_id(arena, &session->run_id) != kSeqOk ||
      join_rel(arena, SEQ_STR_LIT(SEQ_REL_RUNS),
               (const char *)session->run_id.ptr, &session->run_dir) !=
          kSeqOk ||
      join_rel(arena, session->run_dir, "attempts", &session->attempts_dir) !=
          kSeqOk ||
      join_rel(arena, session->run_dir, "logs", &session->logs_dir) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto cleanup;
  }
  if (make_private_directory(arena, session->root, session->attempts_dir,
                             &error) != kSeqOk ||
      make_private_directory(arena, session->root, session->logs_dir, &error) !=
          kSeqOk) {
    code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto cleanup;
  }
  {
    SeqJson *inputs_json = nullptr;
    SeqStr text = SEQ_STR_EMPTY;
    SeqStr path = SEQ_STR_EMPTY;
    if (seq_input_manifest_to_json(arena, &session->inputs, &inputs_json) ==
            kSeqOk &&
        seq_json_dump(arena, inputs_json, 2u, &text) == kSeqOk &&
        join_rel(arena, session->run_dir, "input-manifest.json", &path) ==
            kSeqOk) {
      write_record(arena, session->root, path, text);
    }
  }

  SeqStr logs_absolute = SEQ_STR_EMPTY;
  if (join_rel(arena, session->paths.root, (const char *)session->logs_dir.ptr,
               &logs_absolute) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto cleanup;
  }
  if (seq_model_adapter_create(arena, &session->config, &session->workflow,
                               session->root, SEQ_STR_LIT(SEQ_REL_LOCK_FILE),
                               logs_absolute, &session->adapter,
                               &error) != kSeqOk) {
    code = seq_fail(kSeqExitModel, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
    goto cleanup;
  }
  session->adapter_created = true;
  seq_generation_settings_from_config(&session->settings, &session->config);
  session->total_attempts =
      1 + (int)seq_config_get_int(&session->config,
                                  SEQ_STR_LIT("build.repair_attempts"));

  SeqStr runtime_header = SEQ_STR_EMPTY;
  char runtime_library_hash[SEQ_SHA256_HEX_LENGTH + 1u];
  {
    const char *include_text = nullptr;
    const char *lib_text = nullptr;
    SeqDir include_dir;
    SeqDir lib_dir;
    if (seq_str_to_cstr(arena, session->install.include_dir, &include_text) !=
            kSeqOk ||
        seq_str_to_cstr(arena, session->install.lib_dir, &lib_text) != kSeqOk ||
        seq_dir_open_root(include_text, &include_dir) != kSeqOk) {
      code = seq_fail(kSeqExitPrerequisite, "cannot read the seqc runtime");
      goto cleanup;
    }
    const SeqStatus read =
        seq_io_read_file(arena, include_dir, SEQ_STR_LIT("seq_runtime.h"), 0u,
                         &runtime_header);
    seq_dir_close(&include_dir);
    if (read != kSeqOk || seq_dir_open_root(lib_text, &lib_dir) != kSeqOk) {
      code = seq_fail(kSeqExitPrerequisite, "cannot read the seqc runtime");
      goto cleanup;
    }
    const SeqStatus hashed = seq_sha256_file(lib_dir, SEQ_STR_LIT("libseqrt.a"),
                                             arena, runtime_library_hash);
    seq_dir_close(&lib_dir);
    if (hashed != kSeqOk) {
      code = seq_fail(kSeqExitPrerequisite, "cannot hash libseqrt.a");
      goto cleanup;
    }
  }
  if (seq_backend_create(arena, session->workflow.backend, runtime_header,
                         &session->backend) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto cleanup;
  }

  /* The cache key covers everything that could change the result. Anything
   * left out is something a user could change without the cache noticing. */
  {
    char source_hex[SEQ_SHA256_HEX_LENGTH + 1u];
    char header_hex[SEQ_SHA256_HEX_LENGTH + 1u];
    seq_sha256_hex(session->source.text, source_hex);
    seq_sha256_hex(runtime_header, header_hex);
    SeqJson *components = nullptr;
    SeqJson *value = nullptr;
    SeqJson *identity = nullptr;
    SeqJson *generation = nullptr;
    SeqJson *toolchain_json = nullptr;
    SeqJson *inputs_identity = nullptr;
    if (seq_json_new_object(arena, &components) != kSeqOk ||
        seq_model_identity(&session->adapter, arena, &identity) != kSeqOk ||
        seq_generation_settings_to_json(arena, &session->settings,
                                        &generation) != kSeqOk ||
        seq_toolchain_to_json(arena, &session->toolchain, &toolchain_json) !=
            kSeqOk ||
        seq_input_manifest_identity(arena, &session->inputs,
                                    &inputs_identity) != kSeqOk) {
      code = seq_fail(kSeqExitInternal, "out of memory");
      goto cleanup;
    }
    SET_STR(components, "seqc_version", SEQ_STR_LIT(SEQ_VERSION));
    SET_INT(components, "grammar_version", SEQ_GRAMMAR_VERSION);
    SET_INT(components, "prompt_version", SEQ_PROMPT_VERSION);
    SET_STR(components, "source_sha256", seq_str_from_cstr(source_hex));
    SET_NODE(components, "inputs", inputs_identity);
    SET_NODE(components, "model", identity);
    SET_NODE(components, "generation", generation);
    SET_INT(components, "repair_attempts", session->total_attempts - 1);
    SET_STR(components, "runtime_header_sha256",
            seq_str_from_cstr(header_hex));
    SET_STR(components, "runtime_library_sha256",
            seq_str_from_cstr(runtime_library_hash));
    SET_NODE(components, "toolchain", toolchain_json);
    if (seq_cache_key(arena, components, &session->cache_key) != kSeqOk) {
      code = seq_fail(kSeqExitInternal, "out of memory");
      goto cleanup;
    }
  }

  SeqPlan plan;
  if (seq_plan_init(&plan, arena) != kSeqOk) {
    code = seq_fail(kSeqExitInternal, "out of memory");
    goto cleanup;
  }
  SeqJson *manifest = nullptr;
  const SeqJson *plan_json = nullptr;
  SeqStr miss_reason = SEQ_STR_LIT("--rebuild was given");
  bool cached = false;
  if (!options->rebuild) {
    const SeqStatus loaded = seq_cache_load_accepted(
        arena, &session->paths, session->workflow.name, session->cache_key,
        &manifest, &plan_json, &miss_reason);
    if (loaded == kSeqOk) {
      bool shape_ok = false;
      if (seq_plan_from_json(arena, plan_json, &plan, &shape_ok) != kSeqOk) {
        code = seq_fail(kSeqExitInternal, "out of memory");
        goto cleanup;
      }
      cached = shape_ok;
      if (!shape_ok) {
        miss_reason = SEQ_STR_LIT("the build manifest has no usable plan");
      }
    } else if (loaded != kSeqErrNotFound) {
      code = seq_fail(kSeqExitFilesystem, "cannot read the build manifest");
      goto cleanup;
    }
  }

  if (cached) {
    stage(&session->console, "cache",
          format_or_empty(arena,
                          "reusing the accepted build %" SEQ_STR_FMT
                          " (no inference, no compilation)",
                          SEQ_STR_ARG(seq_str_take(session->cache_key, 12u))));
    const SeqJson *const tests = seq_json_find(manifest, SEQ_STR_LIT("tests"));
    if (tests != nullptr) {
      stage(&session->console, "test",
            format_or_empty(arena,
                            "recorded results: %lld passed, %lld failed",
                            (long long)seq_json_get_int(
                                tests, SEQ_STR_LIT("passed"), 0),
                            (long long)seq_json_get_int(
                                tests, SEQ_STR_LIT("failed"), 0)));
    }
    SeqJson *json = nullptr;
    SeqStr text = SEQ_STR_EMPTY;
    SeqStr path = SEQ_STR_EMPTY;
    if (seq_plan_to_json(arena, &plan, &json) == kSeqOk &&
        seq_json_dump(arena, json, 2u, &text) == kSeqOk &&
        join_rel(arena, session->run_dir, "plan.json", &path) == kSeqOk) {
      write_record(arena, session->root, path, text);
    }
  } else {
    stage(&session->console, "cache",
          format_or_empty(arena, "building: %" SEQ_STR_FMT,
                          SEQ_STR_ARG(miss_reason)));

    SeqCompilerDriver driver;
    seq_compiler_driver_init(&driver, &session->toolchain, &session->install,
                             &session->config);

    /* Prerequisites are checked before inference so that a missing library is
     * reported as such, not as a generated-code error. */
    SeqStr probe_dir = SEQ_STR_EMPTY;
    SeqStr probe_absolute = SEQ_STR_EMPTY;
    if (join_rel(arena, session->attempts_dir, "probe", &probe_dir) != kSeqOk ||
        make_private_directory(arena, session->root, probe_dir, &error) !=
            kSeqOk ||
        join_rel(arena, session->paths.root, (const char *)probe_dir.ptr,
                 &probe_absolute) != kSeqOk) {
      code = seq_fail(kSeqExitFilesystem, "%" SEQ_STR_FMT, SEQ_STR_ARG(error));
      goto cleanup;
    }
    SeqCompileResult static_probe;
    if (seq_compiler_probe_static_link(arena, &driver, probe_absolute,
                                       &static_probe) != kSeqOk) {
      code = seq_fail(kSeqExitInternal, "out of memory");
      goto cleanup;
    }
    if (static_probe.isolation_failure) {
      code = seq_fail(kSeqExitFilesystem, "isolation failed: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(static_probe.diagnostics));
      goto cleanup;
    }
    if (!static_probe.ok) {
      code = seq_fail(kSeqExitPrerequisite,
                      "a static C program does not link: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(seq_str_trim(static_probe.diagnostics)));
      seq_hint("install the static C library (libc6-dev on Debian and Ubuntu, "
               "glibc-static on Fedora)");
      goto cleanup;
    }
    if (driver.sanitize_acceptance) {
      SeqCompileResult sanitizer_probe;
      if (seq_compiler_probe_sanitizers(arena, &driver, probe_absolute,
                                        &sanitizer_probe) != kSeqOk) {
        code = seq_fail(kSeqExitInternal, "out of memory");
        goto cleanup;
      }
      if (!sanitizer_probe.ok) {
        code = seq_fail(kSeqExitPrerequisite,
                        "the sanitizers are not usable: %" SEQ_STR_FMT,
                        SEQ_STR_ARG(seq_str_trim(sanitizer_probe.diagnostics)));
        seq_hint("install libasan and libubsan (libgcc-13-dev on Debian and "
                 "Ubuntu), or set build.sanitize_acceptance=false to accept a "
                 "binary nothing has checked for memory errors");
        goto cleanup;
      }
    }
    (void)seq_dir_remove_all(session->root, probe_dir, arena);

    code = synthesize_plan(session, &plan);
    if (code != kSeqExitOk) {
      goto cleanup;
    }

    ProgramBuild program = {0};
    code = synthesize_program(session, &plan, &driver, &program);
    if (code != kSeqExitOk) {
      goto cleanup;
    }

    TestBuild tests = {0};
    code = synthesize_tests(session, &plan, &driver, &program, &tests);
    if (code != kSeqExitOk) {
      goto cleanup;
    }
    code = run_generated_tests(session, &tests);
    if (code != kSeqExitOk) {
      goto cleanup;
    }
    code = accept_build(session, &plan, &program, &tests, &manifest);
    if (code != kSeqExitOk) {
      goto cleanup;
    }
  }

  /* The inference server is not needed past this point, and it holds a lot of
   * memory. */
  if (session->adapter_created) {
    seq_model_adapter_destroy(&session->adapter);
    session->adapter_created = false;
  }

  if (options->build_only) {
    stage_text(&session->console, "build",
               "stopping before execution (--build-only)");
    report_artifacts(session);
    code = kSeqExitOk;
    goto cleanup;
  }
  if (seq_cancellation_requested()) {
    code = seq_fail(SEQ_EXIT_CANCELLED, "cancelled");
    goto cleanup;
  }
  code = execute(session, &plan, cached);

cleanup:
  if (session->adapter_created) {
    seq_model_adapter_destroy(&session->adapter);
    session->adapter_created = false;
  }
  if (seq_file_lock_is_held(busy_lock)) {
    seq_file_lock_release(&busy_lock);
  }
  if (seq_dir_is_open(session->root)) {
    seq_dir_close(&session->root);
  }
  return code;
}
#endif /* __linux__ && __x86_64__ */

int seq_command_build(const SeqBuildOptions *options) {
  SEQ_CHECK(options != nullptr);

  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  Session session = {0};
  session.arena = &arena;
  session.options = options;
  session.console.quiet = options->quiet;
  session.root = SEQ_DIR_INVALID;
  session.total_attempts = 3;
  int code = kSeqExitOk;

  print_line(&session.console, "Seq Compiler\n");

  SeqConfig config;
  code = seq_cli_load_config(&arena, &options->overrides, &config);
  if (code != kSeqExitOk) {
    goto done;
  }
  session.config = config;

  /* The workflow must be valid before anything else happens. */
  {
    SeqDiagnostics diagnostics;
    const SeqStr directory = seq_path_parent(options->source);
    const char *directory_text = nullptr;
    bool valid = false;
    if (seq_diagnostics_init(&diagnostics, &arena) != kSeqOk ||
        seq_str_to_cstr(&arena,
                        seq_str_is_empty(directory) ? SEQ_STR_LIT(".")
                                                    : directory,
                        &directory_text) != kSeqOk) {
      code = seq_fail(kSeqExitInternal, "out of memory");
      goto done;
    }
    SeqDir dir;
    if (seq_dir_open_root(directory_text, &dir) != kSeqOk) {
      code = seq_fail(kSeqExitSource, "file not found: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(options->source));
      goto done;
    }
    const SeqStatus checked = seq_check_source_file(
        &arena, dir, seq_path_basename(options->source), &session.source,
        &diagnostics, &session.workflow, &valid);
    seq_dir_close(&dir);
    if (checked != kSeqOk) {
      code = seq_fail(kSeqExitInternal, "cannot read %" SEQ_STR_FMT,
                      SEQ_STR_ARG(options->source));
      goto done;
    }
    session.source.path = options->source;
    if (!valid) {
      (void)fflush(stdout);
      (void)seq_diagnostics_print(&diagnostics, stderr, session.source,
                                  seq_use_color());
      (void)fprintf(stderr,
                    "seqc: %zu error(s) in %" SEQ_STR_FMT
                    "; nothing was built\n",
                    seq_diagnostics_count(&diagnostics),
                    SEQ_STR_ARG(options->source));
      code = kSeqExitSource;
      goto done;
    }
  }

  size_t request_count = 0u;
  for (size_t i = 0u; i < session.workflow.steps.len; ++i) {
    request_count += SEQ_VEC_AT(&session.workflow.steps, i)->asks.len;
  }
  stage(&session.console, "check",
        format_or_empty(&arena,
                        "%" SEQ_STR_FMT
                        ": %zu step(s), %zu request(s), backend C",
                        SEQ_STR_ARG(session.source.path),
                        session.workflow.steps.len, request_count));

#if defined(__linux__) && defined(__x86_64__)
  code = build_and_run(&session);
#else
  code = seq_fail(kSeqExitPrerequisite,
                  "building and running workflows is only supported on Linux "
                  "x86_64");
  seq_hint("on Windows, use seqc inside WSL2 or a Linux VM; this build of "
           "seqc can scaffold, check, and clean projects");
#endif

done:
  seq_arena_release(&arena);
  return code;
}
