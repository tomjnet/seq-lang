/* Seq generated-test contract, part of runtime version 2.
 *
 * A generated test file is one C17 translation unit. It defines test cases
 * with SEQ_TEST and the compiler supplies main(), which runs them in
 * definition order and reports each one in Google Test's console format, so
 * the supervisor's parser is unchanged.
 *
 * This replaces Google Test, which was retired in M10 because the project
 * permits no C++ anywhere (docs/decisions.md). What that costs is real and
 * worth stating: there are no fixtures, no parameterized tests, no matchers,
 * and no death tests. What it buys is that generated tests are C and are
 * therefore subject to the same memory-safety policy as generated step
 * functions, which under Google Test they escaped entirely.
 *
 * There is deliberately no death-test equivalent. A death test has to start a
 * process, and the run sandbox denies that; under Google Test the policy check
 * had to reject the macros by name, which only worked because they were
 * spelled recognizably.
 */
#ifndef SEQ_TEST_H_
#define SEQ_TEST_H_

#include <stddef.h>

#include "seq_runtime.h"

#define SEQ_TEST_VERSION 2

/* --- Declaring a case ------------------------------------------------------
 *
 *   SEQ_TEST(Files, TotalIsFifteen) {
 *     seq_ctx ctx;
 *     seq_ctx_init(&ctx);
 *     SEQ_ASSERT_EQ(0, seq_step_1(&ctx));
 *     SEQ_EXPECT_EQ(15, read_total());
 *   }
 *
 * Registration is a constructor rather than a static list, so a case needs no
 * mention anywhere else. The suite and case names are what the supervisor
 * reports, joined with a dot, which is why they are stringified here. */

typedef void (*seq_test_fn)(void);

/* Registers one case. Called from the generated constructors below. */
void seq_test_register(const char *suite, const char *name, seq_test_fn fn);

#define SEQ_TEST(suite_name, case_name)                                     \
  static void seq_test_body_##suite_name##_##case_name(void);               \
  __attribute__((constructor)) static void                                  \
      seq_test_init_##suite_name##_##case_name(void) {                      \
    seq_test_register(#suite_name, #case_name,                             \
                      seq_test_body_##suite_name##_##case_name);            \
  }                                                                         \
  static void seq_test_body_##suite_name##_##case_name(void)

/* --- Assertions ------------------------------------------------------------
 *
 * EXPECT records a failure and continues; ASSERT records it and leaves the
 * case. The split matters in a generated test: a wrong ASSERT stops the case
 * before a later line dereferences something the assertion was guarding. */

/* Records a failure in the running case. Returns nothing; the ASSERT macros
 * return from the case themselves. */
void seq_test_fail(const char *file, int line, const char *format, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

#define SEQ_EXPECT_TRUE(condition)                                        \
  do {                                                                    \
    if (!(condition)) {                                                   \
      seq_test_fail(__FILE__, __LINE__, "expected true: %s", #condition);  \
    }                                                                     \
  } while (0)

#define SEQ_ASSERT_TRUE(condition)                                        \
  do {                                                                    \
    if (!(condition)) {                                                   \
      seq_test_fail(__FILE__, __LINE__, "expected true: %s", #condition);  \
      return;                                                             \
    }                                                                     \
  } while (0)

#define SEQ_EXPECT_FALSE(condition) SEQ_EXPECT_TRUE(!(condition))
#define SEQ_ASSERT_FALSE(condition) SEQ_ASSERT_TRUE(!(condition))

/* Integer comparison. Both sides are widened to long long and printed, so a
 * failure says what the values were rather than only that they differed. */
#define SEQ_EXPECT_EQ(expected, actual)                                      \
  do {                                                                       \
    const long long seq_e_ = (long long)(expected);                          \
    const long long seq_a_ = (long long)(actual);                            \
    if (seq_e_ != seq_a_) {                                                   \
      seq_test_fail(__FILE__, __LINE__, "%s: expected %lld, got %lld",        \
                    #actual, seq_e_, seq_a_);                                \
    }                                                                        \
  } while (0)

#define SEQ_ASSERT_EQ(expected, actual)                                      \
  do {                                                                       \
    const long long seq_e_ = (long long)(expected);                          \
    const long long seq_a_ = (long long)(actual);                            \
    if (seq_e_ != seq_a_) {                                                   \
      seq_test_fail(__FILE__, __LINE__, "%s: expected %lld, got %lld",        \
                    #actual, seq_e_, seq_a_);                                \
      return;                                                                \
    }                                                                        \
  } while (0)

#define SEQ_EXPECT_NE(unexpected, actual)                                    \
  do {                                                                       \
    const long long seq_u_ = (long long)(unexpected);                        \
    const long long seq_a_ = (long long)(actual);                            \
    if (seq_u_ == seq_a_) {                                                   \
      seq_test_fail(__FILE__, __LINE__, "%s: expected anything but %lld",     \
                    #actual, seq_u_);                                        \
    }                                                                        \
  } while (0)

/* Floating-point comparison with an explicit tolerance. There is no
 * exact-equality form on purpose: an exact comparison of two computed doubles
 * is almost always a mistake, and a generated test that makes one would fail
 * for reasons that have nothing to do with the program. */
#define SEQ_EXPECT_NEAR(expected, actual, tolerance)                         \
  do {                                                                       \
    const double seq_e_ = (double)(expected);                                \
    const double seq_a_ = (double)(actual);                                  \
    const double seq_t_ = (double)(tolerance);                               \
    const double seq_d_ = seq_e_ > seq_a_ ? seq_e_ - seq_a_ : seq_a_ - seq_e_; \
    if (!(seq_d_ <= seq_t_)) {                                               \
      seq_test_fail(__FILE__, __LINE__, "%s: expected %g +/- %g, got %g",     \
                    #actual, seq_e_, seq_t_, seq_a_);                        \
    }                                                                        \
  } while (0)

/* String comparison. A null pointer on either side is a failure rather than a
 * crash, which is the whole reason this is a function and not strcmp. */
int seq_test_streq(const char *expected, const char *actual);

#define SEQ_EXPECT_STREQ(expected, actual)                                   \
  do {                                                                       \
    if (!seq_test_streq((expected), (actual))) {                              \
      seq_test_fail(__FILE__, __LINE__, "%s: expected \"%s\", got \"%s\"",     \
                    #actual, (expected) != NULL ? (expected) : "(null)",       \
                    (actual) != NULL ? (actual) : "(null)");                   \
    }                                                                        \
  } while (0)

#define SEQ_ASSERT_STREQ(expected, actual)                                   \
  do {                                                                       \
    if (!seq_test_streq((expected), (actual))) {                              \
      seq_test_fail(__FILE__, __LINE__, "%s: expected \"%s\", got \"%s\"",     \
                    #actual, (expected) != NULL ? (expected) : "(null)",       \
                    (actual) != NULL ? (actual) : "(null)");                   \
      return;                                                                \
    }                                                                        \
  } while (0)

/* --- Reading a file, for checking what a step wrote -------------------------
 *
 * Google Test gave generated tests std::ifstream. These two replace the only
 * two things the fixtures used it for, and both are bounded: a test that reads
 * a file a step was supposed to write must not be the thing that runs out of
 * memory. */

/* Reads up to `capacity - 1` bytes of `relpath` into `buffer` and terminates
 * it. Returns the number of bytes read, or -1 when the file cannot be opened.
 * Same path rules as seq_output_open. */
long seq_test_read_file(const char *relpath, char *buffer, size_t capacity);

/* Number of newline-terminated lines in `relpath`, or -1 when it cannot be
 * opened. A final line without a newline still counts. */
long seq_test_count_lines(const char *relpath);

/* --- The driver -------------------------------------------------------------
 *
 * Supplied by the compiler-owned prelude; a generated test file must not
 * define main. Runs every registered case in definition order, prints the
 * Google Test console format the supervisor parses, and returns 0 when every
 * case passed. */
int seq_test_run_all(void);

#endif /* SEQ_TEST_H_ */
