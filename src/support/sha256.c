#define _POSIX_C_SOURCE 200809L

#include "support/sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

#include "core/panic.h"

static const uint32_t kRoundConstants[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu,
    0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u,
    0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u,
    0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u,
    0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
    0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u,
    0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u, 0x1e376c08u,
    0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu,
    0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

static uint32_t rotate_right(uint32_t value, unsigned bits) {
  return (value >> bits) | (value << (32u - bits));
}

void seq_sha256_init(SeqSha256 *hash) {
  SEQ_ASSERT(hash != nullptr);
  hash->state[0] = 0x6a09e667u;
  hash->state[1] = 0xbb67ae85u;
  hash->state[2] = 0x3c6ef372u;
  hash->state[3] = 0xa54ff53au;
  hash->state[4] = 0x510e527fu;
  hash->state[5] = 0x9b05688cu;
  hash->state[6] = 0x1f83d9abu;
  hash->state[7] = 0x5be0cd19u;
  memset(hash->buffer, 0, sizeof(hash->buffer));
  hash->buffered = 0u;
  hash->total_bytes = 0u;
}

static void transform(SeqSha256 *hash, const unsigned char *block) {
  uint32_t w[64];
  for (size_t i = 0u; i < 16u; ++i) {
    w[i] = ((uint32_t)block[i * 4u] << 24) |
           ((uint32_t)block[i * 4u + 1u] << 16) |
           ((uint32_t)block[i * 4u + 2u] << 8) | (uint32_t)block[i * 4u + 3u];
  }
  for (size_t i = 16u; i < 64u; ++i) {
    const uint32_t s0 = rotate_right(w[i - 15u], 7u) ^
                        rotate_right(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
    const uint32_t s1 = rotate_right(w[i - 2u], 17u) ^
                        rotate_right(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
    w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
  }

  uint32_t a = hash->state[0];
  uint32_t b = hash->state[1];
  uint32_t c = hash->state[2];
  uint32_t d = hash->state[3];
  uint32_t e = hash->state[4];
  uint32_t f = hash->state[5];
  uint32_t g = hash->state[6];
  uint32_t h = hash->state[7];

  for (size_t i = 0u; i < 64u; ++i) {
    const uint32_t s1 =
        rotate_right(e, 6u) ^ rotate_right(e, 11u) ^ rotate_right(e, 25u);
    const uint32_t ch = (e & f) ^ (~e & g);
    const uint32_t t1 = h + s1 + ch + kRoundConstants[i] + w[i];
    const uint32_t s0 =
        rotate_right(a, 2u) ^ rotate_right(a, 13u) ^ rotate_right(a, 22u);
    const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    const uint32_t t2 = s0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }

  hash->state[0] += a;
  hash->state[1] += b;
  hash->state[2] += c;
  hash->state[3] += d;
  hash->state[4] += e;
  hash->state[5] += f;
  hash->state[6] += g;
  hash->state[7] += h;
}

void seq_sha256_update(SeqSha256 *hash, SeqStr data) {
  SEQ_ASSERT(hash != nullptr);

  const unsigned char *bytes = data.ptr;
  size_t remaining = data.len;
  hash->total_bytes += remaining;

  while (remaining > 0u) {
    const size_t room = sizeof(hash->buffer) - hash->buffered;
    const size_t take = remaining < room ? remaining : room;
    memcpy(hash->buffer + hash->buffered, bytes, take);
    hash->buffered += take;
    bytes += take;
    remaining -= take;
    if (hash->buffered == sizeof(hash->buffer)) {
      transform(hash, hash->buffer);
      hash->buffered = 0u;
    }
  }
}

/* Appends the padding and the length, per FIPS 180-4 section 5.1.1. */
static void finish(SeqSha256 *hash) {
  const uint64_t bit_length = hash->total_bytes * 8u;

  const unsigned char one = 0x80u;
  seq_sha256_update(hash, seq_str_from_bytes(&one, 1u));

  const unsigned char zero = 0u;
  while (hash->buffered != 56u) {
    seq_sha256_update(hash, seq_str_from_bytes(&zero, 1u));
  }

  unsigned char length[8];
  for (size_t i = 0u; i < 8u; ++i) {
    length[i] = (unsigned char)(bit_length >> (56u - i * 8u));
  }
  seq_sha256_update(hash, seq_str_from_bytes(length, sizeof(length)));
  SEQ_CHECK(hash->buffered == 0u);
}

void seq_sha256_final(SeqSha256 *hash, unsigned char out[static 32]) {
  finish(hash);
  for (size_t i = 0u; i < 8u; ++i) {
    out[i * 4u] = (unsigned char)(hash->state[i] >> 24);
    out[i * 4u + 1u] = (unsigned char)(hash->state[i] >> 16);
    out[i * 4u + 2u] = (unsigned char)(hash->state[i] >> 8);
    out[i * 4u + 3u] = (unsigned char)hash->state[i];
  }
}

void seq_sha256_final_hex(SeqSha256 *hash, char out[static 65]) {
  static const char kHex[] = "0123456789abcdef";

  finish(hash);
  size_t at = 0u;
  for (size_t i = 0u; i < 8u; ++i) {
    for (int shift = 28; shift >= 0; shift -= 4) {
      out[at] = kHex[(hash->state[i] >> (unsigned)shift) & 0xFu];
      ++at;
    }
  }
  SEQ_CHECK(at == SEQ_SHA256_HEX_LENGTH);
  out[at] = '\0';
}

void seq_sha256_hex(SeqStr data, char out[static 65]) {
  SeqSha256 hash;
  seq_sha256_init(&hash);
  seq_sha256_update(&hash, data);
  seq_sha256_final_hex(&hash, out);
}

SeqStatus seq_sha256_file(SeqDir dir, SeqStr relative, SeqArena *arena,
                          char out[static 65]) {
  SEQ_REQUIRE(seq_dir_is_open(dir));

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }
  const char *name;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &name));

  const int fd = openat(dir.fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return errno == ENOENT ? kSeqErrNotFound : kSeqErrIo;
  }

  SeqSha256 hash;
  seq_sha256_init(&hash);

  SeqStatus status = kSeqOk;
  for (;;) {
    /* 64 KiB, matching the C++ version. The point of streaming is that a
     * multi-gigabyte model file costs no more memory than a small one. */
    unsigned char chunk[65536];
    const ssize_t got = read(fd, chunk, sizeof(chunk));
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      status = kSeqErrIo;
      break;
    }
    if (got == 0) {
      break;
    }
    seq_sha256_update(&hash, seq_str_from_bytes(chunk, (size_t)got));
  }
  (void)close(fd);

  if (status != kSeqOk) {
    return status;
  }
  seq_sha256_final_hex(&hash, out);
  return kSeqOk;
}

bool seq_sha256_is_hex(SeqStr text) {
  if (text.len != SEQ_SHA256_HEX_LENGTH) {
    return false;
  }
  for (size_t i = 0u; i < text.len; ++i) {
    const unsigned char byte = text.ptr[i];
    const bool digit = byte >= '0' && byte <= '9';
    const bool lower = byte >= 'a' && byte <= 'f';
    if (!digit && !lower) {
      return false;
    }
  }
  return true;
}
