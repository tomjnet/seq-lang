/* The generated-test harness: registration, assertions, and the driver.
 *
 * Output is Google Test's console format, byte for byte in the parts the
 * supervisor reads ("[       OK ] Suite.Name (0 ms)" and "[  FAILED  ] ...").
 * That is deliberate: retiring Google Test should not also mean rewriting the
 * supervisor's parser and the tests that cover it. The format is a contract
 * with src/execution/execution.c, not an accident.
 */

#define _POSIX_C_SOURCE 200809L

#include "seq_test.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "seq_internal.h"

/* Registration happens from constructors before main, so the table is fixed
 * rather than grown: a generated test file with more than this many cases is
 * not something the prompt asks for, and a bounded table needs no allocator in
 * a program whose whole point is to be memory safe. */
#define SEQ_TEST_MAX_CASES 256

typedef struct seq_test_case {
  const char* suite;
  const char* name;
  seq_test_fn fn;
} seq_test_case;

static seq_test_case g_cases[SEQ_TEST_MAX_CASES];
static int g_case_count = 0;
static int g_overflowed = 0;
/* Failures recorded by the case that is currently running. */
static int g_current_failures = 0;

void seq_test_register(const char* suite, const char* name, seq_test_fn fn) {
  if (g_case_count >= SEQ_TEST_MAX_CASES) {
    g_overflowed = 1;
    return;
  }
  g_cases[g_case_count].suite = suite;
  g_cases[g_case_count].name = name;
  g_cases[g_case_count].fn = fn;
  ++g_case_count;
}

void seq_test_fail(const char* file, int line, const char* format, ...) {
  va_list args;

  ++g_current_failures;
  printf("%s:%d: Failure\n  ", file, line);
  va_start(args, format);
  vprintf(format, args);
  va_end(args);
  printf("\n");
}

int seq_test_streq(const char* expected, const char* actual) {
  if (expected == NULL || actual == NULL) {
    return expected == actual;
  }
  return strcmp(expected, actual) == 0;
}

long seq_test_read_file(const char* relpath, char* buffer, size_t capacity) {
  FILE* file;
  size_t got;

  if (buffer == NULL || capacity == 0) {
    return -1;
  }
  buffer[0] = '\0';
  if (!seq_path_is_safe(relpath)) {
    return -1;
  }
  file = fopen(relpath, "rb");
  if (file == NULL) {
    return -1;
  }
  got = fread(buffer, 1, capacity - 1, file);
  fclose(file);
  buffer[got] = '\0';
  return (long)got;
}

long seq_test_count_lines(const char* relpath) {
  FILE* file;
  long lines = 0;
  int c;
  int last = '\n';

  if (!seq_path_is_safe(relpath)) {
    return -1;
  }
  file = fopen(relpath, "rb");
  if (file == NULL) {
    return -1;
  }
  while ((c = fgetc(file)) != EOF) {
    if (c == '\n') {
      ++lines;
    }
    last = c;
  }
  fclose(file);
  /* A final line without a newline still counts. */
  if (last != '\n') {
    ++lines;
  }
  return lines;
}

int seq_test_run_all(void) {
  int failed = 0;
  int i;

  printf("[==========] Running %d test%s.\n", g_case_count,
         g_case_count == 1 ? "" : "s");
  if (g_overflowed) {
    printf("[  FAILED  ] seq_test.Registration\n");
    printf("more than %d test cases were defined; the rest were dropped\n",
           SEQ_TEST_MAX_CASES);
    ++failed;
  }

  for (i = 0; i < g_case_count; ++i) {
    printf("[ RUN      ] %s.%s\n", g_cases[i].suite, g_cases[i].name);
    fflush(stdout);
    g_current_failures = 0;
    g_cases[i].fn();
    if (g_current_failures == 0) {
      printf("[       OK ] %s.%s (0 ms)\n", g_cases[i].suite, g_cases[i].name);
    } else {
      printf("[  FAILED  ] %s.%s (0 ms)\n", g_cases[i].suite, g_cases[i].name);
      ++failed;
    }
    fflush(stdout);
  }

  printf("[==========] %d test%s ran.\n", g_case_count,
         g_case_count == 1 ? "" : "s");
  printf("[  PASSED  ] %d test%s.\n", g_case_count - failed,
         g_case_count - failed == 1 ? "" : "s");
  if (failed != 0) {
    printf("[  FAILED  ] %d test%s.\n", failed, failed == 1 ? "" : "s");
  }
  fflush(stdout);
  return failed == 0 ? 0 : 1;
}
