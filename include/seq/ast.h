/* The syntax tree, as written, and the validated workflow.
 *
 * Two stages on purpose. The parser records what the file says without judging
 * it, so that the validator can report every problem with a precise location
 * instead of stopping at the first one. Cardinality, support, names and limits
 * are the validator's job; see src/validation/.
 */
#ifndef SEQ_AST_H_
#define SEQ_AST_H_

#include "core/compat.h"
#include "core/slice.h"
#include "core/vec.h"
#include "support/diagnostics.h"

/* Language limits, from docs/language.md. Exceeding one is a validation error,
 * never a silent truncation: a workflow that was quietly cut short would
 * generate a program that does less than the file asks for. */
#define SEQ_MAX_SOURCE_BYTES (1024u * 1024u)
#define SEQ_MAX_NAME_LENGTH 64u
#define SEQ_MAX_PROMPT_BYTES 4096u
#define SEQ_MAX_STEPS 64u
#define SEQ_MAX_ASKS_PER_STEP 16u

/* The model URL `seqc new` writes and the reference model for the project. */
#define SEQ_REFERENCE_MODEL_URL \
  "https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B-Instruct"

/* --- Syntax tree, as written --------------------------------------------- */

typedef enum SeqArgumentKind {
  kSeqArgumentString = 0,
  kSeqArgumentOther,
} SeqArgumentKind;

typedef struct SeqArgument {
  SeqArgumentKind kind;
  /* Decoded value for a string; the source spelling otherwise. */
  SeqStr value;
  SeqSourceLocation location;
} SeqArgument;

SEQ_VEC_DECLARE(SeqArgumentVec, SeqArgument);

typedef struct SeqModelDecl {
  SeqSourceLocation location;
  SeqArgumentVec arguments;
} SeqModelDecl;

typedef struct SeqBackendDecl {
  SeqSourceLocation location;
  SeqStr selector;
  SeqSourceLocation selector_location;
  SeqArgumentVec arguments;
} SeqBackendDecl;

typedef struct SeqNameDecl {
  SeqSourceLocation location;
  SeqStr value;
  SeqSourceLocation value_location;
} SeqNameDecl;

typedef struct SeqAskStmt {
  SeqSourceLocation location;
  SeqStr prompt;
  SeqSourceLocation prompt_location;
} SeqAskStmt;

SEQ_VEC_DECLARE(SeqAskVec, SeqAskStmt);

typedef struct SeqStepDecl {
  SeqSourceLocation location;
  SeqStr name;
  SeqSourceLocation name_location;
  SeqAskVec asks;
} SeqStepDecl;

SEQ_VEC_DECLARE(SeqStepVec, SeqStepDecl);
SEQ_VEC_DECLARE(SeqModelDeclVec, SeqModelDecl);
SEQ_VEC_DECLARE(SeqBackendDeclVec, SeqBackendDecl);
SEQ_VEC_DECLARE(SeqNameDeclVec, SeqNameDecl);

/* Every declaration the file contains, including duplicates. The validator
 * reports the duplicates; the parser does not suppress them, so that each one
 * gets its own diagnostic with its own location. */
typedef struct SeqProgram {
  SeqModelDeclVec models;
  SeqBackendDeclVec backends;
  SeqNameDeclVec names;
  SeqStepVec steps;
} SeqProgram;

/* --- Validated workflow ---------------------------------------------------- */

typedef enum SeqBackendKind {
  kSeqBackendC = 0,
} SeqBackendKind;

typedef struct SeqModelRef {
  SeqSourceLocation location;
  /* The declared repository URL, exactly as written. */
  SeqStr url;
  SeqStr owner;
  SeqStr repo;
  /* Revision pinned in source with /tree/<revision>, or empty. */
  SeqStr revision;
  /* Reserved inference-server argument. Always empty in v0.1. */
  SeqStr server;
} SeqModelRef;

typedef struct SeqWorkflow {
  SeqModelRef model;
  SeqBackendKind backend;
  SeqStr name;
  /* Steps in source order; each holds its requests in source order. */
  SeqStepVec steps;
} SeqWorkflow;

#endif /* SEQ_AST_H_ */
