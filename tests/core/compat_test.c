/* Exercises every spelling src/core/compat.h defines.
 *
 * This test exists to catch a toolchain problem at build time rather than
 * halfway through a module port. If the dialect is wrong, an attribute is
 * unavailable, or an overflow builtin is missing, this fails to compile under
 * the project's warning set, which is the point: most of what compat.h
 * provides cannot fail at run time, only at compile time.
 */
#include "core/compat.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond)                                                      \
  do {                                                                   \
    if (!(cond)) {                                                       \
      (void)fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__,       \
                    __LINE__, #cond);                                    \
      ++failures;                                                        \
    }                                                                    \
  } while (0)

/* SEQ_NODISCARD must be accepted on a declaration and a definition. */
SEQ_NODISCARD static int returns_value(void);
static int returns_value(void) { return 7; }

SEQ_PRINTF_LIKE(2, 3) static int format_into(char *buf, const char *fmt, ...);

static int format_into(char *buf, const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  const int written = vsnprintf(buf, 32, fmt, args);
  va_end(args);
  return written;
}

/* Ownership annotations must be accepted in a prototype and carry no meaning
 * of their own. The parameter is borrowed; the length is returned. */
static size_t borrowed_length(SEQ_BORROWED const char *text) {
  return text == nullptr ? 0u : strlen(text);
}

static void check_attributes(void) {
  SEQ_MAYBE_UNUSED const int deliberately_unused = 1;
  CHECK(returns_value() == 7);

  char buf[32];
  CHECK(format_into(buf, "%d-%s", 42, "ok") == 5);
  CHECK(strcmp(buf, "42-ok") == 0);

  CHECK(borrowed_length("abcd") == 4u);
  CHECK(borrowed_length(nullptr) == 0u);
}

static void check_fallthrough(void) {
  int reached = 0;
  for (int value = 1; value <= 3; ++value) {
    switch (value) {
      case 1:
        reached |= 1;
        SEQ_FALLTHROUGH;
      case 2:
        reached |= 2;
        break;
      default:
        reached |= 4;
        break;
    }
  }
  /* 1 falls into 2, 2 sets 2, 3 hits default. */
  CHECK(reached == (1 | 2 | 4));
}

static void check_overflow_builtins(void) {
  size_t out = 0;

  CHECK(!SEQ_MUL_OVERFLOW((size_t)3, (size_t)4, &out));
  CHECK(out == 12u);
  CHECK(!SEQ_ADD_OVERFLOW(out, (size_t)1, &out));
  CHECK(out == 13u);
  CHECK(!SEQ_SUB_OVERFLOW(out, (size_t)3, &out));
  CHECK(out == 10u);

  /* The cases that matter: these must report overflow, not wrap silently. */
  CHECK(SEQ_MUL_OVERFLOW(SIZE_MAX, (size_t)2, &out));
  CHECK(SEQ_ADD_OVERFLOW(SIZE_MAX, (size_t)1, &out));
  CHECK(SEQ_SUB_OVERFLOW((size_t)0, (size_t)1, &out));

  int signed_out = 0;
  CHECK(SEQ_ADD_OVERFLOW(INT_MAX, 1, &signed_out));
  CHECK(SEQ_SUB_OVERFLOW(INT_MIN, 1, &signed_out));
  CHECK(!SEQ_ADD_OVERFLOW(INT_MAX - 1, 1, &signed_out));
  CHECK(signed_out == INT_MAX);
}

static void check_dialect(void) {
  /* Everything below compiles only in C23, which is the whole reason compat.h
   * insists on it. That this function compiles at all is the regression test
   * for the dialect flag; the runtime checks only guard against a shim that
   * compiles but behaves wrongly. */
  /* cppcheck-suppress constVariablePointer
   * Deliberately not const: the point is that `nullptr` converts to a plain
   * object pointer, which is what a C17 build cannot do. Making it const would
   * test a different conversion. */
  void *null_pointer = nullptr;
  CHECK(null_pointer == nullptr);

  bool flag = true;
  CHECK(flag);
  flag = false;
  CHECK(!flag);

  typeof(flag) copied = flag;
  CHECK(copied == flag);

  enum fixed : unsigned char { kFixedValue = 200 };
  CHECK((unsigned)kFixedValue == 200u);

  struct pair {
    int first;
    int second;
  };
  const struct pair empty = {};
  CHECK(empty.first == 0 && empty.second == 0);
}

int main(void) {
  check_attributes();
  check_fallthrough();
  check_overflow_builtins();
  check_dialect();

  if (failures != 0) {
    (void)fprintf(stderr, "compat_test: %d check(s) failed\n", failures);
    return 1;
  }
  (void)printf("compat_test: all checks passed\n");
  return 0;
}
