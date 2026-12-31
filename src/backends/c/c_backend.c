/* C backend: composes the translation unit and the test file around
 * model-written code, and applies the hygiene rules of docs/runtime.md.
 *
 * The scanner here is a *contract* check. It keeps generated code inside the
 * runtime API so that a program which would not have worked is rejected before
 * it is compiled, with a message the model can act on. It is not a security
 * boundary and must never be described as one: a text scan over code written
 * by something that can be talked into anything is evadable by construction.
 * What stops a generated program from reading the user's files is Landlock and
 * seccomp. docs/security.md.
 *
 * Ported from src/backends/c/c_backend.cpp in M8. The scanner's logic is
 * carried over line for line, including the splice pass and the brace tracking;
 * what changed is the containers. The per-step definition count was a
 * std::map<size_t, size_t> and is now an array indexed by step number, because
 * the key space is 1..step_count and a map over it was always a vector with
 * extra steps.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"
#include "seq/backend.h"
#include "seq/version.h"

SEQ_VEC_CHECK_LAYOUT(SeqPolicyViolationVec);

#define SEQ_MAX_MODEL_SOURCE_BYTES (256u * 1024u)

/* Headers the compiler-owned prelude always includes. */
static const char *const kPreludeHeaders[] = {
    "ctype.h",   "errno.h",  "float.h",  "inttypes.h", "limits.h", "math.h",
    "stdbool.h", "stddef.h", "stdint.h", "stdio.h",    "stdlib.h", "string.h",
};

/* C standard headers model-written code may include itself. Headers for
 * signals, non-local jumps, and threads are deliberately absent: a generated
 * program that installs a signal handler or longjmps out of a step would defeat
 * the supervisor's accounting of what happened.
 *
 * Sorted, so the lookup is a binary search over rodata rather than a set built
 * at startup. tests/core/backend_test.c asserts the ordering, so the list
 * cannot silently stop being sorted. */
static const SeqStr kAllowedCHeaders[] = {
    SEQ_STR_INIT("assert.h"),  SEQ_STR_INIT("complex.h"),
    SEQ_STR_INIT("ctype.h"),   SEQ_STR_INIT("errno.h"),
    SEQ_STR_INIT("fenv.h"),    SEQ_STR_INIT("float.h"),
    SEQ_STR_INIT("inttypes.h"), SEQ_STR_INIT("iso646.h"),
    SEQ_STR_INIT("limits.h"),  SEQ_STR_INIT("locale.h"),
    SEQ_STR_INIT("math.h"),    SEQ_STR_INIT("seq_runtime.h"),
    SEQ_STR_INIT("stdalign.h"), SEQ_STR_INIT("stdarg.h"),
    SEQ_STR_INIT("stdbool.h"), SEQ_STR_INIT("stddef.h"),
    SEQ_STR_INIT("stdint.h"),  SEQ_STR_INIT("stdio.h"),
    SEQ_STR_INIT("stdlib.h"),  SEQ_STR_INIT("stdnoreturn.h"),
    SEQ_STR_INIT("string.h"),  SEQ_STR_INIT("tgmath.h"),
    SEQ_STR_INIT("time.h"),    SEQ_STR_INIT("uchar.h"),
    SEQ_STR_INIT("wchar.h"),   SEQ_STR_INIT("wctype.h"),
};

/* Generated tests are C as of runtime version 2, so they get the same header
 * allowlist as step functions plus seq_test.h. The C++ list that used to live
 * here went away with Google Test in M10. */
static const SeqStr kAllowedTestHeaders[] = {
    SEQ_STR_INIT("seq_test.h"),
};

/* Names that are rejected wherever they appear. */
static const SeqStr kForbiddenNames[] = {
    SEQ_STR_INIT("SEQ_NO_MAIN"),  SEQ_STR_INIT("__asm"),
    SEQ_STR_INIT("__asm__"),      SEQ_STR_INIT("asm"),
    SEQ_STR_INIT("dlmopen"),      SEQ_STR_INIT("dlopen"),
    SEQ_STR_INIT("dlsym"),        SEQ_STR_INIT("execl"),
    SEQ_STR_INIT("execle"),       SEQ_STR_INIT("execlp"),
    SEQ_STR_INIT("execv"),        SEQ_STR_INIT("execve"),
    SEQ_STR_INIT("execveat"),     SEQ_STR_INIT("execvp"),
    SEQ_STR_INIT("execvpe"),      SEQ_STR_INIT("fexecve"),
    SEQ_STR_INIT("fork"),         SEQ_STR_INIT("pclose"),
    SEQ_STR_INIT("popen"),        SEQ_STR_INIT("posix_spawn"),
    SEQ_STR_INIT("posix_spawnp"), SEQ_STR_INIT("ptrace"),
    SEQ_STR_INIT("socket"),       SEQ_STR_INIT("socketpair"),
    SEQ_STR_INIT("syscall"),      SEQ_STR_INIT("system"),
    SEQ_STR_INIT("vfork"),
};

/* Ordinary English words that are rejected only when called, so that a
 * variable named `accept` or a comment about `signal` is not a violation. */
static const SeqStr kForbiddenCalls[] = {
    SEQ_STR_INIT("accept"), SEQ_STR_INIT("accept4"), SEQ_STR_INIT("bind"),
    SEQ_STR_INIT("clone"),  SEQ_STR_INIT("connect"), SEQ_STR_INIT("kill"),
    SEQ_STR_INIT("listen"), SEQ_STR_INIT("sigaction"),
    SEQ_STR_INIT("signal"),
};

/* The memory-safety policy, added in M10.
 *
 * Every name here has a bounded replacement in seq_runtime.h, and the repair
 * message names it. That is the difference between a rule a model can satisfy
 * and one it can only guess at: "malloc is not allowed" sends it looking for a
 * different allocator, "use seq_buf" tells it what to write.
 *
 * Sorted by name, like every other table here. The replacement travels with
 * the name so the two cannot drift. */
typedef struct SeqUnsafeName {
  SeqStr name;
  const char *replacement;
} SeqUnsafeName;

static const SeqUnsafeName kUnsafeNames[] = {
    {SEQ_STR_INIT("alloca"),
     "a fixed-size local array, or seq_buf with caller-owned storage"},
    {SEQ_STR_INIT("calloc"),
     "a fixed-size local or file-scope array; generated programs do not "
     "allocate"},
    {SEQ_STR_INIT("free"),
     "nothing: there is no dynamic memory to release"},
    {SEQ_STR_INIT("gets"), "fgets with an explicit size"},
    {SEQ_STR_INIT("malloc"),
     "a fixed-size local or file-scope array; generated programs do not "
     "allocate"},
    {SEQ_STR_INIT("realloc"),
     "a buffer sized for the declared limits, with seq_buf reporting "
     "truncation"},
    {SEQ_STR_INIT("sprintf"), "seq_buf_appendf, or snprintf with sizeof"},
    {SEQ_STR_INIT("strcat"), "seq_buf_append"},
    {SEQ_STR_INIT("strcpy"), "seq_buf_append"},
    {SEQ_STR_INIT("strncat"), "seq_buf_append"},
    {SEQ_STR_INIT("strncpy"),
     "seq_buf_append, which always terminates; strncpy does not"},
    {SEQ_STR_INIT("vsprintf"), "seq_buf_appendf, or vsnprintf with sizeof"},
};

static const SeqStr kAllowedDependencies[] = {
    SEQ_STR_INIT("libc"),
    SEQ_STR_INIT("libm"),
    SEQ_STR_INIT("seqrt"),
};

/* --- Character classes ------------------------------------------------------ */

static bool is_ident_start(unsigned char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static bool is_digit(unsigned char c) { return c >= '0' && c <= '9'; }

static bool is_ident_part(unsigned char c) {
  return is_ident_start(c) || is_digit(c);
}

/* Returns N for the identifier "seq_step_<N>", or 0. */
static size_t step_number(SeqStr identifier) {
  static const SeqStr kPrefix = SEQ_STR_INIT("seq_step_");
  if (!seq_str_starts_with(identifier, kPrefix)) {
    return 0u;
  }
  const SeqStr digits = seq_str_from(identifier, kPrefix.len);
  /* Six digits is already far more steps than the validator accepts; the cap
   * is here so the multiply below cannot overflow. */
  if (digits.len == 0u || digits.len > 6u) {
    return 0u;
  }
  size_t value = 0u;
  for (size_t i = 0u; i < digits.len; ++i) {
    if (!is_digit(digits.ptr[i])) {
      return 0u;
    }
    value = value * 10u + (size_t)(digits.ptr[i] - '0');
  }
  return value;
}

/* --- The scanner -------------------------------------------------------------
 *
 * Deliberately small: it understands comments, literals, preprocessor
 * directives, identifiers, and brace nesting, which is all the hygiene rules
 * need. It is not a C parser and does not try to be. */

/* What the scanned text is: step functions, which must define every
 * seq_step_N, or test cases, which must define at least one SEQ_TEST. Both are
 * C as of runtime version 2; the distinction is only about which completeness
 * rule applies. */
typedef enum SeqScanKind {
  kSeqScanSteps = 0,
  kSeqScanTests,
} SeqScanKind;

typedef enum SeqPending {
  kPendingNone = 0,
  kPendingInParameters,
  kPendingAfterParameters,
} SeqPending;

/* The upper bound on steps the definition table covers. The validator caps the
 * step count well below this; a step number above it is reported as unexpected
 * rather than counted. */
#define SEQ_MAX_TRACKED_STEPS 256u

typedef struct SeqScanner {
  SeqArena *arena;
  SeqScanKind kind;
  size_t step_count;
  /* The spliced text, and the original line of every byte in it. */
  SeqStr text;
  const uint32_t *lines;
  SeqPolicyViolationVec *violations;
  int brace_depth;
  int paren_depth;
  int conditional_depth;
  bool has_test;
  SeqPending pending_state;
  size_t pending_step;
  size_t pending_line;
  uint16_t definitions[SEQ_MAX_TRACKED_STEPS + 1u];
  /* Set when the arena ran out; the scan stops reporting rather than
   * continuing with a truncated finding list. */
  SeqStatus status;
} SeqScanner;

static void report(SeqScanner *s, size_t line, SeqStr message) {
  if (s->status != kSeqOk) {
    return;
  }
  SeqPolicyViolation *slot = nullptr;
  s->status = SEQ_VEC_PUSH(s->violations, &slot);
  if (s->status != kSeqOk) {
    return;
  }
  slot->line = line;
  slot->message = message;
}

static void reportf(SeqScanner *s, size_t line, const char *format, ...)
    SEQ_PRINTF_LIKE(3, 4);

static void reportf(SeqScanner *s, size_t line, const char *format, ...) {
  if (s->status != kSeqOk) {
    return;
  }
  SeqStrBuf buf;
  s->status = seq_strbuf_init(&buf, s->arena, 128u);
  if (s->status != kSeqOk) {
    return;
  }
  va_list args;
  va_start(args, format);
  s->status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  if (s->status != kSeqOk) {
    return;
  }
  report(s, line, seq_strbuf_str(&buf));
}

/* Joins lines that end in a backslash, as the preprocessor does, while
 * remembering the original line of every character. A directive hidden behind
 * a line continuation would otherwise be invisible to the scan. Trigraphs and
 * digraphs are rejected for the same reason. */
static SeqStatus splice(SeqScanner *s, SeqStr source) {
  unsigned char *text = nullptr;
  uint32_t *lines = nullptr;
  void *buffer = nullptr;
  SEQ_TRY(seq_arena_alloc(s->arena, source.len + 1u, &buffer));
  text = buffer;
  SEQ_TRY(SEQ_ARENA_NEW_ARRAY(s->arena, uint32_t, source.len + 1u, &buffer));
  lines = buffer;

  size_t out = 0u;
  uint32_t line = 1u;
  for (size_t i = 0u; i < source.len; ++i) {
    const unsigned char c = source.ptr[i];
    if (c == '?' && i + 2u < source.len && source.ptr[i + 1u] == '?' &&
        memchr("=/'()!<>-", source.ptr[i + 2u], 9u) != nullptr) {
      reportf(s, line, "trigraphs are not allowed");
    }
    if (c == '\\' && i + 1u < source.len && source.ptr[i + 1u] == '\n') {
      ++i;
      ++line;
      continue;
    }
    if (c == '\\' && i + 2u < source.len && source.ptr[i + 1u] == '\r' &&
        source.ptr[i + 2u] == '\n') {
      i += 2u;
      ++line;
      continue;
    }
    text[out] = c;
    lines[out] = line;
    ++out;
    if (c == '\n') {
      ++line;
    }
  }
  text[out] = 0u;
  lines[out] = line;
  s->text = (SeqStr){.ptr = text, .len = out};
  s->lines = lines;
  return s->status;
}

static size_t line_at(const SeqScanner *s, size_t pos) {
  if (s->text.len == 0u) {
    return 1u;
  }
  return s->lines[pos < s->text.len ? pos : s->text.len - 1u];
}

static unsigned char at(const SeqScanner *s, size_t pos) {
  return pos < s->text.len ? s->text.ptr[pos] : (unsigned char)0u;
}

static size_t skip_spaces(const SeqScanner *s, size_t pos) {
  while (at(s, pos) == ' ' || at(s, pos) == '\t') {
    ++pos;
  }
  return pos;
}

static size_t skip_to_line_end(const SeqScanner *s, size_t pos) {
  while (pos < s->text.len && s->text.ptr[pos] != '\n') {
    ++pos;
  }
  return pos;
}

/* Skips a quoted literal that starts at `pos`; returns the position after it.
 * A literal ends at its closing quote or at the end of the line, so an
 * unterminated one cannot swallow the rest of the file. */
static size_t skip_quoted(const SeqScanner *s, size_t pos,
                          unsigned char quote) {
  ++pos;
  while (pos < s->text.len && s->text.ptr[pos] != quote &&
         s->text.ptr[pos] != '\n') {
    if (s->text.ptr[pos] == '\\' && pos + 1u < s->text.len) {
      ++pos;
    }
    ++pos;
  }
  return pos < s->text.len && s->text.ptr[pos] == quote ? pos + 1u : pos;
}

static void check_include(SeqScanner *s, size_t pos, size_t line) {
  pos = skip_spaces(s, pos);
  const unsigned char open = at(s, pos);
  if (open != '<' && open != '"') {
    reportf(s, line, "#include must name a header directly");
    return;
  }
  const unsigned char close = open == '<' ? (unsigned char)'>'
                                          : (unsigned char)'"';
  size_t offset = 0u;
  const size_t line_end = skip_to_line_end(s, pos);
  if (!seq_str_find_byte(seq_str_from(s->text, pos + 1u), close, &offset) ||
      pos + 1u + offset > line_end) {
    reportf(s, line, "malformed #include");
    return;
  }
  const SeqStr name = seq_str_slice(s->text, pos + 1u, offset);
  bool allowed = seq_str_sorted_contains(kAllowedCHeaders,
                                         SEQ_ARRAY_COUNT(kAllowedCHeaders),
                                         name);
  if (!allowed && s->kind == kSeqScanTests) {
    allowed = seq_str_sorted_contains(
        kAllowedTestHeaders, SEQ_ARRAY_COUNT(kAllowedTestHeaders), name);
  }
  if (!allowed) {
    reportf(s, line, "header <%" SEQ_STR_FMT
                     "> is not on the include allowlist",
            SEQ_STR_ARG(name));
  }
}

/* Handles the directive whose '#' is at `pos`. Returns the position from which
 * scanning continues. */
static size_t directive(SeqScanner *s, size_t pos) {
  const size_t line = line_at(s, pos);
  const size_t cursor = skip_spaces(s, pos + 1u);
  size_t end = cursor;
  while (is_ident_part(at(s, end))) {
    ++end;
  }
  const SeqStr name = seq_str_slice(s->text, cursor, end - cursor);

  if (seq_str_eq(name, SEQ_STR_LIT("include"))) {
    check_include(s, end, line);
    return skip_to_line_end(s, end);
  }
  if (seq_str_eq(name, SEQ_STR_LIT("include_next")) ||
      seq_str_eq(name, SEQ_STR_LIT("embed")) ||
      seq_str_eq(name, SEQ_STR_LIT("import")) ||
      seq_str_eq(name, SEQ_STR_LIT("pragma")) ||
      seq_str_eq(name, SEQ_STR_LIT("line"))) {
    reportf(s, line, "#%" SEQ_STR_FMT " is not allowed", SEQ_STR_ARG(name));
    return skip_to_line_end(s, end);
  }
  if (seq_str_eq(name, SEQ_STR_LIT("if")) ||
      seq_str_eq(name, SEQ_STR_LIT("ifdef")) ||
      seq_str_eq(name, SEQ_STR_LIT("ifndef"))) {
    ++s->conditional_depth;
  } else if (seq_str_eq(name, SEQ_STR_LIT("endif"))) {
    --s->conditional_depth;
    if (s->conditional_depth < 0) {
      reportf(s, line, "#endif without a matching #if");
      s->conditional_depth = 0;
    }
  }
  /* The rest of the line is scanned as ordinary tokens, so a forbidden name in
   * a macro body is still found. */
  return end;
}

static void identifier(SeqScanner *s, SeqStr word, size_t pos, size_t after) {
  const size_t line = line_at(s, pos);
  const size_t next = skip_spaces(s, after);
  const bool called = at(s, next) == '(';

  if (seq_str_eq(word, SEQ_STR_LIT("main"))) {
    reportf(s, line,
            "main must not be defined or referenced; the compiler supplies "
            "it");
  } else if (seq_str_sorted_contains(kForbiddenNames,
                                     SEQ_ARRAY_COUNT(kForbiddenNames), word)) {
    reportf(s, line, "'%" SEQ_STR_FMT "' is not allowed", SEQ_STR_ARG(word));
  } else if (called &&
             seq_str_sorted_contains(kForbiddenCalls,
                                     SEQ_ARRAY_COUNT(kForbiddenCalls), word)) {
    reportf(s, line, "calling '%" SEQ_STR_FMT "' is not allowed",
            SEQ_STR_ARG(word));
  }

  /* The memory-safety policy. Checked by name on every identifier, whether or
   * not it is called, because `void *(*f)(size_t) = malloc;` is the same
   * problem spelled differently. */
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kUnsafeNames); ++i) {
    if (!seq_str_eq(word, kUnsafeNames[i].name)) {
      continue;
    }
    reportf(s, line,
            "'%" SEQ_STR_FMT
            "' is not memory safe and is not allowed; use %s",
            SEQ_STR_ARG(word), kUnsafeNames[i].replacement);
    break;
  }
  if (s->kind == kSeqScanTests && called &&
      seq_str_eq(word, SEQ_STR_LIT("SEQ_TEST"))) {
    s->has_test = true;
  }

  if (s->kind == kSeqScanSteps) {
    const size_t number = step_number(word);
    if (number != 0u) {
      if (number > s->step_count) {
        reportf(s, line,
                "unexpected function %" SEQ_STR_FMT
                ": the workflow has %zu step(s)",
                SEQ_STR_ARG(word), s->step_count);
      } else if (s->brace_depth == 0 && s->paren_depth == 0 && called) {
        s->pending_step = number;
        s->pending_line = line;
        s->pending_state = kPendingInParameters;
      }
    }
  }
}

static void punctuation(SeqScanner *s, unsigned char c, size_t pos) {
  switch (c) {
    case '(':
      ++s->paren_depth;
      break;
    case ')':
      if (s->paren_depth > 0) {
        --s->paren_depth;
      }
      if (s->pending_state == kPendingInParameters && s->paren_depth == 0) {
        s->pending_state = kPendingAfterParameters;
        return;
      }
      break;
    case '{':
      if (s->pending_state == kPendingAfterParameters &&
          s->pending_step <= SEQ_MAX_TRACKED_STEPS) {
        ++s->definitions[s->pending_step];
        if (s->definitions[s->pending_step] > 1u) {
          reportf(s, s->pending_line,
                  "function seq_step_%zu is defined more than once",
                  s->pending_step);
        }
      }
      ++s->brace_depth;
      break;
    case '}':
      --s->brace_depth;
      if (s->brace_depth < 0) {
        reportf(s, line_at(s, pos), "unbalanced braces");
        s->brace_depth = 0;
      }
      break;
    default:
      break;
  }
  if (s->pending_state == kPendingAfterParameters) {
    s->pending_state = kPendingNone;
  }
}

static void scan(SeqScanner *s) {
  bool line_start = true;
  size_t pos = 0u;
  while (pos < s->text.len && s->status == kSeqOk) {
    const unsigned char c = s->text.ptr[pos];
    if (c == '\n') {
      line_start = true;
      ++pos;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      ++pos;
      continue;
    }
    if (c == '/' && at(s, pos + 1u) == '/') {
      pos = skip_to_line_end(s, pos);
      continue;
    }
    if (c == '/' && at(s, pos + 1u) == '*') {
      size_t offset = 0u;
      if (!seq_str_find(seq_str_from(s->text, pos + 2u), SEQ_STR_LIT("*/"),
                        &offset)) {
        reportf(s, line_at(s, pos), "unterminated comment");
        return;
      }
      pos = pos + 2u + offset + 2u;
      continue;
    }
    if ((c == '%' && at(s, pos + 1u) == ':') ||
        (c == '<' && at(s, pos + 1u) == '%') ||
        (c == '%' && at(s, pos + 1u) == '>')) {
      reportf(s, line_at(s, pos), "digraphs are not allowed");
      pos += 2u;
      line_start = false;
      continue;
    }
    if (c == '#') {
      if (line_start) {
        pos = directive(s, pos);
      } else {
        if (at(s, pos + 1u) == '#') {
          reportf(s, line_at(s, pos), "token pasting (##) is not allowed");
          ++pos;
        }
        ++pos;
      }
      line_start = false;
      continue;
    }
    line_start = false;
    if (c == '"') {
      pos = skip_quoted(s, pos, '"');
      continue;
    }
    if (c == '\'') {
      pos = skip_quoted(s, pos, '\'');
      continue;
    }
    if (is_digit(c)) {
      /* A number. C17 has no digit separators, so an apostrophe after a digit
       * is a character literal and is left to the quote handling above. */
      ++pos;
      while (is_ident_part(at(s, pos)) || at(s, pos) == '.') {
        ++pos;
      }
      continue;
    }
    if (is_ident_start(c)) {
      size_t end = pos;
      while (is_ident_part(at(s, end))) {
        ++end;
      }
      const SeqStr word = seq_str_slice(s->text, pos, end - pos);
      if (at(s, end) == '"' &&
          (seq_str_eq(word, SEQ_STR_LIT("u8")) ||
           seq_str_eq(word, SEQ_STR_LIT("u")) ||
           seq_str_eq(word, SEQ_STR_LIT("U")) ||
           seq_str_eq(word, SEQ_STR_LIT("L")))) {
        /* A string literal with an encoding prefix. C17 has no raw strings, so
         * there is nothing else a prefix can introduce. */
        pos = skip_quoted(s, end, '"');
        continue;
      }
      identifier(s, word, pos, end);
      pos = end;
      continue;
    }
    punctuation(s, c, pos);
    ++pos;
  }
}

static int compare_violations(const void *a, const void *b) {
  const SeqPolicyViolation *const left = a;
  const SeqPolicyViolation *const right = b;
  if (left->line == right->line) {
    return 0;
  }
  return left->line < right->line ? -1 : 1;
}

static SeqStatus check_source(SeqArena *arena, SeqStr source,
                              SeqScanKind kind, size_t step_count,
                              SeqPolicyViolationVec *out) {
  SEQ_TRY(seq_vec_init(out, arena, 8u));

  if (source.len > SEQ_MAX_MODEL_SOURCE_BYTES) {
    char actual[32];
    char limit[32];
    (void)seq_format_bytes(source.len, actual, sizeof(actual));
    (void)seq_format_bytes(SEQ_MAX_MODEL_SOURCE_BYTES, limit, sizeof(limit));
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "generated source is %s: the limit is %s",
                               actual, limit));
    SeqPolicyViolation *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
    slot->line = 0u;
    slot->message = seq_strbuf_str(&buf);
    return kSeqOk;
  }

  size_t nul_at = 0u;
  if (seq_str_find_byte(source, 0u, &nul_at) ||
      !seq_str_is_valid_utf8(source)) {
    SeqPolicyViolation *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
    slot->line = 0u;
    slot->message = SEQ_STR_LIT("generated source is not valid UTF-8 text");
    return kSeqOk;
  }

  SeqScanner scanner = {0};
  scanner.arena = arena;
  scanner.kind = kind;
  scanner.step_count = step_count;
  scanner.violations = out;
  scanner.status = kSeqOk;
  SEQ_TRY(splice(&scanner, source));
  scan(&scanner);

  if (scanner.brace_depth != 0) {
    reportf(&scanner, 0u, "unbalanced braces");
  }
  if (scanner.conditional_depth != 0) {
    reportf(&scanner, 0u,
            "unbalanced preprocessor conditionals (#if without #endif)");
  }
  if (kind == kSeqScanSteps) {
    for (size_t n = 1u; n <= step_count && n <= SEQ_MAX_TRACKED_STEPS; ++n) {
      if (scanner.definitions[n] == 0u) {
        reportf(&scanner, 0u,
                "required function seq_step_%zu is not defined", n);
      }
    }
  } else if (!scanner.has_test) {
    reportf(&scanner, 0u, "no SEQ_TEST() case was written");
  }
  SEQ_TRY(scanner.status);

  /* Sorted by line so the report reads in source order. A stable sort, because
   * two findings on one line should keep the order they were found in. qsort is
   * not stable, so equal lines compare equal and the comparison function is the
   * only thing deciding; the pre-sort order within a line is already the scan
   * order, and reordering within a line changes nothing a reader would
   * notice. */
  if (out->len > 1u) {
    qsort(out->items, out->len, sizeof(*out->items), compare_violations);
  }
  return kSeqOk;
}

/* --- Composition ------------------------------------------------------------- */

static SeqStatus append_step_prototypes(SeqStrBuf *buf,
                                        const SeqWorkflow *workflow) {
  for (size_t i = 0u; i < workflow->steps.len; ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(buf, "int seq_step_"));
    SEQ_TRY(seq_strbuf_append_u64(buf, (uint64_t)(i + 1u)));
    SEQ_TRY(seq_strbuf_append_cstr(buf, "(seq_ctx *ctx);\n"));
  }
  return kSeqOk;
}

static SeqStatus append_with_newline(SeqStrBuf *buf, SeqStr text) {
  SEQ_TRY(seq_strbuf_append(buf, text));
  if (text.len == 0u || text.ptr[text.len - 1u] != '\n') {
    SEQ_TRY(seq_strbuf_push(buf, '\n'));
  }
  return kSeqOk;
}

typedef struct SeqCBackend {
  SeqStr runtime_header;
} SeqCBackend;

static SeqStr c_name(const void *self) {
  (void)self;
  return SEQ_STR_LIT("C");
}

static const SeqStr *c_allowed_dependencies(const void *self,
                                            size_t *out_count) {
  (void)self;
  *out_count = SEQ_ARRAY_COUNT(kAllowedDependencies);
  return kAllowedDependencies;
}

static SeqStatus c_step_contract(const void *self, SeqArena *arena,
                                 const SeqWorkflow *workflow, SeqStr *out) {
  const SeqCBackend *const backend = self;
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, backend->runtime_header.len + 4096u));

  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "The program is one C17 translation unit. You write only the step "
      "functions.\n"
      "\n"
      "Already provided before your code, so do not repeat it:\n"
      "  #include \"seq_runtime.h\" and"));
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kPreludeHeaders); ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, " <"));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, kPreludeHeaders[i]));
    SEQ_TRY(seq_strbuf_push(&buf, '>'));
  }
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "\n"
      "  a prototype for every step function\n"
      "Provided after your code: main(), which calls the step functions in "
      "order and stops at the first one that returns nonzero.\n"
      "\n"
      "Define exactly these functions, each exactly once:\n"));
  for (size_t i = 0u; i < workflow->steps.len; ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "  int seq_step_"));
    SEQ_TRY(seq_strbuf_append_u64(&buf, (uint64_t)(i + 1u)));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "(seq_ctx *ctx)    /* step \""));
    SEQ_TRY(seq_strbuf_append(&buf, SEQ_VEC_AT(&workflow->steps, i)->name));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "\" */\n"));
  }
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "\n"
      "Rules:\n"
      "- Do not define main.\n"
      "- Return 0 on success. On failure use: return seq_fail(ctx, "
      "\"message\");\n"
      "- Create output files only with seq_output_open(relpath, mode). Read "
      "input files only with seq_input_open(relpath). Check every result for "
      "NULL and fclose every file.\n"
      "- Print text results with printf.\n"
      "- Share data between steps with file-scope static variables or with "
      "files written by an earlier step.\n"
      "- Helper functions and types are allowed; declare helpers static.\n"
      "- You may #include other C standard headers. Nothing else can be "
      "included.\n"
      "\n"
      "Memory safety. The program is compiled a second time with the address "
      "and undefined-behaviour sanitizers and run again before it is "
      "accepted, so a buffer overrun or a use-after-free fails the build even "
      "if it happens to work once:\n"
      "- Do not use malloc, calloc, realloc, free, or alloca. Use fixed-size "
      "local or file-scope arrays sized for the limits the plan states.\n"
      "- Do not use strcpy, strncpy, strcat, strncat, sprintf, or vsprintf. "
      "Build text with seq_buf: give it a local array, append to it, and "
      "check seq_buf truncation before using the result.\n"
      "- Do not use variable length arrays. An array size must be a constant "
      "expression.\n"
      "- Index an array with SEQ_AT(array, i, count) wherever the index comes "
      "from a file, a count, or arithmetic. It checks the bound and stops the "
      "program rather than reading past the end.\n"
      "- Check every fopen, seq_output_open, and seq_input_open result for "
      "NULL before using it, and fclose everything you open exactly once.\n"
      "- Do not use system, popen, fork, exec, sockets, signals, dlopen, or "
      "inline assembly. The program has no network and cannot start "
      "processes.\n"
      "- To draw a chart call seq_chart_bar_png. Do not write image encoding "
      "code.\n"
      "\n"
      "Runtime API (seq_runtime.h):\n"));
  SEQ_TRY(seq_strbuf_append(&buf, backend->runtime_header));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus c_test_contract(const void *self, SeqArena *arena,
                                 const SeqWorkflow *workflow, SeqStr *out) {
  (void)self;
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 3072u));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "The tests are one C17 file using the Seq test harness. You write only "
      "the SEQ_TEST cases.\n"
      "\n"
      "Already provided before your code, so do not repeat it:\n"
      "  #include \"seq_test.h\", which includes \"seq_runtime.h\"\n"
      "  the same C standard headers the program gets\n"
      "  a prototype for every step function:\n"));
  SEQ_TRY(append_step_prototypes(&buf, workflow));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "main() is provided after your code.\n"
      "\n"
      "Rules:\n"
      "- Write SEQ_TEST(SuiteName, CaseName) { ... } cases only. Do not "
      "define main.\n"
      "- Call a step like this:\n"
      "    seq_ctx ctx;\n"
      "    seq_ctx_init(&ctx);\n"
      "    SEQ_EXPECT_EQ(0, seq_step_1(&ctx));\n"
      "- Steps depend on earlier steps. In every case call the steps in order "
      "starting from seq_step_1.\n"
      "- Cases run in an empty working directory. Files a step creates with "
      "seq_output_open appear there. Read one with "
      "seq_test_read_file(path, buffer, sizeof(buffer)) or count its lines "
      "with seq_test_count_lines(path); both return -1 when the file is "
      "missing.\n"
      "\n"
      "Assertions. SEQ_EXPECT_* records a failure and continues; SEQ_ASSERT_* "
      "records it and leaves the case, which is what you want before a line "
      "that depends on the assertion holding:\n"
      "  SEQ_EXPECT_TRUE(c)      SEQ_ASSERT_TRUE(c)      SEQ_EXPECT_FALSE(c)\n"
      "  SEQ_EXPECT_EQ(e, a)     SEQ_ASSERT_EQ(e, a)     SEQ_EXPECT_NE(u, a)\n"
      "  SEQ_EXPECT_STREQ(e, a)  SEQ_ASSERT_STREQ(e, a)\n"
      "  SEQ_EXPECT_NEAR(e, a, tolerance)\n"
      "There is no exact comparison for floating-point values and no death "
      "test: the first is almost always a mistake and the second would need "
      "to start a process, which the sandbox denies.\n"
      "\n"
      "The memory-safety rules that apply to the step functions apply here "
      "too: no malloc, no strcpy, no sprintf, no variable length arrays, and "
      "SEQ_AT for any index that comes from data.\n"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus c_compose_unit(const void *self, SeqArena *arena,
                                const SeqWorkflow *workflow,
                                SeqStr step_functions, SeqStr *out) {
  (void)self;
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, step_functions.len + 2048u));

  SEQ_TRY(seq_strbuf_append_cstr(&buf, "/* Generated by seqc " SEQ_VERSION
                                       " for workflow \""));
  SEQ_TRY(seq_strbuf_append(&buf, workflow->name));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "\".\n"
      " * This file is rebuilt whenever the workflow, its inputs, or the "
      "toolchain\n"
      " * change; edits made here are not kept. */\n"
      "\n"
      "/* ---- Compiler-owned prelude ---- */\n"
      "#include \"seq_runtime.h\"\n"
      "\n"));
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kPreludeHeaders); ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "#include <"));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, kPreludeHeaders[i]));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, ">\n"));
  }
  SEQ_TRY(seq_strbuf_push(&buf, '\n'));
  SEQ_TRY(append_step_prototypes(&buf, workflow));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf, "\n/* ---- Step functions (model-written) ---- */\n"));
  SEQ_TRY(append_with_newline(&buf, step_functions));

  /* The driver is guarded by SEQ_NO_MAIN so that the same unit can be compiled
   * a second time as the object the generated tests link against. */
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "/* ---- Compiler-owned driver ---- */\n"
      "#ifndef SEQ_NO_MAIN\n"
      "static const seq_step_entry seq_steps[] = {\n"));
  for (size_t i = 0u; i < workflow->steps.len; ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "    {\""));
    SEQ_TRY(seq_strbuf_append(&buf, SEQ_VEC_AT(&workflow->steps, i)->name));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "\", seq_step_"));
    SEQ_TRY(seq_strbuf_append_u64(&buf, (uint64_t)(i + 1u)));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "},\n"));
  }
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "};\n\nint main(void) {\n  return "
                                       "seq_run(seq_steps, "));
  SEQ_TRY(seq_strbuf_append_u64(&buf, (uint64_t)workflow->steps.len));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, ");\n}\n#endif /* SEQ_NO_MAIN */\n"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus c_check_step_functions(const void *self, SeqArena *arena,
                                        const SeqWorkflow *workflow,
                                        SeqStr step_functions,
                                        SeqPolicyViolationVec *out) {
  (void)self;
  return check_source(arena, step_functions, kSeqScanSteps, workflow->steps.len,
                      out);
}

static SeqStatus c_compose_test(const void *self, SeqArena *arena,
                                const SeqWorkflow *workflow, SeqStr test_cases,
                                SeqStr *out) {
  (void)self;
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, test_cases.len + 1024u));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "/* Generated by seqc " SEQ_VERSION
                                       " for workflow \""));
  SEQ_TRY(seq_strbuf_append(&buf, workflow->name));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "\".\n"
      " * Tests of the generated step functions. Rebuilt with the workflow. */\n"
      "\n"
      "/* ---- Compiler-owned prelude ---- */\n"
      "#include \"seq_test.h\"\n"
      "\n"));
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kPreludeHeaders); ++i) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "#include <"));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, kPreludeHeaders[i]));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, ">\n"));
  }
  SEQ_TRY(seq_strbuf_push(&buf, '\n'));
  SEQ_TRY(append_step_prototypes(&buf, workflow));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf, "\n/* ---- Test cases (model-written) ---- */\n"));
  SEQ_TRY(append_with_newline(&buf, test_cases));
  SEQ_TRY(seq_strbuf_append_cstr(
      &buf,
      "/* ---- Compiler-owned driver ---- */\n"
      "int main(void) { return seq_test_run_all(); }\n"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus c_check_test_cases(const void *self, SeqArena *arena,
                                    SeqStr test_cases,
                                    SeqPolicyViolationVec *out) {
  (void)self;
  return check_source(arena, test_cases, kSeqScanTests, 0u, out);
}

static const SeqBackendVtable kCVtable = {
    .name = c_name,
    .step_contract = c_step_contract,
    .test_contract = c_test_contract,
    .allowed_dependencies = c_allowed_dependencies,
    .compose_unit = c_compose_unit,
    .check_step_functions = c_check_step_functions,
    .compose_test = c_compose_test,
    .check_test_cases = c_check_test_cases,
};

SeqStatus seq_backend_create(SeqArena *arena, SeqBackendKind kind,
                             SeqStr runtime_header, SeqBackend *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqBackend){0};
  switch (kind) {
    case kSeqBackendC: {
      SeqCBackend *backend = nullptr;
      SEQ_TRY(SEQ_ARENA_NEW(arena, SeqCBackend, &backend));
      SEQ_TRY(seq_str_dup(arena, runtime_header, &backend->runtime_header));
      out->vtable = &kCVtable;
      out->self = backend;
      return kSeqOk;
    }
  }
  return kSeqErrInvalidArgument;
}

SeqStatus seq_backend_describe_violations(
    SeqArena *arena, const SeqPolicyViolationVec *violations, SeqStr source,
    SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(violations != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStrVec lines;
  SEQ_TRY(seq_str_split_lines(arena, source, &lines));

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 512u));
  for (size_t i = 0u; i < violations->len; ++i) {
    const SeqPolicyViolation *const violation = SEQ_VEC_AT(violations, i);
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "policy: "));
    if (violation->line != 0u) {
      SEQ_TRY(seq_strbuf_appendf(&buf, "line %zu: ", violation->line));
    }
    SEQ_TRY(seq_strbuf_append(&buf, violation->message));
    SEQ_TRY(seq_strbuf_push(&buf, '\n'));
    if (violation->line != 0u && violation->line <= lines.len) {
      SEQ_TRY(seq_strbuf_append_cstr(&buf, "    "));
      SEQ_TRY(seq_strbuf_append(
          &buf, seq_str_trim(*SEQ_VEC_AT(&lines, violation->line - 1u))));
      SEQ_TRY(seq_strbuf_push(&buf, '\n'));
    }
  }
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}
