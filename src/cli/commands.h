/* Command routing and the commands themselves.
 *
 * Each command returns a process exit status from seq/exit_codes.h and owns its
 * own arena: a command is one pipeline phase in the sense docs/memory-model.md
 * describes, so everything it allocated goes away when it returns.
 *
 * Ported from src/cli/commands.hpp in M9.
 */
#ifndef SEQ_CLI_COMMANDS_H_
#define SEQ_CLI_COMMANDS_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "project/project.h"
#include "support/config.h"
#include "support/util.h"

typedef struct SeqBuildOptions {
  SeqStr source;
  /* Stop after a successful build so the artifacts can be inspected. */
  bool build_only;
  /* Ignore the build cache and synthesize again. */
  bool rebuild;
  /* Replace colliding outputs that the rerun rule would refuse. */
  bool force;
  /* Print only errors, program output, and the final artifact list. */
  bool quiet;
  /* --set key=value overrides, highest precedence. */
  SeqStrVec overrides;
} SeqBuildOptions;

/* seqc <file.seq>: validate, build or reuse the cached build, execute, and
 * report artifacts. */
int seq_command_build(SEQ_BORROWED const SeqBuildOptions *options);

/* seqc new <name> */
int seq_command_new(SeqStr name, SEQ_BORROWED const SeqStrVec *overrides);

/* seqc check <file.seq>: parse and validate only. No model, no compiler. */
int seq_command_check(SeqStr source);

/* seqc doctor */
int seq_command_doctor(SEQ_BORROWED const SeqStrVec *overrides);

/* seqc model pull [--update], for the project in the current directory. */
int seq_command_model_pull(bool update,
                           SEQ_BORROWED const SeqStrVec *overrides);

/* seqc clean [--all], for the project in the current directory. */
int seq_command_clean(bool all);

/* True when diagnostics should use color: stderr is a terminal and NO_COLOR is
 * not set. Escape codes in a redirected log are noise and can corrupt a
 * manifest, so this is checked rather than assumed. */
bool seq_use_color(void);

/* --- Shared between the command files ------------------------------------- */

/* Prints "seqc: error: <message>" and an optional indented hint, and returns
 * `code` so a caller can `return seq_fail(...)`. */
SEQ_PRINTF_LIKE(2, 3) int seq_fail(int code, const char *format, ...);
SEQ_PRINTF_LIKE(1, 2) void seq_hint(const char *format, ...);

/* Resolves the settings chain: built-in defaults, then the configuration file,
 * then SEQC_* variables, then --set flags. Prints the error and returns a
 * usage status when anything in the chain is unacceptable; a mistyped setting
 * is the user's mistake, not a filesystem problem.
 *
 * Shared so that `seqc <file.seq>` and the smaller commands cannot drift
 * about where settings come from or how a bad one is reported. */
int seq_cli_load_config(SEQ_MUT SeqArena *arena,
                        SEQ_BORROWED const SeqStrVec *overrides,
                        SEQ_MUT SeqConfig *out);

/* The project in the current directory, for commands that take no file.
 * `*out_found` is false when src/main.seq is not there, which is a usage
 * problem rather than a failure of this function. */
SEQ_NODISCARD SeqStatus seq_current_project(SEQ_MUT SeqArena *arena,
                                            SEQ_MUT SeqProjectPaths *out_paths,
                                            SeqStr *error, bool *out_found);

#endif /* SEQ_CLI_COMMANDS_H_ */
