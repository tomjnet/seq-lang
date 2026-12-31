#include "parser/parser.h"

#include "core/panic.h"
#include "core/str.h"

/* The "write it like this" hints. Each appears in several diagnostics, so they
 * live here rather than being spelled out at each site. */
#define FORM_MODEL "write model(\"https://huggingface.co/<owner>/<repo>\")"
#define FORM_BACKEND "write backend.C()"
#define FORM_NAME "write name = \"project_name\""
#define FORM_STEP "write a step header as: step step_name():"
#define FORM_ASK "write ask(\"...\")"
#define FORM_WORKFLOW                                                \
  "a workflow has model(...), backend.C(), name = \"...\", and step " \
  "blocks"

SEQ_VEC_DECLARE(SeqBoolVec, bool);
SEQ_VEC_CHECK_LAYOUT(SeqBoolVec);

/* Walks the tokens of one line. */
typedef struct Cursor {
  SeqArena *arena;
  SeqDiagnostics *d;
  const SeqSourceLine *line;
  size_t index;
  /* Set when a diagnostic could not be recorded, so the caller stops rather
   * than continuing with a half-reported error. */
  SeqStatus status;
} Cursor;

static Cursor cursor_make(SeqArena *arena, SeqDiagnostics *d,
                          const SeqSourceLine *line) {
  return (Cursor){.arena = arena,
                  .d = d,
                  .line = line,
                  .index = 0u,
                  .status = kSeqOk};
}

static bool at_end(const Cursor *c) {
  return c->index >= c->line->tokens.len;
}

static const SeqToken *peek(const Cursor *c) {
  SEQ_ASSERT(!at_end(c));
  return &c->line->tokens.items[c->index];
}

static bool is_kind(const Cursor *c, SeqTokenKind kind) {
  return !at_end(c) && peek(c)->kind == kind;
}

static bool is_word(const Cursor *c, const char *word) {
  return is_kind(c, kSeqTokenIdentifier) && seq_str_eq_cstr(peek(c)->text, word);
}

static const SeqToken *next(Cursor *c) {
  const SeqToken *const token = peek(c);
  ++c->index;
  return token;
}

/* Location of the current token, or just past the line's last token, so an
 * "expected X" message points at where X should have been rather than at the
 * start of the line. */
static SeqSourceLocation here(const Cursor *c) {
  return at_end(c) ? c->line->end : peek(c)->location;
}

static bool accept(Cursor *c, SeqTokenKind kind) {
  if (!is_kind(c, kind)) {
    return false;
  }
  ++c->index;
  return true;
}

/* "end of line", "a string", or the token's spelling in quotes. */
SEQ_NODISCARD static SeqStatus describe(const Cursor *c, SeqStr *out) {
  if (at_end(c)) {
    *out = SEQ_STR_LIT("end of line");
    return kSeqOk;
  }
  if (peek(c)->kind == kSeqTokenString) {
    *out = SEQ_STR_LIT("a string");
    return kSeqOk;
  }
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, c->arena, peek(c)->text.len + 4u));
  SEQ_TRY(seq_strbuf_push(&buf, '\''));
  SEQ_TRY(seq_strbuf_append(&buf, peek(c)->text));
  SEQ_TRY(seq_strbuf_push(&buf, '\''));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* Records a diagnostic, remembering a failure to record it on the cursor.
 * Returns false always, so call sites read `return report(...)`. */
static bool report(Cursor *c, const char *code, SeqSourceLocation location,
                   SeqStr message, const char *hint) {
  const SeqStatus status = seq_diagnostics_error(
      c->d, seq_str_from_cstr(code), location, message,
      hint == nullptr ? SEQ_STR_EMPTY : seq_str_from_cstr(hint));
  if (status != kSeqOk) {
    c->status = status;
  }
  return false;
}

/* "expected <what>, found <token>" at the current position. */
static bool expected(Cursor *c, const char *what, const char *hint) {
  SeqStr found = SEQ_STR_EMPTY;
  const SeqStatus status = describe(c, &found);
  if (status != kSeqOk) {
    c->status = status;
    return false;
  }
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, c->arena, 64u) != kSeqOk ||
      seq_strbuf_append_cstr(&buf, "expected ") != kSeqOk ||
      seq_strbuf_append_cstr(&buf, what) != kSeqOk ||
      seq_strbuf_append_cstr(&buf, ", found ") != kSeqOk ||
      seq_strbuf_append(&buf, found) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  return report(c, "E0201", here(c), seq_strbuf_str(&buf), hint);
}

static bool expect_end(Cursor *c, const char *hint) {
  if (at_end(c)) {
    return true;
  }
  return expected(c, "end of line", hint);
}

/* Builds "<prefix>'<text>'<suffix>". Used by the several diagnostics that
 * quote a token. */
SEQ_NODISCARD static SeqStatus quote_message(SeqArena *arena,
                                             const char *prefix, SeqStr text,
                                             const char *suffix, SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, text.len + 64u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, prefix));
  SEQ_TRY(seq_strbuf_append(&buf, text));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, suffix));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* "(" [argument {"," argument}] ")", with the opening parenthesis current. */
static bool parse_arguments(Cursor *c, const char *hint,
                            SeqArgumentVec *arguments) {
  if (seq_vec_init(arguments, c->arena, 0u) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  if (!accept(c, kSeqTokenLeftParen)) {
    return expected(c, "'('", hint);
  }
  if (accept(c, kSeqTokenRightParen)) {
    return true;
  }
  for (;;) {
    SeqArgument argument = {0};
    argument.location = here(c);
    if (is_kind(c, kSeqTokenString)) {
      argument.kind = kSeqArgumentString;
    } else if (is_kind(c, kSeqTokenIdentifier) || is_kind(c, kSeqTokenNumber)) {
      argument.kind = kSeqArgumentOther;
    } else {
      return expected(c, "an argument", hint);
    }
    argument.value = next(c)->text;

    SeqArgument *slot = nullptr;
    if (SEQ_VEC_PUSH(arguments, &slot) != kSeqOk) {
      c->status = kSeqErrOutOfMemory;
      return false;
    }
    *slot = argument;

    if (accept(c, kSeqTokenComma)) {
      continue;
    }
    if (accept(c, kSeqTokenRightParen)) {
      return true;
    }
    return expected(c, "',' or ')'", hint);
  }
}

static bool parse_model(Cursor *c, SeqSourceLocation location,
                        SeqProgram *program) {
  if (is_kind(c, kSeqTokenEquals)) {
    return report(c, "E0202", here(c),
                  SEQ_STR_LIT("model is declared with a call, not an "
                              "assignment"),
                  FORM_MODEL);
  }
  SeqModelDecl decl = {0};
  decl.location = location;
  if (!parse_arguments(c, FORM_MODEL, &decl.arguments)) {
    return false;
  }
  if (!expect_end(c, FORM_MODEL)) {
    return false;
  }
  SeqModelDecl *slot = nullptr;
  if (SEQ_VEC_PUSH(&program->models, &slot) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  *slot = decl;
  return true;
}

static bool parse_backend(Cursor *c, SeqSourceLocation location,
                          SeqProgram *program) {
  if (is_kind(c, kSeqTokenEquals)) {
    return report(c, "E0203", here(c),
                  SEQ_STR_LIT("backend is selected with a call, not an "
                              "assignment"),
                  FORM_BACKEND);
  }
  if (!accept(c, kSeqTokenDot)) {
    return expected(c, "'.' after 'backend'", FORM_BACKEND);
  }
  if (!is_kind(c, kSeqTokenIdentifier)) {
    return expected(c, "a backend name", FORM_BACKEND);
  }
  SeqBackendDecl decl = {0};
  decl.location = location;
  decl.selector_location = here(c);
  decl.selector = next(c)->text;
  if (!parse_arguments(c, FORM_BACKEND, &decl.arguments)) {
    return false;
  }
  if (!expect_end(c, FORM_BACKEND)) {
    return false;
  }
  SeqBackendDecl *slot = nullptr;
  if (SEQ_VEC_PUSH(&program->backends, &slot) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  *slot = decl;
  return true;
}

static bool parse_name(Cursor *c, SeqSourceLocation location,
                       SeqProgram *program) {
  if (!accept(c, kSeqTokenEquals)) {
    return expected(c, "'=' after 'name'", FORM_NAME);
  }
  if (!is_kind(c, kSeqTokenString)) {
    return expected(c, "a string", FORM_NAME);
  }
  SeqNameDecl decl = {0};
  decl.location = location;
  decl.value_location = here(c);
  decl.value = next(c)->text;
  if (!expect_end(c, FORM_NAME)) {
    return false;
  }
  SeqNameDecl *slot = nullptr;
  if (SEQ_VEC_PUSH(&program->names, &slot) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  *slot = decl;
  return true;
}

static bool parse_step(Cursor *c, SeqSourceLocation location,
                       SeqProgram *program) {
  if (!is_kind(c, kSeqTokenIdentifier)) {
    return expected(c, "a step name after 'step'", FORM_STEP);
  }
  SeqStepDecl decl = {0};
  decl.location = location;
  decl.name_location = here(c);
  decl.name = next(c)->text;

  if (seq_is_reserved_word(decl.name)) {
    SeqStr message = SEQ_STR_EMPTY;
    if (quote_message(c->arena, "'", decl.name,
                      "' is a reserved word and cannot be a step name",
                      &message) != kSeqOk) {
      c->status = kSeqErrOutOfMemory;
      return false;
    }
    return report(c, "E0208", decl.name_location, message,
                  "reserved words are model, backend, name, step, and ask");
  }

  if (!accept(c, kSeqTokenLeftParen)) {
    return expected(c, "'(' after the step name", FORM_STEP);
  }
  if (!is_kind(c, kSeqTokenRightParen)) {
    /* A missing ')' and a parameter list are different mistakes and get
     * different codes, so the hint can be specific. */
    if (at_end(c)) {
      return expected(c, "')'", FORM_STEP);
    }
    return report(c, "E0211", here(c), SEQ_STR_LIT("steps take no parameters"),
                  FORM_STEP);
  }
  (void)next(c);
  if (!accept(c, kSeqTokenColon)) {
    return expected(c, "':' after the step header", FORM_STEP);
  }
  if (!expect_end(c, "put each ask() on its own line, indented four spaces")) {
    return false;
  }

  if (seq_vec_init(&decl.asks, c->arena, 0u) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  SeqStepDecl *slot = nullptr;
  if (SEQ_VEC_PUSH(&program->steps, &slot) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  *slot = decl;
  return true;
}

static bool parse_ask(Cursor *c, SeqStepDecl *step) {
  if (!is_word(c, "ask")) {
    return report(
        c, "E0212", here(c),
        SEQ_STR_LIT("only ask(\"...\") statements are allowed inside a step"),
        FORM_ASK);
  }
  SeqAskStmt ask = {0};
  ask.location = next(c)->location;

  if (is_kind(c, kSeqTokenString)) {
    return report(c, "E0204", here(c), SEQ_STR_LIT("ask requires parentheses"),
                  FORM_ASK);
  }
  if (!accept(c, kSeqTokenLeftParen)) {
    return expected(c, "'(' after 'ask'", FORM_ASK);
  }
  if (!is_kind(c, kSeqTokenString)) {
    SeqStr found = SEQ_STR_EMPTY;
    if (describe(c, &found) != kSeqOk) {
      c->status = kSeqErrOutOfMemory;
      return false;
    }
    SeqStr message = SEQ_STR_EMPTY;
    if (quote_message(c->arena,
                      "ask() takes exactly one string literal, found ", found,
                      "", &message) != kSeqOk) {
      c->status = kSeqErrOutOfMemory;
      return false;
    }
    return report(c, "E0213", here(c), message, FORM_ASK);
  }
  ask.prompt_location = here(c);
  ask.prompt = next(c)->text;

  if (is_kind(c, kSeqTokenComma)) {
    return report(c, "E0213", here(c),
                  SEQ_STR_LIT("ask() takes exactly one string literal"),
                  FORM_ASK);
  }
  if (!accept(c, kSeqTokenRightParen)) {
    return expected(c, "')'", FORM_ASK);
  }
  if (!expect_end(c, "write one ask() per line")) {
    return false;
  }

  SeqAskStmt *slot = nullptr;
  if (SEQ_VEC_PUSH(&step->asks, &slot) != kSeqOk) {
    c->status = kSeqErrOutOfMemory;
    return false;
  }
  *slot = ask;
  return true;
}

SeqStatus seq_parse(SeqArena *arena, const SeqSourceLineVec *lines,
                    SeqDiagnostics *d, SeqProgram *out) {
  SEQ_REQUIRE(lines != nullptr);
  SEQ_REQUIRE(d != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_vec_init(&out->models, arena, 0u));
  SEQ_TRY(seq_vec_init(&out->backends, arena, 0u));
  SEQ_TRY(seq_vec_init(&out->names, arena, 0u));
  SEQ_TRY(seq_vec_init(&out->steps, arena, 0u));

  /* Whether a step is open for indented ask() lines. */
  bool step_open = false;
  /* The last top-level line was in error, so indented lines after it are not
   * also reported as stray indentation. One mistake, one diagnostic. */
  bool after_broken_line = false;
  /* Steps whose body had an error are not also reported as empty. */
  SeqBoolVec body_had_error;
  SEQ_TRY(seq_vec_init(&body_had_error, arena, 0u));
  bool seen_step = false;

  for (size_t i = 0u; i < lines->len; ++i) {
    const SeqSourceLine *const line = &lines->items[i];

    if (line->indent != 0u && line->indent != 4u) {
      if (!line->has_error) {
        SeqStrBuf message;
        SEQ_TRY(seq_strbuf_init(&message, arena, 96u));
        SEQ_TRY(seq_strbuf_append_cstr(
            &message, "inconsistent indentation: expected 0 or 4 spaces, "
                      "found "));
        SEQ_TRY(seq_strbuf_append_u64(&message, line->indent));
        SEQ_TRY(seq_diagnostics_error(
            d, SEQ_STR_LIT("E0108"),
            (SeqSourceLocation){.line = line->number,
                                .column = line->indent + 1u},
            seq_strbuf_str(&message),
            SEQ_STR_LIT("top-level declarations are not indented; ask() "
                        "statements are indented exactly four spaces")));
      }
      if (step_open) {
        *SEQ_VEC_LAST(&body_had_error) = true;
      }
      continue;
    }

    if (line->indent == 4u) {
      if (!step_open) {
        if (!after_broken_line && !line->has_error) {
          SEQ_TRY(seq_diagnostics_error(
              d, SEQ_STR_LIT("E0207"),
              (SeqSourceLocation){.line = line->number,
                                  .column = line->indent + 1u},
              SEQ_STR_LIT("unexpected indentation"),
              SEQ_STR_LIT("only ask() statements inside a step are "
                          "indented")));
        }
        continue;
      }
      if (line->has_error) {
        *SEQ_VEC_LAST(&body_had_error) = true;
        continue;
      }
      Cursor cursor = cursor_make(arena, d, line);
      if (!parse_ask(&cursor, SEQ_VEC_LAST(&out->steps))) {
        *SEQ_VEC_LAST(&body_had_error) = true;
      }
      SEQ_TRY(cursor.status);
      continue;
    }

    /* A top-level line closes any open step. */
    step_open = false;
    after_broken_line = false;
    if (line->has_error || line->tokens.len == 0u) {
      after_broken_line = true;
      continue;
    }

    Cursor cursor = cursor_make(arena, d, line);
    if (!is_kind(&cursor, kSeqTokenIdentifier)) {
      (void)expected(&cursor, "a declaration", FORM_WORKFLOW);
      SEQ_TRY(cursor.status);
      after_broken_line = true;
      continue;
    }

    const SeqToken keyword = *next(&cursor);
    const bool is_header = seq_str_eq_cstr(keyword.text, "model") ||
                           seq_str_eq_cstr(keyword.text, "backend") ||
                           seq_str_eq_cstr(keyword.text, "name");
    if (is_header && seen_step) {
      SeqStr message = SEQ_STR_EMPTY;
      SEQ_TRY(quote_message(arena, "'", keyword.text,
                            "' must be declared before the first step",
                            &message));
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0205"), keyword.location, message,
          SEQ_STR_LIT("move header declarations to the top of the file")));
    }

    bool ok = false;
    if (seq_str_eq_cstr(keyword.text, "model")) {
      ok = parse_model(&cursor, keyword.location, out);
    } else if (seq_str_eq_cstr(keyword.text, "backend")) {
      ok = parse_backend(&cursor, keyword.location, out);
    } else if (seq_str_eq_cstr(keyword.text, "name")) {
      ok = parse_name(&cursor, keyword.location, out);
    } else if (seq_str_eq_cstr(keyword.text, "step")) {
      seen_step = true;
      ok = parse_step(&cursor, keyword.location, out);
      if (ok) {
        step_open = true;
        bool *slot = nullptr;
        SEQ_TRY(SEQ_VEC_PUSH(&body_had_error, &slot));
        *slot = false;
      }
    } else if (seq_str_eq_cstr(keyword.text, "ask")) {
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0206"), keyword.location,
          SEQ_STR_LIT("ask() must be inside a step"),
          SEQ_STR_LIT("indent it four spaces under a step header")));
    } else {
      SeqStr message = SEQ_STR_EMPTY;
      SEQ_TRY(quote_message(arena, "unknown declaration '", keyword.text, "'",
                            &message));
      SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0201"), keyword.location,
                                    message,
                                    seq_str_from_cstr(FORM_WORKFLOW)));
    }
    SEQ_TRY(cursor.status);
    if (!ok) {
      after_broken_line = true;
    }
  }

  /* An empty step is reported last, so that a step whose body failed to parse
   * is not reported twice for the same mistake. */
  for (size_t i = 0u; i < out->steps.len; ++i) {
    if (out->steps.items[i].asks.len == 0u && !body_had_error.items[i]) {
      SeqStr message = SEQ_STR_EMPTY;
      SEQ_TRY(quote_message(arena, "step '", out->steps.items[i].name,
                            "' has no ask() statements", &message));
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0209"), out->steps.items[i].location, message,
          SEQ_STR_LIT("add at least one indented ask(\"...\") line")));
    }
  }
  return kSeqOk;
}
