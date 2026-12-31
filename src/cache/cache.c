#define _POSIX_C_SOURCE 200809L

#include "cache/cache.h"

#include "core/io.h"
#include "core/str.h"
#include "support/sha256.h"

static SeqStatus artifact_name(SeqArena *arena, SeqStr directory, SeqStr name,
                               const char *suffix, SeqStr *out_absolute,
                               SeqStr *out_relative, const char *relative_dir) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, directory.len + name.len + 16u));
  SEQ_TRY(seq_strbuf_append(&buf, directory));
  SEQ_TRY(seq_strbuf_push(&buf, '/'));
  SEQ_TRY(seq_strbuf_append(&buf, name));
  SEQ_TRY(seq_strbuf_append_cstr(&buf, suffix));
  const char *ignored = nullptr;
  SEQ_TRY(seq_strbuf_to_cstr(&buf, &ignored));
  *out_absolute = seq_strbuf_str(&buf);

  SeqStrBuf rel;
  SEQ_TRY(seq_strbuf_init(&rel, arena, name.len + 48u));
  SEQ_TRY(seq_strbuf_append_cstr(&rel, relative_dir));
  SEQ_TRY(seq_strbuf_push(&rel, '/'));
  SEQ_TRY(seq_strbuf_append(&rel, name));
  SEQ_TRY(seq_strbuf_append_cstr(&rel, suffix));
  SEQ_TRY(seq_strbuf_to_cstr(&rel, &ignored));
  *out_relative = seq_strbuf_str(&rel);
  return kSeqOk;
}

SeqStatus seq_cache_key(SeqArena *arena, const SeqJson *components,
                        SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(components != nullptr);
  SEQ_REQUIRE(out != nullptr);

  SeqStr text = SEQ_STR_EMPTY;
  SEQ_TRY(seq_json_dump(arena, components, 0u, &text));
  char hex[SEQ_SHA256_HEX_LENGTH + 1u];
  seq_sha256_hex(text, hex);
  return seq_str_dup(arena, seq_str_from_cstr(hex), out);
}

SeqStatus seq_artifact_paths_for(SeqArena *arena, const SeqProjectPaths *paths,
                                 SeqStr name, SeqArtifactPaths *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(out != nullptr);

  /* The workflow name reaches here from the .seq source, so it is checked
   * rather than trusted: it becomes a file name in output/temp/. The validator
   * already accepts only [A-Za-z0-9_] names, and this is the second check that
   * would have to be defeated as well. OWASP Path Traversal. */
  SEQ_REQUIRE(seq_path_is_safe_relative(name));
  SEQ_REQUIRE(!seq_str_contains(name, SEQ_STR_LIT("/")));

  *out = (SeqArtifactPaths){0};
  SEQ_TRY(artifact_name(arena, paths->temp, name, ".c", &out->source,
                        &out->rel_source, SEQ_REL_TEMP));
  SEQ_TRY(artifact_name(arena, paths->temp, name, ".s", &out->assembly,
                        &out->rel_assembly, SEQ_REL_TEMP));
  SEQ_TRY(artifact_name(arena, paths->temp, name, ".bin", &out->binary,
                        &out->rel_binary, SEQ_REL_TEMP));
  SEQ_TRY(artifact_name(arena, paths->test, name, "_test.c",
                        &out->test_source, &out->rel_test_source,
                        SEQ_REL_TEST));
  SEQ_TRY(artifact_name(arena, paths->test, name, "_test.bin",
                        &out->test_binary, &out->rel_test_binary,
                        SEQ_REL_TEST));
  return kSeqOk;
}

static SeqStatus miss(SeqArena *arena, SeqStr *reason, const char *text) {
  SEQ_TRY(seq_str_dup(arena, seq_str_from_cstr(text), reason));
  return kSeqErrNotFound;
}

SeqStatus seq_cache_load_accepted(SeqArena *arena,
                                  const SeqProjectPaths *paths, SeqStr name,
                                  SeqStr cache_key, SeqJson **manifest,
                                  const SeqJson **plan_json, SeqStr *reason) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(paths != nullptr);
  SEQ_REQUIRE(manifest != nullptr);
  SEQ_REQUIRE(plan_json != nullptr);
  SEQ_REQUIRE(reason != nullptr);

  *manifest = nullptr;
  *plan_json = nullptr;
  *reason = SEQ_STR_EMPTY;

  SeqDir root;
  SEQ_TRY(seq_project_open_root(arena, paths, &root));

  SeqStatus status = kSeqOk;
  SeqArtifactPaths artifacts;
  SeqStr text = SEQ_STR_EMPTY;
  SeqStr parse_error = SEQ_STR_EMPTY;
  SeqFileKind kind = kSeqFileMissing;

  SEQ_TRY_GOTO(seq_path_kind_at(root, SEQ_STR_LIT(SEQ_REL_BUILD_FILE), arena,
                                &kind),
               status, cleanup);
  if (kind != kSeqFileRegular) {
    status = miss(arena, reason, "no accepted build yet");
    goto cleanup;
  }

  if (seq_io_read_file(arena, root, SEQ_STR_LIT(SEQ_REL_BUILD_FILE), 0u,
                       &text) != kSeqOk ||
      seq_json_parse(arena, text, 0u, manifest, &parse_error) != kSeqOk ||
      (*manifest)->type != kSeqJsonObject) {
    *manifest = nullptr;
    status = miss(arena, reason, "the build manifest is unreadable");
    goto cleanup;
  }

  if (!seq_str_eq(seq_json_get_string(*manifest, SEQ_STR_LIT("cache_key"),
                                      SEQ_STR_EMPTY),
                  cache_key)) {
    status = miss(arena, reason,
                  "the workflow, its inputs, the model, or the toolchain "
                  "changed");
    goto cleanup;
  }

  *plan_json = seq_json_find(*manifest, SEQ_STR_LIT("plan"));
  if (*plan_json == nullptr) {
    status = miss(arena, reason, "the build manifest has no usable plan");
    goto cleanup;
  }

  SEQ_TRY_GOTO(seq_artifact_paths_for(arena, paths, name, &artifacts), status,
               cleanup);
  const SeqJson *const hashes =
      seq_json_find(*manifest, SEQ_STR_LIT("artifacts"));
  const struct {
    const char *key;
    SeqStr relative;
  } expected[] = {
      {"source", artifacts.rel_source},
      {"assembly", artifacts.rel_assembly},
      {"binary", artifacts.rel_binary},
      {"test_source", artifacts.rel_test_source},
      {"test_binary", artifacts.rel_test_binary},
  };
  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(expected); ++i) {
    SeqFileKind artifact_kind = kSeqFileMissing;
    SEQ_TRY_GOTO(
        seq_path_kind_at(root, expected[i].relative, arena, &artifact_kind),
        status, cleanup);
    char hex[SEQ_SHA256_HEX_LENGTH + 1u];
    if (artifact_kind != kSeqFileRegular ||
        seq_sha256_file(root, expected[i].relative, arena, hex) != kSeqOk) {
      SeqStrBuf buf;
      SEQ_TRY_GOTO(seq_strbuf_init(&buf, arena, 96u), status, cleanup);
      SEQ_TRY_GOTO(seq_strbuf_appendf(&buf,
                                      "build artifact is missing: %" SEQ_STR_FMT,
                                      SEQ_STR_ARG(expected[i].relative)),
                   status, cleanup);
      *reason = seq_strbuf_str(&buf);
      status = kSeqErrNotFound;
      goto cleanup;
    }
    if (!seq_str_eq(seq_json_get_string(hashes,
                                        seq_str_from_cstr(expected[i].key),
                                        SEQ_STR_EMPTY),
                    seq_str_from_cstr(hex))) {
      SeqStrBuf buf;
      SEQ_TRY_GOTO(seq_strbuf_init(&buf, arena, 112u), status, cleanup);
      SEQ_TRY_GOTO(
          seq_strbuf_appendf(&buf,
                             "build artifact changed since it was accepted: "
                             "%" SEQ_STR_FMT,
                             SEQ_STR_ARG(expected[i].relative)),
          status, cleanup);
      *reason = seq_strbuf_str(&buf);
      status = kSeqErrNotFound;
      goto cleanup;
    }
  }

cleanup:
  seq_dir_close(&root);
  if (status != kSeqOk) {
    *plan_json = nullptr;
  }
  return status;
}
