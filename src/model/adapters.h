/* The two adapter constructors, kept out of seq/model.h so that nothing above
 * the model layer can name a concrete adapter. */
#ifndef SEQ_MODEL_ADAPTERS_H_
#define SEQ_MODEL_ADAPTERS_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "seq/model.h"

/* Deterministic adapter that replays scripted responses. Used by the test
 * suite so that ordinary CI does not depend on a model or on sampling.
 *
 * `lock` may be nullptr, which is the case before `seqc model pull` has run;
 * the fake adapter works without one on purpose, so that the pipeline can be
 * tested from a bare project. */
SEQ_NODISCARD SeqStatus seq_fake_adapter_create(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqConfig *config,
    SEQ_BORROWED const SeqModelLock *lock, SeqModelAdapter *out,
    SeqStr *error);

/* Adapter for llama.cpp's `llama-server`, reached over loopback HTTP. By
 * default seqc starts the server itself with the locked weights. */
SEQ_NODISCARD SeqStatus seq_llama_server_adapter_create(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqConfig *config,
    SEQ_BORROWED const SeqModelLock *lock, SeqStr log_dir,
    SeqModelAdapter *out, SeqStr *error);

#endif /* SEQ_MODEL_ADAPTERS_H_ */
