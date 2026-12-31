/* The model layer: what identifies a model, how it is pinned, and how it is
 * asked for a completion.
 *
 * Nothing above this header knows which inference runtime is in use. That
 * matters for more than tidiness: the test suite runs the whole pipeline
 * against a scripted adapter, so ordinary CI needs neither a model nor a
 * network, and a sampling change cannot make a test flaky.
 *
 * Ported from include/seq/model.hpp in M7. The one structural change is the
 * adapter: a C++ abstract class with five virtual functions becomes a vtable
 * of function pointers over an opaque `self`. The shape is deliberate rather
 * than a transliteration -
 *
 *   - the vtable is `static const` per adapter, so there is one copy in rodata
 *     and no per-instance pointer table to corrupt;
 *   - `self` is `void *` at this boundary and is cast back exactly once, in
 *     the adapter's own file;
 *   - `destroy` is in the vtable because the llama-server adapter owns a
 *     running process. An adapter is a linear resource in the sense
 *     docs/memory-model.md describes: destroyed exactly once, by the code that
 *     created it.
 *
 * A model response is untrusted input. Everything that reads one does so with
 * an explicit byte cap and a schema check; see docs/architecture.md.
 */
#ifndef SEQ_MODEL_H_
#define SEQ_MODEL_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"
#include "seq/ast.h"
#include "support/config.h"
#include "support/json.h"

/* --- Generation settings ---------------------------------------------------
 *
 * Sampling and budget settings for one build. Recorded in the build manifest
 * and part of the build cache key, so that changing a limit does not silently
 * reuse a build made under the old one. */
typedef struct SeqGenerationSettings {
  /* Zero, always, in v0.1: a build has to be reproducible, and a nonzero
   * temperature makes the cache key a lie. */
  double temperature;
  int64_t seed;
  int max_output_tokens;
  int context_tokens;
  int timeout_seconds;
  size_t max_response_bytes;
} SeqGenerationSettings;

void seq_generation_settings_from_config(SEQ_MUT SeqGenerationSettings *out,
                                         SEQ_BORROWED const SeqConfig *config);

SEQ_NODISCARD SeqStatus seq_generation_settings_to_json(
    SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqGenerationSettings *settings, SeqJson **out);

/* --- Requests and results ---------------------------------------------------- */

typedef struct SeqInferenceRequest {
  /* "plan", "generate", "repair", "test", or "test-repair". */
  SeqStr kind;
  SeqStr system;
  SeqStr user;
  /* JSON schema the response is constrained to. Not const, because an adapter
   * nests it inside the request body it builds and seq_json_set takes what it
   * is given. The planner builds a fresh schema per request, so nothing
   * reuses one afterwards. */
  SEQ_OWNED SeqJson *schema;
} SeqInferenceRequest;

typedef struct SeqInferenceResult {
  bool ok;
  /* The response text; a JSON document when ok. Never trusted: the caller
   * parses it with a byte cap and validates it against the schema, because a
   * server can answer with anything regardless of what it was asked. */
  SeqStr content;
  SeqStr error;
  double seconds;
} SeqInferenceResult;

/* --- The adapter ------------------------------------------------------------- */

typedef struct SeqModelAdapter SeqModelAdapter;

/* The members carry no SEQ_NODISCARD: the attribute is not valid on a
 * function-pointer declaration. The inline wrappers below do carry it, and
 * nothing outside an adapter's own file calls through the vtable directly. */
typedef struct SeqModelAdapterVtable {
  /* Short adapter name for messages, such as "llama-server". */
  SeqStr (*name)(SEQ_BORROWED const void *self);

  /* What identifies the model this adapter will run. Computable without
   * starting anything, so the build cache can be checked first. */
  SeqStatus (*identity)(SEQ_MUT void *self, SEQ_MUT SeqArena *arena,
                        SeqJson **out);

  /* Makes the model ready for inference: verifies weights, starts or contacts
   * the runtime. Called once, only when synthesis is needed. */
  SeqStatus (*start)(SEQ_MUT void *self, SEQ_MUT SeqArena *arena,
                     SeqStr *error);

  /* Counts prompt tokens so the context budget can be enforced before any
   * inference, rather than discovering it was exceeded from a truncated
   * answer. */
  SeqStatus (*count_tokens)(SEQ_MUT void *self, SEQ_MUT SeqArena *arena,
                            SeqStr text, int *out_tokens, SeqStr *error);

  SeqStatus (*complete)(SEQ_MUT void *self, SEQ_MUT SeqArena *arena,
                        SEQ_BORROWED const SeqInferenceRequest *request,
                        SEQ_BORROWED const SeqGenerationSettings *settings,
                        SeqInferenceResult *out);

  /* Releases whatever the adapter holds outside the arena, which for
   * llama-server is a running process. Must tolerate being called on an
   * adapter whose `start` failed or was never called. */
  void (*destroy)(SEQ_MUT void *self);
} SeqModelAdapterVtable;

struct SeqModelAdapter {
  const SeqModelAdapterVtable *vtable;
  SEQ_OWNED void *self;
};

static inline SeqStr seq_model_name(SEQ_BORROWED const SeqModelAdapter *a) {
  return a->vtable->name(a->self);
}

SEQ_NODISCARD static inline SeqStatus seq_model_identity(
    SEQ_MUT SeqModelAdapter *a, SEQ_MUT SeqArena *arena, SeqJson **out) {
  return a->vtable->identity(a->self, arena, out);
}

SEQ_NODISCARD static inline SeqStatus seq_model_start(
    SEQ_MUT SeqModelAdapter *a, SEQ_MUT SeqArena *arena, SeqStr *error) {
  return a->vtable->start(a->self, arena, error);
}

SEQ_NODISCARD static inline SeqStatus seq_model_count_tokens(
    SEQ_MUT SeqModelAdapter *a, SEQ_MUT SeqArena *arena, SeqStr text,
    int *out_tokens, SeqStr *error) {
  return a->vtable->count_tokens(a->self, arena, text, out_tokens, error);
}

SEQ_NODISCARD static inline SeqStatus seq_model_complete(
    SEQ_MUT SeqModelAdapter *a, SEQ_MUT SeqArena *arena,
    SEQ_BORROWED const SeqInferenceRequest *request,
    SEQ_BORROWED const SeqGenerationSettings *settings,
    SeqInferenceResult *out) {
  return a->vtable->complete(a->self, arena, request, settings, out);
}

/* Call exactly once per created adapter. Poisons the handle, so a second call
 * is caught by SEQ_ASSERT in a debug build rather than stopping a process that
 * something else has since started. */
void seq_model_adapter_destroy(SEQ_MUT SeqModelAdapter *adapter);

/* --- The lock ------------------------------------------------------------------
 *
 * Model identity pinned for a project in seq.lock. `sha256` is the whole point
 * of the file: the weights are verified against it before every run, so a
 * cache directory that has been tampered with fails closed rather than being
 * served to the inference runtime. Software Supply Chain. */
typedef struct SeqModelLock {
  SeqStr declared_url;
  SeqStr declared_revision;
  SeqStr repo;
  SeqStr revision;
  SeqStr file;
  SeqStr quantization;
  SeqStr sha256;
  int grammar_version;
  int prompt_version;
} SeqModelLock;

SEQ_NODISCARD SeqStatus seq_model_lock_to_json(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqModelLock *lock,
    SeqJson **out);

/* Reads a lock out of parsed JSON, rejecting anything incomplete or malformed
 * rather than filling in a default. A lock with a missing hash would otherwise
 * mean "run whatever is in the cache". */
SEQ_NODISCARD SeqStatus seq_model_lock_from_json(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqJson *json,
    SeqModelLock *out, SeqStr *error);

/* `relative` is resolved under `dir`, which is the project root. */
SEQ_NODISCARD SeqStatus seq_model_lock_read(SEQ_MUT SeqArena *arena, SeqDir dir,
                                            SeqStr relative, SeqModelLock *out,
                                            SeqStr *error);

SEQ_NODISCARD SeqStatus seq_model_lock_write(
    SEQ_MUT SeqArena *arena, SeqDir dir, SeqStr relative,
    SEQ_BORROWED const SeqModelLock *lock, SeqStr *error);

/* Where the weights named by a lock are cached:
 * <cache>/models/<sha256>/<file>. Keyed by hash rather than by repository and
 * revision, so two locks that name the same bytes share one download and a
 * mismatched file can never occupy the slot of a correct one. */
SEQ_NODISCARD SeqStatus seq_model_weights_path(SEQ_MUT SeqArena *arena,
                                               SEQ_BORROWED const SeqModelLock *lock,
                                               SeqStr *out);

/* Looks up the runtime artifact for a declared model: first the user mapping
 * in the configuration, then the built-in table. seqc never guesses a
 * substitute; an unknown model is an error, because silently running different
 * weights would make the build irreproducible and the cache key wrong. */
SEQ_NODISCARD SeqStatus seq_model_resolve_artifact(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqModelRef *model,
    SEQ_BORROWED const SeqConfig *config, SeqModelLock *out, SeqStr *error);

/* --- Creating an adapter ----------------------------------------------------- */

/* Creates the adapter selected by `model.adapter`. `root` is the project
 * directory, `lock_relative` the path of seq.lock under it, and `log_dir` an
 * absolute directory that receives the inference server log.
 *
 * The adapter is allocated from `arena` and holds borrowed references into it,
 * so it must not outlive the arena. */
SEQ_NODISCARD SeqStatus seq_model_adapter_create(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqConfig *config,
    SEQ_BORROWED const SeqWorkflow *workflow, SeqDir root, SeqStr lock_relative,
    SeqStr log_dir, SeqModelAdapter *out, SeqStr *error);

/* --- model pull ----------------------------------------------------------------
 *
 * Implements `seqc model pull`. The only place seqc downloads anything; a
 * compile never downloads implicitly. Returns a process exit status from
 * seq/exit_codes.h, and appends its transcript to `out` and `err`. */
SEQ_NODISCARD int seq_model_pull(SEQ_MUT SeqArena *arena,
                                 SEQ_BORROWED const SeqModelRef *model,
                                 SEQ_BORROWED const SeqConfig *config,
                                 SeqDir root, SeqStr lock_relative, bool update,
                                 SEQ_MUT SeqStrBuf *out, SEQ_MUT SeqStrBuf *err);

#endif /* SEQ_MODEL_H_ */
