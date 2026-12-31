#include "support/config.h"

#include <stdlib.h>
#include <string.h>

#include "core/panic.h"
#include "core/str.h"

SEQ_MAP_CHECK_LAYOUT(SeqConfigMap);

/* 33 settings. toolchain.cxx and toolchain.gtest_root went away with Google
 * Test in M10; build.sanitize_acceptance arrived with it. */
static const SeqSetting kSettings[] = {
    {"paths.home", "",
     "Directory holding the seqc runtime and templates. Default: " "<seqc>/../lib/seqc."},
    {"model.adapter", "llama-server",
     "Inference adapter: llama-server or fake."},
    {"model.llama_server", "llama-server",
     "llama.cpp server program started for each build."},
    {"model.endpoint", "",
     "Use an already running llama.cpp server on a loopback address, for " "example http://127.0.0.1:8080."},
    {"model.startup_seconds", "180",
     "Time allowed for the inference server to load the model."},
    {"model.timeout_seconds", "900",
     "Time allowed for one inference call."},
    {"model.max_output_tokens", "4096",
     "Output budget reserved for one inference call."},
    {"model.context_tokens", "32768",
     "Model window for prompt and output combined."},
    {"model.seed", "1",
     "Sampling seed, recorded in the build manifest."},
    {"model.max_response_kib", "512",
     "Largest accepted inference response."},
    {"model.hub_url", "https://huggingface.co",
     "Base URL used by `seqc model pull`."},
    {"model.gguf_repo", "",
     "User mapping: repository holding the GGUF file for the declared " "model."},
    {"model.gguf_file", "",
     "User mapping: GGUF file name."},
    {"model.gguf_revision", "",
     "User mapping: pinned revision."},
    {"model.gguf_sha256", "",
     "User mapping: SHA-256 of the GGUF file."},
    {"model.gguf_quantization", "",
     "User mapping: quantization label."},
    {"model.fake_script", "",
     "Scripted responses for the fake adapter (tests)."},
    {"model.fake_log", "",
     "File that the fake adapter appends one line to per call (tests)."},
    {"toolchain.cc", "gcc",
     "C compiler."},
    {"build.repair_attempts", "2",
     "Repair attempts after the initial generation."},
    {"build.compile_timeout_seconds", "180",
     "Wall-clock limit for one compiler invocation."},
    {"build.compile_memory_mb", "4096",
     "Address-space limit for compiler processes."},
    {"build.sanitize_acceptance", "true",
     "Build and run the accepted program a second time under the address " "and undefined-behaviour sanitizers before publishing it."},
    {"limits.cpu_seconds", "30",
     "CPU time for a generated program."},
    {"limits.wall_seconds", "60",
     "Wall-clock time for a generated program."},
    {"limits.memory_mb", "1024",
     "Address-space limit for a generated program."},
    {"limits.file_mb", "64",
     "Largest single file a generated program may write."},
    {"limits.output_mb", "8",
     "Combined stdout and stderr allowed from a generated program."},
    {"limits.staging_mb", "256",
     "Total size of the files a generated program may leave in staging."},
    {"inputs.max_file_mb", "16",
     "Largest accepted input file."},
    {"inputs.max_total_mb", "64",
     "Total size of accepted input files."},
    {"inputs.max_files", "256",
     "Largest number of input files."},
    {"inputs.preview_bytes", "2048",
     "Bytes of each text input shown to the model."},
};

const SeqSetting *seq_settings_all(size_t *out_count) {
  if (out_count != nullptr) {
    *out_count = SEQ_ARRAY_COUNT(kSettings);
  }
  return kSettings;
}

const SeqSetting *seq_settings_find(SeqStr key) {
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kSettings); ++i) {
    if (seq_str_eq_cstr(key, kSettings[i].key)) {
      return &kSettings[i];
    }
  }
  return nullptr;
}

SeqStatus seq_config_defaults(SeqConfig *config, SeqArena *arena) {
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  config->arena = arena;
  SEQ_TRY(seq_map_init(&config->values, arena, 0u));
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kSettings); ++i) {
    SEQ_TRY(seq_config_set(config, seq_str_from_cstr(kSettings[i].key),
                           seq_str_from_cstr(kSettings[i].default_value)));
  }
  return kSeqOk;
}

SeqStatus seq_config_set(SeqConfig *config, SeqStr key, SeqStr value) {
  SEQ_REQUIRE(config != nullptr && config->arena != nullptr);

  SeqStr owned;
  SEQ_TRY(seq_str_dup(config->arena, value, &owned));
  SeqStr *slot = nullptr;
  SEQ_TRY(SEQ_MAP_PUT(&config->values, key, &slot));
  *slot = owned;
  return kSeqOk;
}

SeqStr seq_config_get(const SeqConfig *config, SeqStr key) {
  SEQ_ASSERT(config != nullptr);
  const SeqStr *const found = SEQ_MAP_GET(&config->values, key);
  return found == nullptr ? SEQ_STR_EMPTY : *found;
}

int64_t seq_config_get_int(const SeqConfig *config, SeqStr key) {
  int64_t value = 0;
  const SeqStr text = seq_config_get(config, key);
  return seq_str_parse_i64(text, &value) == kSeqOk ? value : 0;
}

bool seq_config_get_bool(const SeqConfig *config, SeqStr key) {
  return seq_str_eq(seq_config_get(config, key), SEQ_STR_LIT("true"));
}

SeqStatus seq_config_env_name(SeqArena *arena, SeqStr key, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, key.len + 8u));
  SEQ_TRY(seq_strbuf_append(&buf, SEQ_STR_LIT("SEQC_")));
  for (size_t i = 0u; i < key.len; ++i) {
    const unsigned char c = key.ptr[i];
    unsigned char mapped = c;
    if (c == '.') {
      mapped = '_';
    } else if (c >= 'a' && c <= 'z') {
      mapped = (unsigned char)(c - 'a' + 'A');
    }
    SEQ_TRY(seq_strbuf_push(&buf, mapped));
  }
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

/* --- The TOML subset ------------------------------------------------------ */

SEQ_NODISCARD static SeqStatus toml_fail(SeqArena *arena, SeqStr *error,
                                         size_t line_number,
                                         const char *message) {
  if (error != nullptr) {
    SeqStrBuf buf;
    if (seq_strbuf_init(&buf, arena, 96u) == kSeqOk &&
        seq_strbuf_append_cstr(&buf, "line ") == kSeqOk &&
        seq_strbuf_append_u64(&buf, line_number) == kSeqOk &&
        seq_strbuf_append_cstr(&buf, ": ") == kSeqOk &&
        seq_strbuf_append_cstr(&buf, message) == kSeqOk) {
      *error = seq_strbuf_str(&buf);
    }
  }
  return kSeqErrMalformed;
}

/* Decodes a double-quoted value, returning the bytes consumed in *consumed so
 * the caller can check what follows. Only \", \\, \n and \t are supported,
 * matching what docs/architecture.md documents. */
SEQ_NODISCARD static SeqStatus decode_quoted(SeqArena *arena, SeqStr value,
                                             SeqStr *error, size_t line_number,
                                             SeqStr *out, size_t *consumed) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, value.len));

  size_t i = 1u; /* past the opening quote */
  bool closed = false;
  while (i < value.len) {
    const unsigned char c = value.ptr[i];
    if (c == '"') {
      closed = true;
      ++i;
      break;
    }
    if (c == '\\') {
      if (i + 1u >= value.len) {
        return toml_fail(arena, error, line_number, "unterminated escape");
      }
      ++i;
      const unsigned char escape = value.ptr[i];
      ++i;
      if (escape == '"' || escape == '\\') {
        SEQ_TRY(seq_strbuf_push(&buf, escape));
      } else if (escape == 'n') {
        SEQ_TRY(seq_strbuf_push(&buf, '\n'));
      } else if (escape == 't') {
        SEQ_TRY(seq_strbuf_push(&buf, '\t'));
      } else {
        return toml_fail(arena, error, line_number,
                         "unsupported escape in string");
      }
      continue;
    }
    SEQ_TRY(seq_strbuf_push(&buf, c));
    ++i;
  }
  if (!closed) {
    return toml_fail(arena, error, line_number, "unterminated string");
  }
  *out = seq_strbuf_str(&buf);
  *consumed = i;
  return kSeqOk;
}

SeqStatus seq_config_parse_toml(SeqArena *arena, SeqStr text,
                                SeqConfigMap *out, SeqStr *error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SEQ_TRY(seq_map_init(out, arena, 0u));
  if (error != nullptr) {
    *error = SEQ_STR_EMPTY;
  }

  /* Checked once, over the whole file, before anything is split: a key or a
   * value that is not valid UTF-8 reaches diagnostics and the build manifest,
   * and a manifest is JSON, which has to be UTF-8 to be readable at all. The
   * `.seq` front end has always rejected invalid UTF-8 this way; this is the
   * other file a user writes by hand, and it did not. Found in M12 by
   * fuzz_config, on a quoted value holding an unpaired surrogate. */
  if (!seq_str_is_valid_utf8(text)) {
    return toml_fail(arena, error, 1u, "the file is not valid UTF-8");
  }

  SeqStrVec lines;
  SEQ_TRY(seq_str_split_lines(arena, text, &lines));

  SeqStr section = SEQ_STR_EMPTY;
  for (size_t index = 0u; index < lines.len; ++index) {
    const size_t line_number = index + 1u;
    const SeqStr line = seq_str_trim(lines.items[index]);

    if (line.len == 0u || line.ptr[0] == '#') {
      continue;
    }

    if (line.ptr[0] == '[') {
      if (line.ptr[line.len - 1u] != ']') {
        return toml_fail(arena, error, line_number,
                         "unterminated section header");
      }
      section = seq_str_trim(seq_str_slice(line, 1u, line.len - 2u));
      if (section.len == 0u) {
        return toml_fail(arena, error, line_number, "empty section name");
      }
      continue;
    }

    size_t equals;
    if (!seq_str_find_byte(line, '=', &equals)) {
      return toml_fail(arena, error, line_number, "expected key = value");
    }
    const SeqStr key = seq_str_trim(seq_str_take(line, equals));
    SeqStr value = seq_str_trim(seq_str_from(line, equals + 1u));
    if (key.len == 0u) {
      return toml_fail(arena, error, line_number, "missing key");
    }
    if (value.len == 0u) {
      return toml_fail(arena, error, line_number, "missing value");
    }

    SeqStr decoded;
    if (value.ptr[0] == '"') {
      size_t consumed = 0u;
      SEQ_TRY(decode_quoted(arena, value, error, line_number, &decoded,
                            &consumed));
      const SeqStr rest = seq_str_trim(seq_str_from(value, consumed));
      if (rest.len != 0u && rest.ptr[0] != '#') {
        return toml_fail(arena, error, line_number,
                         "unexpected text after string");
      }
    } else {
      size_t comment;
      if (seq_str_find_byte(value, '#', &comment)) {
        value = seq_str_trim(seq_str_take(value, comment));
      }
      if (!seq_str_eq(value, SEQ_STR_LIT("true")) &&
          !seq_str_eq(value, SEQ_STR_LIT("false"))) {
        size_t i = (value.ptr[0] == '-' || value.ptr[0] == '+') ? 1u : 0u;
        if (i == value.len) {
          return toml_fail(arena, error, line_number, "invalid value");
        }
        for (; i < value.len; ++i) {
          if (value.ptr[i] < '0' || value.ptr[i] > '9') {
            return toml_fail(
                arena, error, line_number,
                "value must be a quoted string, an integer, or true/false");
          }
        }
      }
      decoded = value;
    }

    /* "section.key", or the bare key when no section has been opened. */
    SeqStr qualified = key;
    if (section.len != 0u) {
      SeqStrBuf buf;
      SEQ_TRY(seq_strbuf_init(&buf, arena, section.len + key.len + 2u));
      SEQ_TRY(seq_strbuf_append(&buf, section));
      SEQ_TRY(seq_strbuf_push(&buf, '.'));
      SEQ_TRY(seq_strbuf_append(&buf, key));
      qualified = seq_strbuf_str(&buf);
    }

    SeqStr *slot = nullptr;
    SEQ_TRY(SEQ_MAP_PUT(out, qualified, &slot));
    SEQ_TRY(seq_str_dup(arena, decoded, slot));
  }
  return kSeqOk;
}

/* --- Resolution ----------------------------------------------------------- */

SEQ_NODISCARD static SeqStatus unknown_key(SeqArena *arena, SeqStr *error,
                                           const char *prefix, SeqStr key) {
  if (error != nullptr) {
    SeqStrBuf buf;
    if (seq_strbuf_init(&buf, arena, key.len + 72u) == kSeqOk &&
        seq_strbuf_append_cstr(&buf, prefix) == kSeqOk &&
        seq_strbuf_push(&buf, '\'') == kSeqOk &&
        seq_strbuf_append(&buf, key) == kSeqOk &&
        seq_strbuf_push(&buf, '\'') == kSeqOk) {
      *error = seq_strbuf_str(&buf);
    }
  }
  return kSeqErrInvalidArgument;
}

/* True when every byte is a decimal digit and there is at least one. */
static bool is_digits(SeqStr s) {
  if (s.len == 0u) {
    return false;
  }
  for (size_t i = 0u; i < s.len; ++i) {
    if (s.ptr[i] < '0' || s.ptr[i] > '9') {
      return false;
    }
  }
  return true;
}

/* A setting is numeric when its built-in default is a run of digits. Every
 * such setting is checked after the whole chain has been resolved, so that a
 * bad value from any layer - a flag, the environment, or the configuration
 * file - is reported the same way.
 *
 * This pass was missing from the M3 port and was found in M9, when
 * tests/integration/prerequisites.sh first reached the C path. Without it
 * `--set limits.cpu_seconds=forever` was accepted and then read as 0, which
 * means "no limit": a typo would silently switch a limit off. */
SEQ_NODISCARD static SeqStatus check_numeric_settings(SeqArena *arena,
                                                      const SeqConfig *config,
                                                      SeqStr *error) {
  size_t count = 0u;
  const SeqSetting *const settings = seq_settings_all(&count);
  for (size_t i = 0u; i < count; ++i) {
    if (!is_digits(seq_str_from_cstr(settings[i].default_value))) {
      continue;
    }
    const SeqStr key = seq_str_from_cstr(settings[i].key);
    const SeqStr value = seq_config_get(config, key);
    /* Twelve digits is well past every limit the settings express and keeps
     * the value inside an int64 with room to spare. */
    if (is_digits(value) && value.len <= 12u) {
      continue;
    }
    if (error != nullptr) {
      SeqStrBuf buf;
      if (seq_strbuf_init(&buf, arena, key.len + value.len + 80u) == kSeqOk &&
          seq_strbuf_appendf(&buf,
                             "setting '%" SEQ_STR_FMT
                             "' must be a nonnegative integer, got "
                             "'%" SEQ_STR_FMT "'",
                             SEQ_STR_ARG(key), SEQ_STR_ARG(value)) == kSeqOk) {
        *error = seq_strbuf_str(&buf);
      }
    }
    return kSeqErrInvalidArgument;
  }
  return kSeqOk;
}

SeqStatus seq_config_load(SeqConfig *config, SeqArena *arena,
                          const SeqStrVec *overrides, SeqStr config_text,
                          SeqEnvLookup environment_lookup,
                          void *environment_context, SeqStr *error) {
  SEQ_REQUIRE(config != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  if (error != nullptr) {
    *error = SEQ_STR_EMPTY;
  }
  SEQ_TRY(seq_config_defaults(config, arena));

  /* Lowest precedence first, so a later layer overwrites an earlier one. */

  /* 1. The configuration file. */
  if (config_text.len != 0u) {
    SeqConfigMap from_file;
    SEQ_TRY(seq_config_parse_toml(arena, config_text, &from_file, error));
    for (size_t i = 0u; i < SEQ_MAP_LEN(&from_file); ++i) {
      const SeqStr key = SEQ_MAP_KEY_AT(&from_file, i);
      if (seq_settings_find(key) == nullptr) {
        return unknown_key(arena, error,
                           "unknown setting in configuration file: ", key);
      }
      SEQ_TRY(seq_config_set(config, key, *SEQ_MAP_VALUE_AT(&from_file, i)));
    }
  }

  /* 2. The environment. Skipped when no lookup is supplied, which is what the
   * tests do so a stray SEQC_* variable in the developer's shell cannot
   * change a result. */
  if (environment_lookup != nullptr) {
    size_t count = 0u;
    const SeqSetting *const settings = seq_settings_all(&count);
    for (size_t i = 0u; i < count; ++i) {
      const SeqStr key = seq_str_from_cstr(settings[i].key);
      SeqStr name;
      SEQ_TRY(seq_config_env_name(arena, key, &name));
      SeqStr value = SEQ_STR_EMPTY;
      if (environment_lookup(name, arena, &value, environment_context)) {
        SEQ_TRY(seq_config_set(config, key, value));
      }
    }
    /* SEQC_HOME is the short, documented spelling of SEQC_PATHS_HOME
     * (docs/architecture.md). The M3 port dropped it; M9 found that out when
     * tests/integration/prerequisites.sh first reached the C path. It is
     * applied after the generated names so that the documented short form
     * wins, which is what install.sh and the README tell people to set. */
    SeqStr home = SEQ_STR_EMPTY;
    if (environment_lookup(SEQ_STR_LIT("SEQC_HOME"), arena, &home,
                           environment_context)) {
      SEQ_TRY(seq_config_set(config, SEQ_STR_LIT("paths.home"), home));
    }
  }

  /* 3. --set flags, highest precedence. */
  if (overrides != nullptr) {
    for (size_t i = 0u; i < overrides->len; ++i) {
      const SeqStr entry = overrides->items[i];
      size_t equals;
      if (!seq_str_find_byte(entry, '=', &equals) || equals == 0u) {
        return unknown_key(arena, error, "--set expects key=value, got ",
                           entry);
      }
      const SeqStr key = seq_str_trim(seq_str_take(entry, equals));
      const SeqStr value = seq_str_from(entry, equals + 1u);
      if (seq_settings_find(key) == nullptr) {
        return unknown_key(arena, error, "unknown setting ", key);
      }
      SEQ_TRY(seq_config_set(config, key, value));
    }
  }

  return check_numeric_settings(arena, config, error);
}

bool seq_config_env_getenv(SeqStr name, SeqArena *arena, SeqStr *out_value,
                           void *context) {
  (void)context;
  SEQ_CHECK(arena != nullptr && out_value != nullptr);

  const char *text = nullptr;
  if (seq_str_to_cstr(arena, name, &text) != kSeqOk) {
    return false;
  }
  const char *const value = getenv(text);
  if (value == nullptr) {
    return false;
  }
  /* Copied, so nothing downstream holds a pointer into the environment block;
   * a later setenv would otherwise move it. */
  return seq_str_dup(arena, seq_str_from_cstr(value), out_value) == kSeqOk;
}

/* --- Paths ----------------------------------------------------------------
 *
 * getenv is read once here and the result copied, so nothing downstream holds
 * a pointer into the environment block. */

SEQ_NODISCARD static SeqStatus env_or_home(SeqArena *arena, const char *name,
                                           const char *home_suffix,
                                           SeqStr *out) {
  const char *const value = getenv(name);
  if (value != nullptr && value[0] != '\0') {
    return seq_str_dup(arena, seq_str_from_cstr(value), out);
  }

  const char *const home = getenv("HOME");
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, 128u));
  /* An absent HOME yields a relative path rather than an absolute one under
   * "/", which would be wrong and might be writable. */
  SEQ_TRY(seq_strbuf_append_cstr(&buf, home != nullptr && home[0] != '\0'
                                           ? home
                                           : "."));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, home_suffix));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

SeqStatus seq_config_file_path(SeqArena *arena, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  SeqStr root;
  SEQ_TRY(env_or_home(arena, "XDG_CONFIG_HOME", "/.config", &root));
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, root.len + 32u));
  SEQ_TRY(seq_strbuf_append(&buf, root));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "/seqc/config.toml"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

SeqStatus seq_config_cache_dir(SeqArena *arena, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  SeqStr root;
  SEQ_TRY(env_or_home(arena, "XDG_CACHE_HOME", "/.cache", &root));
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, root.len + 16u));
  SEQ_TRY(seq_strbuf_append(&buf, root));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, "/seqc"));
  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}
