/* Path handling. The replacement for the 84 std::filesystem uses.
 *
 * This is a security boundary, not a convenience layer. seqc publishes files
 * whose names come from a language model, reads a directory whose contents
 * come from the user, and must never let either reach outside the directory
 * it was given. OWASP Path Traversal Prevention cheat sheet and ASVS V5.
 *
 * Two rules the rest of the project depends on:
 *
 *   1. A relative path from an untrusted source is validated by
 *      seq_path_is_safe_relative before it is used for anything. The checks
 *      are the ones the C++ IsSafeRelativePath already made: non-empty, valid
 *      UTF-8, no control characters, no backslash, not absolute, and no
 *      empty, "." or ".." component.
 *
 *   2. Filesystem access goes through a directory descriptor and openat,
 *      never through a rebuilt absolute string. Re-resolving a path after
 *      checking it is the classic time-of-check to time-of-use window: the
 *      checker sees one file and open() gets another, because something
 *      swapped a directory component for a symlink in between. Holding the
 *      descriptor removes the window.
 *
 * Paths are SeqStr like everything else, so they are byte strings with an
 * explicit length. POSIX paths are bytes, not text; the UTF-8 check exists
 * because seqc puts these names in JSON manifests and terminal output, not
 * because the kernel cares.
 */
#ifndef SEQ_CORE_PATH_H_
#define SEQ_CORE_PATH_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/result.h"
#include "core/slice.h"
#include "core/vec.h"

/* PATH_MAX is not a reliable bound (it varies, and some filesystems exceed
 * it), so seqc sets its own and enforces it. Long enough for any real project
 * layout, short enough that a path always fits a stack buffer. */
#define SEQ_PATH_MAX 4096u

/* Why a path was rejected. Carried separately from SeqStatus so a diagnostic
 * can say which rule was broken rather than only "denied". */
typedef enum SeqPathReject {
  kSeqPathOk = 0,
  kSeqPathEmpty,
  kSeqPathTooLong,
  kSeqPathAbsolute,
  kSeqPathNotUtf8,
  kSeqPathControlChar,
  kSeqPathBackslash,
  kSeqPathEmptyComponent,
  kSeqPathDotComponent,
  kSeqPathDotDotComponent,
} SeqPathReject;

const char *seq_path_reject_reason(SeqPathReject reject);

/* The validator every untrusted path passes through. Returns kSeqPathOk or
 * the first rule broken.
 *
 * Note what this deliberately does NOT do: it does not consult the
 * filesystem, and it does not try to resolve or canonicalize anything.
 * A purely textual check cannot be defeated by a race, and combining it with
 * openat below means it does not need to be. */
SeqPathReject seq_path_check_relative(SeqStr path);

static inline bool seq_path_is_safe_relative(SeqStr path) {
  return seq_path_check_relative(path) == kSeqPathOk;
}

/* --- Textual operations --------------------------------------------------
 *
 * These are string operations and touch no filesystem. */

/* Joins with a single separator, collapsing a trailing one on `base` and a
 * leading one on `relative`. Fails with kSeqErrDenied if `relative` is not a
 * safe relative path, so that a join can never be the step that escapes a
 * root. */
SEQ_NODISCARD SeqStatus seq_path_join(SEQ_MUT SeqArena *arena, SeqStr base,
                                      SeqStr relative, SeqStr *out);

/* Everything before the last separator, or empty when there is none. Does not
 * resolve "..", because resolving it textually is what makes traversal checks
 * wrong; ".." is rejected by the validator instead. */
SeqStr seq_path_parent(SeqStr path);

/* Everything after the last separator. */
SeqStr seq_path_basename(SeqStr path);

/* The final ".suffix", including the dot, or empty. A leading dot on the
 * basename is not an extension, so ".gitignore" has none. */
SeqStr seq_path_extension(SeqStr path);

/* Collapses repeated separators and removes "." components. Does NOT remove
 * ".." components: a path containing one is rejected, never rewritten.
 * Rewriting "a/../b" to "b" is wrong when "a" is a symlink, and that
 * discrepancy is the bug behind a long line of traversal advisories. */
SEQ_NODISCARD SeqStatus seq_path_normalize(SEQ_MUT SeqArena *arena,
                                           SeqStr path, SeqStr *out);

static inline bool seq_path_is_absolute(SeqStr path) {
  return path.len != 0u && path.ptr[0] == '/';
}

/* Iterates path components, skipping empty ones. Separator-agnostic about
 * repeats, so "a//b" yields "a" then "b".
 *
 *   SeqPathComponents it = seq_path_components(path);
 *   SeqStr part;
 *   while (seq_path_components_next(&it, &part)) { ... }
 */
typedef struct SeqPathComponents {
  SeqStr rest;
} SeqPathComponents;

static inline SeqPathComponents seq_path_components(SeqStr path) {
  return (SeqPathComponents){.rest = path};
}

SEQ_NODISCARD bool seq_path_components_next(SEQ_MUT SeqPathComponents *it,
                                            SeqStr *out);

/* --- Filesystem access ---------------------------------------------------
 *
 * A SeqDir owns a directory descriptor. Everything underneath is reached with
 * *at syscalls relative to it, so a path is resolved once, by the kernel,
 * with the root pinned.
 *
 * SeqDir is a linear resource in the sense docs/memory-model.md describes: it
 * must be closed exactly once. seq_dir_close poisons the handle so a double
 * close is caught by SEQ_ASSERT in debug builds rather than closing a
 * descriptor that something else has since been given.
 */
typedef struct SeqDir {
  int fd;
} SeqDir;

#define SEQ_DIR_INVALID ((SeqDir){.fd = -1})

static inline bool seq_dir_is_open(SeqDir dir) { return dir.fd >= 0; }

/* Opens an existing directory. `path` may be absolute: this is the call that
 * establishes a root, and the root itself comes from seqc's own
 * configuration, not from untrusted input. */
SEQ_NODISCARD SeqStatus seq_dir_open_root(SEQ_BORROWED const char *path,
                                          SeqDir *out);

/* Opens a subdirectory of `parent`. `relative` must be a safe relative path;
 * anything else is kSeqErrDenied before a syscall is made. */
SEQ_NODISCARD SeqStatus seq_dir_open_at(SeqDir parent, SeqStr relative,
                                        SEQ_MUT SeqArena *arena, SeqDir *out);

void seq_dir_close(SEQ_MUT SeqDir *dir);

/* Creates `relative` and any missing parents under `dir`, mode 0700. Succeeds
 * if it already exists as a directory. */
SEQ_NODISCARD SeqStatus seq_dir_make_all(SeqDir dir, SeqStr relative,
                                         SEQ_MUT SeqArena *arena);

typedef enum SeqFileKind {
  kSeqFileMissing = 0,
  kSeqFileRegular,
  kSeqFileDirectory,
  /* Anything else: symlink, device, socket, fifo. Named rather than lumped
   * into "regular" because input enumeration must reject these before any
   * inference, per docs/security.md. */
  kSeqFileOther,
} SeqFileKind;

/* Does not follow symlinks: a link reports kSeqFileOther rather than the kind
 * of its target. */
SEQ_NODISCARD SeqStatus seq_path_kind_at(SeqDir dir, SeqStr relative,
                                         SEQ_MUT SeqArena *arena,
                                         SeqFileKind *out);

/* --- Listing and removal --------------------------------------------------
 *
 * Added in M6, for input enumeration and `seqc clean`. Both walk a tree, and
 * both do it through descriptors rather than by rebuilding paths, for the
 * reason at the top of this header.
 */

typedef struct SeqDirEntry {
  /* Arena-owned, relative to the directory listed. Never "." or "..". */
  SeqStr name;
  SeqFileKind kind;
} SeqDirEntry;

SEQ_VEC_DECLARE(SeqDirEntryVec, SeqDirEntry);

/* The direct children of `dir`, sorted by name byte value.
 *
 * Sorted because the order matters beyond tidiness: the input manifest feeds
 * the cache key, so a readdir order that varies by filesystem would change the
 * key for an unchanged project. Byte order rather than a locale collation for
 * the same reason.
 *
 * `out` is initialized by this call; a vector passed in is overwritten. */
SEQ_NODISCARD SeqStatus seq_dir_list(SeqDir dir, SEQ_MUT SeqArena *arena,
                                     SEQ_MUT SeqDirEntryVec *out);

/* Removes `relative` under `dir`, recursively if it is a directory. Succeeds
 * when it is already absent, so it can run unconditionally.
 *
 * A symlink is unlinked, never descended into: `seqc clean` removing a tree
 * that a link inside it points out of would delete the user's files. */
SEQ_NODISCARD SeqStatus seq_dir_remove_all(SeqDir dir, SeqStr relative,
                                           SEQ_MUT SeqArena *arena);

/* Removes one non-directory entry. Succeeds when it is already absent. */
SEQ_NODISCARD SeqStatus seq_dir_remove_file(SeqDir dir, SeqStr relative,
                                            SEQ_MUT SeqArena *arena);

/* Renames `from` under `from_dir` to `to` under `to_dir`, replacing the target
 * if it exists. Both paths are checked as relative paths first.
 *
 * Used where a file has to appear complete or not at all: the downloaded model
 * weights are verified under a `.partial` name and renamed only once the hash
 * matches, so a half-written or wrong file can never occupy the slot the
 * inference runtime reads from. */
SEQ_NODISCARD SeqStatus seq_dir_rename(SeqDir from_dir, SeqStr from,
                                       SeqDir to_dir, SeqStr to,
                                       SEQ_MUT SeqArena *arena);

/* --- Making a path absolute ------------------------------------------------
 *
 * These are the two entry points that accept an absolute path, because they
 * are what establishes a root. Everything below a root stays relative. */

/* `path` against the working directory, lexically. Touches no filesystem and
 * resolves no symlink, so an existing path is not required. */
SEQ_NODISCARD SeqStatus seq_path_absolute(SEQ_MUT SeqArena *arena, SeqStr path,
                                          SeqStr *out);

/* Every component resolved by the kernel, as realpath does.
 * kSeqErrNotFound when a component is missing. Use this where the resolved
 * identity matters - deciding that two paths name the same project - and
 * seq_path_absolute where only the spelling does. */
SEQ_NODISCARD SeqStatus seq_path_canonical(SEQ_MUT SeqArena *arena, SeqStr path,
                                           SeqStr *out);

#endif /* SEQ_CORE_PATH_H_ */
