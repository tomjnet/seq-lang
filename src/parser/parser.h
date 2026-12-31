/* Builds the syntax tree from lexed lines.
 *
 * The parser records what the file says and does not judge it: duplicate
 * declarations, an unsupported backend and an out-of-range limit all pass
 * through to the validator. That split is what lets one run report every
 * problem rather than stopping at the first.
 *
 * It reports the E02xx codes in docs/language.md. Recovery is per line: a bad
 * line is reported once and skipped, and a step whose body already failed is
 * not also reported as empty, so one mistake yields one diagnostic.
 */
#ifndef SEQ_PARSER_PARSER_H_
#define SEQ_PARSER_PARSER_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "lexer/lexer.h"
#include "seq/ast.h"
#include "support/diagnostics.h"

SEQ_NODISCARD SeqStatus seq_parse(SEQ_MUT SeqArena *arena,
                                  SEQ_BORROWED const SeqSourceLineVec *lines,
                                  SEQ_MUT SeqDiagnostics *d,
                                  SEQ_MUT SeqProgram *out);

#endif /* SEQ_PARSER_PARSER_H_ */
