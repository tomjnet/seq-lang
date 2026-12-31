/* openat, mkdirat, fstatat, O_DIRECTORY, O_CLOEXEC, O_NOFOLLOW and
 * AT_SYMLINK_NOFOLLOW are POSIX.1-2008, not ISO C. The C targets are built
 * with C_EXTENSIONS OFF, which means -std=c2x rather than -std=gnu2x, so
 * glibc exposes nothing beyond ISO unless asked. This must precede every
 * include. */
#define _POSIX_C_SOURCE 200809L

#include "core/path.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"

const char *seq_path_reject_reason(SeqPathReject reject) {
  switch (reject) {
    case kSeqPathOk:
      return "ok";
    case kSeqPathEmpty:
      return "path is empty";
    case kSeqPathTooLong:
      return "path is too long";
    case kSeqPathAbsolute:
      return "path is absolute";
    case kSeqPathNotUtf8:
      return "path is not valid UTF-8";
    case kSeqPathControlChar:
      return "path contains a control character";
    case kSeqPathBackslash:
      return "path contains a backslash";
    case kSeqPathEmptyComponent:
      return "path contains an empty component";
    case kSeqPathDotComponent:
      return "path contains a \".\" component";
    case kSeqPathDotDotComponent:
      return "path contains a \"..\" component";
  }
  return "unknown reason";
}

SeqPathReject seq_path_check_relative(SeqStr path) {
  if (path.len == 0u) {
    return kSeqPathEmpty;
  }
  if (path.len > SEQ_PATH_MAX) {
    return kSeqPathTooLong;
  }
  if (seq_path_is_absolute(path)) {
    return kSeqPathAbsolute;
  }
  if (!seq_str_is_valid_utf8(path)) {
    return kSeqPathNotUtf8;
  }

  for (size_t i = 0u; i < path.len; ++i) {
    const unsigned char byte = path.ptr[i];
    /* A NUL would truncate the path at the syscall boundary while the check
     * above saw the whole thing; the rest are names that corrupt manifests
     * and terminal output. */
    if (byte < 0x20u || byte == 0x7Fu) {
      return kSeqPathControlChar;
    }
    /* Windows separators are refused rather than translated: accepting both
     * means two spellings of the same path, and the checks would have to
     * agree about both. */
    if (byte == '\\') {
      return kSeqPathBackslash;
    }
  }

  /* Component rules. A trailing separator yields a final empty component and
   * is rejected, so "a/b/" is not accepted as a synonym for "a/b". */
  SeqStrSplit it = seq_str_split(path, SEQ_STR_LIT("/"));
  SeqStr component;
  while (seq_str_split_next(&it, &component)) {
    if (component.len == 0u) {
      return kSeqPathEmptyComponent;
    }
    if (seq_str_eq(component, SEQ_STR_LIT("."))) {
      return kSeqPathDotComponent;
    }
    if (seq_str_eq(component, SEQ_STR_LIT(".."))) {
      return kSeqPathDotDotComponent;
    }
  }
  return kSeqPathOk;
}

/* --- Textual operations --------------------------------------------------- */

SeqStatus seq_path_join(SeqArena *arena, SeqStr base, SeqStr relative,
                        SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }
  if (base.len == 0u) {
    return seq_str_dup(arena, relative, out);
  }

  /* Drop a trailing separator on base so the result has exactly one. */
  SeqStr trimmed = base;
  while (trimmed.len > 1u && trimmed.ptr[trimmed.len - 1u] == '/') {
    trimmed = seq_str_take(trimmed, trimmed.len - 1u);
  }

  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, trimmed.len + relative.len + 2u));
  SEQ_TRY(seq_strbuf_append(&buf, trimmed));
  /* "/" as a base is the one case where appending another separator would
   * double it. */
  if (!(trimmed.len == 1u && trimmed.ptr[0] == '/')) {
    SEQ_TRY(seq_strbuf_push(&buf, '/'));
  }
  SEQ_TRY(seq_strbuf_append(&buf, relative));

  const SeqStr joined = seq_strbuf_str(&buf);
  if (joined.len > SEQ_PATH_MAX) {
    return kSeqErrLimit;
  }
  *out = joined;
  return kSeqOk;
}

/* Index just past the last '/', or 0 when there is none. */
static size_t basename_offset(SeqStr path) {
  size_t offset = path.len;
  while (offset > 0u) {
    if (path.ptr[offset - 1u] == '/') {
      return offset;
    }
    --offset;
  }
  return 0u;
}

SeqStr seq_path_parent(SeqStr path) {
  const size_t at = basename_offset(path);
  if (at == 0u) {
    return SEQ_STR_EMPTY;
  }
  /* Keep "/" itself rather than returning empty for "/x". */
  if (at == 1u) {
    return seq_str_take(path, 1u);
  }
  return seq_str_take(path, at - 1u);
}

SeqStr seq_path_basename(SeqStr path) {
  return seq_str_from(path, basename_offset(path));
}

SeqStr seq_path_extension(SeqStr path) {
  const SeqStr name = seq_path_basename(path);
  size_t i = name.len;
  while (i > 0u) {
    if (name.ptr[i - 1u] == '.') {
      /* A leading dot is a hidden-file marker, not an extension. */
      return i == 1u ? SEQ_STR_EMPTY : seq_str_from(name, i - 1u);
    }
    --i;
  }
  return SEQ_STR_EMPTY;
}

SeqStatus seq_path_normalize(SeqArena *arena, SeqStr path, SeqStr *out) {
  SEQ_REQUIRE(out != nullptr);

  /* A ".." anywhere is refused, not resolved. Textually rewriting "a/../b" to
   * "b" is wrong whenever "a" is a symlink, and that mismatch between what a
   * checker computes and what the kernel does is the mechanism behind a long
   * line of traversal advisories. */
  SeqStrSplit scan = seq_str_split(path, SEQ_STR_LIT("/"));
  SeqStr part;
  while (seq_str_split_next(&scan, &part)) {
    if (seq_str_eq(part, SEQ_STR_LIT(".."))) {
      return kSeqErrDenied;
    }
  }

  const bool absolute = seq_path_is_absolute(path);
  SeqStrBuf buf;
  SEQ_TRY(seq_strbuf_init(&buf, arena, path.len + 2u));
  if (absolute) {
    SEQ_TRY(seq_strbuf_push(&buf, '/'));
  }

  bool first = true;
  SeqPathComponents it = seq_path_components(path);
  SeqStr component;
  while (seq_path_components_next(&it, &component)) {
    if (seq_str_eq(component, SEQ_STR_LIT("."))) {
      continue;
    }
    if (!first) {
      SEQ_TRY(seq_strbuf_push(&buf, '/'));
    }
    SEQ_TRY(seq_strbuf_append(&buf, component));
    first = false;
  }

  SeqStr result = seq_strbuf_str(&buf);
  /* A path that was entirely "." components normalizes to "." rather than to
   * nothing, so the result is always a usable path. */
  if (result.len == 0u) {
    return seq_str_dup(arena, SEQ_STR_LIT("."), out);
  }
  *out = result;
  return kSeqOk;
}

bool seq_path_components_next(SeqPathComponents *it, SeqStr *out) {
  while (it->rest.len != 0u && it->rest.ptr[0] == '/') {
    it->rest = seq_str_from(it->rest, 1u);
  }
  if (it->rest.len == 0u) {
    return false;
  }
  size_t at;
  if (seq_str_find_byte(it->rest, '/', &at)) {
    *out = seq_str_take(it->rest, at);
    it->rest = seq_str_from(it->rest, at + 1u);
  } else {
    *out = it->rest;
    it->rest = SEQ_STR_EMPTY;
  }
  return true;
}

/* --- Filesystem access ---------------------------------------------------- */

SeqStatus seq_dir_open_root(const char *path, SeqDir *out) {
  SEQ_REQUIRE(path != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = SEQ_DIR_INVALID;
  /* O_DIRECTORY so that a file where a directory was expected fails here
   * rather than at the first operation. O_CLOEXEC so a descriptor is never
   * inherited by a sandboxed child that was not meant to have it. */
  const int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) {
    return errno == ENOENT ? kSeqErrNotFound : kSeqErrIo;
  }
  out->fd = fd;
  return kSeqOk;
}

SeqStatus seq_dir_open_at(SeqDir parent, SeqStr relative, SeqArena *arena,
                          SeqDir *out) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(seq_dir_is_open(parent));

  *out = SEQ_DIR_INVALID;
  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }

  const char *name;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &name));

  /* O_NOFOLLOW on the final component: a symlink pointing out of the root is
   * exactly what the relative-path check cannot see. */
  const int fd =
      openat(parent.fd, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) {
    if (errno == ENOENT) {
      return kSeqErrNotFound;
    }
    if (errno == ELOOP || errno == EACCES || errno == EPERM) {
      return kSeqErrDenied;
    }
    return kSeqErrIo;
  }
  out->fd = fd;
  return kSeqOk;
}

void seq_dir_close(SeqDir *dir) {
  if (dir == nullptr) {
    return;
  }
  /* Closing twice would, in a program that opens descriptors in between,
   * close something else's. Catch it in debug rather than letting it be a
   * confusing failure much later. */
  SEQ_ASSERT(dir->fd >= 0);
  if (dir->fd >= 0) {
    (void)close(dir->fd);
  }
  dir->fd = -1;
}

SeqStatus seq_dir_make_all(SeqDir dir, SeqStr relative, SeqArena *arena) {
  SEQ_REQUIRE(seq_dir_is_open(dir));

  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }

  /* Walk down one component at a time, opening as we go, so that every
   * component is resolved relative to a descriptor we already hold. Building
   * the whole path and calling mkdir once would reintroduce the window that
   * holding descriptors is meant to close. */
  SeqDir current = dir;
  bool owns_current = false;
  SeqStatus status = kSeqOk;

  SeqPathComponents it = seq_path_components(relative);
  SeqStr component;
  while (seq_path_components_next(&it, &component)) {
    const char *name;
    status = seq_str_to_cstr(arena, component, &name);
    if (status != kSeqOk) {
      break;
    }
    /* 0700: run records can hold generated text and input excerpts, per
     * docs/security.md. */
    if (mkdirat(current.fd, name, 0700) != 0 && errno != EEXIST) {
      status = errno == EACCES || errno == EPERM ? kSeqErrDenied : kSeqErrIo;
      break;
    }
    const int fd = openat(current.fd, name,
                          O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
      status = errno == ELOOP ? kSeqErrDenied : kSeqErrIo;
      break;
    }
    if (owns_current) {
      seq_dir_close(&current);
    }
    current.fd = fd;
    owns_current = true;
  }

  if (owns_current) {
    seq_dir_close(&current);
  }
  return status;
}

SeqStatus seq_path_kind_at(SeqDir dir, SeqStr relative, SeqArena *arena,
                           SeqFileKind *out) {
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(seq_dir_is_open(dir));

  *out = kSeqFileMissing;
  if (seq_path_check_relative(relative) != kSeqPathOk) {
    return kSeqErrDenied;
  }

  const char *name;
  SEQ_TRY(seq_str_to_cstr(arena, relative, &name));

  struct stat info;
  /* AT_SYMLINK_NOFOLLOW: report the link itself. Input enumeration must
   * reject a symlink before any inference rather than silently following it
   * to whatever it points at. */
  if (fstatat(dir.fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno == ENOENT) {
      return kSeqOk; /* kSeqFileMissing */
    }
    return errno == EACCES || errno == EPERM ? kSeqErrDenied : kSeqErrIo;
  }

  if (S_ISREG(info.st_mode)) {
    *out = kSeqFileRegular;
  } else if (S_ISDIR(info.st_mode)) {
    *out = kSeqFileDirectory;
  } else {
    *out = kSeqFileOther;
  }
  return kSeqOk;
}
