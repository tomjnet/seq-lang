/* Scripted model adapter for deterministic tests.
 *
 * The script is a JSON file with one array of responses per request family:
 *
 *   {
 *     "plan":     [ {...} ],
 *     "generate": [ {"step_functions": "..."}, {"step_functions": "..."} ],
 *     "test":     [ {"test_cases": "..."} ]
 *   }
 *
 * "generate" also serves repair requests and "test" also serves test-repair
 * requests, in order. An object entry is returned as its JSON text, a string
 * entry is returned verbatim (to script malformed responses), and
 * {"$error": "message"} makes the call fail like a provider error.
 *
 * Scripting a malformed response is the point of the string form, not an
 * oversight: the pipeline has to be tested against output that does not match
 * the schema, which is what a real model produces often enough to matter.
 */
#define _POSIX_C_SOURCE 200809L

#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "model/adapters.h"
#include "support/sha256.h"

/* The five request kinds collapse to three families. A fixed array rather than
 * a map: the set is closed and three linear comparisons beat a hash. */
#define SEQ_FAKE_FAMILY_COUNT 3u

static const char *const kFamilies[SEQ_FAKE_FAMILY_COUNT] = {"plan", "generate",
                                                             "test"};

typedef struct SeqFakeAdapter {
  const SeqJson *script;
  SeqStr script_hash;
  SeqStr log_path;
  /* Owned copy, because the caller's lock may live in a shorter-lived frame.
   * `has_lock` rather than a null pointer, per the memory model: a null owning
   * pointer standing for "none" is what the model forbids. */
  SeqModelLock lock;
  bool has_lock;
  size_t next[SEQ_FAKE_FAMILY_COUNT];
} SeqFakeAdapter;

static size_t family_index(SeqStr kind) {
  if (seq_str_eq(kind, SEQ_STR_LIT("plan"))) {
    return 0u;
  }
  if (seq_str_eq(kind, SEQ_STR_LIT("test")) ||
      seq_str_eq(kind, SEQ_STR_LIT("test-repair"))) {
    return 2u;
  }
  /* "generate", "repair", and anything else. */
  return 1u;
}

static SeqStr fake_name(const void *self) {
  (void)self;
  return SEQ_STR_LIT("fake");
}

static SeqStatus fake_identity(void *self, SeqArena *arena, SeqJson **out) {
  SeqFakeAdapter *const adapter = self;
  SeqJson *identity = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &identity));
  SEQ_TRY(seq_json_new_string(arena, SEQ_STR_LIT("fake"), &value));
  SEQ_TRY(seq_json_set(arena, identity, SEQ_STR_LIT("adapter"), value));
  SEQ_TRY(seq_json_new_string(arena, adapter->script_hash, &value));
  SEQ_TRY(seq_json_set(arena, identity, SEQ_STR_LIT("script_sha256"), value));
  if (adapter->has_lock) {
    SeqJson *lock = nullptr;
    SEQ_TRY(seq_model_lock_to_json(arena, &adapter->lock, &lock));
    SEQ_TRY(seq_json_set(arena, identity, SEQ_STR_LIT("lock"), lock));
  }
  *out = identity;
  return kSeqOk;
}

static SeqStatus fake_start(void *self, SeqArena *arena, SeqStr *error) {
  (void)self;
  (void)arena;
  *error = SEQ_STR_EMPTY;
  return kSeqOk;
}

static SeqStatus fake_count_tokens(void *self, SeqArena *arena, SeqStr text,
                                   int *out_tokens, SeqStr *error) {
  (void)self;
  (void)arena;
  *error = SEQ_STR_EMPTY;
  /* Four bytes per token, which is close enough for a budget check and does
   * not need a tokenizer. The real adapter asks the server. */
  return seq_checked_to_int((text.len + 3u) / 4u, out_tokens);
}

/* Appends one line per call, so a test can assert which requests were made and
 * in which order. Append mode and a single write, because two processes may
 * share the log when an integration test runs seqc twice. */
static void fake_log(SeqArena *arena, SeqStr path, SeqStr kind) {
  if (seq_str_is_empty(path)) {
    return;
  }
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, path, &text) != kSeqOk) {
    return;
  }
  const int fd = open(text, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) {
    return;
  }
  char line[64];
  size_t len = kind.len < sizeof(line) - 2u ? kind.len : sizeof(line) - 2u;
  if (len != 0u) {
    memcpy(line, kind.ptr, len);
  }
  line[len] = '\n';
  ++len;
  const ssize_t ignored = write(fd, line, len);
  (void)ignored;
  (void)close(fd);
}

static SeqStatus fake_complete(void *self, SeqArena *arena,
                               const SeqInferenceRequest *request,
                               const SeqGenerationSettings *settings,
                               SeqInferenceResult *out) {
  (void)settings;
  SeqFakeAdapter *const adapter = self;

  *out = (SeqInferenceResult){0};
  out->content = SEQ_STR_EMPTY;
  out->error = SEQ_STR_EMPTY;

  fake_log(arena, adapter->log_path, request->kind);

  const size_t family = family_index(request->kind);
  const SeqJson *const responses =
      seq_json_find(adapter->script, seq_str_from_cstr(kFamilies[family]));
  const size_t index = adapter->next[family];
  adapter->next[family] = index + 1u;

  const SeqJson *const entry =
      responses != nullptr && responses->type == kSeqJsonArray
          ? seq_json_at(responses, index)
          : nullptr;
  if (entry == nullptr) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
    SEQ_TRY(seq_strbuf_appendf(
        &buf, "fake adapter has no scripted response number %zu for '%s'",
        index + 1u, kFamilies[family]));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }

  if (entry->type == kSeqJsonString) {
    out->ok = true;
    out->content = entry->string;
    return kSeqOk;
  }
  const SeqJson *const failure = seq_json_find(entry, SEQ_STR_LIT("$error"));
  if (failure != nullptr) {
    out->error = failure->type == kSeqJsonString
                     ? failure->string
                     : SEQ_STR_LIT("scripted provider error");
    return kSeqOk;
  }
  out->ok = true;
  return seq_json_dump(arena, entry, 0u, &out->content);
}

static void fake_destroy(void *self) {
  /* Nothing outside the arena: the script and the hash are arena-owned and the
   * log file is opened and closed per write. */
  (void)self;
}

static const SeqModelAdapterVtable kFakeVtable = {
    .name = fake_name,
    .identity = fake_identity,
    .start = fake_start,
    .count_tokens = fake_count_tokens,
    .complete = fake_complete,
    .destroy = fake_destroy,
};

SeqStatus seq_fake_adapter_create(SeqArena *arena, const SeqConfig *config,
                                  const SeqModelLock *lock,
                                  SeqModelAdapter *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqModelAdapter){0};
  *error = SEQ_STR_EMPTY;

  const SeqStr script_path =
      seq_config_get(config, SEQ_STR_LIT("model.fake_script"));
  if (seq_str_is_empty(script_path)) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
    SEQ_TRY(seq_strbuf_append_cstr(
        &buf, "the fake adapter needs a script (setting model.fake_script)"));
    *error = seq_strbuf_str(&buf);
    return kSeqErrInvalidArgument;
  }

  /* The script is read with a root descriptor on its own directory, like every
   * other file access in the project. It is a test fixture, but the path comes
   * from a setting and settings are not more trustworthy for being used by
   * tests. */
  const SeqStr directory = seq_path_parent(script_path);
  const SeqStr basename = seq_path_basename(script_path);
  const char *directory_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(
      arena, seq_str_is_empty(directory) ? SEQ_STR_LIT(".") : directory,
      &directory_text));

  SeqDir dir;
  if (seq_dir_open_root(directory_text, &dir) != kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, script_path.len + 32u));
    SEQ_TRY(seq_strbuf_appendf(&buf, "file not found: %" SEQ_STR_FMT,
                               SEQ_STR_ARG(script_path)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrNotFound;
  }
  SeqStr text = SEQ_STR_EMPTY;
  const SeqStatus read = seq_io_read_file(arena, dir, basename, 0u, &text);
  seq_dir_close(&dir);
  if (read != kSeqOk) {
    /* "file not found" and "cannot read" are different problems to the person
     * fixing them, so the two are not collapsed. */
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, script_path.len + 32u));
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               read == kSeqErrNotFound ? "file not found: %"
                                                         SEQ_STR_FMT
                                                       : "cannot read %"
                                                         SEQ_STR_FMT,
                               SEQ_STR_ARG(script_path)));
    *error = seq_strbuf_str(&buf);
    return read;
  }

  SeqJson *script = nullptr;
  SeqStr parse_error = SEQ_STR_EMPTY;
  const SeqStatus parsed =
      seq_json_parse(arena, text, 0u, &script, &parse_error);
  if (parsed != kSeqOk || script->type != kSeqJsonObject) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, script_path.len + 96u));
    SEQ_TRY(seq_strbuf_appendf(
        &buf, "%" SEQ_STR_FMT ": %" SEQ_STR_FMT, SEQ_STR_ARG(script_path),
        SEQ_STR_ARG(seq_str_is_empty(parse_error)
                        ? SEQ_STR_LIT("expected a JSON object")
                        : parse_error)));
    *error = seq_strbuf_str(&buf);
    return parsed == kSeqOk ? kSeqErrMalformed : parsed;
  }

  SeqFakeAdapter *adapter = nullptr;
  SEQ_TRY(SEQ_ARENA_NEW(arena, SeqFakeAdapter, &adapter));
  adapter->script = script;
  adapter->log_path = seq_config_get(config, SEQ_STR_LIT("model.fake_log"));
  if (lock != nullptr) {
    adapter->lock = *lock;
    adapter->has_lock = true;
  }

  char hex[SEQ_SHA256_HEX_LENGTH + 1u];
  seq_sha256_hex(text, hex);
  SEQ_TRY(seq_str_dup(arena, seq_str_from_cstr(hex), &adapter->script_hash));

  out->vtable = &kFakeVtable;
  out->self = adapter;
  return kSeqOk;
}
