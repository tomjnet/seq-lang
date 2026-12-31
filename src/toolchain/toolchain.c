#define _POSIX_C_SOURCE 200809L

#include "toolchain/toolchain.h"

#include "core/io.h"
#include "core/str.h"
#include "support/util.h"

/* --- Argument lists --------------------------------------------------------
 *
 * A compiler command is built by appending to a SeqStrVec. Every element is
 * either a literal from this file or a path from seqc's own configuration;
 * nothing from a model response becomes an argument, which is what keeps this
 * free of the quoting problems an OS-command-injection cheat sheet is about.
 * There is no shell in the path either: seq_process_run execve's directly. */

static SeqStatus push_arg(SeqStrVec *argv, SeqStr value) {
  SeqStr *slot = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(argv, &slot));
  *slot = value;
  return kSeqOk;
}

static SeqStatus push_lit(SeqStrVec *argv, const char *value) {
  return push_arg(argv, seq_str_from_cstr(value));
}

/* prefix + value, as one argument: "-I/usr/include", "-L/opt/lib". */
static SeqStatus push_prefixed(SeqArena *arena, SeqStrVec *argv,
                               const char *prefix, SeqStr value) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, value.len + 8u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, prefix));
  SEQ_TRY(seq_strbuf_append(&buf, value));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  return push_arg(argv, seq_strbuf_str(&buf));
}

static SeqStatus join_abs(SeqArena *arena, SeqStr base, const char *relative,
                          SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, base.len + 16u));
  SEQ_TRY(seq_strbuf_append(&buf, base));
  SEQ_TRY(seq_strbuf_push(&buf, '/'));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, relative));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* --- The hardened compile ---------------------------------------------------
 *
 * The third layer of the generated-code safety gate, after the prompt and the
 * policy scan and before the sanitizer acceptance run. Each of these is a
 * defect class the policy scan cannot see, because there is no name to match
 * on, and the sanitizer run would only catch at run time if the path happened
 * to execute.
 *
 * Promoted to errors individually rather than with -Werror. A model-written
 * program that leaves a variable unused is not a problem; one that declares a
 * variable length array or calls a function nobody declared is. Turning the
 * whole warning set into errors would spend the repair budget on the first
 * kind and never reach the second. */
static SeqStatus push_safety_flags(SeqStrVec *argv) {
  static const char *const kFlags[] = {
      "-Wall",
      "-Wextra",
      "-Wpedantic",
      /* Banned by docs/memory-model.md: a stack overflow on an untrusted
       * size. This is the flag that catches the defect class the policy scan
       * provably cannot, because a VLA has no name. */
      "-Werror=vla",
      "-Werror=alloca-larger-than=4096",
      /* Calling something nobody declared is how a misremembered runtime
       * function compiles anyway and then returns garbage. */
      "-Werror=implicit-function-declaration",
      "-Werror=implicit-int",
      /* A pointer where an integer belongs, or the reverse, is a memory error
       * waiting for the first dereference. */
      "-Werror=incompatible-pointer-types",
      "-Werror=int-conversion",
      /* A path that falls off the end of a non-void function returns whatever
       * was in the return register. */
      "-Werror=return-type",
      /* A format string built at run time is how a %n reaches printf. */
      "-Wformat=2",
      "-Werror=format-security",
      /* Writing past the end of a stack array that the compiler can see. */
      "-Werror=stringop-overflow",
      "-Werror=array-bounds",
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kFlags); ++i) {
    SEQ_TRY(push_lit(argv, kFlags[i]));
  }
  return kSeqOk;
}

/* Applied to the published binary, not to the instrumented one: the sanitizers
 * do their own bounds checking and _FORTIFY_SOURCE conflicts with them. */
static SeqStatus push_hardening_flags(SeqStrVec *argv) {
  static const char *const kFlags[] = {
      "-fstack-protector-strong",
      "-fstack-clash-protection",
      "-D_FORTIFY_SOURCE=3",
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kFlags); ++i) {
    SEQ_TRY(push_lit(argv, kFlags[i]));
  }
  return kSeqOk;
}

/* --- Locating the compilers ------------------------------------------------- */

static SeqStatus read_version(SeqArena *arena, SeqStr program, SeqStr *version,
                              SeqStr *error) {
  SeqProcessSpec spec;
  SEQ_TRY(seq_process_spec_init(&spec, arena));
  SEQ_TRY(push_arg(&spec.argv, program));
  SEQ_TRY(push_lit(&spec.argv, "--version"));
  SEQ_TRY(push_lit(&spec.env, "PATH=/usr/bin:/bin"));
  SEQ_TRY(push_lit(&spec.env, "LC_ALL=C"));
  spec.limits.wall_seconds = 30u;

  SeqProcessResult result;
  SEQ_TRY(seq_process_run(arena, &spec, &result));
  if (!seq_process_succeeded(&result)) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 160u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot run %" SEQ_STR_FMT " --version",
                               SEQ_STR_ARG(program)));
    if (!result.launched) {
      SEQ_TRY(seq_strbuf_append_cstr(&buf, ": "));
      SEQ_TRY(seq_strbuf_append(&buf, result.launch_error));
    }
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }

  SeqStrVec lines;
  SEQ_TRY(seq_str_split_lines(arena, result.out, &lines));
  *version = lines.len == 0u ? SEQ_STR_EMPTY : *SEQ_VEC_AT(&lines, 0u);
  return kSeqOk;
}

SeqStatus seq_toolchain_locate(SeqArena *arena, const SeqConfig *config,
                               SeqToolchain *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqToolchain){0};
  *error = SEQ_STR_EMPTY;
  out->cc = SEQ_STR_EMPTY;
  out->cc_version = SEQ_STR_EMPTY;

  const SeqStr cc_name = seq_config_get(config, SEQ_STR_LIT("toolchain.cc"));
  if (seq_find_program(arena, cc_name, &out->cc) != kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 128u));
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "C compiler '%" SEQ_STR_FMT
                               "' was not found; install GCC or set "
                               "toolchain.cc",
                               SEQ_STR_ARG(cc_name)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrNotFound;
  }
  return read_version(arena, out->cc, &out->cc_version, error);
}

SeqStatus seq_toolchain_to_json(SeqArena *arena, const SeqToolchain *toolchain,
                                SeqJson **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(toolchain != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqJson *json = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &json));
  SEQ_TRY(seq_json_new_string(arena, toolchain->cc, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("cc"), value));
  SEQ_TRY(seq_json_new_string(arena, toolchain->cc_version, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("cc_version"), value));
  *out = json;
  return kSeqOk;
}

void seq_compiler_driver_init(SeqCompilerDriver *driver,
                              const SeqToolchain *toolchain,
                              const SeqInstallation *install,
                              const SeqConfig *config) {
  SEQ_CHECK(driver != nullptr && toolchain != nullptr && install != nullptr &&
            config != nullptr);

  driver->toolchain = toolchain;
  driver->install = install;
  driver->timeout_seconds = (uint64_t)seq_config_get_int(
      config, SEQ_STR_LIT("build.compile_timeout_seconds"));
  driver->memory_bytes =
      (uint64_t)seq_config_get_int(config,
                                   SEQ_STR_LIT("build.compile_memory_mb")) *
      1024u * 1024u;
  driver->sanitize_acceptance =
      seq_config_get_bool(config, SEQ_STR_LIT("build.sanitize_acceptance"));
}

/* --- The build sandbox policy ------------------------------------------------ */

SeqStatus seq_build_sandbox_policy(SeqArena *arena,
                                   const SeqCompilerDriver *driver,
                                   SeqStr work_dir, SeqSandboxPolicy *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  /* The compiler reads the system toolchain and the seqc runtime, and writes
   * only inside its working directory. It may start its own subprocesses, which
   * gcc needs for cc1 and as, but has no network. */
  SEQ_TRY(seq_sandbox_policy_init(out, arena));
  out->allow_process_creation = true;

  static const char *const kSystem[] = {"/usr",   "/bin",   "/lib",
                                        "/lib64", "/lib32", "/libx32"};
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kSystem); ++i) {
    SEQ_TRY(push_lit(&out->read_exec, kSystem[i]));
  }

  /* A compiler installed under its own prefix, such as /opt/gcc/bin/gcc, needs
   * that prefix. A prefix of "/" would expose the whole filesystem, so it is
   * dropped: the system entries above already cover a compiler in /bin. */
  {
    const SeqStr prefix =
        seq_path_parent(seq_path_parent(driver->toolchain->cc));
    if (prefix.len > 1u) {
      SEQ_TRY(push_arg(&out->read_exec, prefix));
    }
  }

  /* From /etc the toolchain needs only the dynamic linker cache and the
   * alternatives links; the rest of /etc stays out of reach of an #include. */
  SEQ_TRY(push_lit(&out->read_only, "/etc/ld.so.cache"));
  SEQ_TRY(push_lit(&out->read_only, "/etc/alternatives"));
  SEQ_TRY(push_arg(&out->read_only, driver->install->include_dir));
  SEQ_TRY(push_arg(&out->read_only, driver->install->lib_dir));

  SEQ_TRY(push_arg(&out->read_write, work_dir));
  SEQ_TRY(push_lit(&out->read_write, "/dev/null"));
  return kSeqOk;
}

/* --- Running one compiler invocation ------------------------------------------ */

static SeqStatus run_compiler(SeqArena *arena, const SeqCompilerDriver *driver,
                              SeqStr work_dir, const SeqStrVec *argv,
                              SeqCompileResult *out) {
  *out = (SeqCompileResult){0};
  out->diagnostics = SEQ_STR_EMPTY;
  SEQ_TRY(seq_str_join(arena, argv, SEQ_STR_LIT(" "), &out->command));
  SEQ_REQUIRE(argv->len != 0u);

  /* A private TMPDIR inside work_dir, because the default /tmp is not in the
   * policy and gcc writes there for anything it does not keep in memory. */
  SeqStr tmp = SEQ_STR_EMPTY;
  SEQ_TRY(join_abs(arena, work_dir, "tmp", &tmp));
  const char *work_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, work_dir, &work_text));
  SeqDir work;
  SEQ_TRY(seq_dir_open_root(work_text, &work));
  SeqStatus status = seq_dir_make_all(work, SEQ_STR_LIT("tmp"), arena);

  SeqProcessSpec spec;
  SEQ_TRY_GOTO(seq_process_spec_init(&spec, arena), status, cleanup);
  for (size_t i = 0u; i < argv->len; ++i) {
    SEQ_TRY_GOTO(push_arg(&spec.argv, *SEQ_VEC_AT(argv, i)), status, cleanup);
  }
  /* Nothing from the caller's environment reaches the compiler: variables such
   * as CPATH, LIBRARY_PATH, or GCC_EXEC_PREFIX could otherwise redirect it to
   * headers and libraries the policy never granted. */
  SEQ_TRY_GOTO(
      push_prefixed(arena, &spec.env, "PATH=",
                    seq_path_parent(*SEQ_VEC_AT(argv, 0u))),
      status, cleanup);
  {
    /* The PATH entry needs the two system directories appended to it. */
    SeqStr *const path_entry = SEQ_VEC_LAST(&spec.env);
    SeqStrBuf buf;
    SEQ_TRY_GOTO(seq_strbuf_init(&buf, arena, path_entry->len + 24u), status,
                 cleanup);
    SEQ_TRY_GOTO(seq_strbuf_append(&buf, *path_entry), status, cleanup);
    SEQ_TRY_GOTO(seq_strbuf_append_cstr(&buf, ":/usr/bin:/bin"), status,
                 cleanup);
    const char *ignored = nullptr;
    SEQ_TRY_GOTO(seq_strbuf_to_cstr(&buf, &ignored), status, cleanup);
    *path_entry = seq_strbuf_str(&buf);
  }
  SEQ_TRY_GOTO(push_lit(&spec.env, "LC_ALL=C"), status, cleanup);
  SEQ_TRY_GOTO(push_prefixed(arena, &spec.env, "TMPDIR=", tmp), status,
               cleanup);

  spec.cwd = work_dir;
  spec.limits.wall_seconds = driver->timeout_seconds;
  spec.limits.memory_bytes = driver->memory_bytes;
  spec.limits.output_bytes = 4u * 1024u * 1024u;
  spec.limits.file_bytes = 512u * 1024u * 1024u;

  SeqSandboxPolicy policy;
  SEQ_TRY_GOTO(seq_build_sandbox_policy(arena, driver, work_dir, &policy),
               status, cleanup);
  spec.sandbox = &policy;

  SeqProcessResult result;
  SEQ_TRY_GOTO(seq_process_run(arena, &spec, &result), status, cleanup);
  out->seconds = result.seconds;

  SeqStrBuf diagnostics;
  SEQ_TRY_GOTO(
      seq_strbuf_init(&diagnostics, arena, result.err.len + result.out.len + 96u),
      status, cleanup);
  SEQ_TRY_GOTO(seq_strbuf_append(&diagnostics, result.err), status, cleanup);
  SEQ_TRY_GOTO(seq_strbuf_append(&diagnostics, result.out), status, cleanup);

  (void)seq_dir_remove_all(work, SEQ_STR_LIT("tmp"), arena);

  if (!result.launched) {
    out->infrastructure_failure = true;
    out->isolation_failure = result.isolation_failure;
    out->diagnostics = result.launch_error;
    goto cleanup;
  }
  if (result.cancelled) {
    out->infrastructure_failure = true;
    out->diagnostics = SEQ_STR_LIT("cancelled");
    goto cleanup;
  }
  if (result.timed_out) {
    seq_strbuf_clear(&diagnostics);
    SEQ_TRY_GOTO(
        seq_strbuf_appendf(&diagnostics,
                           "the compiler did not finish within %llu seconds "
                           "(setting build.compile_timeout_seconds)",
                           (unsigned long long)driver->timeout_seconds),
        status, cleanup);
    out->infrastructure_failure = true;
    out->diagnostics = seq_strbuf_str(&diagnostics);
    goto cleanup;
  }
  if (result.output_limit_exceeded || result.signal != 0) {
    out->infrastructure_failure = true;
    if (result.signal != 0) {
      SEQ_TRY_GOTO(
          seq_strbuf_appendf(&diagnostics,
                             "\nthe compiler was terminated by signal %d",
                             result.signal),
          status, cleanup);
    } else {
      SEQ_TRY_GOTO(seq_strbuf_append_cstr(
                       &diagnostics, "\nthe compiler produced too much output"),
                   status, cleanup);
    }
    out->diagnostics = seq_strbuf_str(&diagnostics);
    goto cleanup;
  }
  out->diagnostics = seq_strbuf_str(&diagnostics);
  out->ok = result.exit_code == 0;

cleanup:
  seq_dir_close(&work);
  return status;
}

/* --- The invocations ----------------------------------------------------------- */

SeqStatus seq_compiler_emit_assembly(SeqArena *arena,
                                     const SeqCompilerDriver *driver,
                                     SeqStr work_dir, SeqStr source,
                                     SeqStr assembly, SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 12u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-std=c17"));
  SEQ_TRY(push_lit(&argv, "-O3"));
  SEQ_TRY(push_safety_flags(&argv));
  SEQ_TRY(push_hardening_flags(&argv));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_prefixed(arena, &argv, "-I", driver->install->include_dir));
  SEQ_TRY(push_lit(&argv, "-S"));
  SEQ_TRY(push_arg(&argv, source));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_arg(&argv, assembly));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

SeqStatus seq_compiler_link_program(SeqArena *arena,
                                    const SeqCompilerDriver *driver,
                                    SeqStr work_dir, SeqStr assembly,
                                    SeqStr binary, SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  /* Link arguments come only from the compiler-owned allowlist: the C library,
   * libm, and the seqc runtime. A model cannot add a -l of its own, because it
   * never contributes an argument. */
  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 10u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_arg(&argv, assembly));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_arg(&argv, binary));
  SEQ_TRY(push_lit(&argv, "-static"));
  SEQ_TRY(push_prefixed(arena, &argv, "-L", driver->install->lib_dir));
  SEQ_TRY(push_lit(&argv, "-lseqrt"));
  SEQ_TRY(push_lit(&argv, "-lm"));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

SeqStatus seq_compiler_compile_test_object(SeqArena *arena,
                                           const SeqCompilerDriver *driver,
                                           SeqStr work_dir, SeqStr source,
                                           SeqStr object,
                                           SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 10u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-std=c17"));
  SEQ_TRY(push_lit(&argv, "-O3"));
  SEQ_TRY(push_lit(&argv, "-DSEQ_NO_MAIN"));
  SEQ_TRY(push_safety_flags(&argv));
  SEQ_TRY(push_hardening_flags(&argv));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_prefixed(arena, &argv, "-I", driver->install->include_dir));
  SEQ_TRY(push_lit(&argv, "-c"));
  SEQ_TRY(push_arg(&argv, source));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_arg(&argv, object));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

SeqStatus seq_compiler_link_test(SeqArena *arena,
                                 const SeqCompilerDriver *driver,
                                 SeqStr work_dir, SeqStr test_source,
                                 SeqStr object, SeqStr binary,
                                 SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 12u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-std=c17"));
  /* -O1, not -O3: a test binary is compiled on every build and run once. */
  SEQ_TRY(push_lit(&argv, "-O1"));
  /* A generated test is held to the same rules as the program it tests. */
  SEQ_TRY(push_safety_flags(&argv));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_prefixed(arena, &argv, "-I", driver->install->include_dir));
  SEQ_TRY(push_arg(&argv, test_source));
  SEQ_TRY(push_arg(&argv, object));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_arg(&argv, binary));
  SEQ_TRY(push_lit(&argv, "-static"));
  SEQ_TRY(push_prefixed(arena, &argv, "-L", driver->install->lib_dir));
  SEQ_TRY(push_lit(&argv, "-lseqrt"));
  SEQ_TRY(push_lit(&argv, "-lm"));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

/* The acceptance build. The whole point is to detect what the optimized build
 * hides, so this one is -O1 with frame pointers and no static linking: ASan
 * does not link statically on glibc, and -O3 can fold away the access the
 * sanitizer exists to catch. */
SeqStatus seq_compiler_build_sanitized(SeqArena *arena,
                                       const SeqCompilerDriver *driver,
                                       SeqStr work_dir, SeqStr source,
                                       SeqStr binary, SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 16u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-std=c17"));
  SEQ_TRY(push_lit(&argv, "-O1"));
  SEQ_TRY(push_lit(&argv, "-g"));
  SEQ_TRY(push_lit(&argv, "-fno-omit-frame-pointer"));
  SEQ_TRY(push_safety_flags(&argv));
  SEQ_TRY(push_lit(&argv, "-fsanitize=address,undefined"));
  /* No recovery: the first finding ends the run with a nonzero status, so the
   * supervisor does not have to decide which of several reports mattered. */
  SEQ_TRY(push_lit(&argv, "-fno-sanitize-recover=all"));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_prefixed(arena, &argv, "-I", driver->install->include_dir));
  SEQ_TRY(push_arg(&argv, source));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_arg(&argv, binary));
  SEQ_TRY(push_prefixed(arena, &argv, "-L", driver->install->lib_dir));
  SEQ_TRY(push_lit(&argv, "-lseqrt"));
  SEQ_TRY(push_lit(&argv, "-lm"));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

/* --- Prerequisite probes --------------------------------------------------------- */

static SeqStatus write_probe(SeqArena *arena, SeqStr work_dir,
                             const char *name, const char *text,
                             SeqCompileResult *out, bool *out_written) {
  *out_written = false;
  const char *work_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, work_dir, &work_text));
  SeqDir work;
  SEQ_TRY(seq_dir_open_root(work_text, &work));
  const SeqStatus status = seq_io_write_file_atomic(
      arena, work, seq_str_from_cstr(name), seq_str_from_cstr(text), 0600u);
  seq_dir_close(&work);
  if (status != kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot write %" SEQ_STR_FMT "/%s",
                               SEQ_STR_ARG(work_dir), name));
    *out = (SeqCompileResult){0};
    out->infrastructure_failure = true;
    out->diagnostics = seq_strbuf_str(&buf);
    out->command = SEQ_STR_EMPTY;
    return kSeqOk;
  }
  *out_written = true;
  return kSeqOk;
}

SeqStatus seq_compiler_probe_static_link(SeqArena *arena,
                                         const SeqCompilerDriver *driver,
                                         SeqStr work_dir,
                                         SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  bool written = false;
  SEQ_TRY(write_probe(arena, work_dir, "probe.c",
                      "int main(void) { return 0; }\n", out, &written));
  if (!written) {
    return kSeqOk;
  }

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 6u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_lit(&argv, "probe.c"));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_lit(&argv, "probe.bin"));
  SEQ_TRY(push_lit(&argv, "-static"));
  return run_compiler(arena, driver, work_dir, &argv, out);
}

SeqStatus seq_compiler_probe_sanitizers(SeqArena *arena,
                                        const SeqCompilerDriver *driver,
                                        SeqStr work_dir,
                                        SeqCompileResult *out) {
  SEQ_REQUIRE(driver != nullptr);
  SEQ_REQUIRE(out != nullptr);

  bool written = false;
  SEQ_TRY(write_probe(arena, work_dir, "probe_asan.c",
                      "int main(void) { return 0; }\n", out, &written));
  if (!written) {
    return kSeqOk;
  }

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 10u));
  SEQ_TRY(push_arg(&argv, driver->toolchain->cc));
  SEQ_TRY(push_lit(&argv, "-fdiagnostics-color=never"));
  SEQ_TRY(push_lit(&argv, "-fsanitize=address,undefined"));
  SEQ_TRY(push_lit(&argv, "-fno-sanitize-recover=all"));
  SEQ_TRY(push_lit(&argv, "probe_asan.c"));
  SEQ_TRY(push_lit(&argv, "-o"));
  SEQ_TRY(push_lit(&argv, "probe_asan.bin"));
  return run_compiler(arena, driver, work_dir, &argv, out);
}
