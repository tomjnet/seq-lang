#include "validation/validator.h"

#include "core/io.h"
#include "core/map.h"
#include "core/panic.h"
#include "core/str.h"
#include "lexer/lexer.h"
#include "parser/parser.h"

#define MODEL_PREFIX "https://huggingface.co/"
#define MODEL_FORM                                                    \
  "use https://huggingface.co/<owner>/<repo>, optionally followed by " \
  "/tree/<revision>"

/* Owner, repo and revision segments. The character set is deliberately narrow:
 * this value ends up in a URL and in a cache directory name, so anything
 * outside it could escape either. */
static bool is_repo_segment(SeqStr segment) {
  if (segment.len == 0u || segment.len > 96u) {
    return false;
  }
  if (seq_str_eq(segment, SEQ_STR_LIT(".")) ||
      seq_str_eq(segment, SEQ_STR_LIT(".."))) {
    return false;
  }
  for (size_t i = 0u; i < segment.len; ++i) {
    const unsigned char c = segment.ptr[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
    if (!ok) {
      return false;
    }
  }
  return true;
}

static bool is_blank(SeqStr text) { return seq_str_trim(text).len == 0u; }

/* "<prefix><text><suffix>" */
SEQ_NODISCARD static SeqStatus message3(SeqArena *arena, const char *prefix,
                                        SeqStr text, const char *suffix,
                                        SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, text.len + 96u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, prefix));
  SEQ_TRY(seq_strbuf_append(&buf, text));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, suffix));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* "<prefix><number><suffix>" */
SEQ_NODISCARD static SeqStatus message_num(SeqArena *arena, const char *prefix,
                                           uint64_t number,
                                           const char *suffix, SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, prefix));
  SEQ_TRY(seq_strbuf_append_u64(&buf, number));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, suffix));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* "first declared on line N" */
SEQ_NODISCARD static SeqStatus first_declared_hint(SeqArena *arena, size_t line,
                                                   SeqStr *out) {
  return message_num(arena, "first declared on line ", line, "", out);
}

bool seq_is_valid_project_name(SeqStr name, SeqStr *reason) {
  SEQ_ASSERT(reason != nullptr);

  if (name.len == 0u) {
    *reason = SEQ_STR_LIT("the name is empty");
    return false;
  }
  if (name.len > SEQ_MAX_NAME_LENGTH) {
    /* The limit is a compile-time constant, so the phrase can be a literal
     * rather than being built at run time. */
    *reason = SEQ_STR_LIT("the name is longer than 64 characters");
    return false;
  }
  const unsigned char first = name.ptr[0];
  if (!((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z') ||
        first == '_')) {
    *reason = SEQ_STR_LIT("the name must start with a letter or underscore");
    return false;
  }
  for (size_t i = 0u; i < name.len; ++i) {
    const unsigned char c = name.ptr[i];
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) {
      *reason = SEQ_STR_LIT(
          "the name contains a character other than letters, digits, "
          "underscores, and hyphens");
      return false;
    }
  }
  return true;
}

bool seq_parse_model_url(SeqArena *arena, SeqStr url, SeqModelRef *out) {
  SEQ_ASSERT(out != nullptr);

  if (!seq_str_starts_with(url, SEQ_STR_LIT(MODEL_PREFIX))) {
    return false;
  }
  const SeqStr rest = seq_str_from(url, sizeof(MODEL_PREFIX) - 1u);

  /* Split on '/', keeping empty segments so that a trailing or doubled slash
   * fails the segment check rather than being silently tolerated. */
  SeqStr segments[5];
  size_t count = 0u;
  SeqStrSplit it = seq_str_split(rest, SEQ_STR_LIT("/"));
  SeqStr segment;
  while (seq_str_split_next(&it, &segment)) {
    if (count >= SEQ_ARRAY_COUNT(segments)) {
      return false; /* more segments than any accepted form has */
    }
    segments[count] = segment;
    ++count;
  }

  /* owner/repo, or owner/repo/tree/revision. Nothing else. */
  if (count != 2u && count != 4u) {
    return false;
  }
  if (!is_repo_segment(segments[0]) || !is_repo_segment(segments[1])) {
    return false;
  }

  SeqStr owned_url;
  SeqStr owned_owner;
  SeqStr owned_repo;
  if (seq_str_dup(arena, url, &owned_url) != kSeqOk ||
      seq_str_dup(arena, segments[0], &owned_owner) != kSeqOk ||
      seq_str_dup(arena, segments[1], &owned_repo) != kSeqOk) {
    return false;
  }

  SeqStr owned_revision = SEQ_STR_EMPTY;
  if (count == 4u) {
    if (!seq_str_eq(segments[2], SEQ_STR_LIT("tree")) ||
        !is_repo_segment(segments[3])) {
      return false;
    }
    if (seq_str_dup(arena, segments[3], &owned_revision) != kSeqOk) {
      return false;
    }
  }

  out->url = owned_url;
  out->owner = owned_owner;
  out->repo = owned_repo;
  out->revision = owned_revision;
  out->server = SEQ_STR_EMPTY;
  return true;
}

/* Reports E0304 for every declaration after the first. */
#define REPORT_DUPLICATES(arena, d, vec, what)                              \
  do {                                                                      \
    for (size_t dup_i = 1u; dup_i < (vec)->len; ++dup_i) {                  \
      SeqStr dup_hint = SEQ_STR_EMPTY;                                      \
      SEQ_TRY(first_declared_hint((arena), (vec)->items[0].location.line,   \
                                  &dup_hint));                             \
      SEQ_TRY(seq_diagnostics_error(                                        \
          (d), SEQ_STR_LIT("E0304"), (vec)->items[dup_i].location,          \
          SEQ_STR_LIT("duplicate " what " declaration"), dup_hint));        \
    }                                                                       \
  } while (0)

SEQ_NODISCARD static SeqStatus validate_model(SeqArena *arena,
                                              const SeqProgram *program,
                                              SeqDiagnostics *d,
                                              SeqWorkflow *workflow) {
  if (program->models.len == 0u) {
    SEQ_TRY(seq_diagnostics_error(
        d, SEQ_STR_LIT("E0301"), SEQ_SOURCE_LOCATION_START,
        SEQ_STR_LIT("missing required model declaration"),
        SEQ_STR_LIT("add model(\"" SEQ_REFERENCE_MODEL_URL "\")")));
    return kSeqOk;
  }
  REPORT_DUPLICATES(arena, d, &program->models, "model");

  const SeqModelDecl *const decl = &program->models.items[0];
  if (decl->arguments.len == 0u) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0307"), decl->location,
        SEQ_STR_LIT("model() requires one string argument"),
        SEQ_STR_LIT("write model(\"https://huggingface.co/<owner>/<repo>\")"));
  }
  if (decl->arguments.len > 2u) {
    SeqStr message = SEQ_STR_EMPTY;
    SEQ_TRY(message_num(arena, "model() takes one argument, found ",
                        decl->arguments.len, "", &message));
    return seq_diagnostics_error(d, SEQ_STR_LIT("E0307"),
                                 decl->arguments.items[2].location, message,
                                 SEQ_STR_EMPTY);
  }
  for (size_t i = 0u; i < decl->arguments.len; ++i) {
    const SeqArgument *const argument = &decl->arguments.items[i];
    if (argument->kind != kSeqArgumentString) {
      return seq_diagnostics_error(
          d, SEQ_STR_LIT("E0308"), argument->location,
          SEQ_STR_LIT("model() arguments must be string literals"),
          SEQ_STR_EMPTY);
    }
    if (is_blank(argument->value)) {
      return seq_diagnostics_error(
          d, SEQ_STR_LIT("E0309"), argument->location,
          SEQ_STR_LIT("model() argument must not be empty"), SEQ_STR_EMPTY);
    }
  }
  if (decl->arguments.len == 2u) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0310"), decl->arguments.items[1].location,
        SEQ_STR_LIT("model server argument is not supported in v0.1"),
        SEQ_STR_LIT("remove the second argument; the inference runtime is set "
                    "in the user configuration"));
  }

  SeqModelRef model = {0};
  if (!seq_parse_model_url(arena, decl->arguments.items[0].value, &model)) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0311"), decl->arguments.items[0].location,
        SEQ_STR_LIT("model must be a Hugging Face repository URL"),
        SEQ_STR_LIT(MODEL_FORM));
  }
  model.location = decl->location;
  workflow->model = model;
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus validate_backend(SeqArena *arena,
                                                const SeqProgram *program,
                                                SeqDiagnostics *d,
                                                SeqWorkflow *workflow) {
  if (program->backends.len == 0u) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0302"), SEQ_SOURCE_LOCATION_START,
        SEQ_STR_LIT("missing required backend declaration"),
        SEQ_STR_LIT("add backend.C()"));
  }
  REPORT_DUPLICATES(arena, d, &program->backends, "backend");

  const SeqBackendDecl *const decl = &program->backends.items[0];
  /* Rust gets its own code and message because it is planned, not a typo. */
  if (seq_str_eq(decl->selector, SEQ_STR_LIT("Rust"))) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0305"), decl->selector_location,
        SEQ_STR_LIT("backend.Rust() is not supported in v0.1"),
        SEQ_STR_LIT("use backend.C()"));
  }
  if (!seq_str_eq(decl->selector, SEQ_STR_LIT("C"))) {
    SeqStr message = SEQ_STR_EMPTY;
    SEQ_TRY(message3(arena, "unknown backend '", decl->selector, "'",
                     &message));
    return seq_diagnostics_error(d, SEQ_STR_LIT("E0306"),
                                 decl->selector_location, message,
                                 SEQ_STR_LIT("use backend.C()"));
  }
  if (decl->arguments.len != 0u) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0320"), decl->arguments.items[0].location,
        SEQ_STR_LIT("backend.C() takes no arguments in v0.1"), SEQ_STR_EMPTY);
  }
  workflow->backend = kSeqBackendC;
  return kSeqOk;
}

SEQ_NODISCARD static SeqStatus validate_name(SeqArena *arena,
                                             const SeqProgram *program,
                                             SeqDiagnostics *d,
                                             SeqWorkflow *workflow) {
  if (program->names.len == 0u) {
    return seq_diagnostics_error(
        d, SEQ_STR_LIT("E0303"), SEQ_SOURCE_LOCATION_START,
        SEQ_STR_LIT("missing required name declaration"),
        SEQ_STR_LIT("add name = \"project_name\""));
  }
  REPORT_DUPLICATES(arena, d, &program->names, "name");

  const SeqNameDecl *const decl = &program->names.items[0];
  SeqStr reason = SEQ_STR_EMPTY;
  if (!seq_is_valid_project_name(decl->value, &reason)) {
    SeqStr message = SEQ_STR_EMPTY;
    SEQ_TRY(message3(arena, "invalid name: ", reason, "", &message));
    /* Too long gets its own code so that the CLI can suggest shortening
     * rather than re-spelling. */
    return seq_diagnostics_error(
        d,
        decl->value.len > SEQ_MAX_NAME_LENGTH ? SEQ_STR_LIT("E0313")
                                              : SEQ_STR_LIT("E0312"),
        decl->value_location, message,
        SEQ_STR_LIT("use letters, digits, underscores, and hyphens, starting "
                    "with a letter or underscore"));
  }
  workflow->name = decl->value;
  return kSeqOk;
}

SEQ_MAP_DECLARE(SeqLineMap, size_t);
SEQ_MAP_CHECK_LAYOUT(SeqLineMap);

SEQ_NODISCARD static SeqStatus validate_steps(SeqArena *arena,
                                              const SeqProgram *program,
                                              SeqDiagnostics *d,
                                              SeqWorkflow *workflow) {
  if (program->steps.len == 0u) {
    /* An empty file is reported through its missing headers alone; adding
     * "no steps" to that would be a fourth way of saying the file is blank. */
    const bool has_any_header = program->models.len != 0u ||
                                program->backends.len != 0u ||
                                program->names.len != 0u;
    if (has_any_header) {
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0314"), SEQ_SOURCE_LOCATION_START,
          SEQ_STR_LIT("workflow has no steps"),
          SEQ_STR_LIT("add a step block: a line `step step1():` followed by "
                      "an indented `ask(\"...\")`")));
    }
    return kSeqOk;
  }

  if (program->steps.len > SEQ_MAX_STEPS) {
    SeqStr message = SEQ_STR_EMPTY;
    SEQ_TRY(message_num(arena, "too many steps: the limit is ", SEQ_MAX_STEPS,
                        "", &message));
    SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0318"),
                                  program->steps.items[SEQ_MAX_STEPS].location,
                                  message, SEQ_STR_EMPTY));
  }

  SeqLineMap first_line;
  SEQ_TRY(seq_map_init(&first_line, arena, 0u));

  for (size_t i = 0u; i < program->steps.len; ++i) {
    const SeqStepDecl *const step = &program->steps.items[i];

    size_t *slot = nullptr;
    bool inserted = false;
    SEQ_TRY(SEQ_MAP_PUT_NEW(&first_line, step->name, &slot, &inserted));
    if (inserted) {
      *slot = step->location.line;
    } else {
      SeqStr message = SEQ_STR_EMPTY;
      SEQ_TRY(message3(arena, "duplicate step name '", step->name, "'",
                       &message));
      SeqStr hint = SEQ_STR_EMPTY;
      SEQ_TRY(first_declared_hint(arena, *slot, &hint));
      SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0315"),
                                    step->name_location, message, hint));
    }

    if (step->asks.len > SEQ_MAX_ASKS_PER_STEP) {
      SeqStrBuf buf;
      SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
      SEQ_TRY(seq_strbuf_append_cstr(&buf,
                                     "too many ask() statements in step '"));
      SEQ_TRY(seq_strbuf_append(&buf, step->name));
      SEQ_TRY(seq_strbuf_append_cstr(&buf, "': the limit is "));
      SEQ_TRY(seq_strbuf_append_u64(&buf, SEQ_MAX_ASKS_PER_STEP));
      SEQ_TRY(seq_diagnostics_error(
          d, SEQ_STR_LIT("E0319"),
          step->asks.items[SEQ_MAX_ASKS_PER_STEP].location,
          seq_strbuf_str(&buf), SEQ_STR_EMPTY));
    }

    for (size_t j = 0u; j < step->asks.len; ++j) {
      const SeqAskStmt *const ask = &step->asks.items[j];
      if (is_blank(ask->prompt)) {
        SEQ_TRY(seq_diagnostics_error(
            d, SEQ_STR_LIT("E0316"), ask->prompt_location,
            SEQ_STR_LIT("ask() prompt must not be empty"), SEQ_STR_EMPTY));
      } else if (ask->prompt.len > SEQ_MAX_PROMPT_BYTES) {
        SeqStrBuf buf;
        SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
        SEQ_TRY(seq_strbuf_append_cstr(&buf, "ask() prompt is "));
        SEQ_TRY(seq_strbuf_append_u64(&buf, ask->prompt.len));
        SEQ_TRY(seq_strbuf_append_cstr(&buf, " bytes: the limit is "));
        SEQ_TRY(seq_strbuf_append_u64(&buf, SEQ_MAX_PROMPT_BYTES));
        SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0317"),
                                      ask->prompt_location,
                                      seq_strbuf_str(&buf), SEQ_STR_EMPTY));
      }
    }
  }

  workflow->steps = program->steps;
  return kSeqOk;
}

SeqStatus seq_validate(SeqArena *arena, const SeqProgram *program,
                       SeqDiagnostics *d, SeqWorkflow *workflow,
                       bool *out_valid) {
  SEQ_REQUIRE(program != nullptr);
  SEQ_REQUIRE(d != nullptr);
  SEQ_REQUIRE(workflow != nullptr);
  SEQ_REQUIRE(out_valid != nullptr);

  const size_t before = d->items.len;
  SEQ_TRY(validate_model(arena, program, d, workflow));
  SEQ_TRY(validate_backend(arena, program, d, workflow));
  SEQ_TRY(validate_name(arena, program, d, workflow));
  SEQ_TRY(validate_steps(arena, program, d, workflow));
  *out_valid = d->items.len == before;
  return kSeqOk;
}

/* The four findings that only restate a syntax error when the tree is
 * incomplete. */
static bool is_structural_code(SeqStr code) {
  return seq_str_eq(code, SEQ_STR_LIT("E0301")) ||
         seq_str_eq(code, SEQ_STR_LIT("E0302")) ||
         seq_str_eq(code, SEQ_STR_LIT("E0303")) ||
         seq_str_eq(code, SEQ_STR_LIT("E0314"));
}

SeqStatus seq_check_source_text(SeqArena *arena, SeqStr raw,
                                SeqStr display_path, SeqSourceText *source,
                                SeqDiagnostics *d, SeqWorkflow *workflow,
                                bool *out_valid) {
  SEQ_REQUIRE(out_valid != nullptr);

  *out_valid = false;
  const SeqStatus normalized =
      seq_normalize_source(arena, raw, display_path, source, d);
  if (normalized != kSeqOk) {
    /* Malformed means unlexable: the size limit or invalid UTF-8. Both are
     * already reported as diagnostics, so this is not an error to propagate. */
    return normalized == kSeqErrMalformed ? kSeqOk : normalized;
  }

  SeqSourceLineVec lines;
  SEQ_TRY(seq_lex(arena, *source, d, &lines));
  SeqProgram program = {0};
  SEQ_TRY(seq_parse(arena, &lines, d, &program));

  if (!seq_diagnostics_has_errors(d)) {
    return seq_validate(arena, &program, d, workflow, out_valid);
  }

  /* After a syntax error the tree is incomplete. What was parsed is still
   * validated, so a bad name or an over-long prompt is still reported, but the
   * four structural findings are dropped because they would only repeat the
   * syntax errors already shown. */
  SeqDiagnostics semantic;
  SEQ_TRY(seq_diagnostics_init(&semantic, arena));
  bool ignored = false;
  SEQ_TRY(seq_validate(arena, &program, &semantic, workflow, &ignored));
  for (size_t i = 0u; i < semantic.items.len; ++i) {
    const SeqDiagnostic *const item = &semantic.items.items[i];
    if (is_structural_code(item->code)) {
      continue;
    }
    SEQ_TRY(seq_diagnostics_error(d, item->code, item->location, item->message,
                                  item->hint));
  }
  return kSeqOk;
}

SeqStatus seq_check_source_file(SeqArena *arena, SeqDir dir, SeqStr relative,
                                SeqSourceText *source, SeqDiagnostics *d,
                                SeqWorkflow *workflow, bool *out_valid) {
  SEQ_REQUIRE(out_valid != nullptr);

  *out_valid = false;

  SeqStr raw = SEQ_STR_EMPTY;
  /* The cap is generous on purpose: an oversized source should be reported as
   * E0109 by normalization, not as a read failure, because "file too large" and
   * "cannot read file" are different problems to the person fixing it. */
  const SeqStatus read =
      seq_io_read_file(arena, dir, relative, 64u * 1024u * 1024u, &raw);
  if (read != kSeqOk) {
    /* "file not found" and "cannot read" are different problems to the person
     * fixing them, so the two are not collapsed. The M4 port did collapse
     * them, which only showed up in M9 when the C path reached
     * tests/integration/check.sh. */
    SeqStr message = SEQ_STR_EMPTY;
    SEQ_TRY(message3(arena,
                     read == kSeqErrNotFound ? "file not found: "
                                             : "cannot read ",
                     relative, "", &message));
    SEQ_TRY(seq_diagnostics_error(d, SEQ_STR_LIT("E0110"),
                                  SEQ_SOURCE_LOCATION_START, message,
                                  SEQ_STR_EMPTY));
    return kSeqOk;
  }
  return seq_check_source_text(arena, raw, relative, source, d, workflow,
                               out_valid);
}
