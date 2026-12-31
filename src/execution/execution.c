#define _POSIX_C_SOURCE 200809L

#include "execution/execution.h"

#include <string.h>

#include "core/checked.h"
#include "core/io.h"
#include "core/map.h"
#include "core/panic.h"
#include "core/str.h"
#include "support/json.h"
#include "support/sha256.h"

SEQ_VEC_CHECK_LAYOUT(SeqStepRecordVec);
SEQ_VEC_CHECK_LAYOUT(SeqTestCaseResultVec);
SEQ_VEC_CHECK_LAYOUT(SeqPublishedFileVec);

#define SEQ_MIB (UINT64_C(1024) * UINT64_C(1024))

/* A generated program may produce a large file, so the kind checks read with a
 * generous cap rather than the default. They read the whole file because a PNG
 * signature is in the first eight bytes but UTF-8 validity is a property of all
 * of them. */
#define SEQ_OUTPUT_READ_CAP (4096u * 1024u * 1024u)

/* Path -> hex hash, for the record of what seqc published. */
SEQ_MAP_DECLARE(SeqPublishedRecord, SeqStr);

/* --- Helpers ---------------------------------------------------------------- */

static SeqStatus format_str(SeqArena *arena, SeqStr *out, const char *format,
                            ...) SEQ_PRINTF_LIKE(3, 4);

static SeqStatus format_str(SeqArena *arena, SeqStr *out, const char *format,
                            ...) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(&buf, format, args);
  va_end(args);
  SEQ_TRY(status);
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus push_arg(SeqStrVec *vec, SeqStr value) {
  SeqStr *slot = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(vec, &slot));
  *slot = value;
  return kSeqOk;
}

static SeqStatus join_rel(SeqArena *arena, SeqStr base, SeqStr relative,
                          SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, base.len + relative.len + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, base));
  if (base.len != 0u && base.ptr[base.len - 1u] != '/') {
    SEQ_TRY(seq_strbuf_push(&buf, '/'));
  }
  SEQ_TRY(seq_strbuf_append(&buf, relative));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static bool is_directory_at(SeqArena *arena, SeqStr path) {
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, path, &text) != kSeqOk) {
    return false;
  }
  SeqDir dir;
  if (seq_dir_open_root(text, &dir) != kSeqOk) {
    return false;
  }
  seq_dir_close(&dir);
  return true;
}

/* --- The run policy ----------------------------------------------------------- */

SeqStatus seq_run_sandbox_policy(SeqArena *arena, SeqStr binary,
                                 SeqStr staging, SeqStr input_dir,
                                 SeqSandboxPolicy *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_sandbox_policy_init(out, arena));
  /* A generated program never needs a subprocess: everything it can do, it does
   * through the runtime API. */
  out->allow_process_creation = false;
  SEQ_TRY(push_arg(&out->read_exec, binary));
  SEQ_TRY(push_arg(&out->read_write, staging));
  /* A missing input/ grants nothing rather than failing: a workflow may have
   * no inputs. */
  if (!seq_str_is_empty(input_dir) && is_directory_at(arena, input_dir)) {
    SEQ_TRY(push_arg(&out->read_only, input_dir));
  }
  return kSeqOk;
}

SeqStatus seq_run_isolated(SeqArena *arena, SeqStr binary, SeqStr staging,
                           SeqStr input_dir, const SeqConfig *config,
                           bool live_stdout, bool live_stderr,
                           SeqProcessResult *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqProcessSpec spec;
  SEQ_TRY(seq_process_spec_init(&spec, arena));
  SEQ_TRY(push_arg(&spec.argv, binary));
  /* The complete environment. Nothing from the user's shell reaches a
   * generated program, so its behaviour cannot depend on a locale or a
   * variable the build did not record. */
  SEQ_TRY(push_arg(&spec.env, SEQ_STR_LIT("LC_ALL=C")));
  SEQ_TRY(push_arg(&spec.env, SEQ_STR_LIT("TZ=UTC")));
  spec.cwd = staging;
  spec.report_pipe = true;
  spec.live_stdout = live_stdout;
  spec.live_stderr = live_stderr;
  spec.limits.cpu_seconds =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.cpu_seconds"));
  spec.limits.wall_seconds =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.wall_seconds"));
  spec.limits.memory_bytes =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.memory_mb")) *
      SEQ_MIB;
  spec.limits.file_bytes =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.file_mb")) *
      SEQ_MIB;
  spec.limits.output_bytes =
      (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.output_mb")) *
      SEQ_MIB;
  if (!seq_str_is_empty(input_dir) && is_directory_at(arena, input_dir)) {
    spec.input_dir = input_dir;
  }

  SeqSandboxPolicy policy;
  SEQ_TRY(seq_run_sandbox_policy(arena, binary, staging, input_dir, &policy));
  spec.sandbox = &policy;
  return seq_process_run(arena, &spec, out);
}

/* --- Step records --------------------------------------------------------------
 *
 * The report is one record per line:
 *
 *   begin <i> <name> | ok <i> <name> | message <i> <text> | fail <i> <name>
 *   <code>
 */

/* Splits `line` into at most `max_words` fields on single spaces; the last
 * field keeps the remainder of the line, including spaces. */
static size_t split_words(SeqStr line, size_t max_words, SeqStr *out) {
  size_t count = 0u;
  SeqStr rest = line;
  while (count + 1u < max_words) {
    size_t space = 0u;
    if (!seq_str_find_byte(rest, ' ', &space)) {
      break;
    }
    out[count] = seq_str_take(rest, space);
    ++count;
    rest = seq_str_from(rest, space + 1u);
  }
  out[count] = rest;
  return count + 1u;
}

static bool parse_index(SeqStr text, int *out) {
  uint64_t value = 0u;
  if (seq_str_parse_u64(text, &value) != kSeqOk || value == 0u ||
      value > (uint64_t)INT_MAX) {
    return false;
  }
  *out = (int)value;
  return true;
}

SeqStatus seq_parse_step_records(SeqArena *arena, SeqStr report,
                                 SeqStepRecordVec *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_vec_init(out, arena, 8u));
  SeqStrVec lines;
  SEQ_TRY(seq_str_split_lines(arena, report, &lines));

  for (size_t i = 0u; i < lines.len; ++i) {
    SeqStr head[3];
    if (split_words(*SEQ_VEC_AT(&lines, i), 3u, head) < 3u) {
      continue;
    }
    int index = 0;
    if (!parse_index(head[1], &index)) {
      continue;
    }

    if (seq_str_eq(head[0], SEQ_STR_LIT("begin"))) {
      SeqStepRecord *slot = nullptr;
      SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
      slot->index = index;
      slot->name = head[2];
      slot->status = SEQ_STR_LIT("running");
      slot->message = SEQ_STR_EMPTY;
      continue;
    }

    /* A record for a step that never began is dropped: the runtime always
     * emits `begin` first, so anything else is a report seqc did not produce
     * the conditions for. */
    SeqStepRecord *record = nullptr;
    for (size_t n = 0u; n < out->len && record == nullptr; ++n) {
      if (SEQ_VEC_AT(out, n)->index == index) {
        record = SEQ_VEC_AT(out, n);
      }
    }
    if (record == nullptr) {
      continue;
    }

    if (seq_str_eq(head[0], SEQ_STR_LIT("ok"))) {
      record->status = SEQ_STR_LIT("ok");
    } else if (seq_str_eq(head[0], SEQ_STR_LIT("message"))) {
      record->message = head[2];
    } else if (seq_str_eq(head[0], SEQ_STR_LIT("fail"))) {
      SeqStr tail[2];
      record->status = SEQ_STR_LIT("failed");
      record->code = 0;
      if (split_words(head[2], 2u, tail) == 2u) {
        uint64_t code = 0u;
        if (seq_str_parse_u64(seq_str_trim(tail[1]), &code) == kSeqOk &&
            code <= (uint64_t)INT_MAX) {
          record->code = (int)code;
        }
      }
    }
  }
  return kSeqOk;
}

SeqStatus seq_parse_test_output(SeqArena *arena, SeqStr output,
                                       SeqTestCaseResultVec *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  /* Google Test prints "[       OK ] Suite.Name (0 ms)" or
   * "[  FAILED  ] Suite.Name (0 ms)" as each test finishes, and repeats the
   * failed names in a summary. Only the first result per test is kept. */
  static const SeqStr kOk = SEQ_STR_INIT("[       OK ] ");
  static const SeqStr kFailed = SEQ_STR_INIT("[  FAILED  ] ");

  SEQ_TRY(seq_vec_init(out, arena, 8u));
  SeqStrSet seen;
  SEQ_TRY(seq_set_init(&seen, arena, 16u));

  SeqStrVec lines;
  SEQ_TRY(seq_str_split_lines(arena, output, &lines));
  for (size_t i = 0u; i < lines.len; ++i) {
    const SeqStr line = *SEQ_VEC_AT(&lines, i);
    bool passed = false;
    SeqStr rest = SEQ_STR_EMPTY;
    if (seq_str_starts_with(line, kOk)) {
      passed = true;
      rest = seq_str_from(line, kOk.len);
    } else if (seq_str_starts_with(line, kFailed)) {
      rest = seq_str_from(line, kFailed.len);
    } else {
      continue;
    }

    size_t end = rest.len;
    for (size_t n = 0u; n < rest.len; ++n) {
      if (rest.ptr[n] == ' ' || rest.ptr[n] == ',') {
        end = n;
        break;
      }
    }
    const SeqStr name = seq_str_take(rest, end);
    /* Suite.Name, so a stray bracketed line is not mistaken for a result. */
    if (!seq_str_contains(name, SEQ_STR_LIT("."))) {
      continue;
    }
    bool added = false;
    SEQ_TRY(seq_set_add(&seen, name, &added));
    if (!added) {
      continue;
    }
    SeqTestCaseResult *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
    slot->name = name;
    slot->passed = passed;
  }
  return kSeqOk;
}

SeqStatus seq_describe_abnormal_end(SeqArena *arena,
                                    const SeqProcessResult *result,
                                    const SeqConfig *config, SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(result != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = SEQ_STR_EMPTY;
  if (!result->launched) {
    return format_str(arena, out, "it could not be started: %" SEQ_STR_FMT,
                      SEQ_STR_ARG(result->launch_error));
  }
  if (result->cancelled) {
    *out = SEQ_STR_LIT("it was cancelled");
    return kSeqOk;
  }
  /* Each limit names its setting. "It was killed" on its own tells the user
   * nothing they can act on. */
  if (result->timed_out) {
    return format_str(
        arena, out,
        "it exceeded the wall-clock limit of %" SEQ_STR_FMT
        " seconds (setting limits.wall_seconds)",
        SEQ_STR_ARG(seq_config_get(config, SEQ_STR_LIT("limits.wall_seconds"))));
  }
  if (result->output_limit_exceeded) {
    return format_str(
        arena, out,
        "it wrote more than %" SEQ_STR_FMT
        " MiB to stdout and stderr (setting limits.output_mb)",
        SEQ_STR_ARG(seq_config_get(config, SEQ_STR_LIT("limits.output_mb"))));
  }
  switch (result->signal) {
    case 0:
      return kSeqOk;
    case 24: /* SIGXCPU */
      return format_str(
          arena, out,
          "it exceeded the CPU limit of %" SEQ_STR_FMT
          " seconds (setting limits.cpu_seconds)",
          SEQ_STR_ARG(
              seq_config_get(config, SEQ_STR_LIT("limits.cpu_seconds"))));
    case 9: /* SIGKILL */
      *out = SEQ_STR_LIT(
          "it was killed (SIGKILL), most likely for exceeding the CPU or "
          "memory limit");
      return kSeqOk;
    case 25: /* SIGXFSZ */
      return format_str(
          arena, out,
          "it tried to write a file larger than %" SEQ_STR_FMT
          " MiB (setting limits.file_mb)",
          SEQ_STR_ARG(seq_config_get(config, SEQ_STR_LIT("limits.file_mb"))));
    case 11:
      *out = SEQ_STR_LIT("it crashed with a segmentation fault (SIGSEGV)");
      return kSeqOk;
    case 6:
      *out = SEQ_STR_LIT("it aborted (SIGABRT)");
      return kSeqOk;
    case 8:
      *out = SEQ_STR_LIT("it crashed with an arithmetic error (SIGFPE)");
      return kSeqOk;
    case 31:
      /* SIGSYS is the seccomp filter's kill action: the program attempted
       * something the policy refuses outright rather than denies. */
      *out = SEQ_STR_LIT(
          "it was stopped for making a forbidden system call (SIGSYS)");
      return kSeqOk;
    default:
      return format_str(arena, out, "it was terminated by signal %d",
                        result->signal);
  }
}

/* --- The published-file record ------------------------------------------------- */

static SeqStatus read_published_record(SeqArena *arena, SeqDir root,
                                       SeqPublishedRecord *out) {
  SEQ_TRY(seq_map_init(out, arena, 16u));

  SeqStr text = SEQ_STR_EMPTY;
  if (seq_io_read_file(arena, root, SEQ_STR_LIT(SEQ_REL_PUBLISHED),
                       16u * 1024u * 1024u, &text) != kSeqOk) {
    return kSeqOk;
  }
  SeqJson *json = nullptr;
  SeqStr parse_error = SEQ_STR_EMPTY;
  if (seq_json_parse(arena, text, 0u, &json, &parse_error) != kSeqOk) {
    /* An unreadable record means "nothing is known to be seqc's", which makes
     * every collision a refusal. That is the safe direction. */
    return kSeqOk;
  }
  const SeqJson *const files = seq_json_find(json, SEQ_STR_LIT("files"));
  if (files == nullptr || files->type != kSeqJsonObject) {
    return kSeqOk;
  }
  for (size_t i = 0u; i < files->member_count; ++i) {
    if (files->members[i].value->type != kSeqJsonString) {
      continue;
    }
    SeqStr *slot = nullptr;
    SEQ_TRY(SEQ_MAP_PUT(out, files->members[i].key, &slot));
    *slot = files->members[i].value->string;
  }
  return kSeqOk;
}

static SeqStatus write_published_record(SeqArena *arena, SeqDir root,
                                        const SeqPublishedRecord *record,
                                        SeqStr *error) {
  SeqJson *files = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &files));
  for (size_t i = 0u; i < SEQ_MAP_LEN(record); ++i) {
    SeqJson *value = nullptr;
    SEQ_TRY(seq_json_new_string(arena, *SEQ_MAP_VALUE_AT(record, i), &value));
    SEQ_TRY(seq_json_set(arena, files, SEQ_MAP_KEY_AT(record, i), value));
  }

  SeqJson *json = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &json));
  SEQ_TRY(seq_json_new_int(arena, 1, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("schema_version"), value));
  SEQ_TRY(seq_json_new_string(
      arena,
      SEQ_STR_LIT("Files seqc published into output/ and their hashes. A "
                  "rerun may replace a listed file only while its hash still "
                  "matches."),
      &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("note"), value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("files"), files));

  SeqStr text = SEQ_STR_EMPTY;
  SEQ_TRY(seq_json_dump(arena, json, 2u, &text));
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, text.len + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, text));
  SEQ_TRY(seq_strbuf_push(&buf, '\n'));
  const SeqStatus written = seq_io_write_file_atomic(
      arena, root, SEQ_STR_LIT(SEQ_REL_PUBLISHED), seq_strbuf_str(&buf),
      0644u);
  if (written != kSeqOk) {
    SEQ_TRY(format_str(arena, error, "cannot write %s", SEQ_REL_PUBLISHED));
  }
  return written;
}

/* --- Output kind checks ---------------------------------------------------------
 *
 * Both read through the staging descriptor rather than an absolute path, so a
 * component cannot be swapped between the check and the publish. */

static bool has_png_signature(SeqArena *arena, SeqDir staging,
                              SeqStr relative) {
  static const SeqStr kSignature = SEQ_STR_INIT("\x89PNG\r\n\x1a\n");
  SeqStr data = SEQ_STR_EMPTY;
  if (seq_io_read_file(arena, staging, relative, SEQ_OUTPUT_READ_CAP, &data) !=
      kSeqOk) {
    return false;
  }
  return seq_str_starts_with(data, kSignature);
}

static bool is_utf8_file(SeqArena *arena, SeqDir staging, SeqStr relative) {
  SeqStr data = SEQ_STR_EMPTY;
  if (seq_io_read_file(arena, staging, relative, SEQ_OUTPUT_READ_CAP, &data) !=
      kSeqOk) {
    return false;
  }
  return seq_str_is_valid_utf8(data);
}

/* --- Validate and publish --------------------------------------------------------
 *
 * Four phases, in this order, because each depends on the one before:
 *
 *   1. everything in staging is a regular file or a directory, and within the
 *      total size limit;
 *   2. every declared output exists, is nonempty, and looks like its kind;
 *   3. no collision in output/ is refused by the rerun rule;
 *   4. only then, the moves.
 */

/* Path -> size, for what the program left in staging. */
SEQ_MAP_DECLARE(SeqStagedMap, uint64_t);

static SeqStatus collect_staged(SeqArena *arena, SeqDir staging,
                                SeqStagedMap *staged, uint64_t *out_total,
                                SeqStr *out_bad_path, bool *out_ok) {
  *out_ok = true;
  *out_total = 0u;
  *out_bad_path = SEQ_STR_EMPTY;
  SEQ_TRY(seq_map_init(staged, arena, 16u));

  /* Breadth-first over descriptors, as the input walk does. */
  typedef struct Pending {
    SeqDir dir;
    SeqStr relative;
  } Pending;
  SEQ_VEC_DECLARE(PendingVec, Pending);
  PendingVec pending;
  SEQ_TRY(seq_vec_init(&pending, arena, 4u));
  Pending *first = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(&pending, &first));
  first->dir = staging;
  first->relative = SEQ_STR_EMPTY;

  SeqStatus status = kSeqOk;
  size_t next = 0u;
  while (next < pending.len && status == kSeqOk && *out_ok) {
    const Pending current = *SEQ_VEC_AT(&pending, next);
    ++next;

    SeqDirEntryVec entries;
    status = seq_dir_list(current.dir, arena, &entries);
    if (status != kSeqOk) {
      break;
    }
    for (size_t i = 0u; i < entries.len && status == kSeqOk; ++i) {
      const SeqDirEntry *const entry = SEQ_VEC_AT(&entries, i);
      SeqStr relative = entry->name;
      if (!seq_str_is_empty(current.relative)) {
        status = join_rel(arena, current.relative, entry->name, &relative);
        if (status != kSeqOk) {
          break;
        }
      }
      if (entry->kind == kSeqFileDirectory) {
        Pending *slot = nullptr;
        status = SEQ_VEC_PUSH(&pending, &slot);
        if (status != kSeqOk) {
          break;
        }
        status = seq_dir_open_at(current.dir, entry->name, arena, &slot->dir);
        if (status != kSeqOk) {
          SEQ_VEC_POP(&pending);
          break;
        }
        slot->relative = relative;
        continue;
      }
      if (entry->kind != kSeqFileRegular) {
        /* A symlink, device, or fifo in staging would be published into the
         * user's output/ as whatever it points at. */
        *out_ok = false;
        *out_bad_path = relative;
        break;
      }
      uint64_t size = 0u;
      status = seq_io_file_size(current.dir, entry->name, arena, &size);
      if (status != kSeqOk) {
        break;
      }
      uint64_t *slot = nullptr;
      status = SEQ_MAP_PUT(staged, relative, &slot);
      if (status != kSeqOk) {
        break;
      }
      *slot = size;
      *out_total += size;
    }
  }

  for (size_t i = 1u; i < pending.len; ++i) {
    Pending *const item = SEQ_VEC_AT(&pending, i);
    if (seq_dir_is_open(item->dir)) {
      seq_dir_close(&item->dir);
    }
  }
  return status;
}

/* Refuses to publish when any parent component under output/ exists and is not
 * a directory: publishing must stay inside output/, and a link in the way is
 * exactly how it would not. */
static SeqStatus check_parents(SeqArena *arena, SeqDir output_dir,
                               SeqStr relative, SeqStr *error, bool *out_ok) {
  *out_ok = true;
  const SeqStr parent = seq_path_parent(relative);
  if (seq_str_is_empty(parent)) {
    return kSeqOk;
  }

  SeqStrBuf walked;
  SEQ_TRY(seq_strbuf_init(&walked, arena, parent.len + 1u));
  SeqPathComponents it = seq_path_components(parent);
  SeqStr component = SEQ_STR_EMPTY;
  while (seq_path_components_next(&it, &component)) {
    if (walked.len != 0u) {
      SEQ_TRY(seq_strbuf_push(&walked, '/'));
    }
    SEQ_TRY(seq_strbuf_append(&walked, component));
    SeqFileKind kind = kSeqFileMissing;
    SEQ_TRY(
        seq_path_kind_at(output_dir, seq_strbuf_str(&walked), arena, &kind));
    if (kind != kSeqFileMissing && kind != kSeqFileDirectory) {
      SEQ_TRY(format_str(arena, error,
                         "cannot publish %" SEQ_STR_FMT
                         ": output/%" SEQ_STR_FMT " is not a directory",
                         SEQ_STR_ARG(relative),
                         SEQ_STR_ARG(seq_strbuf_str(&walked))));
      *out_ok = false;
      return kSeqOk;
    }
  }
  return kSeqOk;
}

SeqStatus seq_validate_and_publish(SeqArena *arena, const SeqPlan *plan,
                                   SeqStr staging_relative,
                                   const SeqProjectPaths *paths, bool force,
                                   const SeqConfig *config,
                                   SeqPublishOutcome *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(plan != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqPublishOutcome){0};
  out->error = SEQ_STR_EMPTY;
  SEQ_TRY(seq_vec_init(&out->published, arena, 4u));
  SEQ_TRY(seq_vec_init(&out->undeclared, arena, 4u));

  SeqDir root;
  SEQ_TRY(seq_project_open_root(arena, paths, &root));

  SeqStatus status = kSeqOk;
  SeqDir staging = SEQ_DIR_INVALID;
  SeqDir output_dir = SEQ_DIR_INVALID;
  SeqStagedMap staged;
  SeqPublishedRecord record;
  uint64_t total = 0u;
  bool ok = false;
  SeqStr bad_path = SEQ_STR_EMPTY;

  SEQ_TRY_GOTO(seq_dir_open_at(root, staging_relative, arena, &staging), status,
               cleanup);
  SEQ_TRY_GOTO(seq_dir_make_all(root, SEQ_STR_LIT(SEQ_REL_OUTPUT), arena),
               status, cleanup);
  SEQ_TRY_GOTO(
      seq_dir_open_at(root, SEQ_STR_LIT(SEQ_REL_OUTPUT), arena, &output_dir),
      status, cleanup);

  /* 1. Everything in staging must be a regular file or a directory. */
  SEQ_TRY_GOTO(
      collect_staged(arena, staging, &staged, &total, &bad_path, &ok), status,
      cleanup);
  if (!ok) {
    SEQ_TRY_GOTO(format_str(arena, &out->error,
                            "the program left something that is not a regular "
                            "file in its output directory: %" SEQ_STR_FMT,
                            SEQ_STR_ARG(bad_path)),
                 status, cleanup);
    goto cleanup;
  }
  {
    const uint64_t staging_limit =
        (uint64_t)seq_config_get_int(config, SEQ_STR_LIT("limits.staging_mb")) *
        SEQ_MIB;
    if (total > staging_limit) {
      char actual[32];
      char limit[32];
      (void)seq_format_bytes(total, actual, sizeof(actual));
      (void)seq_format_bytes(staging_limit, limit, sizeof(limit));
      SEQ_TRY_GOTO(format_str(arena, &out->error,
                              "the program wrote %s in total: the limit is %s "
                              "(setting limits.staging_mb)",
                              actual, limit),
                   status, cleanup);
      goto cleanup;
    }
  }

  /* 2. Every declared output must exist, be nonempty, and look like its kind. */
  SeqStrSet declared;
  SEQ_TRY_GOTO(seq_set_init(&declared, arena, 8u), status, cleanup);
  for (size_t i = 0u; i < plan->outputs.len; ++i) {
    const SeqPlanOutput *const output = SEQ_VEC_AT(&plan->outputs, i);
    bool added = false;
    SEQ_TRY_GOTO(seq_set_add(&declared, output->path, &added), status, cleanup);

    const uint64_t *const size = SEQ_MAP_GET(&staged, output->path);
    if (size == nullptr) {
      SEQ_TRY_GOTO(format_str(arena, &out->error,
                              "declared output was not produced: %" SEQ_STR_FMT,
                              SEQ_STR_ARG(output->path)),
                   status, cleanup);
      goto cleanup;
    }
    if (*size == 0u) {
      SEQ_TRY_GOTO(format_str(arena, &out->error,
                              "declared output is empty: %" SEQ_STR_FMT,
                              SEQ_STR_ARG(output->path)),
                   status, cleanup);
      goto cleanup;
    }
    if (seq_str_eq(output->kind, SEQ_STR_LIT("png")) &&
        !has_png_signature(arena, staging, output->path)) {
      SEQ_TRY_GOTO(
          format_str(arena, &out->error,
                     "declared PNG output is not a PNG file: %" SEQ_STR_FMT,
                     SEQ_STR_ARG(output->path)),
          status, cleanup);
      goto cleanup;
    }
    if (seq_str_eq(output->kind, SEQ_STR_LIT("text")) &&
        !is_utf8_file(arena, staging, output->path)) {
      SEQ_TRY_GOTO(
          format_str(arena, &out->error,
                     "declared text output is not valid UTF-8: %" SEQ_STR_FMT,
                     SEQ_STR_ARG(output->path)),
          status, cleanup);
      goto cleanup;
    }
  }
  for (size_t i = 0u; i < SEQ_MAP_LEN(&staged); ++i) {
    const SeqStr name = SEQ_MAP_KEY_AT(&staged, i);
    if (!seq_set_contains(&declared, name)) {
      SEQ_TRY_GOTO(push_arg(&out->undeclared, name), status, cleanup);
    }
  }

  /* 3. Collisions. A file seqc published before, and that nobody edited
   * since, may be replaced. Anything else is the user's and is left alone. */
  SEQ_TRY_GOTO(read_published_record(arena, root, &record), status, cleanup);
  for (size_t i = 0u; i < plan->outputs.len; ++i) {
    const SeqPlanOutput *const output = SEQ_VEC_AT(&plan->outputs, i);
    bool parents_ok = false;
    SEQ_TRY_GOTO(
        check_parents(arena, output_dir, output->path, &out->error, &parents_ok),
        status, cleanup);
    if (!parents_ok) {
      out->filesystem_failure = true;
      goto cleanup;
    }

    SeqFileKind kind = kSeqFileMissing;
    SEQ_TRY_GOTO(seq_path_kind_at(output_dir, output->path, arena, &kind),
                 status, cleanup);
    if (kind == kSeqFileMissing) {
      continue;
    }
    if (kind == kSeqFileDirectory) {
      out->filesystem_failure = true;
      SEQ_TRY_GOTO(format_str(arena, &out->error,
                              "cannot publish %" SEQ_STR_FMT
                              ": a directory with that name exists in output/",
                              SEQ_STR_ARG(output->path)),
                   status, cleanup);
      goto cleanup;
    }
    if (force) {
      continue;
    }

    const SeqStr *const known = SEQ_MAP_GET(&record, output->path);
    bool replaceable = false;
    if (known != nullptr && kind == kSeqFileRegular) {
      char hex[SEQ_SHA256_HEX_LENGTH + 1u];
      replaceable =
          seq_sha256_file(output_dir, output->path, arena, hex) == kSeqOk &&
          seq_str_eq_cstr(*known, hex);
    }
    if (!replaceable) {
      out->filesystem_failure = true;
      SEQ_TRY_GOTO(
          format_str(arena, &out->error,
                     "output/%" SEQ_STR_FMT
                     " %s; move it away or rerun with --force to replace it",
                     SEQ_STR_ARG(output->path),
                     known == nullptr
                         ? "already exists and was not created by seqc"
                         : "was modified after seqc created it"),
          status, cleanup);
      goto cleanup;
    }
  }

  /* 4. Publish. Staging is under output/temp/, on the same filesystem as
   * output/, so each file moves with one atomic rename. */
  for (size_t i = 0u; i < plan->outputs.len; ++i) {
    const SeqPlanOutput *const output = SEQ_VEC_AT(&plan->outputs, i);
    SeqPublishedFile *slot = nullptr;
    SEQ_TRY_GOTO(SEQ_VEC_PUSH(&out->published, &slot), status, cleanup);
    slot->path = output->path;
    slot->kind = output->kind;
    slot->final_artifact = output->final_artifact;
    const uint64_t *const size = SEQ_MAP_GET(&staged, output->path);
    slot->size = size != nullptr ? *size : 0u;

    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    if (seq_sha256_file(staging, output->path, arena, hex) != kSeqOk) {
      out->filesystem_failure = true;
      SEQ_TRY_GOTO(format_str(arena, &out->error, "cannot hash %" SEQ_STR_FMT,
                              SEQ_STR_ARG(output->path)),
                   status, cleanup);
      goto cleanup;
    }
    SEQ_TRY_GOTO(seq_str_dup(arena, seq_str_from_cstr(hex), &slot->sha256),
                 status, cleanup);

    const SeqStr parent = seq_path_parent(output->path);
    if (!seq_str_is_empty(parent)) {
      SEQ_TRY_GOTO(seq_dir_make_all(output_dir, parent, arena), status,
                   cleanup);
    }
    if (seq_dir_rename(staging, output->path, output_dir, output->path,
                       arena) != kSeqOk) {
      out->filesystem_failure = true;
      SEQ_TRY_GOTO(format_str(arena, &out->error,
                              "cannot publish %" SEQ_STR_FMT,
                              SEQ_STR_ARG(output->path)),
                   status, cleanup);
      goto cleanup;
    }

    SeqStr *entry = nullptr;
    SEQ_TRY_GOTO(SEQ_MAP_PUT(&record, output->path, &entry), status, cleanup);
    *entry = slot->sha256;
  }
  if (out->published.len != 0u) {
    const SeqStatus written =
        write_published_record(arena, root, &record, &out->error);
    if (written != kSeqOk) {
      out->filesystem_failure = true;
      goto cleanup;
    }
  }
  out->ok = true;

cleanup:
  if (seq_dir_is_open(output_dir)) {
    seq_dir_close(&output_dir);
  }
  if (seq_dir_is_open(staging)) {
    seq_dir_close(&staging);
  }
  seq_dir_close(&root);
  return status;
}
