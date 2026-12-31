/* Placeholder for platforms other than Linux. Seq targets Linux x86_64 only;
 * on other hosts seqc can still scaffold, check, and clean projects.
 *
 * Every entry point here fails rather than degrading. There is deliberately no
 * "run it without the sandbox" path: an unsandboxed run of model-written code
 * is the one outcome this project exists to prevent, so a host that cannot
 * isolate refuses to execute. */

#include "support/process.h"

#include "core/str.h"

static const SeqStr kUnsupported =
    SEQ_STR_INIT("this operation is only supported on Linux x86_64");

SeqStatus seq_sandbox_policy_init(SeqSandboxPolicy *policy, SeqArena *arena) {
  SEQ_REQUIRE(policy != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  *policy = (SeqSandboxPolicy){0};
  SEQ_TRY(seq_vec_init(&policy->read_only, arena, 0u));
  SEQ_TRY(seq_vec_init(&policy->read_exec, arena, 0u));
  SEQ_TRY(seq_vec_init(&policy->read_write, arena, 0u));
  return kSeqOk;
}

SeqStatus seq_process_spec_init(SeqProcessSpec *spec, SeqArena *arena) {
  SEQ_REQUIRE(spec != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  *spec = (SeqProcessSpec){0};
  spec->cwd = SEQ_STR_EMPTY;
  spec->input_dir = SEQ_STR_EMPTY;
  SEQ_TRY(seq_vec_init(&spec->argv, arena, 0u));
  SEQ_TRY(seq_vec_init(&spec->env, arena, 0u));
  return kSeqOk;
}

SeqStatus seq_process_run(SeqArena *arena, const SeqProcessSpec *spec,
                          SeqProcessResult *out) {
  (void)arena;
  (void)spec;
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqProcessResult){0};
  out->exit_code = -1;
  out->launch_error = kUnsupported;
  out->out = SEQ_STR_EMPTY;
  out->err = SEQ_STR_EMPTY;
  out->report = SEQ_STR_EMPTY;
  return kSeqOk;
}

SeqStatus seq_sandbox_detect(SeqArena *arena, SeqSandboxSupport *out) {
  (void)arena;
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqSandboxSupport){0};
  out->kernel = SEQ_STR_EMPTY;
  out->detail = SEQ_STR_LIT("the sandbox is only implemented for Linux x86_64");
  return kSeqOk;
}

SeqStatus seq_find_program(SeqArena *arena, SeqStr name, SeqStr *out) {
  (void)arena;
  (void)name;
  SEQ_REQUIRE(out != nullptr);

  *out = SEQ_STR_EMPTY;
  return kSeqErrNotFound;
}

void seq_request_cancellation(void) {}
bool seq_cancellation_requested(void) { return false; }
void seq_install_cancellation_handlers(void) {}

SeqStatus seq_background_start(SeqArena *arena, const SeqStrVec *argv,
                               SeqStr log_path, SeqBackgroundProcess *out,
                               SeqStr *out_error) {
  (void)arena;
  (void)argv;
  (void)log_path;
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(out_error != nullptr);

  *out = SEQ_BACKGROUND_PROCESS_NONE;
  *out_error = kUnsupported;
  return kSeqErrIo;
}

bool seq_background_running(SeqBackgroundProcess *process) {
  (void)process;
  return false;
}

void seq_background_stop(SeqBackgroundProcess *process) { (void)process; }

SeqStatus seq_file_lock_acquire(SeqArena *arena, SeqStr path, SeqFileLock *out,
                                bool *out_busy, SeqStr *out_error) {
  (void)arena;
  (void)path;
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(out_busy != nullptr);
  SEQ_REQUIRE(out_error != nullptr);

  /* No locking, and nothing is reported busy: a single-process host cannot
   * race with itself, and the C++ stub behaved the same way. */
  *out = SEQ_FILE_LOCK_INVALID;
  *out_busy = false;
  *out_error = SEQ_STR_EMPTY;
  return kSeqOk;
}

void seq_file_lock_release(SeqFileLock *lock) {
  SEQ_ASSERT(lock != nullptr);
  lock->fd = -1;
}

SeqStatus seq_http_request(SeqArena *arena, SeqStr host, int port,
                           SeqStr method, SeqStr path, SeqStr body,
                           int timeout_seconds, SeqHttpResponse *out) {
  (void)arena;
  (void)host;
  (void)port;
  (void)method;
  (void)path;
  (void)body;
  (void)timeout_seconds;
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqHttpResponse){0};
  out->error = kUnsupported;
  out->body = SEQ_STR_EMPTY;
  return kSeqOk;
}

int seq_find_free_loopback_port(void) { return 0; }
