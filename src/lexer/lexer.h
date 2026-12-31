/* Normalization and tokenizing.
 *
 * Two stages. Normalization turns raw file bytes into SeqSourceText: it drops
 * one leading byte-order mark, folds CRLF to LF, and reports NUL, tabs, a lone
 * CR, other control characters and invalid UTF-8. Tokenizing then walks the
 * normalized text a line at a time.
 *
 * Columns count Unicode code points, not bytes. That is the property most
 * likely to break quietly: a diagnostic pointing at the third character of
 * "cafex" must say column 3, and if it counts bytes it says 5 and the caret
 * lands in the wrong place. Every E01xx code and its column is asserted by the
 * language test suite, so treat the numbers as a contract.
 */
#ifndef SEQ_LEXER_LEXER_H_
#define SEQ_LEXER_LEXER_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/vec.h"
#include "support/diagnostics.h"

typedef enum SeqTokenKind {
  kSeqTokenIdentifier = 0,
  kSeqTokenString,
  kSeqTokenNumber,
  kSeqTokenLeftParen,
  kSeqTokenRightParen,
  kSeqTokenColon,
  kSeqTokenEquals,
  kSeqTokenDot,
  kSeqTokenComma,
} SeqTokenKind;

typedef struct SeqToken {
  SeqTokenKind kind;
  /* Decoded value for a string, source spelling for everything else. */
  SeqStr text;
  SeqSourceLocation location;
} SeqToken;

SEQ_VEC_DECLARE(SeqTokenVec, SeqToken);

/* One logical line that carries tokens. Blank and comment-only lines are not
 * reported: they have no indentation meaning. */
typedef struct SeqSourceLine {
  size_t number;
  /* Count of leading spaces. */
  size_t indent;
  SeqTokenVec tokens;
  /* Location just past the last token, for "expected X" messages. */
  SeqSourceLocation end;
  /* A lexical error was reported on this line; the parser skips it. */
  bool has_error;
} SeqSourceLine;

SEQ_VEC_DECLARE(SeqSourceLineVec, SeqSourceLine);

/* Returns kSeqErrMalformed when the text cannot be lexed at all, which is only
 * the size limit and invalid UTF-8. Every other problem is recorded as a
 * diagnostic and normalization continues, so one run reports every bad byte
 * rather than stopping at the first. */
SEQ_NODISCARD SeqStatus seq_normalize_source(SEQ_MUT SeqArena *arena,
                                             SeqStr raw, SeqStr display_path,
                                             SEQ_MUT SeqSourceText *out,
                                             SEQ_MUT SeqDiagnostics *d);

SEQ_NODISCARD SeqStatus seq_lex(SEQ_MUT SeqArena *arena, SeqSourceText source,
                                SEQ_MUT SeqDiagnostics *d,
                                SEQ_MUT SeqSourceLineVec *out);

/* model, backend, name, step, ask. */
bool seq_is_reserved_word(SeqStr word);

#endif /* SEQ_LEXER_LEXER_H_ */
