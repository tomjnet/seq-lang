/* Settings, resolved in precedence order.
 *
 *   --set key=value flags, then
 *   SEQC_<SECTION>_<KEY> environment variables, then
 *   the configuration file, then
 *   built-in defaults.
 *
 * ASVS V13. Two properties worth keeping in mind:
 *
 *   - An unknown key is an error, never ignored. A typo in `--set
 *     limits.cpu_second=5` that silently did nothing would leave the user
 *     believing a limit was raised when it was not.
 *   - A value is never logged with its key by this module. Nothing here is
 *     secret today, but model.endpoint and any future token would be, and the
 *     Secrets Management cheat sheet asks that config values not be echoed by
 *     default.
 *
 * `seqc --settings` prints the same table that docs/architecture.md lists.
 */
#ifndef SEQ_SUPPORT_CONFIG_H_
#define SEQ_SUPPORT_CONFIG_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/map.h"
#include "core/result.h"
#include "core/slice.h"
#include "support/util.h"

/* One configurable setting and its built-in default. */
typedef struct SeqSetting {
  const char *key;
  const char *default_value;
  const char *description;
} SeqSetting;

/* Every setting seqc understands, in the order `seqc --settings` prints. */
SEQ_BORROWED const SeqSetting *seq_settings_all(size_t *out_count);

/* nullptr when the key is not a setting. */
SEQ_BORROWED const SeqSetting *seq_settings_find(SeqStr key);

SEQ_MAP_DECLARE(SeqConfigMap, SeqStr);

typedef struct SeqConfig {
  SeqArena *arena;
  SeqConfigMap values;
} SeqConfig;

/* Built-in defaults only. */
SEQ_NODISCARD SeqStatus seq_config_defaults(SEQ_MUT SeqConfig *config,
                                            SEQ_MUT SeqArena *arena);

/* Full resolution. `overrides` holds `key=value` strings from --set flags.
 * `config_text` is the contents of the configuration file, or an empty slice
 * when there is none. `environment_lookup` resolves SEQC_* variables; passing
 * nullptr skips the environment layer, which is what the tests do so that a
 * stray variable in the developer's shell cannot change a result.
 *
 * On failure returns a status and, when `error` is not null, a message naming
 * the offending key or line. */
typedef bool (*SeqEnvLookup)(SeqStr name, SEQ_MUT SeqArena *arena,
                             SeqStr *out_value, void *context);

/* The lookup that reads the real environment. `context` is ignored. Added in
 * M9 so that the CLI does not have to write one, and kept out of the tests on
 * purpose: they pass nullptr so that a stray SEQC_* variable in the
 * developer's shell cannot change a result. */
SEQ_NODISCARD bool seq_config_env_getenv(SeqStr name, SEQ_MUT SeqArena *arena,
                                         SeqStr *out_value, void *context);

SEQ_NODISCARD SeqStatus seq_config_load(SEQ_MUT SeqConfig *config,
                                        SEQ_MUT SeqArena *arena,
                                        SEQ_BORROWED const SeqStrVec *overrides,
                                        SeqStr config_text,
                                        SeqEnvLookup environment_lookup,
                                        void *environment_context,
                                        SeqStr *error);

/* The resolved value, or an empty slice when the key is unknown. */
SeqStr seq_config_get(SEQ_BORROWED const SeqConfig *config, SeqStr key);

/* The resolved value as an integer, or 0 when it is absent or not a number.
 * Callers treat 0 as "no limit" for the limits.* settings, which is why this
 * does not distinguish the two. */
int64_t seq_config_get_int(SEQ_BORROWED const SeqConfig *config, SeqStr key);

bool seq_config_get_bool(SEQ_BORROWED const SeqConfig *config, SeqStr key);

SEQ_NODISCARD SeqStatus seq_config_set(SEQ_MUT SeqConfig *config, SeqStr key,
                                       SeqStr value);

/* The TOML subset config.toml uses: `[section]` headers and `key = value`
 * lines whose value is a double-quoted string, an integer, or true/false.
 * Keys are produced as "section.key".
 *
 * Deliberately not a TOML parser. Accepting more of TOML would mean a
 * configuration file that this reads one way and a real TOML parser reads
 * another, and the subset is what docs/architecture.md documents. */
SEQ_NODISCARD SeqStatus seq_config_parse_toml(SEQ_MUT SeqArena *arena,
                                              SeqStr text,
                                              SEQ_MUT SeqConfigMap *out,
                                              SeqStr *error);

/* $XDG_CONFIG_HOME/seqc/config.toml, else ~/.config/seqc/config.toml. */
SEQ_NODISCARD SeqStatus seq_config_file_path(SEQ_MUT SeqArena *arena,
                                             SeqStr *out);
/* $XDG_CACHE_HOME/seqc, else ~/.cache/seqc. */
SEQ_NODISCARD SeqStatus seq_config_cache_dir(SEQ_MUT SeqArena *arena,
                                             SeqStr *out);

/* "limits.cpu_seconds" becomes "SEQC_LIMITS_CPU_SECONDS". */
SEQ_NODISCARD SeqStatus seq_config_env_name(SEQ_MUT SeqArena *arena, SeqStr key,
                                            SeqStr *out);

#endif /* SEQ_SUPPORT_CONFIG_H_ */
