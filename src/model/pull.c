/* `seqc model pull`: the only place seqc downloads anything. A compile never
 * downloads implicitly.
 *
 * The download is done by curl rather than by a client written here, which is
 * a deliberate trade. It means trusting curl's TLS, which is better tested
 * than anything this project would write, and it means the only thing that
 * crosses the process boundary is a URL built from the lock. curl is given a
 * minimal environment, an explicit protocol allowlist, and an output path; it
 * is not given a shell.
 *
 * Nothing from the project is sent. The URL is the hub, the repository and
 * revision from the lock, and the file name, and the message printed to the
 * user says so, because "the compiler is downloading something" deserves to be
 * visible.
 */
#define _POSIX_C_SOURCE 200809L

#include <stdlib.h>
#include <string.h>

#include "core/checked.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "seq/exit_codes.h"
#include "seq/model.h"
#include "seq/version.h"
#include "support/process.h"
#include "support/sha256.h"

/* curl inherits only what it needs to reach the network. Everything else from
 * the caller's environment is dropped, because a variable such as LD_PRELOAD
 * or a proxy setting the user did not intend would otherwise travel into a
 * process that talks to the internet. */
static SeqStatus download_environment(SeqArena *arena, SeqStrVec *out) {
  static const char *const kNames[] = {
      "PATH",       "HOME",          "HTTPS_PROXY",   "https_proxy",
      "HTTP_PROXY", "http_proxy",    "NO_PROXY",      "no_proxy",
      "SSL_CERT_FILE", "SSL_CERT_DIR", "CURL_CA_BUNDLE",
  };
  SEQ_TRY(seq_vec_init(out, arena, SEQ_ARRAY_COUNT(kNames)));
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kNames); ++i) {
    const char *const value = getenv(kNames[i]);
    if (value == nullptr) {
      continue;
    }
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, strlen(kNames[i]) + strlen(value) + 2u));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, kNames[i]));
    SEQ_TRY(seq_strbuf_push(&buf, '='));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, value));
    const char *ignored = nullptr;
    SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
    SeqStr *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(out, &slot));
    *slot = seq_strbuf_str(&buf);
  }
  return kSeqOk;
}

/* Plain HTTP is accepted only when the hub itself was configured that way,
 * which the test suite does with a local server. Otherwise https only, so a
 * redirect cannot downgrade the transport. */
static SeqStr allowed_protocols(SeqStr hub) {
  return seq_str_starts_with(hub, SEQ_STR_LIT("http://"))
             ? SEQ_STR_LIT("=http,https")
             : SEQ_STR_LIT("=https");
}

static SeqStatus push_arg(SeqStrVec *argv, SeqStr value) {
  SeqStr *slot = nullptr;
  SEQ_TRY(SEQ_VEC_PUSH(argv, &slot));
  *slot = value;
  return kSeqOk;
}

static SeqStatus push_lit(SeqStrVec *argv, const char *value) {
  return push_arg(argv, seq_str_from_cstr(value));
}

/* Concatenates into one NUL-terminated arena string. */
static SeqStatus concat(SeqArena *arena, SeqStr *out, size_t count,
                        const SeqStr *parts) {
  size_t total = 1u;
  for (size_t i = 0u; i < count; ++i) {
    SEQ_TRY(seq_checked_add(total, parts[i].len, &total));
  }
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, total));
  for (size_t i = 0u; i < count; ++i) {
    SEQ_TRY(seq_strbuf_append(&buf, parts[i]));
  }
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

static SeqStatus say(SeqStrBuf *stream, const char *format, ...)
    SEQ_PRINTF_LIKE(2, 3);

static SeqStatus say(SeqStrBuf *stream, const char *format, ...) {
  va_list args;
  va_start(args, format);
  const SeqStatus status = seq_strbuf_vappendf(stream, format, args);
  va_end(args);
  return status;
}

/* --- Hub queries ------------------------------------------------------------- */

/* Fetches a JSON document into `scratch` under `cache` and parses it.
 *
 * curl writes to a file rather than to a pipe so that the response size is
 * bounded by the filesystem and then by the read limit below, instead of by
 * however much the supervisor is willing to buffer. */
static SeqStatus fetch_json(SeqArena *arena, SeqStr curl, SeqStr hub,
                            SeqStr url, SeqDir cache, SeqStr scratch,
                            SeqJson **out, SeqStr *error) {
  SeqStr scratch_path = SEQ_STR_EMPTY;
  SeqStr cache_path = SEQ_STR_EMPTY;
  SEQ_TRY(seq_config_cache_dir(arena, &cache_path));
  const SeqStr scratch_parts[3] = {cache_path, SEQ_STR_LIT("/models/"),
                                   scratch};
  SEQ_TRY(concat(arena, &scratch_path, 3u, scratch_parts));

  SeqProcessSpec spec;
  SEQ_TRY(seq_process_spec_init(&spec, arena));
  SEQ_TRY(push_arg(&spec.argv, curl));
  SEQ_TRY(push_lit(&spec.argv, "--fail"));
  SEQ_TRY(push_lit(&spec.argv, "--silent"));
  SEQ_TRY(push_lit(&spec.argv, "--show-error"));
  SEQ_TRY(push_lit(&spec.argv, "--location"));
  SEQ_TRY(push_lit(&spec.argv, "--proto"));
  SEQ_TRY(push_arg(&spec.argv, allowed_protocols(hub)));
  SEQ_TRY(push_lit(&spec.argv, "--max-time"));
  SEQ_TRY(push_lit(&spec.argv, "120"));
  SEQ_TRY(push_lit(&spec.argv, "--output"));
  SEQ_TRY(push_arg(&spec.argv, scratch_path));
  SEQ_TRY(push_arg(&spec.argv, url));
  SEQ_TRY(download_environment(arena, &spec.env));

  SeqProcessResult result;
  SEQ_TRY(seq_process_run(arena, &spec, &result));
  if (!seq_process_succeeded(&result)) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot fetch %" SEQ_STR_FMT ": ",
                               SEQ_STR_ARG(url)));
    SEQ_TRY(seq_strbuf_append(&buf, result.launched
                                        ? seq_str_trim(result.err)
                                        : result.launch_error));
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }

  SeqStr text = SEQ_STR_EMPTY;
  const SeqStatus read =
      seq_io_read_file(arena, cache, scratch, 8u * 1024u * 1024u, &text);
  (void)seq_dir_remove_file(cache, scratch, arena);
  if (read != kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 128u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot read the response to %" SEQ_STR_FMT,
                               SEQ_STR_ARG(url)));
    *error = seq_strbuf_str(&buf);
    return read;
  }

  SeqStr parse_error = SEQ_STR_EMPTY;
  const SeqStatus parsed = seq_json_parse(arena, text, 0u, out, &parse_error);
  if (parsed != kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "unexpected response from %" SEQ_STR_FMT
                               ": %" SEQ_STR_FMT,
                               SEQ_STR_ARG(url), SEQ_STR_ARG(parse_error)));
    *error = seq_strbuf_str(&buf);
  }
  return parsed;
}

/* Re-resolves the newest revision of the GGUF repository and the hash the hub
 * records for the file.
 *
 * The hash comes from the hub's LFS metadata, which is why `--update` is a
 * separate, explicit command: it replaces a pin that was verified when it was
 * written with one the hub asserts today. */
static SeqStatus reresolve(SeqArena *arena, SeqStr curl, SeqStr hub,
                           SeqDir cache, SeqModelLock *lock, SeqStr *error) {
  SeqStr url = SEQ_STR_EMPTY;
  const SeqStr info_parts[3] = {hub, SEQ_STR_LIT("/api/models/"), lock->repo};
  SEQ_TRY(concat(arena, &url, 3u, info_parts));

  SeqJson *info = nullptr;
  SEQ_TRY(fetch_json(arena, curl, hub, url, cache,
                     SEQ_STR_LIT("resolve.tmp"), &info, error));
  const SeqStr revision =
      seq_json_get_string(info, SEQ_STR_LIT("sha"), SEQ_STR_EMPTY);
  if (seq_str_is_empty(revision)) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 128u));
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "the hub did not report a revision for "
                               "%" SEQ_STR_FMT,
                               SEQ_STR_ARG(lock->repo)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrMalformed;
  }

  const SeqStr tree_parts[5] = {hub, SEQ_STR_LIT("/api/models/"), lock->repo,
                                SEQ_STR_LIT("/tree/"), revision};
  SEQ_TRY(concat(arena, &url, 5u, tree_parts));
  SeqJson *tree = nullptr;
  SEQ_TRY(fetch_json(arena, curl, hub, url, cache,
                     SEQ_STR_LIT("resolve.tmp"), &tree, error));

  if (tree->type == kSeqJsonArray) {
    for (size_t i = 0u; i < tree->item_count; ++i) {
      const SeqJson *const entry = seq_json_at(tree, i);
      if (!seq_str_eq(
              seq_json_get_string(entry, SEQ_STR_LIT("path"), SEQ_STR_EMPTY),
              lock->file)) {
        continue;
      }
      const SeqJson *const lfs = seq_json_find(entry, SEQ_STR_LIT("lfs"));
      const SeqStr hash =
          lfs != nullptr
              ? seq_json_get_string(lfs, SEQ_STR_LIT("oid"), SEQ_STR_EMPTY)
              : SEQ_STR_EMPTY;
      /* Checked for shape here rather than only for length, so that a hub
       * answering with something that is not a hash is reported as "not
       * listed" rather than pinned. */
      if (!seq_sha256_is_hex(hash)) {
        break;
      }
      SEQ_TRY(seq_str_dup(arena, revision, &lock->revision));
      SEQ_TRY(seq_str_dup(arena, hash, &lock->sha256));
      return kSeqOk;
    }
  }

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));
  SEQ_TRY(seq_strbuf_appendf(
      &buf,
      "the hub does not list %" SEQ_STR_FMT " with a SHA-256 in %" SEQ_STR_FMT
      " at %" SEQ_STR_FMT,
      SEQ_STR_ARG(lock->file), SEQ_STR_ARG(lock->repo),
      SEQ_STR_ARG(revision)));
  *error = seq_strbuf_str(&buf);
  return kSeqErrNotFound;
}

/* --- The command --------------------------------------------------------------
 *
 * Reported through SeqStrBuf rather than a stream, so that the CLI decides
 * where the transcript goes and this function stays testable. A SeqStatus
 * failure inside is folded into the returned exit code; there is nothing a
 * caller could usefully do with a separate channel here. */

#define SEQ_PULL_TRY(expr, code)   \
  do {                             \
    if ((expr) != kSeqOk) {        \
      return (code);               \
    }                              \
  } while (0)

int seq_model_pull(SeqArena *arena, const SeqModelRef *model,
                   const SeqConfig *config, SeqDir root, SeqStr lock_relative,
                   bool update, SeqStrBuf *out, SeqStrBuf *err) {
  SEQ_CHECK(arena != nullptr && model != nullptr && config != nullptr);
  SEQ_CHECK(out != nullptr && err != nullptr);

  SeqStr error = SEQ_STR_EMPTY;
  SeqModelLock lock = {0};

  SeqFileKind lock_kind = kSeqFileMissing;
  SEQ_PULL_TRY(seq_path_kind_at(root, lock_relative, arena, &lock_kind),
               kSeqExitInternal);
  if (lock_kind != kSeqFileMissing) {
    if (seq_model_lock_read(arena, root, lock_relative, &lock, &error) !=
        kSeqOk) {
      SEQ_PULL_TRY(say(err, "seqc: error: %" SEQ_STR_FMT "\n",
                       SEQ_STR_ARG(error)),
                   kSeqExitInternal);
      return kSeqExitModel;
    }
    if (!seq_str_eq(lock.declared_url, model->url)) {
      if (!update) {
        SEQ_PULL_TRY(
            say(err,
                "seqc: error: seq.lock was written for %" SEQ_STR_FMT
                " but the workflow declares %" SEQ_STR_FMT
                "\n  run `seqc model pull --update` to lock the new model\n",
                SEQ_STR_ARG(lock.declared_url), SEQ_STR_ARG(model->url)),
            kSeqExitInternal);
        return kSeqExitModel;
      }
      if (seq_model_resolve_artifact(arena, model, config, &lock, &error) !=
          kSeqOk) {
        SEQ_PULL_TRY(say(err, "seqc: error: %" SEQ_STR_FMT "\n",
                         SEQ_STR_ARG(error)),
                     kSeqExitInternal);
        return kSeqExitModel;
      }
    }
  } else if (seq_model_resolve_artifact(arena, model, config, &lock, &error) !=
             kSeqOk) {
    SEQ_PULL_TRY(say(err, "seqc: error: %" SEQ_STR_FMT "\n",
                     SEQ_STR_ARG(error)),
                 kSeqExitInternal);
    return kSeqExitModel;
  }
  lock.declared_url = model->url;
  lock.declared_revision = model->revision;
  lock.grammar_version = SEQ_GRAMMAR_VERSION;
  lock.prompt_version = SEQ_PROMPT_VERSION;

  SeqStr curl = SEQ_STR_EMPTY;
  const bool have_curl =
      seq_find_program(arena, SEQ_STR_LIT("curl"), &curl) == kSeqOk;
  const SeqStr hub = seq_config_get(config, SEQ_STR_LIT("model.hub_url"));

  SeqStr cache_root = SEQ_STR_EMPTY;
  SEQ_PULL_TRY(seq_config_cache_dir(arena, &cache_root), kSeqExitInternal);
  const char *cache_text = nullptr;
  SEQ_PULL_TRY(seq_str_to_cstr(arena, cache_root, &cache_text), kSeqExitInternal);

  /* The cache root may not exist yet, and neither may its parents. */
  SeqDir cache_parent;
  if (seq_dir_open_root("/", &cache_parent) != kSeqOk) {
    SEQ_PULL_TRY(say(err, "seqc: error: cannot open /\n"), kSeqExitInternal);
    return kSeqExitFilesystem;
  }
  SeqStr cache_relative = SEQ_STR_EMPTY;
  const SeqStr models_parts[2] = {seq_str_from(cache_root, 1u),
                                  SEQ_STR_LIT("/models")};
  const SeqStatus joined = concat(arena, &cache_relative, 2u, models_parts);
  SeqStatus made = joined;
  if (made == kSeqOk) {
    made = seq_dir_make_all(cache_parent, cache_relative, arena);
  }
  seq_dir_close(&cache_parent);
  if (made != kSeqOk) {
    SEQ_PULL_TRY(say(err, "seqc: error: cannot create %" SEQ_STR_FMT "/models\n",
                     SEQ_STR_ARG(cache_root)),
                 kSeqExitInternal);
    return kSeqExitFilesystem;
  }

  SeqStr models_dir = SEQ_STR_EMPTY;
  const SeqStr dir_parts[2] = {cache_root, SEQ_STR_LIT("/models")};
  SEQ_PULL_TRY(concat(arena, &models_dir, 2u, dir_parts), kSeqExitInternal);
  const char *models_text = nullptr;
  SEQ_PULL_TRY(seq_str_to_cstr(arena, models_dir, &models_text),
               kSeqExitInternal);
  SeqDir models;
  if (seq_dir_open_root(models_text, &models) != kSeqOk) {
    SEQ_PULL_TRY(say(err, "seqc: error: cannot open %s\n", models_text),
                 kSeqExitInternal);
    return kSeqExitFilesystem;
  }

  int exit_code = kSeqExitOk;
  if (update) {
    if (!have_curl) {
      (void)say(err,
                "seqc: error: curl was not found; it is required to download "
                "models\n");
      exit_code = kSeqExitPrerequisite;
      goto done;
    }
    if (say(out, "[resolve] %" SEQ_STR_FMT "/%" SEQ_STR_FMT "\n",
            SEQ_STR_ARG(hub), SEQ_STR_ARG(lock.repo)) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }
    if (reresolve(arena, curl, hub, models, &lock, &error) != kSeqOk) {
      (void)say(err, "seqc: error: %" SEQ_STR_FMT "\n", SEQ_STR_ARG(error));
      exit_code = kSeqExitModel;
      goto done;
    }
  }

  if (say(out,
          "Model:        %" SEQ_STR_FMT
          "\nArtifact:     %" SEQ_STR_FMT " / %" SEQ_STR_FMT
          "\nRevision:     %" SEQ_STR_FMT "\nSHA-256:      %" SEQ_STR_FMT "\n",
          SEQ_STR_ARG(model->url), SEQ_STR_ARG(lock.repo),
          SEQ_STR_ARG(lock.file), SEQ_STR_ARG(lock.revision),
          SEQ_STR_ARG(lock.sha256)) != kSeqOk) {
    exit_code = kSeqExitInternal;
    goto done;
  }

  /* <models>/<sha256>/<file>, reached through the models descriptor. */
  SeqStr weights_relative = SEQ_STR_EMPTY;
  const SeqStr weights_parts[3] = {lock.sha256, SEQ_STR_LIT("/"), lock.file};
  if (concat(arena, &weights_relative, 3u, weights_parts) != kSeqOk) {
    exit_code = kSeqExitInternal;
    goto done;
  }
  SeqStr weights_absolute = SEQ_STR_EMPTY;
  if (seq_model_weights_path(arena, &lock, &weights_absolute) != kSeqOk) {
    exit_code = kSeqExitInternal;
    goto done;
  }

  bool present = false;
  SeqFileKind weights_kind = kSeqFileMissing;
  if (seq_path_kind_at(models, weights_relative, arena, &weights_kind) !=
      kSeqOk) {
    exit_code = kSeqExitFilesystem;
    goto done;
  }
  if (weights_kind == kSeqFileRegular) {
    (void)say(out, "[verify] %" SEQ_STR_FMT "\n",
              SEQ_STR_ARG(weights_absolute));
    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    if (seq_sha256_file(models, weights_relative, arena, hex) != kSeqOk) {
      (void)say(err, "seqc: error: cannot hash %" SEQ_STR_FMT "\n",
                SEQ_STR_ARG(weights_absolute));
      exit_code = kSeqExitFilesystem;
      goto done;
    }
    if (seq_str_eq_cstr(lock.sha256, hex)) {
      present = true;
    } else {
      (void)say(out, "[verify] cached file does not match; downloading again\n");
      (void)seq_dir_remove_file(models, weights_relative, arena);
    }
  }

  if (!present) {
    if (!have_curl) {
      (void)say(err,
                "seqc: error: curl was not found; it is required to download "
                "models\n");
      exit_code = kSeqExitPrerequisite;
      goto done;
    }
    SeqStr url = SEQ_STR_EMPTY;
    const SeqStr url_parts[6] = {hub,
                                 SEQ_STR_LIT("/"),
                                 lock.repo,
                                 SEQ_STR_LIT("/resolve/"),
                                 lock.revision,
                                 SEQ_STR_LIT("/")};
    if (concat(arena, &url, 6u, url_parts) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }
    const SeqStr full_parts[2] = {url, lock.file};
    if (concat(arena, &url, 2u, full_parts) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }

    if (seq_dir_make_all(models, lock.sha256, arena) != kSeqOk) {
      (void)say(err, "seqc: error: cannot create %" SEQ_STR_FMT "/%" SEQ_STR_FMT
                     "\n",
                SEQ_STR_ARG(models_dir), SEQ_STR_ARG(lock.sha256));
      exit_code = kSeqExitFilesystem;
      goto done;
    }

    SeqStr partial_relative = SEQ_STR_EMPTY;
    SeqStr partial_absolute = SEQ_STR_EMPTY;
    const SeqStr partial_parts[2] = {weights_relative,
                                     SEQ_STR_LIT(".partial")};
    const SeqStr partial_abs_parts[2] = {weights_absolute,
                                         SEQ_STR_LIT(".partial")};
    if (concat(arena, &partial_relative, 2u, partial_parts) != kSeqOk ||
        concat(arena, &partial_absolute, 2u, partial_abs_parts) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }

    (void)say(out,
              "[download] %" SEQ_STR_FMT "\n           to %" SEQ_STR_FMT
              "\n           Only this file is fetched; nothing from the "
              "project is sent.\n",
              SEQ_STR_ARG(url), SEQ_STR_ARG(weights_absolute));

    SeqProcessSpec spec;
    if (seq_process_spec_init(&spec, arena) != kSeqOk ||
        push_arg(&spec.argv, curl) != kSeqOk ||
        push_lit(&spec.argv, "--fail") != kSeqOk ||
        push_lit(&spec.argv, "--location") != kSeqOk ||
        push_lit(&spec.argv, "--proto") != kSeqOk ||
        push_arg(&spec.argv, allowed_protocols(hub)) != kSeqOk ||
        push_lit(&spec.argv, "--retry") != kSeqOk ||
        push_lit(&spec.argv, "3") != kSeqOk ||
        push_lit(&spec.argv, "--continue-at") != kSeqOk ||
        push_lit(&spec.argv, "-") != kSeqOk ||
        push_lit(&spec.argv, "--progress-bar") != kSeqOk ||
        push_lit(&spec.argv, "--output") != kSeqOk ||
        push_arg(&spec.argv, partial_absolute) != kSeqOk ||
        push_arg(&spec.argv, url) != kSeqOk ||
        download_environment(arena, &spec.env) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }
    /* The progress bar goes to the terminal as it arrives; a multi-gigabyte
     * download with no output looks like a hang. */
    spec.live_stderr = true;

    SeqProcessResult result;
    if (seq_process_run(arena, &spec, &result) != kSeqOk) {
      exit_code = kSeqExitInternal;
      goto done;
    }
    if (!seq_process_succeeded(&result)) {
      (void)say(err, "seqc: error: download failed");
      if (!result.launched) {
        (void)say(err, ": %" SEQ_STR_FMT, SEQ_STR_ARG(result.launch_error));
      }
      (void)say(err, "\n");
      exit_code = kSeqExitModel;
      goto done;
    }

    (void)say(out, "[verify] %" SEQ_STR_FMT "\n",
              SEQ_STR_ARG(partial_absolute));
    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    if (seq_sha256_file(models, partial_relative, arena, hex) != kSeqOk) {
      (void)say(err, "seqc: error: cannot hash %" SEQ_STR_FMT "\n",
                SEQ_STR_ARG(partial_absolute));
      exit_code = kSeqExitFilesystem;
      goto done;
    }
    if (!seq_str_eq_cstr(lock.sha256, hex)) {
      /* Deleted, and nothing is locked. A file that does not match the pin is
       * not kept for a later attempt to resume: it may be an attacker's. */
      (void)seq_dir_remove_file(models, partial_relative, arena);
      (void)say(err,
                "seqc: error: the downloaded file does not match the pinned "
                "SHA-256\n  expected %" SEQ_STR_FMT
                "\n  got      %s\n  The file was deleted. Nothing was "
                "locked.\n",
                SEQ_STR_ARG(lock.sha256), hex);
      exit_code = kSeqExitModel;
      goto done;
    }

    if (seq_dir_rename(models, partial_relative, models, weights_relative,
                       arena) != kSeqOk) {
      (void)say(err, "seqc: error: cannot store %" SEQ_STR_FMT "\n",
                SEQ_STR_ARG(weights_absolute));
      exit_code = kSeqExitFilesystem;
      goto done;
    }
  }

  if (seq_model_lock_write(arena, root, lock_relative, &lock, &error) !=
      kSeqOk) {
    (void)say(err, "seqc: error: %" SEQ_STR_FMT "\n", SEQ_STR_ARG(error));
    exit_code = kSeqExitFilesystem;
    goto done;
  }
  (void)say(out, "[lock] %" SEQ_STR_FMT "\nModel is ready.\n",
            SEQ_STR_ARG(lock_relative));

done:
  seq_dir_close(&models);
  return exit_code;
}
