/* The build cache key and the accepted-build manifest.
 *
 * A cache hit skips inference, compilation, and the sanitizer acceptance run,
 * so the key has to cover everything that could change the result. It is a
 * SHA-256 over a canonical JSON document holding the normalized source, the
 * input manifest's identity, the locked model identity, the generation
 * settings, the prompt and grammar versions, the runtime, and the toolchain.
 * Anything left out of that document is something a user could change without
 * the cache noticing.
 *
 * Ported from src/cache/cache.cpp in M6, with one structural change. The C++
 * LoadAcceptedBuild also parsed the plan, which made the cache depend on the
 * planner's schema. Here it returns the plan's JSON and leaves the parse to
 * the caller, so this module knows only about hashes and file names.
 */
#ifndef SEQ_CACHE_CACHE_H_
#define SEQ_CACHE_CACHE_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "project/project.h"
#include "support/json.h"

/* SHA-256 over the single-line serialization of `components`, as 64 lowercase
 * hex digits. Single-line because object members keep insertion order, which
 * makes the serialization byte-for-byte stable from run to run; an indented
 * form would be equally stable but gratuitously larger. */
SEQ_NODISCARD SeqStatus seq_cache_key(SEQ_MUT SeqArena *arena,
                                      SEQ_BORROWED const SeqJson *components,
                                      SeqStr *out);

/* File names of the accepted build of workflow `name`. */
typedef struct SeqArtifactPaths {
  SeqStr source;      /* output/temp/<name>.c */
  SeqStr assembly;    /* output/temp/<name>.s */
  SeqStr binary;      /* output/temp/<name>.bin */
  SeqStr test_source; /* output/temp/test/<name>_test.c */
  SeqStr test_binary; /* output/temp/test/<name>_test.bin */
  /* The same five, relative to the project root, which is how they are
   * reached through the root descriptor and how they are reported. */
  SeqStr rel_source;
  SeqStr rel_assembly;
  SeqStr rel_binary;
  SeqStr rel_test_source;
  SeqStr rel_test_binary;
} SeqArtifactPaths;

SEQ_NODISCARD SeqStatus seq_artifact_paths_for(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    SeqStr name, SeqArtifactPaths *out);

/* Loads the accepted build if its key equals `cache_key` and its artifacts are
 * present and unchanged.
 *
 * Returns kSeqOk on a hit, with `*manifest` set and `*plan_json` pointing into
 * it. On a miss returns kSeqErrNotFound and `*reason` says why, in the wording
 * the CLI prints. Anything else is a failure to read at all.
 *
 * Every artifact is re-hashed rather than trusted: a stale or edited
 * executable is never run, which matters because the thing being cached is a
 * binary compiled from model-written code. */
SEQ_NODISCARD SeqStatus seq_cache_load_accepted(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    SeqStr name, SeqStr cache_key, SeqJson **manifest,
    const SeqJson **plan_json, SeqStr *reason);

#endif /* SEQ_CACHE_CACHE_H_ */
