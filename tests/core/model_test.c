/* Tests for the ported model layer: generation settings, seq.lock, artifact
 * resolution, and the two adapters.
 *
 * The lock gets the most attention. It is what pins the weights a build runs
 * against, so every field that would weaken the pin if it were missing has a
 * case here: an absent hash, a hash that is not a hash, a file name with a
 * separator in it, and a lock written for a different model.
 *
 * `seqc model pull` is covered by integration.model_pull through the C++ path
 * and is not reachable from here without a hub; what is tested is the part that
 * decides what to download and where to put it.
 *
 * Takes the work directory as argv[1].
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/arena.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "model/adapters.h"
#include "seq/model.h"
#include "seq/version.h"
#include "support/config.h"
#include "support/sha256.h"

static int failures = 0;
static int checks = 0;

#define CHECK(cond)                                                    \
  do {                                                                 \
    ++checks;                                                          \
    if (!(cond)) {                                                     \
      (void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, \
                    #cond);                                            \
      ++failures;                                                      \
    }                                                                  \
  } while (0)

#define CHECK_STATUS(expr, expected)                                      \
  do {                                                                    \
    const SeqStatus seq_actual_ = (expr);                                 \
    ++checks;                                                             \
    if (seq_actual_ != (expected)) {                                      \
      (void)fprintf(stderr, "%s:%d: %s: expected %s, got %s\n", __FILE__, \
                    __LINE__, #expr, seq_status_name(expected),           \
                    seq_status_name(seq_actual_));                        \
      ++failures;                                                         \
    }                                                                     \
  } while (0)

#define CHECK_STR(actual, expected)                                   \
  do {                                                                \
    const SeqStr seq_a_ = (actual);                                   \
    const SeqStr seq_b_ = (expected);                                 \
    ++checks;                                                         \
    if (!seq_str_eq(seq_a_, seq_b_)) {                                \
      (void)fprintf(stderr,                                           \
                    "%s:%d: %s\n  expected: %" SEQ_STR_FMT            \
                    "\n  actual:   %" SEQ_STR_FMT "\n",               \
                    __FILE__, __LINE__, #actual, SEQ_STR_ARG(seq_b_), \
                    SEQ_STR_ARG(seq_a_));                             \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

#define FATAL(message) seq_panic(__FILE__, __LINE__, __func__, "%s", (message))

static SeqStr g_work = {.ptr = nullptr, .len = 0u};

/* The reference model's pinned artifact, as src/model/model.c records it. */
#define REFERENCE_SHA \
  "cc324af070c2ecbfd324a30884d2f951a7ff756aba85cb811a6ec436933bb046"
#define REFERENCE_FILE "qwen2.5-coder-1.5b-instruct-q4_k_m.gguf"

/* --- Fixture plumbing ------------------------------------------------------ */

static const char *cstr(SeqArena *arena, SeqStr s) {
  const char *text = nullptr;
  if (seq_str_to_cstr(arena, s, &text) != kSeqOk) {
    FATAL("model_test: interior NUL in a path");
  }
  return text;
}

static SeqStr join(SeqArena *arena, SeqStr base, const char *relative) {
  SeqStrBuf buf;
  if (seq_strbuf_init(&buf, arena, base.len + strlen(relative) + 2u) !=
          kSeqOk ||
      seq_strbuf_append(&buf, base) != kSeqOk ||
      seq_strbuf_push(&buf, '/') != kSeqOk ||
      seq_strbuf_append_cstr(&buf, relative) != kSeqOk) {
    FATAL("model_test: out of memory");
  }
  const char *ignored = nullptr;
  if (seq_strbuf_to_cstr(&buf, &ignored) != kSeqOk) {
    FATAL("model_test: out of memory");
  }
  return seq_strbuf_str(&buf);
}

static void write_text(SeqArena *arena, SeqStr path, const char *text) {
  const int fd = open(cstr(arena, path), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) {
    (void)fprintf(stderr, "model_test: cannot write %s\n", cstr(arena, path));
    ++failures;
    return;
  }
  const size_t len = strlen(text);
  const ssize_t wrote = write(fd, text, len);
  if (wrote < 0 || (size_t)wrote != len) {
    ++failures;
  }
  (void)close(fd);
}

static SeqDir open_work(SeqArena *arena, const char *name) {
  const SeqStr path = join(arena, g_work, name);
  SeqDir parent;
  if (seq_dir_open_root(cstr(arena, g_work), &parent) != kSeqOk) {
    FATAL("model_test: cannot open the work directory");
  }
  (void)seq_dir_remove_all(parent, seq_str_from_cstr(name), arena);
  if (seq_dir_make_all(parent, seq_str_from_cstr(name), arena) != kSeqOk) {
    FATAL("model_test: cannot create a fixture directory");
  }
  seq_dir_close(&parent);
  SeqDir dir;
  if (seq_dir_open_root(cstr(arena, path), &dir) != kSeqOk) {
    FATAL("model_test: cannot open a fixture directory");
  }
  return dir;
}

static SeqModelLock reference_lock(void) {
  SeqModelLock lock = {0};
  lock.declared_url =
      SEQ_STR_LIT("https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B-Instruct");
  lock.declared_revision = SEQ_STR_EMPTY;
  lock.repo = SEQ_STR_LIT("Qwen/Qwen2.5-Coder-1.5B-Instruct-GGUF");
  lock.revision = SEQ_STR_LIT("f86cb2c1fa58255f8052cc32aeede1b7482d4361");
  lock.file = SEQ_STR_LIT(REFERENCE_FILE);
  lock.quantization = SEQ_STR_LIT("q4_k_m");
  lock.sha256 = SEQ_STR_LIT(REFERENCE_SHA);
  lock.grammar_version = SEQ_GRAMMAR_VERSION;
  lock.prompt_version = SEQ_PROMPT_VERSION;
  return lock;
}

/* --- Generation settings ---------------------------------------------------- */

static void test_generation_settings(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  SeqGenerationSettings settings;
  seq_generation_settings_from_config(&settings, &config);
  /* Not configurable: a nonzero temperature would make two builds with the
   * same cache key produce different programs. */
  CHECK(settings.temperature == 0.0);
  CHECK(settings.seed == 1);
  CHECK(settings.max_output_tokens == 4096);
  CHECK(settings.context_tokens == 32768);
  CHECK(settings.timeout_seconds == 900);
  CHECK(settings.max_response_bytes == 512u * 1024u);

  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("model.max_response_kib"),
                              SEQ_STR_LIT("8")),
               kSeqOk);
  seq_generation_settings_from_config(&settings, &config);
  CHECK(settings.max_response_bytes == 8u * 1024u);

  /* The serialized form carries only what affects the output, because it goes
   * into the cache key: a timeout change must not invalidate a build. */
  SeqJson *json = nullptr;
  CHECK_STATUS(seq_generation_settings_to_json(arena, &settings, &json),
               kSeqOk);
  SeqStr text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, json, 0u, &text), kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"seed\":1")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"max_output_tokens\":4096")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"context_tokens\":32768")));
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("timeout")));
  CHECK(!seq_str_contains(text, SEQ_STR_LIT("max_response")));
}

/* --- The lock ----------------------------------------------------------------- */

static void test_lock_round_trip(SeqArena *arena) {
  const SeqModelLock lock = reference_lock();
  SeqJson *json = nullptr;
  CHECK_STATUS(seq_model_lock_to_json(arena, &lock, &json), kSeqOk);
  SeqStr text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, json, 0u, &text), kSeqOk);
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\"lock_version\":1")));

  SeqModelLock loaded;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_model_lock_from_json(arena, json, &loaded, &error), kSeqOk);
  CHECK(seq_str_is_empty(error));
  CHECK_STR(loaded.declared_url, lock.declared_url);
  CHECK_STR(loaded.repo, lock.repo);
  CHECK_STR(loaded.revision, lock.revision);
  CHECK_STR(loaded.file, lock.file);
  CHECK_STR(loaded.quantization, lock.quantization);
  CHECK_STR(loaded.sha256, lock.sha256);
  CHECK(loaded.grammar_version == SEQ_GRAMMAR_VERSION);
  CHECK(loaded.prompt_version == SEQ_PROMPT_VERSION);
}

/* Each of these would weaken the pin if it were accepted. */
static void test_lock_rejections(SeqArena *arena) {
  static const struct {
    const char *what;
    const char *json;
  } kBad[] = {
      {"no version", "{}"},
      {"wrong version", "{\"lock_version\":2}"},
      {"not an object", "[]"},
      {"missing declared_url",
       "{\"lock_version\":1,\"repo\":\"a/b\",\"revision\":\"r\","
       "\"file\":\"m.gguf\",\"sha256\":\"" REFERENCE_SHA "\"}"},
      {"missing repo",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"revision\":\"r\","
       "\"file\":\"m.gguf\",\"sha256\":\"" REFERENCE_SHA "\"}"},
      {"missing revision",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"file\":\"m.gguf\",\"sha256\":\"" REFERENCE_SHA "\"}"},
      {"no hash",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"m.gguf\"}"},
      {"short hash",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"m.gguf\",\"sha256\":\"abc\"}"},
      {"uppercase hash",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"m.gguf\",\"sha256\":\"CC324AF070C2ECBFD"
       "324A30884D2F951A7FF756ABA85CB811A6EC436933BB046\"}"},
      /* A file name with a separator would put the cache path outside the
       * hash directory it is supposed to live in. */
      {"file with a separator",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"sub/m.gguf\",\"sha256\":\"" REFERENCE_SHA
       "\"}"},
      {"file that escapes",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"../m.gguf\",\"sha256\":\"" REFERENCE_SHA
       "\"}"},
      {"absolute file",
       "{\"lock_version\":1,\"declared_url\":\"u\",\"repo\":\"a/b\","
       "\"revision\":\"r\",\"file\":\"/etc/passwd\",\"sha256\":\"" REFERENCE_SHA
       "\"}"},
  };

  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kBad); ++i) {
    SeqJson *json = nullptr;
    SeqStr parse_error = SEQ_STR_EMPTY;
    CHECK_STATUS(seq_json_parse(arena, seq_str_from_cstr(kBad[i].json), 0u,
                                &json, &parse_error),
                 kSeqOk);
    SeqModelLock loaded;
    SeqStr error = SEQ_STR_EMPTY;
    const SeqStatus status =
        seq_model_lock_from_json(arena, json, &loaded, &error);
    ++checks;
    if (status != kSeqErrMalformed || seq_str_is_empty(error)) {
      (void)fprintf(stderr, "%s:%d: %s was accepted (status %s)\n", __FILE__,
                    __LINE__, kBad[i].what, seq_status_name(status));
      ++failures;
    }
  }
}

static void test_lock_read_write(SeqArena *arena) {
  SeqDir dir = open_work(arena, "lock");
  const SeqModelLock lock = reference_lock();
  SeqStr error = SEQ_STR_EMPTY;

  CHECK_STATUS(
      seq_model_lock_write(arena, dir, SEQ_STR_LIT("seq.lock"), &lock, &error),
      kSeqOk);
  SeqModelLock loaded;
  CHECK_STATUS(
      seq_model_lock_read(arena, dir, SEQ_STR_LIT("seq.lock"), &loaded, &error),
      kSeqOk);
  CHECK_STR(loaded.sha256, lock.sha256);
  CHECK_STR(loaded.file, lock.file);

  /* The file is human-readable and newline-terminated: it is committed to the
   * user's repository. */
  SeqStr text = SEQ_STR_EMPTY;
  CHECK_STATUS(
      seq_io_read_file(arena, dir, SEQ_STR_LIT("seq.lock"), 0u, &text), kSeqOk);
  CHECK(seq_str_ends_with(text, SEQ_STR_LIT("\n")));
  CHECK(seq_str_contains(text, SEQ_STR_LIT("\n  \"repo\"")));

  /* A missing lock is reported, not invented. */
  CHECK_STATUS(seq_model_lock_read(arena, dir, SEQ_STR_LIT("absent.lock"),
                                   &loaded, &error),
               kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("absent.lock")));

  /* A corrupt lock names the file so the user knows which one to fix. */
  write_text(arena, join(arena, join(arena, g_work, "lock"), "broken.lock"),
             "{not json");
  CHECK_STATUS(seq_model_lock_read(arena, dir, SEQ_STR_LIT("broken.lock"),
                                   &loaded, &error),
               kSeqErrMalformed);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("broken.lock")));

  seq_dir_close(&dir);
}

static void test_weights_path(SeqArena *arena) {
  const SeqModelLock lock = reference_lock();
  SeqStr path = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_model_weights_path(arena, &lock, &path), kSeqOk);
  /* Keyed by hash, so two locks naming the same bytes share one download and a
   * mismatched file cannot occupy a correct one's slot. */
  CHECK(seq_str_contains(path, SEQ_STR_LIT("/models/" REFERENCE_SHA "/")));
  CHECK(seq_str_ends_with(path, SEQ_STR_LIT(REFERENCE_FILE)));
  CHECK(seq_path_is_absolute(path));
}

/* --- Artifact resolution --------------------------------------------------------- */

static SeqModelRef reference_ref(void) {
  SeqModelRef model = {0};
  model.url =
      SEQ_STR_LIT("https://huggingface.co/Qwen/Qwen2.5-Coder-1.5B-Instruct");
  model.owner = SEQ_STR_LIT("Qwen");
  model.repo = SEQ_STR_LIT("Qwen2.5-Coder-1.5B-Instruct");
  model.revision = SEQ_STR_EMPTY;
  model.server = SEQ_STR_EMPTY;
  return model;
}

static void test_resolve_known_model(SeqArena *arena) {
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  const SeqModelRef model = reference_ref();

  SeqModelLock lock;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(
      seq_model_resolve_artifact(arena, &model, &config, &lock, &error),
      kSeqOk);
  CHECK(seq_str_is_empty(error));
  CHECK_STR(lock.repo, SEQ_STR_LIT("Qwen/Qwen2.5-Coder-1.5B-Instruct-GGUF"));
  CHECK_STR(lock.file, SEQ_STR_LIT(REFERENCE_FILE));
  CHECK_STR(lock.sha256, SEQ_STR_LIT(REFERENCE_SHA));
  CHECK(lock.grammar_version == SEQ_GRAMMAR_VERSION);
  CHECK(lock.prompt_version == SEQ_PROMPT_VERSION);

  /* An unknown model is an error, never a guess: running substitute weights
   * would make the build irreproducible and the cache key wrong. */
  SeqModelRef unknown = model;
  unknown.url = SEQ_STR_LIT("https://huggingface.co/someone/unknown-model");
  unknown.owner = SEQ_STR_LIT("someone");
  unknown.repo = SEQ_STR_LIT("unknown-model");
  CHECK_STATUS(
      seq_model_resolve_artifact(arena, &unknown, &config, &lock, &error),
      kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("no runtime artifact is known")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("model.gguf_repo")));
}

static void test_resolve_user_mapping(SeqArena *arena) {
  const SeqModelRef model = reference_ref();
  SeqModelLock lock;
  SeqStr error = SEQ_STR_EMPTY;

  /* All four settings or none: three of four would resolve to a URL with a
   * hole in it, or to a download nothing verifies. */
  SeqConfig partial;
  CHECK_STATUS(seq_config_defaults(&partial, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&partial, SEQ_STR_LIT("model.gguf_repo"),
                              SEQ_STR_LIT("me/mine")),
               kSeqOk);
  CHECK_STATUS(
      seq_model_resolve_artifact(arena, &model, &partial, &lock, &error),
      kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("incomplete")));

  SeqConfig bad_hash;
  CHECK_STATUS(seq_config_defaults(&bad_hash, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_hash, SEQ_STR_LIT("model.gguf_repo"),
                              SEQ_STR_LIT("me/mine")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_hash, SEQ_STR_LIT("model.gguf_file"),
                              SEQ_STR_LIT("m.gguf")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_hash, SEQ_STR_LIT("model.gguf_revision"),
                              SEQ_STR_LIT("main")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_hash, SEQ_STR_LIT("model.gguf_sha256"),
                              SEQ_STR_LIT("not-a-hash")),
               kSeqOk);
  CHECK_STATUS(
      seq_model_resolve_artifact(arena, &model, &bad_hash, &lock, &error),
      kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("64 lowercase hex digits")));

  /* A file name that is a path is refused: it becomes a cache path. */
  SeqConfig bad_file;
  CHECK_STATUS(seq_config_defaults(&bad_file, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_file, SEQ_STR_LIT("model.gguf_repo"),
                              SEQ_STR_LIT("me/mine")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_file, SEQ_STR_LIT("model.gguf_file"),
                              SEQ_STR_LIT("../../etc/passwd")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_file, SEQ_STR_LIT("model.gguf_revision"),
                              SEQ_STR_LIT("main")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&bad_file, SEQ_STR_LIT("model.gguf_sha256"),
                              SEQ_STR_LIT(REFERENCE_SHA)),
               kSeqOk);
  CHECK_STATUS(
      seq_model_resolve_artifact(arena, &model, &bad_file, &lock, &error),
      kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("plain file name")));

  /* A complete mapping wins over the built-in table, so an unknown model can
   * be used without changing seqc. */
  SeqConfig good;
  CHECK_STATUS(seq_config_defaults(&good, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&good, SEQ_STR_LIT("model.gguf_repo"),
                              SEQ_STR_LIT("me/mine")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&good, SEQ_STR_LIT("model.gguf_file"),
                              SEQ_STR_LIT("m.gguf")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&good, SEQ_STR_LIT("model.gguf_revision"),
                              SEQ_STR_LIT("main")),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&good, SEQ_STR_LIT("model.gguf_sha256"),
                              SEQ_STR_LIT(REFERENCE_SHA)),
               kSeqOk);
  CHECK_STATUS(seq_config_set(&good, SEQ_STR_LIT("model.gguf_quantization"),
                              SEQ_STR_LIT("q8_0")),
               kSeqOk);
  CHECK_STATUS(seq_model_resolve_artifact(arena, &model, &good, &lock, &error),
               kSeqOk);
  CHECK_STR(lock.repo, SEQ_STR_LIT("me/mine"));
  CHECK_STR(lock.file, SEQ_STR_LIT("m.gguf"));
  CHECK_STR(lock.quantization, SEQ_STR_LIT("q8_0"));
}

/* --- The fake adapter -------------------------------------------------------- */

static const char *const kScript =
    "{\n"
    "  \"plan\": [ {\"steps\": [1, 2]} ],\n"
    "  \"generate\": [ {\"step_functions\": \"one\"},\n"
    "                  {\"step_functions\": \"two\"},\n"
    "                  \"not json at all\",\n"
    "                  {\"$error\": \"the provider fell over\"} ],\n"
    "  \"test\": [ {\"test_cases\": \"t\"} ]\n"
    "}\n";

static void test_fake_adapter(SeqArena *arena) {
  SeqDir dir = open_work(arena, "fake");
  const SeqStr script_path = join(arena, join(arena, g_work, "fake"),
                                  "script.json");
  write_text(arena, script_path, kScript);
  const SeqStr log_path = join(arena, join(arena, g_work, "fake"), "calls.log");

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(
      seq_config_set(&config, SEQ_STR_LIT("model.fake_script"), script_path),
      kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("model.fake_log"), log_path),
               kSeqOk);

  SeqModelAdapter adapter;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_fake_adapter_create(arena, &config, nullptr, &adapter,
                                       &error),
               kSeqOk);
  CHECK_STR(seq_model_name(&adapter), SEQ_STR_LIT("fake"));
  CHECK_STATUS(seq_model_start(&adapter, arena, &error), kSeqOk);

  /* The identity carries the script hash, so a changed script invalidates the
   * build cache exactly as changed weights would. */
  SeqJson *identity = nullptr;
  CHECK_STATUS(seq_model_identity(&adapter, arena, &identity), kSeqOk);
  SeqStr identity_text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, identity, 0u, &identity_text), kSeqOk);
  CHECK(seq_str_contains(identity_text, SEQ_STR_LIT("\"adapter\":\"fake\"")));
  CHECK(seq_str_contains(identity_text, SEQ_STR_LIT("script_sha256")));
  CHECK(!seq_str_contains(identity_text, SEQ_STR_LIT("\"lock\"")));

  int tokens = 0;
  CHECK_STATUS(seq_model_count_tokens(&adapter, arena, SEQ_STR_LIT("abcdefgh"),
                                      &tokens, &error),
               kSeqOk);
  CHECK(tokens == 2);

  SeqGenerationSettings settings;
  seq_generation_settings_from_config(&settings, &config);

  SeqJson *schema = nullptr;
  CHECK_STATUS(seq_json_new_object(arena, &schema), kSeqOk);
  SeqInferenceRequest request = {.kind = SEQ_STR_LIT("plan"),
                                 .system = SEQ_STR_LIT("s"),
                                 .user = SEQ_STR_LIT("u"),
                                 .schema = schema};
  SeqInferenceResult result;
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(result.ok);
  CHECK_STR(result.content, SEQ_STR_LIT("{\"steps\":[1,2]}"));

  /* "generate" and "repair" draw from the same array, in order, which is what
   * lets a test script a first attempt and its repair. */
  request.kind = SEQ_STR_LIT("generate");
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(result.ok);
  CHECK_STR(result.content, SEQ_STR_LIT("{\"step_functions\":\"one\"}"));
  request.kind = SEQ_STR_LIT("repair");
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(result.ok);
  CHECK_STR(result.content, SEQ_STR_LIT("{\"step_functions\":\"two\"}"));

  /* A string entry is returned verbatim, so a malformed response can be
   * scripted. The pipeline has to be tested against output that does not match
   * the schema. */
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(result.ok);
  CHECK_STR(result.content, SEQ_STR_LIT("not json at all"));

  /* {"$error": ...} fails like a provider error rather than returning
   * content. */
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(!result.ok);
  CHECK_STR(result.error, SEQ_STR_LIT("the provider fell over"));

  /* Running off the end of the script says which response was missing. */
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(!result.ok);
  CHECK(seq_str_contains(result.error,
                         SEQ_STR_LIT("no scripted response number 5")));
  CHECK(seq_str_contains(result.error, SEQ_STR_LIT("'generate'")));

  /* "test-repair" draws from "test". */
  request.kind = SEQ_STR_LIT("test-repair");
  CHECK_STATUS(
      seq_model_complete(&adapter, arena, &request, &settings, &result),
      kSeqOk);
  CHECK(result.ok);
  CHECK_STR(result.content, SEQ_STR_LIT("{\"test_cases\":\"t\"}"));

  seq_model_adapter_destroy(&adapter);

  /* The log records every call in order, which is how a test asserts that a
   * repair was attempted rather than inferring it from the output. */
  SeqStr log = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_io_read_file(arena, dir, SEQ_STR_LIT("calls.log"), 0u, &log),
               kSeqOk);
  CHECK_STR(log, SEQ_STR_LIT("plan\ngenerate\nrepair\nrepair\nrepair\nrepair\n"
                             "test-repair\n"));

  seq_dir_close(&dir);
}

static void test_fake_adapter_rejections(SeqArena *arena) {
  SeqDir dir = open_work(arena, "fakebad");
  SeqModelAdapter adapter;
  SeqStr error = SEQ_STR_EMPTY;

  SeqConfig no_script;
  CHECK_STATUS(seq_config_defaults(&no_script, arena), kSeqOk);
  CHECK_STATUS(seq_fake_adapter_create(arena, &no_script, nullptr, &adapter,
                                       &error),
               kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("model.fake_script")));

  SeqConfig absent;
  CHECK_STATUS(seq_config_defaults(&absent, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&absent, SEQ_STR_LIT("model.fake_script"),
                              join(arena, g_work, "fakebad/no-such.json")),
               kSeqOk);
  CHECK_STATUS(
      seq_fake_adapter_create(arena, &absent, nullptr, &adapter, &error),
      kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("file not found")));

  const SeqStr bad = join(arena, join(arena, g_work, "fakebad"), "bad.json");
  write_text(arena, bad, "[1, 2, 3]");
  SeqConfig not_object;
  CHECK_STATUS(seq_config_defaults(&not_object, arena), kSeqOk);
  CHECK_STATUS(
      seq_config_set(&not_object, SEQ_STR_LIT("model.fake_script"), bad),
      kSeqOk);
  CHECK_STATUS(
      seq_fake_adapter_create(arena, &not_object, nullptr, &adapter, &error),
      kSeqErrMalformed);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("expected a JSON object")));

  seq_dir_close(&dir);
}

/* --- Adapter selection ---------------------------------------------------------- */

static void test_adapter_selection(SeqArena *arena) {
  SeqDir dir = open_work(arena, "select");
  const SeqStr script_path =
      join(arena, join(arena, g_work, "select"), "script.json");
  write_text(arena, script_path, kScript);

  SeqWorkflow workflow = {0};
  workflow.model = reference_ref();

  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
  CHECK_STATUS(
      seq_config_set(&config, SEQ_STR_LIT("model.fake_script"), script_path),
      kSeqOk);
  CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("model.adapter"),
                              SEQ_STR_LIT("fake")),
               kSeqOk);

  SeqModelAdapter adapter;
  SeqStr error = SEQ_STR_EMPTY;
  /* The fake adapter works without a lock, so the pipeline can be tested from
   * a bare project. */
  CHECK_STATUS(seq_model_adapter_create(arena, &config, &workflow, dir,
                                        SEQ_STR_LIT("seq.lock"), g_work,
                                        &adapter, &error),
               kSeqOk);
  CHECK_STR(seq_model_name(&adapter), SEQ_STR_LIT("fake"));
  seq_model_adapter_destroy(&adapter);

  /* llama-server without a lock is refused rather than defaulted. */
  SeqConfig llama;
  CHECK_STATUS(seq_config_defaults(&llama, arena), kSeqOk);
  CHECK_STATUS(seq_model_adapter_create(arena, &llama, &workflow, dir,
                                       SEQ_STR_LIT("seq.lock"), g_work,
                                       &adapter, &error),
               kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("not locked for this project")));

  /* With a lock it is created, and the identity names the locked file. */
  const SeqModelLock lock = reference_lock();
  CHECK_STATUS(
      seq_model_lock_write(arena, dir, SEQ_STR_LIT("seq.lock"), &lock, &error),
      kSeqOk);
  CHECK_STATUS(seq_model_adapter_create(arena, &llama, &workflow, dir,
                                        SEQ_STR_LIT("seq.lock"), g_work,
                                        &adapter, &error),
               kSeqOk);
  CHECK_STR(seq_model_name(&adapter), SEQ_STR_LIT("llama-server"));
  SeqJson *identity = nullptr;
  CHECK_STATUS(seq_model_identity(&adapter, arena, &identity), kSeqOk);
  SeqStr identity_text = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_json_dump(arena, identity, 0u, &identity_text), kSeqOk);
  CHECK(seq_str_contains(identity_text, SEQ_STR_LIT(REFERENCE_FILE)));
  /* Destroy is safe on an adapter whose start was never called. */
  seq_model_adapter_destroy(&adapter);

  /* A lock written for a different model is refused rather than ignored: the
   * cache key would otherwise name weights that are not the ones being run. */
  SeqWorkflow other = workflow;
  other.model.url = SEQ_STR_LIT("https://huggingface.co/someone/other");
  CHECK_STATUS(seq_model_adapter_create(arena, &llama, &other, dir,
                                       SEQ_STR_LIT("seq.lock"), g_work,
                                       &adapter, &error),
               kSeqErrMalformed);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("seq.lock was written for")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("model pull --update")));

  /* An unknown adapter names the setting. */
  SeqConfig unknown;
  CHECK_STATUS(seq_config_defaults(&unknown, arena), kSeqOk);
  CHECK_STATUS(seq_config_set(&unknown, SEQ_STR_LIT("model.adapter"),
                              SEQ_STR_LIT("openai")),
               kSeqOk);
  CHECK_STATUS(seq_model_adapter_create(arena, &unknown, &workflow, dir,
                                       SEQ_STR_LIT("seq.lock"), g_work,
                                       &adapter, &error),
               kSeqErrInvalidArgument);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("unknown model adapter")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("model.adapter")));

  seq_dir_close(&dir);
}

/* --- The llama-server adapter ----------------------------------------------------
 *
 * Without a server the reachable surface is the endpoint parser and the two
 * refusals that gate it. Those are the parts that matter here: they are what
 * keeps inference on the machine and on the locked weights. */

static void test_llama_endpoint_rules(SeqArena *arena) {
  SeqDir dir = open_work(arena, "llama");
  const SeqModelLock lock = reference_lock();

  static const struct {
    const char *endpoint;
    bool loopback;
  } kEndpoints[] = {
      {"http://127.0.0.1:8080", true},
      {"http://localhost:8080/", true},
      /* Not loopback: inference must not leave the machine in v0.1. */
      {"http://192.168.1.5:8080", false},
      {"http://example.com:80", false},
  };

  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kEndpoints); ++i) {
    SeqConfig config;
    CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
    CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("model.endpoint"),
                                seq_str_from_cstr(kEndpoints[i].endpoint)),
                 kSeqOk);
    SeqModelAdapter adapter;
    SeqStr error = SEQ_STR_EMPTY;
    CHECK_STATUS(seq_llama_server_adapter_create(arena, &config, &lock, g_work,
                                                 &adapter, &error),
                 kSeqOk);
    const SeqStatus started = seq_model_start(&adapter, arena, &error);
    ++checks;
    if (kEndpoints[i].loopback) {
      /* Nothing is listening, so a loopback endpoint gets as far as the health
       * check and fails there rather than being refused outright. */
      if (started != kSeqErrIo ||
          !seq_str_contains(error, SEQ_STR_LIT("is not ready"))) {
        (void)fprintf(stderr, "%s:%d: %s: expected a health-check failure, "
                              "got %s: %" SEQ_STR_FMT "\n",
                      __FILE__, __LINE__, kEndpoints[i].endpoint,
                      seq_status_name(started), SEQ_STR_ARG(error));
        ++failures;
      }
    } else {
      if (started != kSeqErrDenied ||
          !seq_str_contains(error, SEQ_STR_LIT("must be a loopback address"))) {
        (void)fprintf(stderr,
                      "%s:%d: %s: expected a loopback refusal, got %s: "
                      "%" SEQ_STR_FMT "\n",
                      __FILE__, __LINE__, kEndpoints[i].endpoint,
                      seq_status_name(started), SEQ_STR_ARG(error));
        ++failures;
      }
    }
    seq_model_adapter_destroy(&adapter);
  }

  /* A malformed endpoint is refused before any socket is created. */
  static const char *const kMalformed[] = {
      "127.0.0.1:8080",           /* no scheme */
      "https://127.0.0.1:8080",   /* wrong scheme; there is no TLS client */
      "http://127.0.0.1",         /* no port */
      "http://127.0.0.1:0",       /* port zero */
      "http://127.0.0.1:99999",   /* out of range */
      "http://127.0.0.1:80x",     /* not a number */
      "http://:8080",             /* no host */
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kMalformed); ++i) {
    SeqConfig config;
    CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);
    CHECK_STATUS(seq_config_set(&config, SEQ_STR_LIT("model.endpoint"),
                                seq_str_from_cstr(kMalformed[i])),
                 kSeqOk);
    SeqModelAdapter adapter;
    SeqStr error = SEQ_STR_EMPTY;
    CHECK_STATUS(seq_llama_server_adapter_create(arena, &config, &lock, g_work,
                                                 &adapter, &error),
                 kSeqOk);
    const SeqStatus started = seq_model_start(&adapter, arena, &error);
    ++checks;
    if (started != kSeqErrInvalidArgument ||
        !seq_str_contains(error, SEQ_STR_LIT("must look like"))) {
      (void)fprintf(stderr,
                    "%s:%d: %s was not rejected as malformed (%s): "
                    "%" SEQ_STR_FMT "\n",
                    __FILE__, __LINE__, kMalformed[i],
                    seq_status_name(started), SEQ_STR_ARG(error));
      ++failures;
    }
    seq_model_adapter_destroy(&adapter);
  }

  seq_dir_close(&dir);
}

static void test_llama_requires_matching_weights(SeqArena *arena) {
  const SeqModelLock lock = reference_lock();
  SeqConfig config;
  CHECK_STATUS(seq_config_defaults(&config, arena), kSeqOk);

  SeqModelAdapter adapter;
  SeqStr error = SEQ_STR_EMPTY;
  CHECK_STATUS(seq_llama_server_adapter_create(arena, &config, &lock, g_work,
                                               &adapter, &error),
               kSeqOk);
  /* Nothing has been downloaded, so starting its own server stops at the
   * weights check rather than launching anything. */
  CHECK_STATUS(seq_model_start(&adapter, arena, &error), kSeqErrNotFound);
  CHECK(seq_str_contains(error, SEQ_STR_LIT("not downloaded")));
  CHECK(seq_str_contains(error, SEQ_STR_LIT("seqc model pull")));
  seq_model_adapter_destroy(&adapter);
}

int main(int argc, char *argv[]) {
  if (argc < 2) {
    (void)fprintf(stderr, "usage: %s <work-directory>\n", argv[0]);
    return 2;
  }

  SeqArena arena;
  if (seq_arena_init(&arena, 0u) != kSeqOk) {
    (void)fprintf(stderr, "model_test: cannot create an arena\n");
    return 1;
  }
  g_work = seq_str_from_cstr(argv[1]);

  /* The weights path comes from the cache directory, which follows
   * XDG_CACHE_HOME. Pointing it into the work directory keeps the test from
   * reading or writing the developer's real model cache. */
  if (setenv("XDG_CACHE_HOME", cstr(&arena, join(&arena, g_work, "cache")), 1) !=
      0) {
    (void)fprintf(stderr, "model_test: cannot set XDG_CACHE_HOME\n");
    return 1;
  }

  test_generation_settings(&arena);
  test_lock_round_trip(&arena);
  test_lock_rejections(&arena);
  test_lock_read_write(&arena);
  test_weights_path(&arena);
  test_resolve_known_model(&arena);
  test_resolve_user_mapping(&arena);
  test_fake_adapter(&arena);
  test_fake_adapter_rejections(&arena);
  test_adapter_selection(&arena);
  test_llama_endpoint_rules(&arena);
  test_llama_requires_matching_weights(&arena);

  seq_arena_release(&arena);

  if (failures != 0) {
    (void)fprintf(stderr, "%d of %d checks failed\n", failures, checks);
    return 1;
  }
  (void)printf("all %d checks passed\n", checks);
  return 0;
}
