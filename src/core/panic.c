#include "core/panic.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

/* Not thread-safe, and deliberately so: seqc is single-threaded (see
 * docs/decisions.md) and the hook exists only for tests. If seqc ever becomes
 * threaded, this is one of the places that has to change. */
static SeqPanicHook g_panic_hook = nullptr;

SeqPanicHook seq_panic_set_hook(SeqPanicHook hook) {
  const SeqPanicHook previous = g_panic_hook;
  g_panic_hook = hook;
  return previous;
}

void seq_panic(const char *file, int line, const char *function,
               const char *format, ...) {
  char message[512];
  va_list args;

  va_start(args, format);
  /* vsnprintf truncates rather than overruns, and a truncated panic message is
   * better than no panic. The return value is deliberately ignored: there is
   * nothing useful to do about a formatting failure while already aborting. */
  (void)vsnprintf(message, sizeof(message), format, args);
  va_end(args);

  if (g_panic_hook != nullptr) {
    g_panic_hook(message);
    /* A hook that returns has not done its job; it is supposed to longjmp or
     * exit. Falling through to abort() is the safe response, because the
     * invariant that triggered the panic still does not hold. */
  }

  (void)fprintf(stderr, "seqc: %s:%d: %s: %s\n", file, line, function,
                message);
  (void)fflush(stderr);
  abort();
}
