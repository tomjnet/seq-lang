/* Incremental SHA-256, FIPS 180-4.
 *
 * Used for the build cache key, the model weight verification in
 * `seqc model pull`, and the artifact hashes in build.json. It is an integrity
 * check in all three cases, never a security protocol: nothing here
 * authenticates anything, and ASVS V11 is out of scope for this project for
 * that reason (docs/standards.md).
 *
 * Ported from src/support/sha256.cpp, which the C++ adapter now forwards to.
 * The round constants and the compression function are unchanged; only the
 * container types differ.
 */
#ifndef SEQ_SUPPORT_SHA256_H_
#define SEQ_SUPPORT_SHA256_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/str.h"

/* 32 raw bytes, or 64 hex digits plus a terminator. */
#define SEQ_SHA256_BYTES 32u
#define SEQ_SHA256_HEX_LENGTH 64u

typedef struct SeqSha256 {
  uint32_t state[8];
  unsigned char buffer[64];
  size_t buffered;
  uint64_t total_bytes;
} SeqSha256;

void seq_sha256_init(SEQ_MUT SeqSha256 *hash);
void seq_sha256_update(SEQ_MUT SeqSha256 *hash, SeqStr data);

/* Finishes the hash and writes 64 lowercase hex digits plus a NUL into `out`,
 * which must have room for SEQ_SHA256_HEX_LENGTH + 1 bytes. The object must
 * not be used afterwards. */
void seq_sha256_final_hex(SEQ_MUT SeqSha256 *hash,
                          char out[static SEQ_SHA256_HEX_LENGTH + 1u]);

/* Finishes the hash and writes the 32 raw bytes. */
void seq_sha256_final(SEQ_MUT SeqSha256 *hash,
                      unsigned char out[static SEQ_SHA256_BYTES]);

/* One-shot over a slice. */
void seq_sha256_hex(SeqStr data, char out[static SEQ_SHA256_HEX_LENGTH + 1u]);

/* Streams a file under `dir` without holding it in memory, so a large model
 * file is hashed at constant cost. Same path rules as the rest of core/path.h:
 * a relative path that escapes is kSeqErrDenied before any syscall. */
SEQ_NODISCARD SeqStatus seq_sha256_file(SeqDir dir, SeqStr relative,
                                        SEQ_MUT SeqArena *arena,
                                        char out[static SEQ_SHA256_HEX_LENGTH +
                                                 1u]);

/* True when `text` is exactly 64 lowercase hex digits. Used before comparing a
 * recorded hash, so that a malformed lock file is reported as malformed rather
 * than as a mismatch. */
bool seq_sha256_is_hex(SeqStr text);

#endif /* SEQ_SUPPORT_SHA256_H_ */
