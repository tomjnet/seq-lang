/* Adapter for llama.cpp's llama-server.
 *
 * The server is reached over plain HTTP on a loopback address. By default seqc
 * starts it for the duration of one build with the weights pinned in seq.lock;
 * `model.endpoint` selects an already running loopback server instead. v0.1 has
 * no remote adapter, so nothing leaves the machine, and that is enforced rather
 * than documented: a non-loopback endpoint is refused.
 *
 * Two checks here are the supply-chain boundary for the weights, and neither
 * has a fallback:
 *
 *   - before starting its own server, the adapter hashes the cached file and
 *     refuses to start if it does not match seq.lock;
 *   - before using somebody else's server, it asks /props what model is loaded
 *     and refuses if it is not the locked file.
 *
 * The second is weaker than the first - it trusts the server's answer - but the
 * alternative is to run inference against whatever happens to be loaded, which
 * would make the build manifest wrong about what produced the program.
 */
#define _POSIX_C_SOURCE 200809L

#include <time.h>

#include "core/checked.h"
#include "core/io.h"
#include "core/panic.h"
#include "core/str.h"
#include "model/adapters.h"
#include "support/process.h"
#include "support/sha256.h"

typedef struct SeqLlamaAdapter {
  SeqModelLock lock;
  SeqStr log_dir;
  SeqStr program;
  SeqStr endpoint;
  int startup_seconds;
  int context_tokens;
  SeqStr host;
  int port;
  SeqBackgroundProcess server;
} SeqLlamaAdapter;

static bool is_loopback_host(SeqStr host) {
  return seq_str_eq(host, SEQ_STR_LIT("127.0.0.1")) ||
         seq_str_eq(host, SEQ_STR_LIT("localhost")) ||
         seq_str_eq(host, SEQ_STR_LIT("::1"));
}

/* Parses http://host:port with nothing after the port. Deliberately strict:
 * accepting a path or a query would let an endpoint setting redirect requests
 * somewhere other than where the host and port say. */
static bool parse_endpoint(SeqStr endpoint, SeqStr *out_host, int *out_port) {
  static const SeqStr kScheme = SEQ_STR_INIT("http://");
  if (!seq_str_starts_with(endpoint, kScheme)) {
    return false;
  }
  SeqStr rest = seq_str_from(endpoint, kScheme.len);
  while (rest.len != 0u && rest.ptr[rest.len - 1u] == '/') {
    rest = seq_str_take(rest, rest.len - 1u);
  }

  /* The last colon, so an IPv6 literal keeps its own. */
  size_t colon = 0u;
  bool found = false;
  for (size_t i = rest.len; i > 0u; --i) {
    if (rest.ptr[i - 1u] == ':') {
      colon = i - 1u;
      found = true;
      break;
    }
  }
  if (!found || colon == 0u) {
    return false;
  }

  const SeqStr port_text = seq_str_from(rest, colon + 1u);
  if (port_text.len == 0u || port_text.len > 5u) {
    return false;
  }
  uint64_t port = 0u;
  if (seq_str_parse_u64(port_text, &port) != kSeqOk || port == 0u ||
      port > 65535u) {
    return false;
  }
  *out_host = seq_str_take(rest, colon);
  *out_port = (int)port;
  return true;
}

static SeqStr llama_name(const void *self) {
  (void)self;
  return SEQ_STR_LIT("llama-server");
}

static SeqStatus llama_identity(void *self, SeqArena *arena, SeqJson **out) {
  SeqLlamaAdapter *const adapter = self;
  SeqJson *identity = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &identity));
  SEQ_TRY(seq_json_new_string(arena, SEQ_STR_LIT("llama-server"), &value));
  SEQ_TRY(seq_json_set(arena, identity, SEQ_STR_LIT("adapter"), value));
  SeqJson *lock = nullptr;
  SEQ_TRY(seq_model_lock_to_json(arena, &adapter->lock, &lock));
  SEQ_TRY(seq_json_set(arena, identity, SEQ_STR_LIT("lock"), lock));
  *out = identity;
  return kSeqOk;
}

/* --- Starting ----------------------------------------------------------------- */

static SeqStatus use_running_server(SeqLlamaAdapter *adapter, SeqArena *arena,
                                    SeqStr *error) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 256u));

  if (!parse_endpoint(adapter->endpoint, &adapter->host, &adapter->port)) {
    SEQ_TRY(seq_strbuf_appendf(
        &buf,
        "model.endpoint must look like http://127.0.0.1:8080, got '%" SEQ_STR_FMT
        "'",
        SEQ_STR_ARG(adapter->endpoint)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrInvalidArgument;
  }
  if (!is_loopback_host(adapter->host)) {
    SEQ_TRY(seq_strbuf_append_cstr(
        &buf,
        "model.endpoint must be a loopback address in v0.1; remote inference "
        "servers are not supported"));
    *error = seq_strbuf_str(&buf);
    return kSeqErrDenied;
  }

  SeqHttpResponse health;
  SEQ_TRY(seq_http_request(arena, adapter->host, adapter->port,
                           SEQ_STR_LIT("GET"), SEQ_STR_LIT("/health"),
                           SEQ_STR_EMPTY, 10, &health));
  if (!health.ok || health.status != 200) {
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "inference server at %" SEQ_STR_FMT
                               " is not ready: ",
                               SEQ_STR_ARG(adapter->endpoint)));
    if (health.ok) {
      SEQ_TRY(seq_strbuf_appendf(&buf, "HTTP %d", health.status));
    } else {
      SEQ_TRY(seq_strbuf_append(&buf, health.error));
    }
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }

  /* The server must be serving the locked weights. There is no fallback to
   * whatever model happens to be loaded. */
  SeqHttpResponse props;
  SEQ_TRY(seq_http_request(arena, adapter->host, adapter->port,
                           SEQ_STR_LIT("GET"), SEQ_STR_LIT("/props"),
                           SEQ_STR_EMPTY, 10, &props));
  SeqStr served = SEQ_STR_EMPTY;
  if (props.ok && props.status == 200) {
    SeqJson *json = nullptr;
    SeqStr parse_error = SEQ_STR_EMPTY;
    if (seq_json_parse(arena, props.body, 0u, &json, &parse_error) == kSeqOk) {
      served = seq_path_basename(
          seq_json_get_string(json, SEQ_STR_LIT("model_path"), SEQ_STR_EMPTY));
    }
  }
  if (!seq_str_eq(served, adapter->lock.file)) {
    SEQ_TRY(seq_strbuf_appendf(
        &buf, "inference server at %" SEQ_STR_FMT " serves '%" SEQ_STR_FMT "'",
        SEQ_STR_ARG(adapter->endpoint),
        SEQ_STR_ARG(seq_str_is_empty(served) ? SEQ_STR_LIT("an unknown model")
                                             : served)));
    SEQ_TRY(seq_strbuf_appendf(&buf, ", not the locked %" SEQ_STR_FMT,
                               SEQ_STR_ARG(adapter->lock.file)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrDenied;
  }
  return kSeqOk;
}

static SeqStatus start_own_server(SeqLlamaAdapter *adapter, SeqArena *arena,
                                  SeqStr *error) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 384u));

  SeqStr weights = SEQ_STR_EMPTY;
  SEQ_TRY(seq_model_weights_path(arena, &adapter->lock, &weights));
  const SeqStr weights_dir = seq_path_parent(weights);
  const SeqStr weights_file = seq_path_basename(weights);
  const char *weights_dir_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, weights_dir, &weights_dir_text));

  SeqDir cache;
  SeqFileKind kind = kSeqFileMissing;
  if (seq_dir_open_root(weights_dir_text, &cache) == kSeqOk) {
    const SeqStatus checked =
        seq_path_kind_at(cache, weights_file, arena, &kind);
    if (checked != kSeqOk) {
      seq_dir_close(&cache);
      return checked;
    }
  } else {
    cache = SEQ_DIR_INVALID;
  }
  if (kind != kSeqFileRegular) {
    if (seq_dir_is_open(cache)) {
      seq_dir_close(&cache);
    }
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "model weights are not downloaded (%" SEQ_STR_FMT
                               "); run `seqc model pull`",
                               SEQ_STR_ARG(weights)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrNotFound;
  }

  /* Hashed before every run, not only at download time. A cache directory is
   * ordinary user-writable storage, so the download-time check alone would
   * leave a window in which the file could be replaced. */
  char hex[SEQ_SHA256_HEX_LENGTH + 1u];
  const SeqStatus hashed =
      seq_sha256_file(cache, weights_file, arena, hex);
  seq_dir_close(&cache);
  if (hashed != kSeqOk) {
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot hash %" SEQ_STR_FMT,
                               SEQ_STR_ARG(weights)));
    *error = seq_strbuf_str(&buf);
    return hashed;
  }
  if (!seq_str_eq_cstr(adapter->lock.sha256, hex)) {
    SEQ_TRY(seq_strbuf_appendf(
        &buf,
        "model weights do not match seq.lock (%" SEQ_STR_FMT
        " has SHA-256 %s, expected %" SEQ_STR_FMT
        "); run `seqc model pull` to download them again",
        SEQ_STR_ARG(weights), hex, SEQ_STR_ARG(adapter->lock.sha256)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrDenied;
  }

  SeqStr program = SEQ_STR_EMPTY;
  if (seq_find_program(arena, adapter->program, &program) != kSeqOk) {
    SEQ_TRY(seq_strbuf_appendf(&buf,
                               "inference runtime '%" SEQ_STR_FMT
                               "' was not found; install llama.cpp or set "
                               "model.llama_server",
                               SEQ_STR_ARG(adapter->program)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrNotFound;
  }

  adapter->host = SEQ_STR_LIT("127.0.0.1");
  adapter->port = seq_find_free_loopback_port();
  if (adapter->port == 0) {
    SEQ_TRY(seq_strbuf_append_cstr(
        &buf, "cannot find a free loopback port for the inference server"));
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }

  const char *log_dir_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, adapter->log_dir, &log_dir_text));
  SeqDir log_parent;
  if (seq_dir_open_root(log_dir_text, &log_parent) != kSeqOk) {
    SEQ_TRY(seq_strbuf_appendf(&buf, "cannot open %" SEQ_STR_FMT,
                               SEQ_STR_ARG(adapter->log_dir)));
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }
  seq_dir_close(&log_parent);

  SeqStrBuf log_path;
  SEQ_TRY(seq_strbuf_init(&log_path, arena, adapter->log_dir.len + 24u));
  SEQ_TRY(seq_strbuf_append(&log_path, adapter->log_dir));
  SEQ_TRY(seq_strbuf_append_cstr(&log_path, "/llama-server.log"));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&log_path, &ignored));
  const SeqStr log = seq_strbuf_str(&log_path);

  SeqStrVec argv;
  SEQ_TRY(seq_vec_init(&argv, arena, 12u));
  SeqStr port_text = SEQ_STR_EMPTY;
  SeqStr ctx_text = SEQ_STR_EMPTY;
  SeqStrBuf numbers;
  SEQ_TRY(seq_strbuf_init(&numbers, arena, 32u));
  SEQ_TRY(seq_strbuf_append_i64(&numbers, adapter->port));
  SEQ_TRY(seq_strbuf_to_cstr(&numbers, &ignored));
  port_text = seq_strbuf_str(&numbers);
  SeqStrBuf ctx_buf;
  SEQ_TRY(seq_strbuf_init(&ctx_buf, arena, 32u));
  SEQ_TRY(seq_strbuf_append_i64(&ctx_buf, adapter->context_tokens));
  SEQ_TRY(seq_strbuf_to_cstr(&ctx_buf, &ignored));
  ctx_text = seq_strbuf_str(&ctx_buf);

  const SeqStr parts[] = {
      program,
      SEQ_STR_LIT("--model"),
      weights,
      SEQ_STR_LIT("--host"),
      adapter->host,
      SEQ_STR_LIT("--port"),
      port_text,
      SEQ_STR_LIT("--ctx-size"),
      ctx_text,
      SEQ_STR_LIT("--parallel"),
      SEQ_STR_LIT("1"),
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(parts); ++i) {
    SeqStr *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(&argv, &slot));
    *slot = parts[i];
  }

  SeqStr start_error = SEQ_STR_EMPTY;
  const SeqStatus started = seq_background_start(arena, &argv, log,
                                                 &adapter->server, &start_error);
  if (started != kSeqOk) {
    *error = start_error;
    return started;
  }

  /* Polled rather than waited on: the server has no readiness signal other
   * than answering /health, and a child that dies during loading has to be
   * noticed rather than waited out. */
  struct timespec now;
  (void)clock_gettime(CLOCK_MONOTONIC, &now);
  const double deadline =
      (double)now.tv_sec + (double)now.tv_nsec / 1e9 +
      (double)adapter->startup_seconds;
  while (true) {
    (void)clock_gettime(CLOCK_MONOTONIC, &now);
    if ((double)now.tv_sec + (double)now.tv_nsec / 1e9 >= deadline) {
      break;
    }
    if (seq_cancellation_requested()) {
      SEQ_TRY(seq_strbuf_append_cstr(&buf, "cancelled"));
      *error = seq_strbuf_str(&buf);
      return kSeqErrDenied;
    }
    if (!seq_background_running(&adapter->server)) {
      SEQ_TRY(seq_strbuf_appendf(&buf,
                                 "the inference server exited during startup; "
                                 "see %" SEQ_STR_FMT,
                                 SEQ_STR_ARG(log)));
      *error = seq_strbuf_str(&buf);
      return kSeqErrIo;
    }
    SeqHttpResponse health;
    SEQ_TRY(seq_http_request(arena, adapter->host, adapter->port,
                             SEQ_STR_LIT("GET"), SEQ_STR_LIT("/health"),
                             SEQ_STR_EMPTY, 5, &health));
    if (health.ok && health.status == 200) {
      return kSeqOk;
    }
    const struct timespec pause = {.tv_sec = 0, .tv_nsec = 250000000L};
    (void)nanosleep(&pause, nullptr);
  }

  SEQ_TRY(seq_strbuf_appendf(
      &buf,
      "the inference server did not become ready within %d seconds (setting "
      "model.startup_seconds); see %" SEQ_STR_FMT,
      adapter->startup_seconds, SEQ_STR_ARG(log)));
  *error = seq_strbuf_str(&buf);
  return kSeqErrIo;
}

static SeqStatus llama_start(void *self, SeqArena *arena, SeqStr *error) {
  SeqLlamaAdapter *const adapter = self;
  *error = SEQ_STR_EMPTY;
  if (!seq_str_is_empty(adapter->endpoint)) {
    return use_running_server(adapter, arena, error);
  }
  return start_own_server(adapter, arena, error);
}

/* --- Inference ------------------------------------------------------------------ */

static SeqStatus llama_count_tokens(void *self, SeqArena *arena, SeqStr text,
                                    int *out_tokens, SeqStr *error) {
  SeqLlamaAdapter *const adapter = self;
  *error = SEQ_STR_EMPTY;

  SeqJson *body = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &body));
  SEQ_TRY(seq_json_new_string(arena, text, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("content"), value));
  SeqStr payload = SEQ_STR_EMPTY;
  SEQ_TRY(seq_json_dump(arena, body, 0u, &payload));

  SeqHttpResponse response;
  SEQ_TRY(seq_http_request(arena, adapter->host, adapter->port,
                           SEQ_STR_LIT("POST"), SEQ_STR_LIT("/tokenize"),
                           payload, 120, &response));

  SeqJson *json = nullptr;
  SeqStr parse_error = SEQ_STR_EMPTY;
  if (!response.ok || response.status != 200 ||
      seq_json_parse(arena, response.body, 0u, &json, &parse_error) !=
          kSeqOk) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 128u));
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "cannot count tokens: "));
    if (response.ok) {
      SEQ_TRY(seq_strbuf_appendf(&buf, "HTTP %d", response.status));
    } else {
      SEQ_TRY(seq_strbuf_append(&buf, response.error));
    }
    *error = seq_strbuf_str(&buf);
    return kSeqErrIo;
  }
  const SeqJson *const list = seq_json_find(json, SEQ_STR_LIT("tokens"));
  if (list == nullptr || list->type != kSeqJsonArray) {
    SeqStrBuf buf;
    SEQ_TRY(seq_strbuf_init(&buf, arena, 96u));
    SEQ_TRY(seq_strbuf_append_cstr(
        &buf, "cannot count tokens: unexpected /tokenize response"));
    *error = seq_strbuf_str(&buf);
    return kSeqErrMalformed;
  }
  return seq_checked_to_int(list->item_count, out_tokens);
}

static SeqStatus llama_complete(void *self, SeqArena *arena,
                                const SeqInferenceRequest *request,
                                const SeqGenerationSettings *settings,
                                SeqInferenceResult *out) {
  SeqLlamaAdapter *const adapter = self;

  *out = (SeqInferenceResult){0};
  out->content = SEQ_STR_EMPTY;
  out->error = SEQ_STR_EMPTY;

  SeqJson *messages = nullptr;
  SeqJson *entry = nullptr;
  SeqJson *value = nullptr;
  SEQ_TRY(seq_json_new_array(arena, &messages));
  SEQ_TRY(seq_json_new_object(arena, &entry));
  SEQ_TRY(seq_json_new_string(arena, SEQ_STR_LIT("system"), &value));
  SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("role"), value));
  SEQ_TRY(seq_json_new_string(arena, request->system, &value));
  SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("content"), value));
  SEQ_TRY(seq_json_push(arena, messages, entry));
  SEQ_TRY(seq_json_new_object(arena, &entry));
  SEQ_TRY(seq_json_new_string(arena, SEQ_STR_LIT("user"), &value));
  SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("role"), value));
  SEQ_TRY(seq_json_new_string(arena, request->user, &value));
  SEQ_TRY(seq_json_set(arena, entry, SEQ_STR_LIT("content"), value));
  SEQ_TRY(seq_json_push(arena, messages, entry));

  /* Constrained decoding: the server enforces the schema while sampling. That
   * is a convenience, not a guarantee - the response is still parsed and
   * validated here, because a server may ignore the constraint. */
  SeqJson *schema_holder = nullptr;
  SeqJson *format = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &schema_holder));
  SeqStrBuf schema_name;
  SEQ_TRY(seq_strbuf_init(&schema_name, arena, request->kind.len + 8u));
  SEQ_TRY(seq_strbuf_append_cstr(&schema_name, "seq_"));
  SEQ_TRY(seq_strbuf_append(&schema_name, request->kind));
  SEQ_TRY(seq_json_new_string(arena, seq_strbuf_str(&schema_name), &value));
  SEQ_TRY(seq_json_set(arena, schema_holder, SEQ_STR_LIT("name"), value));
  SEQ_TRY(seq_json_new_bool(arena, true, &value));
  SEQ_TRY(seq_json_set(arena, schema_holder, SEQ_STR_LIT("strict"), value));
  SEQ_TRY(seq_json_set(arena, schema_holder, SEQ_STR_LIT("schema"),
                       request->schema));
  SEQ_TRY(seq_json_new_object(arena, &format));
  SEQ_TRY(seq_json_new_string(arena, SEQ_STR_LIT("json_schema"), &value));
  SEQ_TRY(seq_json_set(arena, format, SEQ_STR_LIT("type"), value));
  SEQ_TRY(
      seq_json_set(arena, format, SEQ_STR_LIT("json_schema"), schema_holder));

  SeqJson *body = nullptr;
  SEQ_TRY(seq_json_new_object(arena, &body));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("messages"), messages));
  SEQ_TRY(seq_json_new_double(arena, settings->temperature, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("temperature"), value));
  SEQ_TRY(seq_json_new_int(arena, settings->seed, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("seed"), value));
  SEQ_TRY(seq_json_new_int(arena, settings->max_output_tokens, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("max_tokens"), value));
  SEQ_TRY(seq_json_new_bool(arena, false, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("stream"), value));
  SEQ_TRY(seq_json_new_bool(arena, false, &value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("cache_prompt"), value));
  SEQ_TRY(seq_json_set(arena, body, SEQ_STR_LIT("response_format"), format));

  SeqStr payload = SEQ_STR_EMPTY;
  SEQ_TRY(seq_json_dump(arena, body, 0u, &payload));

  SeqHttpResponse response;
  SEQ_TRY(seq_http_request(arena, adapter->host, adapter->port,
                           SEQ_STR_LIT("POST"),
                           SEQ_STR_LIT("/v1/chat/completions"), payload,
                           settings->timeout_seconds, &response));

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 512u));
  if (!response.ok) {
    SEQ_TRY(seq_strbuf_append_cstr(&buf, "inference request failed: "));
    SEQ_TRY(seq_strbuf_append(&buf, response.error));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }
  if (response.status != 200) {
    /* The body is truncated to 400 bytes: it is attacker-controlled text on
     * its way to a terminal, and a server that answers with a megabyte of
     * HTML should not fill the screen. */
    SEQ_TRY(seq_strbuf_appendf(&buf, "inference server answered HTTP %d: ",
                               response.status));
    SEQ_TRY(seq_strbuf_append(&buf, seq_str_take(response.body, 400u)));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }

  SeqJson *json = nullptr;
  SeqStr parse_error = SEQ_STR_EMPTY;
  if (seq_json_parse(arena, response.body, settings->max_response_bytes, &json,
                     &parse_error) != kSeqOk) {
    SEQ_TRY(
        seq_strbuf_append_cstr(&buf, "inference server sent malformed JSON: "));
    SEQ_TRY(seq_strbuf_append(&buf, parse_error));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }
  const SeqJson *const choices = seq_json_find(json, SEQ_STR_LIT("choices"));
  const SeqJson *const choice =
      choices != nullptr && choices->type == kSeqJsonArray
          ? seq_json_at(choices, 0u)
          : nullptr;
  if (choice == nullptr) {
    SEQ_TRY(
        seq_strbuf_append_cstr(&buf, "inference response has no choices"));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }
  if (seq_str_eq(seq_json_get_string(choice, SEQ_STR_LIT("finish_reason"),
                                     SEQ_STR_EMPTY),
                 SEQ_STR_LIT("length"))) {
    /* Reported as its own error rather than as malformed output: a truncated
     * answer is a budget problem the user can fix, and telling them it was
     * malformed would send them looking in the wrong place. */
    SEQ_TRY(seq_strbuf_appendf(
        &buf,
        "the response was cut off at the output budget of %d tokens (setting "
        "model.max_output_tokens)",
        settings->max_output_tokens));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }
  const SeqJson *const message = seq_json_find(choice, SEQ_STR_LIT("message"));
  const SeqJson *const content =
      message != nullptr ? seq_json_find(message, SEQ_STR_LIT("content"))
                         : nullptr;
  if (content == nullptr || content->type != kSeqJsonString) {
    SEQ_TRY(seq_strbuf_append_cstr(
        &buf, "inference response has no message content"));
    out->error = seq_strbuf_str(&buf);
    return kSeqOk;
  }
  out->ok = true;
  out->content = content->string;
  return kSeqOk;
}

static void llama_destroy(void *self) {
  SeqLlamaAdapter *const adapter = self;
  if (adapter == nullptr) {
    return;
  }
  /* Idempotent, so this is safe on an adapter whose start failed. */
  seq_background_stop(&adapter->server);
}

static const SeqModelAdapterVtable kLlamaVtable = {
    .name = llama_name,
    .identity = llama_identity,
    .start = llama_start,
    .count_tokens = llama_count_tokens,
    .complete = llama_complete,
    .destroy = llama_destroy,
};

SeqStatus seq_llama_server_adapter_create(SeqArena *arena,
                                          const SeqConfig *config,
                                          const SeqModelLock *lock,
                                          SeqStr log_dir,
                                          SeqModelAdapter *out,
                                          SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(lock != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(error != nullptr);

  *out = (SeqModelAdapter){0};
  *error = SEQ_STR_EMPTY;

  SeqLlamaAdapter *adapter = nullptr;
  SEQ_TRY(SEQ_ARENA_NEW(arena, SeqLlamaAdapter, &adapter));
  adapter->lock = *lock;
  adapter->log_dir = log_dir;
  adapter->program =
      seq_config_get(config, SEQ_STR_LIT("model.llama_server"));
  adapter->endpoint = seq_config_get(config, SEQ_STR_LIT("model.endpoint"));
  adapter->startup_seconds =
      (int)seq_config_get_int(config, SEQ_STR_LIT("model.startup_seconds"));
  adapter->context_tokens =
      (int)seq_config_get_int(config, SEQ_STR_LIT("model.context_tokens"));
  adapter->host = SEQ_STR_EMPTY;
  adapter->port = 0;
  adapter->server = SEQ_BACKGROUND_PROCESS_NONE;

  out->vtable = &kLlamaVtable;
  out->self = adapter;
  return kSeqOk;
}
