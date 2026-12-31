/* SHA-256 against the FIPS 180-4 and RFC 6234 published vectors.
 *
 * Published vectors matter more than a self-consistency check here: this hash
 * feeds the build cache key and verifies downloaded model weights, so an
 * implementation that is wrong but consistent would silently accept the wrong
 * file and silently invalidate every cache entry.
 *
 * The multi-block and streaming cases are the ones that catch a real bug. A
 * single short input exercises almost none of the padding logic.
 */
#include <stdio.h>
#include <string.h>

#include "core/arena.h"
#include "core/io.h"
#include "core/path.h"
#include "support/sha256.h"

static int failures = 0;
static int checks = 0;

static void expect_hex(SeqStr input, const char *expected, const char *label) {
  char actual[SEQ_SHA256_HEX_LENGTH + 1u];
  seq_sha256_hex(input, actual);
  ++checks;
  if (strcmp(actual, expected) != 0) {
    (void)fprintf(stderr, "%s:\n  expected %s\n  actual   %s\n", label,
                  expected, actual);
    ++failures;
  }
}

#define CHECK(cond)                                                     \
  do {                                                                  \
    ++checks;                                                           \
    if (!(cond)) {                                                      \
      (void)fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__,  \
                    #cond);                                             \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

int main(int argc, char *argv[]) {
  /* The canonical vectors. */
  expect_hex(SEQ_STR_EMPTY,
             "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
             "empty");
  expect_hex(SEQ_STR_LIT("abc"),
             "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
             "abc");
  expect_hex(SEQ_STR_LIT("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnop"
                         "nopq"),
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
             "448-bit, two blocks");
  /* 896 bits: exercises the length-field placement at the block boundary. */
  expect_hex(SEQ_STR_LIT("abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijk"
                         "lmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstn"
                         "opqrstu"),
             "cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1",
             "896-bit");

  /* Exactly one block, and one byte either side of it. These are where an
   * off-by-one in the padding shows up. */
  {
    unsigned char block[64];
    memset(block, 'a', sizeof(block));
    expect_hex(
        seq_str_from_bytes(block, 55u),
        "9f4390f8d30c2dd92ec9f095b65e2b9ae9b0a925a5258e241c9f1e910f734318",
        "55 bytes, padding just fits");
    expect_hex(
        seq_str_from_bytes(block, 56u),
        "b35439a4ac6f0948b6d6f9e3c6af0f5f590ce20f1bde7090ef7970686ec6738a",
        "56 bytes, padding spills to a second block");
    expect_hex(
        seq_str_from_bytes(block, 64u),
        "ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb",
        "64 bytes, exactly one block");
  }

  /* A million 'a', the classic long vector, fed in awkward chunk sizes so the
   * buffering path is exercised rather than the aligned fast path. */
  {
    SeqSha256 hash;
    seq_sha256_init(&hash);
    unsigned char chunk[1000];
    memset(chunk, 'a', sizeof(chunk));
    for (int i = 0; i < 1000; ++i) {
      seq_sha256_update(&hash, seq_str_from_bytes(chunk, sizeof(chunk)));
    }
    char actual[SEQ_SHA256_HEX_LENGTH + 1u];
    seq_sha256_final_hex(&hash, actual);
    ++checks;
    if (strcmp(actual,
               "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0")
        != 0) {
      (void)fprintf(stderr, "one million 'a': got %s\n", actual);
      ++failures;
    }
  }

  /* Streaming one byte at a time must equal the one-shot result. */
  {
    const SeqStr text = SEQ_STR_LIT("The quick brown fox jumps over the lazy dog");
    char one_shot[SEQ_SHA256_HEX_LENGTH + 1u];
    seq_sha256_hex(text, one_shot);

    SeqSha256 hash;
    seq_sha256_init(&hash);
    for (size_t i = 0u; i < text.len; ++i) {
      seq_sha256_update(&hash, seq_str_slice(text, i, 1u));
    }
    char streamed[SEQ_SHA256_HEX_LENGTH + 1u];
    seq_sha256_final_hex(&hash, streamed);
    CHECK(strcmp(one_shot, streamed) == 0);
    CHECK(strcmp(one_shot,
                 "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592")
          == 0);
  }

  /* The raw-byte form must agree with the hex form. */
  {
    SeqSha256 hash;
    seq_sha256_init(&hash);
    seq_sha256_update(&hash, SEQ_STR_LIT("abc"));
    unsigned char raw[SEQ_SHA256_BYTES];
    seq_sha256_final(&hash, raw);
    CHECK(raw[0] == 0xBAu && raw[1] == 0x78u && raw[2] == 0x16u);
    CHECK(raw[SEQ_SHA256_BYTES - 1u] == 0xADu);
  }

  /* The hex-shape guard, used before comparing a recorded hash so that a
   * malformed lock file reads as malformed rather than as a mismatch. */
  CHECK(seq_sha256_is_hex(SEQ_STR_LIT(
      "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")));
  CHECK(!seq_sha256_is_hex(SEQ_STR_EMPTY));
  CHECK(!seq_sha256_is_hex(SEQ_STR_LIT("abc")));
  /* Upper case is rejected: seqc writes lower case, so upper case means the
   * value came from somewhere else and should not compare equal by accident. */
  CHECK(!seq_sha256_is_hex(SEQ_STR_LIT(
      "E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855")));
  /* 64 characters but not all hex. */
  CHECK(!seq_sha256_is_hex(SEQ_STR_LIT(
      "g3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855")));

  /* File hashing, against the same vector, when a work directory is given. */
  if (argc > 1) {
    SeqArena arena;
    CHECK(seq_arena_init(&arena, 4096u) == kSeqOk);
    SeqDir dir = SEQ_DIR_INVALID;
    if (seq_dir_open_root(argv[1], &dir) == kSeqOk) {
      /* Written here rather than by a build fixture so the expected digest and
       * the file contents cannot drift apart. */
      CHECK(seq_io_write_file_atomic(&arena, dir, SEQ_STR_LIT("hash-me.txt"),
                                     SEQ_STR_LIT("abc"), 0600u) == kSeqOk);
      char digest[SEQ_SHA256_HEX_LENGTH + 1u];
      CHECK(seq_sha256_file(dir, SEQ_STR_LIT("hash-me.txt"), &arena, digest) ==
            kSeqOk);
      CHECK(strcmp(digest,
                   "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad")
            == 0);
      /* A missing file and an escaping path are distinguished. */
      CHECK(seq_sha256_file(dir, SEQ_STR_LIT("absent"), &arena, digest) ==
            kSeqErrNotFound);
      CHECK(seq_sha256_file(dir, SEQ_STR_LIT("../etc/passwd"), &arena,
                            digest) == kSeqErrDenied);
    } else {
      (void)fprintf(stderr, "sha256_test: cannot open %s\n", argv[1]);
      ++failures;
    }
    seq_arena_release(&arena);
  }

  if (failures != 0) {
    (void)fprintf(stderr, "sha256_test: %d of %d checks failed\n", failures,
                  checks);
    return 1;
  }
  (void)printf("sha256_test: all %d checks passed\n", checks);
  return 0;
}
