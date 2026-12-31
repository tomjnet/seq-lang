/* Running generated code, reading what it reported, and publishing what it
 * produced.
 *
 * This is where model-written code actually executes, so the shape of the
 * module follows from what must not be possible:
 *
 *   - A generated program runs only under the run policy. There is no
 *     unsandboxed path and no fallback when isolation cannot be applied; the
 *     run fails instead.
 *   - Nothing is published unless every declared output is present, nonempty,
 *     and the kind the plan said it was. A partial publish would leave the
 *     project in a state no rerun can reason about, so publishing is all or
 *     nothing.
 *   - A file in output/ that seqc did not create, or that somebody edited
 *     since, is never overwritten without --force. The record of what seqc
 *     published and its hash is what makes that decidable.
 *
 * Ported from src/execution/execution.hpp in M9.
 */
#ifndef SEQ_EXECUTION_EXECUTION_H_
#define SEQ_EXECUTION_EXECUTION_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "planner/planner.h"
#include "project/project.h"
#include "support/config.h"
#include "support/process.h"

/* One step as reported by the runtime driver on descriptor 3. */
typedef struct SeqStepRecord {
  int index;
  SeqStr name;
  /* "running" (no completion record arrived), "ok", or "failed". */
  SeqStr status;
  int code;
  SeqStr message;
} SeqStepRecord;

typedef struct SeqTestCaseResult {
  SeqStr name;
  bool passed;
} SeqTestCaseResult;

SEQ_VEC_DECLARE(SeqStepRecordVec, SeqStepRecord);
SEQ_VEC_DECLARE(SeqTestCaseResultVec, SeqTestCaseResult);

/* The filesystem view a generated program gets: read and execute the binary
 * itself, read input/, and read and write staging. Nothing else on the
 * machine, no network, and no process creation.
 *
 * Exposed separately from the run below because tests/security/ checks it
 * directly: a policy only reachable through the thing it protects cannot be
 * tested for what it forbids. */
SEQ_NODISCARD SeqStatus seq_run_sandbox_policy(SEQ_MUT SeqArena *arena,
                                               SeqStr binary, SeqStr staging,
                                               SeqStr input_dir,
                                               SeqSandboxPolicy *out);

/* Runs model-written code (the workflow executable or its test binary) under
 * that policy. The environment holds only LC_ALL=C and TZ=UTC, stdin is
 * /dev/null, and there are no arguments, so a generated program's behaviour
 * cannot depend on the user's shell. */
SEQ_NODISCARD SeqStatus seq_run_isolated(SEQ_MUT SeqArena *arena,
                                         SeqStr binary, SeqStr staging,
                                         SeqStr input_dir,
                                         SEQ_BORROWED const SeqConfig *config,
                                         bool live_stdout, bool live_stderr,
                                         SeqProcessResult *out);

/* Parses the step records the runtime wrote to descriptor 3. The report is
 * written by model-written code's runtime and is parsed defensively: an
 * unknown verb, a bad index, or a record for a step that never began is
 * ignored rather than trusted. */
SEQ_NODISCARD SeqStatus seq_parse_step_records(SEQ_MUT SeqArena *arena,
                                               SeqStr report,
                                               SEQ_MUT SeqStepRecordVec *out);

/* Reads per-test results from the console output of a generated test binary.
 *
 * The format is Google Test's, which this no longer links: runtime version 2
 * replaced it with seq_test.h, and that harness prints the same lines because
 * this parser reads them. Retiring a test framework should not also mean
 * rewriting the supervisor. See runtime.md. */
SEQ_NODISCARD SeqStatus seq_parse_test_output(
    SEQ_MUT SeqArena *arena, SeqStr output, SEQ_MUT SeqTestCaseResultVec *out);

/* One sentence on how a run ended abnormally, or an empty slice if the process
 * ran to completion, whatever its exit status. Each limit names the setting
 * that governs it, because "it was killed" without that is unactionable. */
SEQ_NODISCARD SeqStatus seq_describe_abnormal_end(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProcessResult *result,
    SEQ_BORROWED const SeqConfig *config, SeqStr *out);

typedef struct SeqPublishedFile {
  SeqStr path;
  uint64_t size;
  SeqStr sha256;
  SeqStr kind;
  bool final_artifact;
} SeqPublishedFile;

SEQ_VEC_DECLARE(SeqPublishedFileVec, SeqPublishedFile);

typedef struct SeqPublishOutcome {
  bool ok;
  /* True when the failure is a refused collision or another filesystem rule,
   * rather than a problem with what the program produced. The caller uses it
   * to pick the exit status, and the difference matters: one is the user's to
   * resolve and the other is the model's. */
  bool filesystem_failure;
  SeqStr error;
  SeqPublishedFileVec published;
  /* Files the program left in staging that the plan did not declare. They stay
   * in the run directory and are not published. */
  SeqStrVec undeclared;
} SeqPublishOutcome;

/* Validates the declared outputs in `staging` and moves them into output/.
 * Nothing is published unless every declared output is valid and every
 * collision is allowed by the rerun rule (or `force`). */
SEQ_NODISCARD SeqStatus seq_validate_and_publish(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqPlan *plan,
    SeqStr staging_relative, SEQ_BORROWED const SeqProjectPaths *paths,
    bool force, SEQ_BORROWED const SeqConfig *config,
    SeqPublishOutcome *out);

#endif /* SEQ_EXECUTION_EXECUTION_H_ */
