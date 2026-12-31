/* The parts of the old support/util.hpp that are not already in src/core/.
 *
 * Most of that header moved into the substrate during M2, which is why this
 * one is short. For the record, so nobody re-implements them here:
 *
 *   Utf8SequenceLength, IsValidUtf8, Utf8Length  -> core/str.h
 *   TrimWhitespace, StartsWith, EndsWith         -> core/slice.h
 *   ToLower                                      -> core/str.h
 *   SplitLines                                   -> core/slice.h, split on "\n"
 *   FormatBytes                                  -> core/str.h
 *   ReadFile, WriteFile                          -> core/io.h
 *   IsSafeRelativePath                           -> core/path.h
 *
 * What is left is the handful that needs the clock, the process, or a lexical
 * path operation.
 */
#ifndef SEQ_SUPPORT_UTIL_H_
#define SEQ_SUPPORT_UTIL_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/vec.h"

SEQ_VEC_DECLARE(SeqStrVec, SeqStr);

/* Joins with `separator` between elements. An empty vector yields an empty
 * string. */
SEQ_NODISCARD SeqStatus seq_str_join(SEQ_MUT SeqArena *arena,
                                     SEQ_BORROWED const SeqStrVec *parts,
                                     SeqStr separator, SeqStr *out);

/* ASCII only, like its counterpart seq_str_ascii_lower in core/str.h. A
 * locale-dependent toupper would make behaviour depend on the environment,
 * which the run contract forbids (LC_ALL=C). */
SEQ_NODISCARD SeqStatus seq_str_ascii_upper(SEQ_MUT SeqArena *arena, SeqStr s,
                                            SeqStr *out);

/* Splits on '\n'. A trailing newline does not produce a final empty line, so
 * a file ending in a newline has the line count a reader would expect. */
SEQ_NODISCARD SeqStatus seq_str_split_lines(SEQ_MUT SeqArena *arena, SeqStr s,
                                            SEQ_MUT SeqStrVec *out);

/* Path of the running executable, used to locate the runtime and templates
 * relative to the binary. Empty on failure, which callers treat as "fall back
 * to SEQC_HOME". */
SEQ_NODISCARD SeqStatus seq_executable_path(SEQ_MUT SeqArena *arena,
                                            SeqStr *out);

/* UTC timestamp such as 2026-09-30T18:04:05Z, for manifests and run ids.
 * Always UTC and always this format: run identifiers have to sort by start
 * time, and a local-time or locale-formatted stamp would break that. */
size_t seq_timestamp_utc(char *out, size_t out_size);

/* `path` expressed relative to `base`, with forward slashes, for display and
 * manifests.
 *
 * Purely lexical, deliberately. Resolving the path would follow symbolic links
 * and report the target rather than the name that is actually in the
 * directory, which is both wrong for a manifest and a way for a link to
 * misreport where a file came from. Returns `path` unchanged when it does not
 * start with `base`. */
SEQ_NODISCARD SeqStatus seq_path_relative_to(SEQ_MUT SeqArena *arena,
                                             SeqStr path, SeqStr base,
                                             SeqStr *out);

#endif /* SEQ_SUPPORT_UTIL_H_ */
