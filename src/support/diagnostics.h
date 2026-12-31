/* Source positions and user-facing error reports.
 *
 * Every E01xx, E02xx and E03xx code in docs/language.md is reported through
 * this. Two properties the test suite depends on, so do not change either
 * without changing docs/language.md too:
 *
 *   - Columns count Unicode code points, not bytes. A diagnostic pointing at
 *     the 3rd character of "caféx" must say column 3, not column 5, or the
 *     caret lands in the wrong place for anyone using non-ASCII names.
 *   - Output is sorted by line then column, stably, so two runs over the same
 *     source produce byte-identical output.
 */
#ifndef SEQ_SUPPORT_DIAGNOSTICS_H_
#define SEQ_SUPPORT_DIAGNOSTICS_H_

#include <stdio.h>

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/vec.h"

/* 1-based. Columns count code points; see the header comment. */
typedef struct SeqSourceLocation {
  size_t line;
  size_t column;
} SeqSourceLocation;

#define SEQ_SOURCE_LOCATION_START ((SeqSourceLocation){.line = 1u, .column = 1u})

/* Source text after normalization: no byte-order mark, LF line endings. */
typedef struct SeqSourceText {
  /* Path as the user wrote it, used in diagnostics. */
  SeqStr path;
  SeqStr text;
} SeqSourceText;

/* Line `line`, 1-based, without its newline. Empty when out of range. */
SeqStr seq_source_line(SeqSourceText source, size_t line);

typedef struct SeqDiagnostic {
  /* Stable code such as "E0304". docs/language.md lists every one. */
  SeqStr code;
  SeqSourceLocation location;
  SeqStr message;
  /* Optional second line saying how to fix it. Empty when there is none. */
  SeqStr hint;
} SeqDiagnostic;

SEQ_VEC_DECLARE(SeqDiagnosticVec, SeqDiagnostic);

typedef struct SeqDiagnostics {
  SeqArena *arena;
  SeqDiagnosticVec items;
} SeqDiagnostics;

SEQ_NODISCARD SeqStatus seq_diagnostics_init(SEQ_MUT SeqDiagnostics *d,
                                             SEQ_MUT SeqArena *arena);

/* Records an error. `code`, `message` and `hint` are copied into the arena, so
 * a caller may pass borrowed slices built in a scratch buffer. `hint` may be
 * empty. */
SEQ_NODISCARD SeqStatus seq_diagnostics_error(SEQ_MUT SeqDiagnostics *d,
                                              SeqStr code,
                                              SeqSourceLocation location,
                                              SeqStr message, SeqStr hint);

static inline bool seq_diagnostics_has_errors(
    SEQ_BORROWED const SeqDiagnostics *d) {
  return d->items.len != 0u;
}

static inline size_t seq_diagnostics_count(
    SEQ_BORROWED const SeqDiagnostics *d) {
  return d->items.len;
}

/* Prints every diagnostic as
 *
 *   path:line:column: error[E0000]: message
 *       the source line
 *       ^
 *       hint: ...
 *
 * sorted by line then column. `color` adds ANSI attributes; it must be false
 * when the stream is not a terminal, since escape codes in a redirected log
 * are noise and can corrupt a manifest. */
SEQ_NODISCARD SeqStatus seq_diagnostics_print(SEQ_BORROWED const SeqDiagnostics *d,
                                              FILE *out, SeqSourceText source,
                                              bool color);

#endif /* SEQ_SUPPORT_DIAGNOSTICS_H_ */
