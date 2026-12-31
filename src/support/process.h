/* Process execution, the sandbox, file locking, and the HTTP client.
 *
 * This is the C replacement for support/process.hpp. The C++ beside it is
 * frozen until its last caller is ported in M9; see docs/decisions.md.
 *
 * The sandbox is the security boundary of this project. Everything else in
 * seqc is a contract check that a cooperating program would honour anyway, and
 * the hygiene scan in the C backend is explicitly not a boundary. Here the
 * kernel refuses, so a generated program that has been talked into reading
 * /etc/passwd gets EACCES rather than a warning. docs/security.md.
 *
 * Four things differ from the C++ shape, and each is a consequence of the
 * memory model rather than a preference:
 *
 *   - Every result lives in an arena the caller supplies. A SeqProcessResult
 *     borrows from that arena and is valid until it is released.
 *   - An absent sandbox is a null `sandbox` pointer rather than an optional.
 *   - Live output is a bool per stream, not a stream object. Every caller
 *     wanted the supervisor's own stdout or stderr, and a bool cannot be
 *     confused with descriptor 0 the way an `int` default would.
 *   - SeqFileLock and SeqBackgroundProcess are linear handles closed exactly
 *     once, in the sense docs/memory-model.md describes, not RAII objects.
 */
#ifndef SEQ_SUPPORT_PROCESS_H_
#define SEQ_SUPPORT_PROCESS_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "support/util.h"

/* --- Policy ---------------------------------------------------------------
 *
 * The filesystem view of a sandboxed child. Everything not listed is denied,
 * including the network and signals to other processes, which no policy can
 * grant. Paths are absolute and come from seqc's own configuration, never
 * from a model response or from input/.
 */
typedef struct SeqSandboxPolicy {
  /* Files or directories that may be read. */
  SeqStrVec read_only;
  /* Files or directories that may be read and executed. */
  SeqStrVec read_exec;
  /* Directories in which regular files and subdirectories may be created,
   * read, written, and removed; or single files that may be read and
   * written. */
  SeqStrVec read_write;
  /* The compiler needs to start its own subprocesses; generated programs must
   * not create any process. */
  bool allow_process_creation;
} SeqSandboxPolicy;

/* Initializes the three vectors over `arena`, all empty. */
SEQ_NODISCARD SeqStatus seq_sandbox_policy_init(SEQ_MUT SeqSandboxPolicy *policy,
                                                SEQ_MUT SeqArena *arena);

/* A zero value means "no limit", matching the C++ struct and the settings
 * file, where 0 is how a limit is switched off. */
typedef struct SeqProcessLimits {
  uint64_t cpu_seconds;
  uint64_t wall_seconds;
  uint64_t memory_bytes;
  uint64_t file_bytes;
  /* Combined stdout and stderr. The child is killed when it writes more. */
  uint64_t output_bytes;
} SeqProcessLimits;

typedef struct SeqProcessSpec {
  /* argv[0] must be an absolute path; PATH is never searched. Searching PATH
   * for something seqc is about to run sandboxed would let the environment
   * choose the program. OWASP OS Command Injection. */
  SeqStrVec argv;
  /* Complete environment as NAME=value entries. Nothing is inherited. */
  SeqStrVec env;
  SeqStr cwd;
  /* When non-null the child runs sandboxed. If the sandbox cannot be applied
   * the child is not executed; there is no unsandboxed fallback. */
  SEQ_BORROWED const SeqSandboxPolicy *sandbox;
  SeqProcessLimits limits;
  /* Give the child a pipe on descriptor 3 and collect what it writes there. */
  bool report_pipe;
  /* When non-empty, the child receives this directory, opened read-only, as
   * descriptor 4. */
  SeqStr input_dir;
  /* Copy output to the supervisor's own stdout or stderr as it arrives, in
   * addition to capturing it. */
  bool live_stdout;
  bool live_stderr;
} SeqProcessSpec;

/* Zeroes the spec and initializes argv and env over `arena`. */
SEQ_NODISCARD SeqStatus seq_process_spec_init(SEQ_MUT SeqProcessSpec *spec,
                                              SEQ_MUT SeqArena *arena);

typedef struct SeqProcessResult {
  /* False if the child could not be executed at all; see launch_error. */
  bool launched;
  SeqStr launch_error;
  /* The sandbox could not be applied. Never fall back to running
   * unsandboxed. */
  bool isolation_failure;
  int exit_code;
  /* Nonzero when the child was terminated by a signal. */
  int signal;
  bool timed_out;
  bool output_limit_exceeded;
  bool cancelled;
  SeqStr out;
  SeqStr err;
  SeqStr report;
  double seconds;
} SeqProcessResult;

static inline bool seq_process_succeeded(
    SEQ_BORROWED const SeqProcessResult *result) {
  return result->launched && result->signal == 0 && result->exit_code == 0 &&
         !result->timed_out && !result->output_limit_exceeded &&
         !result->cancelled;
}

/* Runs a child to completion. The child is placed in its own process group and
 * the whole group is killed on timeout, cancellation, or when the child exits.
 *
 * A non-ok status means seqc could not carry the run out: the arena was
 * exhausted while capturing output, or an argument broke the contract. A child
 * that failed to launch, was denied, or exited nonzero is kSeqOk with the
 * details in `*out`. The distinction matters because the first is a bug or a
 * resource limit in seqc and the second is a normal outcome the pipeline
 * reports. */
SEQ_NODISCARD SeqStatus seq_process_run(SEQ_MUT SeqArena *arena,
                                        SEQ_BORROWED const SeqProcessSpec *spec,
                                        SeqProcessResult *out);

/* --- Capability detection ------------------------------------------------- */

typedef struct SeqSandboxSupport {
  bool available;
  /* Landlock ABI version, or 0 when Landlock is unavailable. */
  int landlock_abi;
  bool seccomp;
  SeqStr kernel;
  /* One-line explanation, suitable for `seqc doctor` and error messages. */
  SeqStr detail;
} SeqSandboxSupport;

/* Minimum Landlock ABI: version 3 adds truncation control, without which a
 * sandboxed program could truncate its read-only inputs. */
#define SEQ_MIN_LANDLOCK_ABI 3

SEQ_NODISCARD SeqStatus seq_sandbox_detect(SEQ_MUT SeqArena *arena,
                                           SeqSandboxSupport *out);

/* Searches PATH for a program. A name containing a slash is checked as given.
 * Returns kSeqErrNotFound when nothing executable matches. */
SEQ_NODISCARD SeqStatus seq_find_program(SEQ_MUT SeqArena *arena, SeqStr name,
                                         SeqStr *out);

/* --- Cancellation ---------------------------------------------------------
 *
 * seq_request_cancellation is async-signal-safe and is what the SIGINT and
 * SIGTERM handlers call. */
void seq_request_cancellation(void);
bool seq_cancellation_requested(void);
void seq_install_cancellation_handlers(void);

/* --- Background process ---------------------------------------------------
 *
 * A long-running helper, such as the inference server. Not sandboxed: it is
 * seqc's own choice of program, it needs the network to serve loopback
 * requests, and it is not running model-written code.
 *
 * A linear handle. seq_background_stop must be called exactly once for a
 * started process; it is idempotent on an already-stopped one so it can sit on
 * a cleanup path. */
typedef struct SeqBackgroundProcess {
  long pid;
} SeqBackgroundProcess;

#define SEQ_BACKGROUND_PROCESS_NONE ((SeqBackgroundProcess){.pid = -1})

/* Starts argv with stdout and stderr appended to log_path. On failure the
 * status is kSeqErrIo and `*out_error` explains which step failed. */
SEQ_NODISCARD SeqStatus seq_background_start(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqStrVec *argv,
    SeqStr log_path, SEQ_MUT SeqBackgroundProcess *out, SeqStr *out_error);

bool seq_background_running(SEQ_MUT SeqBackgroundProcess *process);
void seq_background_stop(SEQ_MUT SeqBackgroundProcess *process);

/* --- File lock ------------------------------------------------------------
 *
 * An exclusive advisory lock held until seq_file_lock_release. Another handle
 * in the same process would deadlock against itself under flock semantics, so
 * there is one per lock file and it is held by the phase that owns it. */
typedef struct SeqFileLock {
  int fd;
} SeqFileLock;

#define SEQ_FILE_LOCK_INVALID ((SeqFileLock){.fd = -1})

static inline bool seq_file_lock_is_held(SeqFileLock lock) {
  return lock.fd >= 0;
}

/* Fails immediately rather than waiting. `*out_busy` is true when another
 * process holds the lock, which the caller reports differently from a lock
 * file it could not open at all. */
SEQ_NODISCARD SeqStatus seq_file_lock_acquire(SEQ_MUT SeqArena *arena,
                                              SeqStr path, SeqFileLock *out,
                                              bool *out_busy,
                                              SeqStr *out_error);

void seq_file_lock_release(SEQ_MUT SeqFileLock *lock);

/* --- HTTP -----------------------------------------------------------------
 *
 * Plain HTTP/1.1 to a loopback or LAN host. No TLS: v0.1 only talks to an
 * inference server on the same machine, and a half-implemented TLS client
 * would be worse than none. The response size is capped so a hostile or broken
 * server cannot exhaust memory. */
typedef struct SeqHttpResponse {
  /* Transport succeeded; check `status` separately. */
  bool ok;
  SeqStr error;
  int status;
  SeqStr body;
} SeqHttpResponse;

#define SEQ_HTTP_MAX_RESPONSE_BYTES (64u * 1024u * 1024u)

SEQ_NODISCARD SeqStatus seq_http_request(SEQ_MUT SeqArena *arena, SeqStr host,
                                         int port, SeqStr method, SeqStr path,
                                         SeqStr body, int timeout_seconds,
                                         SeqHttpResponse *out);

/* Asks the kernel for a currently unused loopback TCP port. Returns 0 when it
 * cannot, which callers treat as "use the configured port". */
int seq_find_free_loopback_port(void);

#endif /* SEQ_SUPPORT_PROCESS_H_ */
