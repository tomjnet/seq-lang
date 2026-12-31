/* openat, fsync, fdatasync and renameat are POSIX.1-2008, not ISO C. Must
 * precede every include; see the note in path.c. */
#define _POSIX_C_SOURCE 200809L

#include "core/io.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"

/* Maps errno to a status, once, so the mapping cannot drift between call
 * sites. errno is read by the caller immediately after the failing call, as
 * Google_C_Style_Guide section 8 requires. */
static SeqStatus status_from_errno(int error) {
  switch (error) {
    case ENOENT:
    case ENOTDIR:
      return kSeqErrNotFound;
    case EACCES:
    case EPERM:
    case ELOOP:
      return kSeqErrDenied;
    case EFBIG:
    case ENOSPC:
    case EDQUOT:
      return kSeqErrLimit;
    default:
      return kSeqErrIo;
  }
}

/* Reads from an already-open descriptor until end of input. */
SEQ_NODISCARD static SeqStatus read_all(SeqArena *arena, int fd,
                                        size_t max_bytes, size_t size_hint,
                                        SeqStr *out) {
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, size_hint));

  for (;;) {
    unsigned char chunk[65536];
    const ssize_t got = read(fd, chunk, sizeof(chunk));
    if (got < 0) {
      /* A signal during a read is not a failure; retry. */
      if (errno == EINTR) {
        continue;
      }
      return status_from_errno(errno);
    }
    if (got == 0) {
      break;
    }
    const size_t count = (size_t)got;
    size_t total;
    SEQ_TRY(seq_checked_add(seq_strbuf_str(&buf).len, count, &total));
    /* Checked before appending, so an oversized stream is refused rather than
     * buffered first and rejected after. */
    if (total > max_bytes) {
      return kSeqErrLimit;
    }
    SEQ_TRY(seq_strbuf_append(&buf, seq_str_from_bytes(chunk, count)));
  }

  *out = seq_strbuf_str(&buf);
  return kSeqOk;
}

SeqStatus seq_io_read_fd(SeqArena *arena, int fd, size_t max_bytes,
                         SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(fd >= 0);

  const size_t limit = max_bytes == 0u ? SEQ_IO_DEFAULT_MAX_BYTES : max_bytes;
  return read_all(arena, fd, limit, 0u, out);
}

SeqStatus seq_io_read_file(SeqArena *arena, SeqDir dir, SeqStr relative,
                           size_t max_bytes, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(seq_dir_is_open(dir));

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }
  const size_t limit = max_bytes == 0u ? SEQ_IO_DEFAULT_MAX_BYTES : max_bytes;

  const char *name;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &name));

  /* O_NOFOLLOW: a symlink on the final component is the one escape the
   * textual path check cannot see. */
  const int fd = openat(dir.fd, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    return status_from_errno(errno);
  }

  SeqStatus status = kSeqOk;
  struct stat info;
  if (fstat(fd, &info) != 0) {
    status = status_from_errno(errno);
    goto cleanup;
  }
  /* Anything but a regular file is refused. A fifo would block the compiler
   * forever and a character device could return without end; neither is a
   * thing seqc should be reading. */
  if (!S_ISREG(info.st_mode)) {
    status = kSeqErrDenied;
    goto cleanup;
  }
  /* Checked from the stat as well as during the read: this rejects a large
   * file before a single byte is buffered, while the check inside read_all
   * catches a file that grows while being read. */
  if (info.st_size < 0 || (uint64_t)info.st_size > (uint64_t)limit) {
    status = kSeqErrLimit;
    goto cleanup;
  }

  status = read_all(arena, fd, limit, (size_t)info.st_size, out);

cleanup:
  (void)close(fd);
  return status;
}

SeqStatus seq_io_file_size(SeqDir dir, SeqStr relative, SeqArena *arena,
                           uint64_t *out) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(seq_dir_is_open(dir));

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }

  const char *name;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &name));

  struct stat info;
  if (fstatat(dir.fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
    return status_from_errno(errno);
  }
  if (!S_ISREG(info.st_mode)) {
    return kSeqErrDenied;
  }
  *out = (uint64_t)info.st_size;
  return kSeqOk;
}

/* Writes the whole buffer, retrying a short write. write() may return fewer
 * bytes than asked for without an error; treating that as done is a classic
 * silent truncation. */
SEQ_NODISCARD static SeqStatus write_all(int fd, SeqStr data) {
  size_t written = 0u;
  while (written < data.len) {
    const ssize_t got =
        write(fd, data.ptr + written, data.len - written);
    if (got < 0) {
      if (errno == EINTR) {
        continue;
      }
      return status_from_errno(errno);
    }
    written += (size_t)got;
  }
  return kSeqOk;
}

SeqStatus seq_io_write_file_atomic(SeqArena *arena, SeqDir dir,
                                   SeqStr relative, SeqStr data,
                                   unsigned int mode) {
  SEQ_REQUIRE(seq_dir_is_open(dir));

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }

  const char *target;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &target));

  /* The temporary is a sibling of the target, so the rename stays within one
   * filesystem and is therefore atomic. A name under /tmp would not be. */
  SeqStrBuf temp_name;
  SEQ_TRY(seq_strbuf_init(&temp_name, arena, relative.len + 16u));
  SEQ_TRY(seq_strbuf_append(&temp_name, relative));
  SEQ_TRY(seq_strbuf_append_cstr(&temp_name, ".tmp"));
  const char *temp;
  SEQ_TRY(seq_strbuf_to_cstr(&temp_name, &temp));

  /* O_EXCL: if a stale temporary is in the way, fail rather than silently
   * reusing a file somebody else may be writing. */
  const int fd = openat(dir.fd, temp,
                        O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW,
                        (mode_t)mode);
  if (fd < 0) {
    return status_from_errno(errno);
  }

  SeqStatus status = write_all(fd, data);
  if (status == kSeqOk) {
    /* Flush the contents before the rename. Without this the rename can be
     * durable while the data is not, which on a crash leaves an empty file
     * where the old contents used to be. */
    while (fsync(fd) != 0) {
      if (errno != EINTR) {
        status = status_from_errno(errno);
        break;
      }
    }
  }
  if (close(fd) != 0 && status == kSeqOk) {
    /* A close can report a deferred write error, so it is checked too. */
    status = status_from_errno(errno);
  }

  if (status == kSeqOk && renameat(dir.fd, temp, dir.fd, target) != 0) {
    status = status_from_errno(errno);
  }

  if (status != kSeqOk) {
    /* Leave the target as it was and take the temporary with us. */
    (void)unlinkat(dir.fd, temp, 0);
    return status;
  }

  /* Flush the directory so the rename itself survives a crash. Failure here
   * is not fatal: the data is written and visible, only its durability is
   * uncertain, and some filesystems do not support it on a directory. */
  while (fsync(dir.fd) != 0) {
    if (errno != EINTR) {
      break;
    }
  }
  return kSeqOk;
}
