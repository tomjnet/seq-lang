/* Prompts, response schemas, and plan validation.
 *
 * Everything a model is asked and everything it answers passes through here.
 * Two properties are worth stating because the rest of the file depends on
 * them:
 *
 *   - A response is untrusted. `seq_plan_parse` re-checks every field that the
 *     schema was supposed to constrain, because a server can ignore the
 *     constraint, and because the schema cannot express the cross-checks that
 *     matter: that step 3 is the workflow's step 3, that an output path stays
 *     inside output/, that a dependency is on the allowlist.
 *
 *   - Input excerpts in a prompt are delimited and labelled as data. Prompt
 *     injection from `input/` is assumed, not prevented: whatever the model is
 *     talked into writing still has to pass the backend's contract check and
 *     then runs in the sandbox. docs/security.md.
 *
 * Ported from src/planner/planner.hpp in M8.
 */
#ifndef SEQ_PLANNER_PLANNER_H_
#define SEQ_PLANNER_PLANNER_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "project/project.h"
#include "seq/ast.h"
#include "seq/backend.h"
#include "seq/model.h"
#include "support/json.h"
#include "support/util.h"

typedef struct SeqPlanStep {
  int index;
  SeqStr name;
  SeqStr summary;
  SeqStrVec reads;
  SeqStrVec writes;
} SeqPlanStep;

typedef struct SeqPlanOutput {
  /* Relative to output/. */
  SeqStr path;
  /* "text", "png", or "binary". */
  SeqStr kind;
  /* A result the user asked for, as opposed to an intermediate file. */
  bool final_artifact;
} SeqPlanOutput;

SEQ_VEC_DECLARE(SeqPlanStepVec, SeqPlanStep);
SEQ_VEC_DECLARE(SeqPlanOutputVec, SeqPlanOutput);

/* The structured whole-workflow plan (plan.json). */
typedef struct SeqPlan {
  SeqPlanStepVec steps;
  SeqPlanOutputVec outputs;
  SeqStrVec dependencies;
} SeqPlan;

SEQ_NODISCARD SeqStatus seq_plan_init(SEQ_MUT SeqPlan *plan,
                                      SEQ_MUT SeqArena *arena);

SEQ_NODISCARD SeqStatus seq_plan_to_json(SEQ_MUT SeqArena *arena,
                                         SEQ_BORROWED const SeqPlan *plan,
                                         SeqJson **out);

typedef enum SeqPlanError {
  kSeqPlanOk = 0,
  /* The response is not a plan: malformed JSON, wrong shape, or a step that is
   * missing, duplicated, or out of order. Repairable: the model is asked
   * again. */
  kSeqPlanInvalid,
  /* The plan asks for a library outside the allowlist. Not repairable, because
   * the library will not appear however many times the model is asked. */
  kSeqPlanUnsupportedDependency,
} SeqPlanError;

/* Parses and validates a planning response against the workflow.
 *
 * Returns a SeqStatus for failures of seqc itself (the arena) and reports
 * everything about the response through `*out_error_kind` and `*error`. The
 * two are separate because one is a bug here and the other is a normal outcome
 * that becomes a repair request. */
SEQ_NODISCARD SeqStatus seq_plan_parse(
    SEQ_MUT SeqArena *arena, SeqStr content,
    SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqStr *allowed_dependencies, size_t dependency_count,
    SEQ_MUT SeqPlan *out, SeqPlanError *out_error_kind, SeqStr *error);

/* Reads a plan back from a build manifest. Only shape is checked: the manifest
 * was written by seqc after the plan had already been validated, and the
 * artifacts it describes are hash-checked separately. */
SEQ_NODISCARD SeqStatus seq_plan_from_json(SEQ_MUT SeqArena *arena,
                                           SEQ_BORROWED const SeqJson *json,
                                           SEQ_MUT SeqPlan *out, bool *out_ok);

/* --- Requests ---------------------------------------------------------------
 *
 * Every request carries the entire ordered workflow and the approved input
 * context, so that later steps can rely on what earlier steps create. That
 * costs context budget and is the reason the budget is checked before any
 * inference. */

SEQ_NODISCARD SeqStatus seq_make_plan_request(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqInputManifest *inputs,
    SEQ_BORROWED const SeqBackend *backend, SeqInferenceRequest *out);

SEQ_NODISCARD SeqStatus seq_make_generate_request(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqInputManifest *inputs,
    SEQ_BORROWED const SeqPlan *plan, SEQ_BORROWED const SeqBackend *backend,
    SeqInferenceRequest *out);

SEQ_NODISCARD SeqStatus seq_make_repair_request(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqInputManifest *inputs,
    SEQ_BORROWED const SeqPlan *plan, SEQ_BORROWED const SeqBackend *backend,
    SeqStr previous_source, SeqStr problems, SeqInferenceRequest *out);

SEQ_NODISCARD SeqStatus seq_make_test_request(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqPlan *plan, SEQ_BORROWED const SeqBackend *backend,
    SeqStr step_functions, SeqInferenceRequest *out);

SEQ_NODISCARD SeqStatus seq_make_test_repair_request(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqWorkflow *workflow,
    SEQ_BORROWED const SeqPlan *plan, SEQ_BORROWED const SeqBackend *backend,
    SeqStr step_functions, SeqStr previous_tests, SeqStr problems,
    SeqInferenceRequest *out);

/* Response fields that carry source code. */
#define SEQ_STEP_FUNCTIONS_FIELD "step_functions"
#define SEQ_TEST_CASES_FIELD "test_cases"

/* Extracts the single string field of a generation response. Reports a
 * malformed response through `*out_ok` and `*error`; fails with a status only
 * when the arena does. An empty value is rejected, because an empty step
 * function body would compile and do nothing. */
SEQ_NODISCARD SeqStatus seq_extract_source_field(SEQ_MUT SeqArena *arena,
                                                 SeqStr content,
                                                 const char *field,
                                                 SeqStr *out_source,
                                                 bool *out_ok, SeqStr *error);

#endif /* SEQ_PLANNER_PLANNER_H_ */
