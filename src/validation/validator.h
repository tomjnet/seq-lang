/* Semantic checks over the parsed tree: cardinality, support, names, limits.
 *
 * Reports the E03xx codes in docs/language.md. Where the parser asks "does
 * this line say something", the validator asks "does the file mean something
 * seqc can act on", which is why duplicate declarations and unsupported
 * backends surface here rather than earlier.
 *
 * One behaviour is subtle and load-bearing. After a syntax error the tree is
 * incomplete, so the "missing model", "missing backend", "missing name" and
 * "no steps" findings would simply restate the syntax errors. Those four are
 * dropped in that case; everything else is still reported. See
 * seq_check_source_text.
 */
#ifndef SEQ_VALIDATION_VALIDATOR_H_
#define SEQ_VALIDATION_VALIDATOR_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "seq/ast.h"
#include "support/diagnostics.h"

/* True when `name` is a usable project name. On failure `reason` is set to a
 * phrase that completes "invalid name: ...". */
bool seq_is_valid_project_name(SeqStr name, SeqStr *reason);

/* Splits a Hugging Face repository URL into owner, repo and optional revision.
 * Returns false for anything else, including a URL with extra path segments,
 * which is what keeps a model declaration from pointing at an arbitrary
 * location. */
SEQ_NODISCARD bool seq_parse_model_url(SEQ_MUT SeqArena *arena, SeqStr url,
                                       SEQ_MUT SeqModelRef *out);

/* Validates `program` into `workflow`. `out_valid` is true when nothing was
 * reported. The SeqStatus covers only allocation failure, not validation
 * outcome; a workflow that fails validation is a normal result, not an error
 * of this function. */
SEQ_NODISCARD SeqStatus seq_validate(SEQ_MUT SeqArena *arena,
                                     SEQ_BORROWED const SeqProgram *program,
                                     SEQ_MUT SeqDiagnostics *d,
                                     SEQ_MUT SeqWorkflow *workflow,
                                     bool *out_valid);

/* Normalize, lex, parse and validate in one call. */
SEQ_NODISCARD SeqStatus seq_check_source_text(SEQ_MUT SeqArena *arena,
                                              SeqStr raw, SeqStr display_path,
                                              SEQ_MUT SeqSourceText *source,
                                              SEQ_MUT SeqDiagnostics *d,
                                              SEQ_MUT SeqWorkflow *workflow,
                                              bool *out_valid);

/* The same, reading the file first. A read failure is reported as E0110. The
 * read cap is deliberately generous so that an oversized source is reported as
 * E0109 by normalization rather than as a read failure, which would be a
 * confusing message for the same mistake. */
SEQ_NODISCARD SeqStatus seq_check_source_file(SEQ_MUT SeqArena *arena,
                                              SeqDir dir, SeqStr relative,
                                              SEQ_MUT SeqSourceText *source,
                                              SEQ_MUT SeqDiagnostics *d,
                                              SEQ_MUT SeqWorkflow *workflow,
                                              bool *out_valid);

#endif /* SEQ_VALIDATION_VALIDATOR_H_ */
