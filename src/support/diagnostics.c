#include "support/diagnostics.h"

#include "core/panic.h"
#include "core/str.h"

SEQ_VEC_CHECK_LAYOUT(SeqDiagnosticVec);

SeqStr seq_source_line(SeqSourceText source, size_t line) {
  if (line == 0u) {
    return SEQ_STR_EMPTY;
  }

  size_t start = 0u;
  for (size_t current = 1u; current < line; ++current) {
    SeqStr rest = seq_str_from(source.text, start);
    size_t newline;
    if (!seq_str_find_byte(rest, '\n', &newline)) {
      return SEQ_STR_EMPTY;
    }
    start += newline + 1u;
  }
  if (start > source.text.len) {
    return SEQ_STR_EMPTY;
  }

  SeqStr rest = seq_str_from(source.text, start);
  size_t end;
  if (seq_str_find_byte(rest, '\n', &end)) {
    return seq_str_take(rest, end);
  }
  return rest;
}

SeqStatus seq_diagnostics_init(SeqDiagnostics *d, SeqArena *arena) {
  SEQ_REQUIRE(d != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  d->arena = arena;
  return seq_vec_init(&d->items, arena, 0u);
}

SeqStatus seq_diagnostics_error(SeqDiagnostics *d, SeqStr code,
                                SeqSourceLocation location, SeqStr message,
                                SeqStr hint) {
  SEQ_REQUIRE(d != nullptr && d->arena != nullptr);

  /* Copied so a caller can build a message in a scratch buffer and let it go.
   * Without this a diagnostic would point at reused memory by the time it is
   * printed, which is the kind of bug that only shows up in the error path. */
  SeqStr owned_code;
  SeqStr owned_message;
  SeqStr owned_hint;
  SEQ_TRY(seq_str_dup(d->arena, code, &owned_code));
  SEQ_TRY(seq_str_dup(d->arena, message, &owned_message));
  SEQ_TRY(seq_str_dup(d->arena, hint, &owned_hint));

  SeqDiagnostic *slot = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(&d->items, &slot));
  slot->code = owned_code;
  slot->location = location;
  slot->message = owned_message;
  slot->hint = owned_hint;
  return kSeqOk;
}

/* Insertion sort by (line, column), stable. The count is bounded by the
 * grammar limits (64 steps, 16 requests each), so this is never more than a
 * few hundred items and a simple stable sort is the right trade. Stability
 * matters: two diagnostics at the same position must print in the order they
 * were reported, or output stops being reproducible. */
static void sort_by_position(SeqDiagnostic *items, size_t count) {
  for (size_t i = 1u; i < count; ++i) {
    const SeqDiagnostic key = items[i];
    size_t j = i;
    while (j > 0u) {
      const SeqDiagnostic *const previous = &items[j - 1u];
      const bool after = previous->location.line > key.location.line ||
                         (previous->location.line == key.location.line &&
                          previous->location.column > key.location.column);
      if (!after) {
        break;
      }
      items[j] = items[j - 1u];
      --j;
    }
    items[j] = key;
  }
}

SeqStatus seq_diagnostics_print(const SeqDiagnostics *d, FILE *out,
                                SeqSourceText source, bool color) {
  SEQ_REQUIRE(d != nullptr);
  SEQ_REQUIRE(out != nullptr);

  const char *const bold = color ? "\033[1m" : "";
  const char *const red = color ? "\033[1;31m" : "";
  const char *const green = color ? "\033[1;32m" : "";
  const char *const cyan = color ? "\033[36m" : "";
  const char *const reset = color ? "\033[0m" : "";

  /* Sorted on a copy: printing must not reorder what the caller recorded, and
   * a const input is the honest signature for a print function. */
  SeqDiagnostic *ordered = nullptr;
  if (d->items.len != 0u) {
    void *memory;
    SEQ_TRY(seq_arena_alloc_array(d->arena, d->items.len,
                                  sizeof(SeqDiagnostic), &memory));
    ordered = memory;
    for (size_t i = 0u; i < d->items.len; ++i) {
      ordered[i] = d->items.items[i];
    }
    sort_by_position(ordered, d->items.len);
  }

  for (size_t i = 0u; i < d->items.len; ++i) {
    const SeqDiagnostic *const item = &ordered[i];
    (void)fprintf(out, "%s%" SEQ_STR_FMT ":%zu:%zu: %s%serror[%" SEQ_STR_FMT
                       "]%s%s: %" SEQ_STR_FMT "%s\n",
                  bold, SEQ_STR_ARG(source.path), item->location.line,
                  item->location.column, reset, red, SEQ_STR_ARG(item->code),
                  reset, bold, SEQ_STR_ARG(item->message), reset);

    const SeqStr line = seq_source_line(source, item->location.line);
    if (line.len != 0u || item->location.column == 1u) {
      (void)fprintf(out, "    %" SEQ_STR_FMT "\n", SEQ_STR_ARG(line));
      (void)fprintf(out, "    ");
      /* The caret sits under the reported column. Columns are code points, so
       * one space per column is right for ASCII and approximate for wide
       * characters; matching the C++ version exactly. */
      const size_t pad =
          item->location.column > 0u ? item->location.column - 1u : 0u;
      for (size_t space = 0u; space < pad; ++space) {
        (void)fputc(' ', out);
      }
      (void)fprintf(out, "%s^%s\n", green, reset);
    }
    if (item->hint.len != 0u) {
      (void)fprintf(out, "    %shint: %s%" SEQ_STR_FMT "\n", cyan, reset,
                    SEQ_STR_ARG(item->hint));
    }
  }
  return kSeqOk;
}
