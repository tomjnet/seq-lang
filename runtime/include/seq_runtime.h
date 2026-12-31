/* Seq runtime contract, version 2.
 *
 * A generated program is one C17 translation unit. It defines one function
 * per workflow step, named by 1-based source order:
 *
 *   int seq_step_1(seq_ctx *ctx);   returns 0 on success, nonzero on failure
 *
 * The compiler supplies main(); the program must not define it. The program
 * runs with the output staging directory as its working directory, with no
 * arguments, no network, and no ability to start other processes. Steps
 * share data through file-scope static variables or through files.
 *
 * Version 2, added in M10, changes two things:
 *
 *   - Generated tests are C against seq_test.h, not C++ against Google Test.
 *   - Dynamic memory and string building go through the bounded primitives
 *     below. `malloc`, `strcpy`, `strcat`, `sprintf`, `alloca`, and variable
 *     length arrays are rejected by the memory-safety policy, and these are
 *     what the repair message points at. The rules are the ones in
 *     docs/memory-model.md: the same model applies to the C seqc writes and
 *     the C it asks a model to write, because nobody reviews the second.
 */
#ifndef SEQ_RUNTIME_H_
#define SEQ_RUNTIME_H_

#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SEQ_RUNTIME_VERSION 2

/* Exit status of the program when a step fails. */
#define SEQ_EXIT_STEP_FAILED 70

#define SEQ_MESSAGE_MAX 256

/* Per-step context. Step functions pass it to seq_fail(). */
typedef struct seq_ctx {
  int step_index;        /* 1-based index of the running step */
  const char* step_name; /* step name from the workflow source */
  char message[SEQ_MESSAGE_MAX];
} seq_ctx;

/* Opens an output file. relpath is relative to the output directory; an
 * absolute path or a ".." component is rejected. Missing parent directories
 * are created. mode is an fopen() mode. Returns NULL on failure. */
FILE* seq_output_open(const char* relpath, const char* mode);

/* Opens a file from the project's input/ directory for reading. Inputs are
 * read-only. Returns NULL on failure. */
FILE* seq_input_open(const char* relpath);

/* Records a printf-style error message for the current step and returns 1,
 * so a step can fail with:  return seq_fail(ctx, "cannot open %s", name); */
int seq_fail(seq_ctx* ctx, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* Renders a labelled bar chart as a PNG image at relpath (same path rules as
 * seq_output_open). labels[i] names values[i]; count is 1 to 32. Returns 0 on
 * success and nonzero on failure. */
int seq_chart_bar_png(const char* relpath, const char* title,
                      const char* const* labels, const double* values,
                      int count);

/* ---- Bounded text and arrays (version 2) ----------------------------------
 *
 * A generated program needs to build strings and collect values, and the two
 * ordinary ways of doing that in C are the two that go wrong: `strcpy` into a
 * fixed buffer and `malloc` with an unchecked size. These four replace both.
 *
 * Every one of them is bounded by a capacity the caller states, every one of
 * them reports truncation rather than hiding it, and none of them allocates.
 * A step that needs more than its buffer holds has to say so, which is the
 * point: silently writing half a result is worse than failing. */

/* A fixed-capacity text buffer over storage the caller owns, usually a local
 * array. `truncated` latches: once anything has been dropped it stays set, so
 * a step can check once at the end instead of after every append. */
typedef struct seq_buf {
  char* data;
  size_t capacity; /* Including the terminator. */
  size_t length;
  int truncated;
} seq_buf;

/* Binds `storage` of `capacity` bytes and writes an empty string into it.
 * Returns 0 on success, nonzero when `storage` is null or `capacity` is 0.
 *
 *   char storage[256];
 *   seq_buf line;
 *   if (seq_buf_init(&line, storage, sizeof(storage)) != 0) { ... }
 */
int seq_buf_init(seq_buf* buf, char* storage, size_t capacity);

/* Appends text, stopping at the capacity. Returns 0 when everything fit and
 * nonzero when anything was dropped. */
int seq_buf_append(seq_buf* buf, const char* text);

/* printf-style append with the same contract. */
int seq_buf_appendf(seq_buf* buf, const char* format, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* The accumulated text, always terminated, never null for an initialized
 * buffer. */
const char* seq_buf_str(const seq_buf* buf);

/* A checked index into an array of `count` elements. Returns `index` when it
 * is in range; otherwise prints the position and aborts.
 *
 * Aborting is deliberate and is the one place a generated program is allowed
 * to end abruptly: the alternative is reading past the end, and the sandbox
 * permits a process to signal itself precisely so that this works. The
 * supervisor reports it as SIGABRT with the step it happened in. */
size_t seq_index(size_t index, size_t count, const char* file, int line);

#define SEQ_AT(array, index, count) \
  ((array)[seq_index((index), (count), __FILE__, __LINE__)])

/* ---- Used by compiler-owned code and by tests, not by step functions. ---- */

typedef int (*seq_step_fn)(seq_ctx* ctx);

typedef struct seq_step_entry {
  const char* name;
  seq_step_fn fn;
} seq_step_entry;

/* Prepares a context for calling a step function directly, as tests do. */
void seq_ctx_init(seq_ctx* ctx);

/* Runs the steps in order, reports each one, and stops at the first failure.
 * Returns the process exit status. */
int seq_run(const seq_step_entry* steps, int count);

#ifdef __cplusplus
}
#endif

#endif /* SEQ_RUNTIME_H_ */
