/* Argument parsing and command routing.
 *
 * Deliberately strict: an unknown option is a usage error rather than being
 * ignored, and a flag that does not apply to a command is refused rather than
 * accepted and dropped. A `--force` that silently did nothing would be the
 * worst kind of flag, because the user would believe a collision was going to
 * be replaced.
 *
 * Ported from src/cli/main.cpp in M9.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <string.h>

#include "cli/commands.h"
#include "core/arena.h"
#include "core/str.h"
#include "seq/exit_codes.h"
#include "seq/version.h"
#include "support/config.h"
#include "support/process.h"

static void print_help(FILE *out) {
  (void)fputs(
      "Seq Compiler\n"
      "\n"
      "Usage:\n"
      "  seqc new <name>            Create a project in ./<name>.\n"
      "  seqc <file.seq>            Validate, build or reuse the cached build, "
      "run,\n"
      "                             and list the results.\n"
      "  seqc check <file.seq>      Parse and validate only.\n"
      "  seqc doctor                Check the prerequisites on this host.\n"
      "  seqc model pull [--update] Download and lock the project's model.\n"
      "  seqc clean [--all]         Remove run records; --all also removes "
      "build\n"
      "                             artifacts. Outputs and inputs are kept.\n"
      "  seqc --version             Show version information.\n"
      "  seqc --help                Show this message.\n"
      "\n"
      "Options for seqc <file.seq>:\n"
      "  --build-only   Stop after a successful build.\n"
      "  --rebuild      Ignore the build cache and synthesize again.\n"
      "  --force        Replace outputs that already exist and were not "
      "created\n"
      "                 by seqc, or were edited since.\n"
      "  --quiet        Print only errors, program output, and the results.\n"
      "\n"
      "Options for every command:\n"
      "  --set <section.key>=<value>   Override a setting for this run.\n"
      "  --settings                    List the settings and their defaults.\n"
      "\n",
      out);
}

static void print_help_tail(FILE *out, SeqStr config_path) {
  (void)fprintf(out,
                "Settings are read from flags, then SEQC_<SECTION>_<KEY> "
                "environment\nvariables, then %" SEQ_STR_FMT
                ",\nthen built-in defaults. The entry point of a project is "
                "src/main.seq.\n",
                SEQ_STR_ARG(config_path));
}

static void print_version(FILE *out) {
  (void)fprintf(out,
                "seqc " SEQ_VERSION "\n"
                "commit: " SEQ_GIT_COMMIT "\n"
                "grammar version: %d\n"
                "prompt version: %d\n",
                SEQ_GRAMMAR_VERSION, SEQ_PROMPT_VERSION);
}

static void print_settings(FILE *out) {
  (void)fputs("Settings (section.key = default):\n\n", out);
  size_t count = 0u;
  const SeqSetting *const settings = seq_settings_all(&count);
  for (size_t i = 0u; i < count; ++i) {
    (void)fprintf(out, "  %s = \"%s\"\n      %s\n", settings[i].key,
                  settings[i].default_value, settings[i].description);
  }
}

static int usage(const char *format, ...) SEQ_PRINTF_LIKE(1, 2);

static int usage(const char *format, ...) {
  (void)fputs("seqc: error: ", stderr);
  va_list args;
  va_start(args, format);
  (void)vfprintf(stderr, format, args);
  va_end(args);
  (void)fputs("\nRun 'seqc --help' for usage.\n", stderr);
  return kSeqExitUsage;
}

static bool ends_with_seq(SeqStr text) {
  return seq_str_ends_with(text, SEQ_STR_LIT(".seq"));
}

static int run(SeqArena *arena, int argc, char *argv[]) {
  SeqStrVec positional;
  SeqStrVec overrides;
  if (seq_vec_init(&positional, arena, 4u) != kSeqOk ||
      seq_vec_init(&overrides, arena, 4u) != kSeqOk) {
    return seq_fail(kSeqExitInternal, "out of memory");
  }

  bool build_only = false;
  bool rebuild = false;
  bool force = false;
  bool quiet = false;
  bool update = false;
  bool all = false;

  for (int i = 1; i < argc; ++i) {
    const SeqStr arg = seq_str_from_cstr(argv[i]);
    if (seq_str_eq(arg, SEQ_STR_LIT("--help")) ||
        seq_str_eq(arg, SEQ_STR_LIT("-h"))) {
      print_help(stdout);
      SeqStr path = SEQ_STR_EMPTY;
      (void)seq_config_file_path(arena, &path);
      print_help_tail(stdout, path);
      return kSeqExitOk;
    }
    if (seq_str_eq(arg, SEQ_STR_LIT("--version"))) {
      print_version(stdout);
      return kSeqExitOk;
    }
    if (seq_str_eq(arg, SEQ_STR_LIT("--settings"))) {
      print_settings(stdout);
      return kSeqExitOk;
    }

    SeqStr *slot = nullptr;
    if (seq_str_eq(arg, SEQ_STR_LIT("--set"))) {
      if (i + 1 >= argc) {
        return usage("--set needs key=value");
      }
      ++i;
      if (SEQ_VEC_PUSH(&overrides, &slot) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      *slot = seq_str_from_cstr(argv[i]);
    } else if (seq_str_starts_with(arg, SEQ_STR_LIT("--set="))) {
      if (SEQ_VEC_PUSH(&overrides, &slot) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      *slot = seq_str_from(arg, 6u);
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--build-only"))) {
      build_only = true;
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--rebuild"))) {
      rebuild = true;
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--force"))) {
      force = true;
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--quiet"))) {
      quiet = true;
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--update"))) {
      update = true;
    } else if (seq_str_eq(arg, SEQ_STR_LIT("--all"))) {
      all = true;
    } else if (arg.len > 1u && arg.ptr[0] == '-') {
      return usage("unknown option '%" SEQ_STR_FMT "'", SEQ_STR_ARG(arg));
    } else {
      if (SEQ_VEC_PUSH(&positional, &slot) != kSeqOk) {
        return seq_fail(kSeqExitInternal, "out of memory");
      }
      *slot = arg;
    }
  }

  if (positional.len == 0u) {
    print_help(stderr);
    SeqStr path = SEQ_STR_EMPTY;
    (void)seq_config_file_path(arena, &path);
    print_help_tail(stderr, path);
    return kSeqExitUsage;
  }
  const SeqStr command = *SEQ_VEC_AT(&positional, 0u);
  const bool build_flags = build_only || rebuild || force || quiet;

  if (seq_str_eq(command, SEQ_STR_LIT("new"))) {
    if (positional.len != 2u) {
      return usage("usage: seqc new <name>");
    }
    if (build_flags || update || all) {
      return usage("seqc new takes no build options");
    }
    return seq_command_new(*SEQ_VEC_AT(&positional, 1u), &overrides);
  }
  if (seq_str_eq(command, SEQ_STR_LIT("check"))) {
    if (positional.len != 2u) {
      return usage("usage: seqc check <file.seq>");
    }
    if (build_flags || update || all) {
      return usage("seqc check takes no build options");
    }
    return seq_command_check(*SEQ_VEC_AT(&positional, 1u));
  }
  if (seq_str_eq(command, SEQ_STR_LIT("doctor"))) {
    if (positional.len != 1u || build_flags || update || all) {
      return usage("usage: seqc doctor");
    }
    return seq_command_doctor(&overrides);
  }
  if (seq_str_eq(command, SEQ_STR_LIT("model"))) {
    if (positional.len != 2u ||
        !seq_str_eq(*SEQ_VEC_AT(&positional, 1u), SEQ_STR_LIT("pull")) ||
        build_flags || all) {
      return usage("usage: seqc model pull [--update]");
    }
    return seq_command_model_pull(update, &overrides);
  }
  if (seq_str_eq(command, SEQ_STR_LIT("clean"))) {
    if (positional.len != 1u || build_flags || update) {
      return usage("usage: seqc clean [--all]");
    }
    return seq_command_clean(all);
  }

  if (positional.len != 1u) {
    return usage("expected one source file, got %zu arguments",
                 positional.len);
  }
  if (update || all) {
    return usage("--update and --all do not apply to a build");
  }
  if (!ends_with_seq(command)) {
    return usage("'%" SEQ_STR_FMT "' is not a command or a .seq source file",
                 SEQ_STR_ARG(command));
  }

  SeqBuildOptions options = {0};
  options.source = command;
  options.build_only = build_only;
  options.rebuild = rebuild;
  options.force = force;
  options.quiet = quiet;
  options.overrides = overrides;
  return seq_command_build(&options);
}

int main(int argc, char *argv[]) {
  seq_install_cancellation_handlers();

  /* One arena for argument parsing, separate from the per-command arenas: the
   * argument slices it holds are borrowed by whichever command runs, so it has
   * to outlive the call. */
  SeqArena arena;
  if (seq_arena_init(&arena, 4096u) != kSeqOk) {
    (void)fputs("seqc: error: out of memory\n", stderr);
    return kSeqExitInternal;
  }
  const int code = run(&arena, argc, argv);
  seq_arena_release(&arena);
  return code;
}
