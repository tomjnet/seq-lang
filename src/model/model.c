#define _POSIX_C_SOURCE 200809L

#include "seq/model.h"

#include <string.h>

#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "model/adapters.h"
#include "seq/version.h"
#include "support/sha256.h"

/* Declared repository -> runtime artifact. The declared repository holds
 * safetensors weights; llama.cpp needs a quantized GGUF file that is published
 * in a different repository, so the mapping is explicit and pinned.
 *
 * Revision and hash as reported by the Hugging Face API on 2026-09-30.
 * `seqc model pull` verifies the download against the hash, so a wrong pin
 * fails closed instead of running other weights. */
typedef struct SeqKnownModel {
  const char *declared_repo;
  const char *gguf_repo;
  const char *file;
  const char *quantization;
  const char *revision;
  const char *sha256;
} SeqKnownModel;

static const SeqKnownModel kKnownModels[] = {
    {"Qwen/Qwen2.5-Coder-1.5B-Instruct",
     "Qwen/Qwen2.5-Coder-1.5B-Instruct-GGUF",
     "qwen2.5-coder-1.5b-instruct-q4_k_m.gguf", "q4_k_m",
     "f86cb2c1fa58255f8052cc32aeede1b7482d4361",
     "cc324af070c2ecbfd324a30884d2f951a7ff756aba85cb811a6ec436933bb046"},
};

/* --- Helpers ---------------------------------------------------------------- */

static SeqStatus format_error(SeqArena *arena, SeqStr *out, const char *format,
                              ...) SEQ_PRINTF_LIKE(3, 4);

static SeqStatus format_error(SeqArena *arena, SeqStr *out, const char *format,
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

/* A plain file name: safe as a relative path and with no separator at all.
 * This is what keeps a hub-supplied or configuration-supplied file name from
 * becoming a path. OWASP Path Traversal. */
static bool is_plain_file_name(SeqStr name) {
  return seq_path_is_safe_relative(name) &&
         !seq_str_contains(name, SEQ_STR_LIT("/"));
}

static SeqStatus set_string(SeqArena *arena, SeqJson *object, const char *key,
                            SeqStr value) {
  SeqJson *node = nullptr;
  SEQ_TRY(seq_json_new_string(arena, value, &node));
  return seq_json_set(arena, object, seq_str_from_cstr(key), node);
}

static SeqStatus set_int(SeqArena *arena, SeqJson *object, const char *key,
                         int64_t value) {
  SeqJson *node = nullptr;
  SEQ_TRY(seq_json_new_int(arena, value, &node));
  return seq_json_set(arena, object, seq_str_from_cstr(key), node);
}

/* --- Generation settings ------------------------------------------------------ */

void seq_generation_settings_from_config(SeqGenerationSettings *out,
                                         const SeqConfig *config) {
  SEQ_CHECK(out != nullptr && config != nullptr);

  *out = (SeqGenerationSettings){0};
  /* Not configurable, and deliberately so: a nonzero temperature would make
   * two builds with the same cache key produce different programs. */
  out->temperature = 0.0;
  out->seed = seq_config_get_int(config, SEQ_STR_LIT("model.seed"));
  out->max_output_tokens =
      (int)seq_config_get_int(config, SEQ_STR_LIT("model.max_output_tokens"));
  out->context_tokens =
      (int)seq_config_get_int(config, SEQ_STR_LIT("model.context_tokens"));
  out->timeout_seconds =
      (int)seq_config_get_int(config, SEQ_STR_LIT("model.timeout_seconds"));
  out->max_response_bytes =
      (size_t)seq_config_get_int(config,
                                 SEQ_STR_LIT("model.max_response_kib")) *
      1024u;
}

SeqStatus seq_generation_settings_to_json(SeqArena *arena,
                                          const SeqGenerationSettings *settings,
                                          SeqJson **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(settings != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqJson *json = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &json));
  SEQ_TRY(seq_json_new_double(arena, settings->temperature, &value));
  SEQ_TRY(seq_json_set(arena, json, SEQ_STR_LIT("temperature"), value));
  SEQ_TRY(set_int(arena, json, "seed", settings->seed));
  SEQ_TRY(set_int(arena, json, "max_output_tokens",
                  settings->max_output_tokens));
  SEQ_TRY(set_int(arena, json, "context_tokens", settings->context_tokens));
  *out = json;
  return kSeqOk;
}

/* --- The lock -------------------------------------------------------------- */

SeqStatus seq_model_lock_to_json(SeqArena *arena, const SeqModelLock *lock,
                                 SeqJson **out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(lock != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqJson *json = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &json));
  SEQ_TRY(set_int(arena, json, "lock_version", 1));
  SEQ_TRY(set_string(arena, json, "declared_url", lock->declared_url));
  SEQ_TRY(
      set_string(arena, json, "declared_revision", lock->declared_revision));
  SEQ_TRY(set_string(arena, json, "repo", lock->repo));
  SEQ_TRY(set_string(arena, json, "revision", lock->revision));
  SEQ_TRY(set_string(arena, json, "file", lock->file));
  SEQ_TRY(set_string(arena, json, "quantization", lock->quantization));
  SEQ_TRY(set_string(arena, json, "sha256", lock->sha256));
  SEQ_TRY(set_int(arena, json, "grammar_version", lock->grammar_version));
  SEQ_TRY(set_int(arena, json, "prompt_version", lock->prompt_version));
  *out = json;
  return kSeqOk;
}

SeqStatus seq_model_lock_from_json(SeqArena *arena, const SeqJson *json,
                                   SeqModelLock *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqModelLock){0};
  *error = SEQ_STR_EMPTY;
  if (json == nullptr || json->type != kSeqJsonObject ||
      seq_json_get_int(json, SEQ_STR_LIT("lock_version"), 0) != 1) {
    SEQ_TRY(format_error(arena, error, "unsupported lock file version"));
    return kSeqErrMalformed;
  }

  out->declared_url =
      seq_json_get_string(json, SEQ_STR_LIT("declared_url"), SEQ_STR_EMPTY);
  out->declared_revision = seq_json_get_string(
      json, SEQ_STR_LIT("declared_revision"), SEQ_STR_EMPTY);
  out->repo = seq_json_get_string(json, SEQ_STR_LIT("repo"), SEQ_STR_EMPTY);
  out->revision =
      seq_json_get_string(json, SEQ_STR_LIT("revision"), SEQ_STR_EMPTY);
  out->file = seq_json_get_string(json, SEQ_STR_LIT("file"), SEQ_STR_EMPTY);
  out->quantization =
      seq_json_get_string(json, SEQ_STR_LIT("quantization"), SEQ_STR_EMPTY);
  out->sha256 = seq_json_get_string(json, SEQ_STR_LIT("sha256"), SEQ_STR_EMPTY);
  out->grammar_version =
      (int)seq_json_get_int(json, SEQ_STR_LIT("grammar_version"), 0);
  out->prompt_version =
      (int)seq_json_get_int(json, SEQ_STR_LIT("prompt_version"), 0);

  /* Every one of these is load-bearing. An empty repo or revision means the
   * download URL cannot be rebuilt; a file name with a separator in it means
   * the cache path could point outside the cache; a malformed hash means the
   * verification that gates every run compares against nothing. */
  if (seq_str_is_empty(out->declared_url) || seq_str_is_empty(out->repo) ||
      seq_str_is_empty(out->revision) || !is_plain_file_name(out->file) ||
      !seq_sha256_is_hex(out->sha256)) {
    SEQ_TRY(
        format_error(arena, error, "lock file is incomplete or malformed"));
    return kSeqErrMalformed;
  }
  return kSeqOk;
}

SeqStatus seq_model_lock_read(SeqArena *arena, SeqDir dir, SeqStr relative,
                              SeqModelLock *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SeqStr text = SEQ_STR_EMPTY;
  const SeqStatus read =
      seq_io_read_file(arena, dir, relative, 1024u * 1024u, &text);
  if (read != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot read %" SEQ_STR_FMT,
                         SEQ_STR_ARG(relative)));
    return read;
  }

  SeqJson *json = nullptr;
  SeqStr parse_error = SEQ_STR_EMPTY;
  const SeqStatus parsed =
      seq_json_parse(arena, text, 1024u * 1024u, &json, &parse_error);
  if (parsed != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "%" SEQ_STR_FMT ": %" SEQ_STR_FMT,
                         SEQ_STR_ARG(relative), SEQ_STR_ARG(parse_error)));
    return parsed;
  }

  SeqStr reason = SEQ_STR_EMPTY;
  const SeqStatus loaded =
      seq_model_lock_from_json(arena, json, out, &reason);
  if (loaded != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "%" SEQ_STR_FMT ": %" SEQ_STR_FMT,
                         SEQ_STR_ARG(relative), SEQ_STR_ARG(reason)));
  }
  return loaded;
}

SeqStatus seq_model_lock_write(SeqArena *arena, SeqDir dir, SeqStr relative,
                               const SeqModelLock *lock, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(lock != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *error = SEQ_STR_EMPTY;
  SeqJson *json = nullptr;
  SEQ_TRY(seq_model_lock_to_json(arena, lock, &json));
  SeqStr text = SEQ_STR_EMPTY;
  SEQ_TRY(seq_json_dump(arena, json, 2u, &text));

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, text.len + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, text));
  SEQ_TRY(seq_strbuf_push(&buf, '\n'));

  /* 0644: seq.lock is committed to the user's repository and read by people,
   * unlike the 0600 run records. */
  const SeqStatus written = seq_io_write_file_atomic(
      arena, dir, relative, seq_strbuf_str(&buf), 0644u);
  if (written != kSeqOk) {
    SEQ_TRY(format_error(arena, error, "cannot write %" SEQ_STR_FMT,
                         SEQ_STR_ARG(relative)));
  }
  return written;
}

SeqStatus seq_model_weights_path(SeqArena *arena, const SeqModelLock *lock,
                                 SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(lock != nullptr);
  SEQ_REQUIRE(out != nullptr);

  /* Both components are checked rather than trusted. They come from seq.lock,
   * which a project carries in its repository, so they are as untrusted as any
   * other file in it. */
  SEQ_REQUIRE(seq_sha256_is_hex(lock->sha256));
  SEQ_REQUIRE(is_plain_file_name(lock->file));

  SeqStr cache = SEQ_STR_EMPTY;
  SEQ_TRY(seq_config_cache_dir(arena, &cache));

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, cache.len + lock->file.len + 80u));
  SEQ_TRY(seq_strbuf_append(&buf, cache));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "/models/"));
  SEQ_TRY(seq_strbuf_append(&buf, lock->sha256));
  SEQ_TRY(seq_strbuf_push(&buf, '/'));
  SEQ_TRY(seq_strbuf_append(&buf, lock->file));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

SeqStatus seq_model_resolve_artifact(SeqArena *arena, const SeqModelRef *model,
                                     const SeqConfig *config,
                                     SeqModelLock *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(model != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqModelLock){0};
  *error = SEQ_STR_EMPTY;
  out->declared_url = model->url;
  out->declared_revision = model->revision;
  out->repo = SEQ_STR_EMPTY;
  out->revision = SEQ_STR_EMPTY;
  out->file = SEQ_STR_EMPTY;
  out->quantization = SEQ_STR_EMPTY;
  out->sha256 = SEQ_STR_EMPTY;
  out->grammar_version = SEQ_GRAMMAR_VERSION;
  out->prompt_version = SEQ_PROMPT_VERSION;

  const SeqStr user_repo =
      seq_config_get(config, SEQ_STR_LIT("model.gguf_repo"));
  const SeqStr user_file =
      seq_config_get(config, SEQ_STR_LIT("model.gguf_file"));
  const SeqStr user_revision =
      seq_config_get(config, SEQ_STR_LIT("model.gguf_revision"));
  const SeqStr user_sha =
      seq_config_get(config, SEQ_STR_LIT("model.gguf_sha256"));

  if (!seq_str_is_empty(user_repo) || !seq_str_is_empty(user_file) ||
      !seq_str_is_empty(user_revision) || !seq_str_is_empty(user_sha)) {
    /* All four or none: three of four would resolve to a URL with a hole in
     * it, or to a download nothing verifies. */
    if (seq_str_is_empty(user_repo) || seq_str_is_empty(user_file) ||
        seq_str_is_empty(user_revision) || seq_str_is_empty(user_sha)) {
      SEQ_TRY(format_error(arena, error,
                           "the user model mapping is incomplete: "
                           "model.gguf_repo, model.gguf_file, "
                           "model.gguf_revision, and model.gguf_sha256 must "
                           "all be set"));
      return kSeqErrInvalidArgument;
    }
    if (!seq_sha256_is_hex(user_sha)) {
      SEQ_TRY(format_error(arena, error,
                           "model.gguf_sha256 must be 64 lowercase hex "
                           "digits"));
      return kSeqErrInvalidArgument;
    }
    if (!is_plain_file_name(user_file)) {
      SEQ_TRY(format_error(arena, error,
                           "model.gguf_file must be a plain file name"));
      return kSeqErrInvalidArgument;
    }
    out->repo = user_repo;
    out->file = user_file;
    out->revision = user_revision;
    out->sha256 = user_sha;
    out->quantization =
        seq_config_get(config, SEQ_STR_LIT("model.gguf_quantization"));
    return kSeqOk;
  }

  SeqStrBuf declared;
  SEQ_TRY(seq_strbuf_init(&declared, arena,
                          model->owner.len + model->repo.len + 2u));
  SEQ_TRY(seq_strbuf_append(&declared, model->owner));
  SEQ_TRY(seq_strbuf_push(&declared, '/'));
  SEQ_TRY(seq_strbuf_append(&declared, model->repo));
  const SeqStr key = seq_strbuf_str(&declared);

  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kKnownModels); ++i) {
    if (!seq_str_eq_cstr(key, kKnownModels[i].declared_repo)) {
      continue;
    }
    out->repo = seq_str_from_cstr(kKnownModels[i].gguf_repo);
    out->file = seq_str_from_cstr(kKnownModels[i].file);
    out->quantization = seq_str_from_cstr(kKnownModels[i].quantization);
    out->revision = seq_str_from_cstr(kKnownModels[i].revision);
    out->sha256 = seq_str_from_cstr(kKnownModels[i].sha256);
    return kSeqOk;
  }

  SEQ_TRY(format_error(arena, error,
                       "no runtime artifact is known for %" SEQ_STR_FMT
                       "; set model.gguf_repo, model.gguf_file, "
                       "model.gguf_revision, and model.gguf_sha256 in the "
                       "configuration to map it to a GGUF file",
                       SEQ_STR_ARG(model->url)));
  return kSeqErrNotFound;
}

/* --- Creating an adapter ------------------------------------------------------ */

void seq_model_adapter_destroy(SeqModelAdapter *adapter) {
  if (adapter == nullptr) {
    return;
  }
  /* A second destroy would stop a process that something else has since
   * started, so it is caught here rather than later. */
  SEQ_ASSERT(adapter->vtable != nullptr);
  if (adapter->vtable != nullptr && adapter->vtable->destroy != nullptr) {
    adapter->vtable->destroy(adapter->self);
  }
  adapter->vtable = nullptr;
  adapter->self = nullptr;
}

SeqStatus seq_model_adapter_create(SeqArena *arena, const SeqConfig *config,
                                   const SeqWorkflow *workflow, SeqDir root,
                                   SeqStr lock_relative, SeqStr log_dir,
                                   SeqModelAdapter *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(workflow != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqModelAdapter){0};
  *error = SEQ_STR_EMPTY;
  const SeqStr kind = seq_config_get(config, SEQ_STR_LIT("model.adapter"));

  SeqModelLock loaded;
  const SeqModelLock *lock = nullptr;
  SeqFileKind lock_kind = kSeqFileMissing;
  SEQ_TRY(seq_path_kind_at(root, lock_relative, arena, &lock_kind));
  if (lock_kind != kSeqFileMissing) {
    SEQ_TRY(seq_model_lock_read(arena, root, lock_relative, &loaded, error));
    /* A lock written for a different model is refused rather than ignored: the
     * cache key would otherwise name weights that are not the ones being
     * run. */
    if (!seq_str_eq(loaded.declared_url, workflow->model.url)) {
      SEQ_TRY(format_error(arena, error,
                           "seq.lock was written for %" SEQ_STR_FMT
                           " but the workflow declares %" SEQ_STR_FMT
                           "; run `seqc model pull --update`",
                           SEQ_STR_ARG(loaded.declared_url),
                           SEQ_STR_ARG(workflow->model.url)));
      return kSeqErrMalformed;
    }
    lock = &loaded;
  }

  if (seq_str_eq(kind, SEQ_STR_LIT("fake"))) {
    return seq_fake_adapter_create(arena, config, lock, out, error);
  }
  if (seq_str_eq(kind, SEQ_STR_LIT("llama-server"))) {
    if (lock == nullptr) {
      SEQ_TRY(format_error(arena, error,
                           "the model is not locked for this project; run "
                           "`seqc model pull` first"));
      return kSeqErrNotFound;
    }
    return seq_llama_server_adapter_create(arena, config, lock, log_dir, out,
                                          error);
  }
  SEQ_TRY(format_error(arena, error,
                       "unknown model adapter '%" SEQ_STR_FMT
                       "' (setting model.adapter); use llama-server",
                       SEQ_STR_ARG(kind)));
  return kSeqErrInvalidArgument;
}
