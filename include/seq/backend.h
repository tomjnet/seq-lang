/* The generated-language backend interface.
 *
 * A backend consumes the validated workflow and the model-written parts and
 * produces composed source plus findings. Parsing and validation never depend
 * on one; that separation is what lets the front end be tested without a
 * backend and a backend without a model.
 *
 * Ported from include/seq/backend.hpp in M8. As with the model adapter, the
 * abstract class becomes a `static const` vtable over an opaque `self`. There
 * is no `destroy`: a backend owns nothing outside the arena it was created
 * from, so there is nothing to release.
 */
#ifndef SEQ_BACKEND_H_
#define SEQ_BACKEND_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/vec.h"
#include "seq/ast.h"
#include "support/util.h"

/* One hygiene-rule violation in model-written source.
 *
 * These checks keep generated code inside the runtime contract. They are a
 * *contract* check, not a security boundary, and must not be described as one:
 * a scanner over text can be evaded, and the thing that actually stops a
 * generated program from reading /etc/passwd is the kernel. docs/security.md.
 */
typedef struct SeqPolicyViolation {
  /* 1-based line within the model-written text, or 0 when the violation is
   * about the text as a whole. */
  size_t line;
  SeqStr message;
} SeqPolicyViolation;

SEQ_VEC_DECLARE(SeqPolicyViolationVec, SeqPolicyViolation);

typedef struct SeqBackend SeqBackend;

/* No SEQ_NODISCARD on the members: the attribute is not valid on a
 * function-pointer declaration. The wrappers below carry it. */
typedef struct SeqBackendVtable {
  /* Name shown to the user, such as "C". */
  SeqStr (*name)(SEQ_BORROWED const void *self);

  /* The rules and runtime API the model must follow when writing step
   * functions. Part of the synthesis prompt. */
  SeqStatus (*step_contract)(SEQ_BORROWED const void *self,
                             SEQ_MUT SeqArena *arena,
                             SEQ_BORROWED const SeqWorkflow *workflow,
                             SeqStr *out);
  /* The rules for writing tests of the step functions. */
  SeqStatus (*test_contract)(SEQ_BORROWED const void *self,
                             SEQ_MUT SeqArena *arena,
                             SEQ_BORROWED const SeqWorkflow *workflow,
                             SeqStr *out);

  /* Dependency names a synthesis plan may list. A sorted static table, so the
   * plan validator can binary-search it and a test can assert it is ordered. */
  SEQ_BORROWED const SeqStr *(*allowed_dependencies)(
      SEQ_BORROWED const void *self, size_t *out_count);

  /* Wraps model-written step functions in the compiler-owned prelude and
   * main(). */
  SeqStatus (*compose_unit)(SEQ_BORROWED const void *self,
                            SEQ_MUT SeqArena *arena,
                            SEQ_BORROWED const SeqWorkflow *workflow,
                            SeqStr step_functions, SeqStr *out);
  SeqStatus (*check_step_functions)(SEQ_BORROWED const void *self,
                                    SEQ_MUT SeqArena *arena,
                                    SEQ_BORROWED const SeqWorkflow *workflow,
                                    SeqStr step_functions,
                                    SEQ_MUT SeqPolicyViolationVec *out);

  /* Wraps model-written test cases in the compiler-owned test prelude. */
  SeqStatus (*compose_test)(SEQ_BORROWED const void *self,
                            SEQ_MUT SeqArena *arena,
                            SEQ_BORROWED const SeqWorkflow *workflow,
                            SeqStr test_cases, SeqStr *out);
  SeqStatus (*check_test_cases)(SEQ_BORROWED const void *self,
                                SEQ_MUT SeqArena *arena, SeqStr test_cases,
                                SEQ_MUT SeqPolicyViolationVec *out);
} SeqBackendVtable;

struct SeqBackend {
  const SeqBackendVtable *vtable;
  void *self;
};

static inline SeqStr seq_backend_name(SEQ_BORROWED const SeqBackend *b) {
  return b->vtable->name(b->self);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_step_contract(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqStr *out) {
  return b->vtable->step_contract(b->self, arena, workflow, out);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_test_contract(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqStr *out) {
  return b->vtable->test_contract(b->self, arena, workflow, out);
}

SEQ_BORROWED static inline const SeqStr *seq_backend_allowed_dependencies(
    SEQ_BORROWED const SeqBackend *b, size_t *out_count) {
  return b->vtable->allowed_dependencies(b->self, out_count);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_compose_unit(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqStr step_functions,
    SeqStr *out) {
  return b->vtable->compose_unit(b->self, arena, workflow, step_functions, out);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_check_step_functions(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqStr step_functions,
    SEQ_MUT SeqPolicyViolationVec *out) {
  return b->vtable->check_step_functions(b->self, arena, workflow,
                                         step_functions, out);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_compose_test(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqStr test_cases, SeqStr *out) {
  return b->vtable->compose_test(b->self, arena, workflow, test_cases, out);
}

SEQ_NODISCARD static inline SeqStatus seq_backend_check_test_cases(
    SEQ_BORROWED const SeqBackend *b, SEQ_MUT SeqArena *arena,
    SeqStr test_cases, SEQ_MUT SeqPolicyViolationVec *out) {
  return b->vtable->check_test_cases(b->self, arena, test_cases, out);
}

/* Creates the backend for a validated workflow. `runtime_header` is the text of
 * the installed seq_runtime.h, which is the single source of the runtime API
 * shown to the model: the prompt cannot drift from the header it describes,
 * because it *is* the header. */
SEQ_NODISCARD SeqStatus seq_backend_create(SEQ_MUT SeqArena *arena,
                                           SeqBackendKind kind,
                                           SeqStr runtime_header,
                                           SeqBackend *out);

/* Formats violations for the console and for repair prompts. The offending
 * line of `source` is quoted under each finding, which is most of what makes a
 * repair request actionable. */
SEQ_NODISCARD SeqStatus seq_backend_describe_violations(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqPolicyViolationVec *violations,
    SeqStr source, SeqStr *out);

#endif /* SEQ_BACKEND_H_ */
