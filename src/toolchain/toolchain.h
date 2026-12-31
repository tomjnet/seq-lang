/* Finding the native compilers and running them in the build sandbox.
 *
 * Every compiler invocation is sandboxed. That is not defence against a hostile
 * compiler, which would be pointless - the compiler is the user's own GCC. It
 * is defence against the *input*: the source being compiled was written by a
 * language model, and an `#include "/etc/shadow"` or a `#include` of something
 * under the user's home directory must fail rather than succeed quietly. The
 * build policy grants the system toolchain, the seqc runtime, and the working
 * directory; nothing else, and no network.
 *
 * Ported from src/toolchain/toolchain.cpp in M6. The class becomes a value
 * holding its settings, since C has no member functions and an opaque handle
 * would add a create/destroy pair for something with no invariant to protect.
 * Google_C_Style_Guide 5.1.
 *
 * M10 removed the g++ and Google Test entry points and added the sanitizer
 * acceptance build: generated code is now compiled twice, once optimized for
 * publication and once instrumented for checking.
 */
#ifndef SEQ_TOOLCHAIN_TOOLCHAIN_H_
#define SEQ_TOOLCHAIN_TOOLCHAIN_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "project/project.h"
#include "support/config.h"
#include "support/json.h"
#include "support/process.h"

/* The native compiler used for generated code. */
typedef struct SeqToolchain {
  SeqStr cc;
  /* First line of `--version`, recorded in manifests and the cache key, so
   * that a compiler upgrade invalidates the cache. */
  SeqStr cc_version;
} SeqToolchain;

/* Finds the configured C compiler and reads its version. A missing compiler is
 * a prerequisite error, never a generated-code error: no amount of asking the
 * model again will install GCC. The C++ compiler went away with Google Test in
 * M10. */
SEQ_NODISCARD SeqStatus seq_toolchain_locate(SEQ_MUT SeqArena *arena,
                                             SEQ_BORROWED const SeqConfig *config,
                                             SeqToolchain *out, SeqStr *error);

SEQ_NODISCARD SeqStatus seq_toolchain_to_json(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqToolchain *toolchain,
    SeqJson **out);

typedef struct SeqCompileResult {
  /* The command ran and succeeded. */
  bool ok;
  /* The command could not run properly: it could not be started, was killed,
   * timed out, or the sandbox failed. Never a candidate for model repair,
   * because the model did nothing wrong. */
  bool infrastructure_failure;
  bool isolation_failure;
  /* Compiler output, stderr then stdout. */
  SeqStr diagnostics;
  /* The command line, for logs. */
  SeqStr command;
  double seconds;
} SeqCompileResult;

/* The compiler driver's settings. Built once per build and passed by pointer;
 * it owns nothing and borrows the toolchain and installation it was given. */
typedef struct SeqCompilerDriver {
  const SeqToolchain *toolchain;
  const SeqInstallation *install;
  uint64_t timeout_seconds;
  uint64_t memory_bytes;
  /* Whether the sanitizer acceptance build and run happen at all. Setting
   * build.sanitize_acceptance, default on. Turning it off is a deliberate
   * choice to accept a binary nothing has checked for memory errors. */
  bool sanitize_acceptance;
} SeqCompilerDriver;

void seq_compiler_driver_init(SEQ_MUT SeqCompilerDriver *driver,
                              SEQ_BORROWED const SeqToolchain *toolchain,
                              SEQ_BORROWED const SeqInstallation *install,
                              SEQ_BORROWED const SeqConfig *config);

/* The filesystem view every compiler invocation gets: read and execute the
 * system toolchain, read the seqc runtime, and write only in `work_dir`.
 *
 * Exposed because tests/security/ checks it directly. A policy that is only
 * reachable through the thing it protects cannot be tested for what it
 * forbids. */
SEQ_NODISCARD SeqStatus seq_build_sandbox_policy(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqSandboxPolicy *out);

/* File arguments are given relative to `work_dir`, which is both the working
 * directory and the only place the compiler may write, so diagnostics show
 * short names and no absolute path from the host leaks into model-visible
 * output. */

/* gcc -std=c17 -O3 -Wall -Wextra -Wpedantic -S <source> -o <assembly> */
SEQ_NODISCARD SeqStatus seq_compiler_emit_assembly(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqStr source, SeqStr assembly, SeqCompileResult *out);

/* gcc <assembly> -o <binary> -static -lseqrt -lm */
SEQ_NODISCARD SeqStatus seq_compiler_link_program(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqStr assembly, SeqStr binary, SeqCompileResult *out);

/* gcc -std=c17 -O3 -DSEQ_NO_MAIN -c <source> -o <object> */
SEQ_NODISCARD SeqStatus seq_compiler_compile_test_object(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqStr source, SeqStr object, SeqCompileResult *out);

/* gcc -std=c17 -O1 <test source> <object> -o <binary> -static -lseqrt -lm.
 * The test file is C as of runtime version 2; g++ and Google Test went away in
 * M10. -O1 rather than -O3 because a test binary is run once and compiled on
 * every build. */
SEQ_NODISCARD SeqStatus seq_compiler_link_test(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqStr test_source, SeqStr object, SeqStr binary,
    SeqCompileResult *out);

/* gcc -std=c17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all
 *     <source> -o <binary> -lseqrt -lm
 *
 * The acceptance build. Deliberately not static and not -O3: ASan does not
 * link statically on glibc, and an optimizing build can fold away the very
 * access the sanitizer is there to catch. The binary this produces is run once
 * and discarded; the binary that is published is the -O3 one. */
SEQ_NODISCARD SeqStatus seq_compiler_build_sanitized(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqStr source, SeqStr binary, SeqCompileResult *out);

/* Checks that a trivial static C program links, which is how a missing static
 * C library is reported as a prerequisite rather than as a generated-code
 * failure on every build. */
SEQ_NODISCARD SeqStatus seq_compiler_probe_static_link(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqCompileResult *out);

/* Checks that a program links against the address and undefined-behaviour
 * sanitizers, so a missing libasan is reported as a prerequisite rather than
 * as a generated-code failure on every build. */
SEQ_NODISCARD SeqStatus seq_compiler_probe_sanitizers(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqCompilerDriver *driver,
    SeqStr work_dir, SeqCompileResult *out);

#endif /* SEQ_TOOLCHAIN_TOOLCHAIN_H_ */
