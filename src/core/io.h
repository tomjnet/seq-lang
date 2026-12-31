/* Reading and writing whole files. The replacement for the C++ ReadFile and
 * WriteFile in src/support/util.hpp.
 *
 * Everything here works relative to a SeqDir, never an absolute path string,
 * for the reason path.h gives: the directory descriptor pins the root so a
 * path is resolved once, by the kernel, with no window between the check and
 * the use.
 *
 * Two behaviours carried over from the C++ version because callers depend on
 * them:
 *
 *   - A read has a byte limit and fails rather than truncating. A caller that
 *     got a truncated file and did not know would hash it, cache it, or send
 *     it to a model as if it were whole.
 *
 *   - A write goes to a temporary sibling and is renamed over the target, so
 *     a reader never observes a partially written file and an interrupted
 *     write leaves the old contents intact. The build manifest depends on
 *     this: an interrupted replacement must not look like an accepted build.
 */
#ifndef SEQ_CORE_IO_H_
#define SEQ_CORE_IO_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"

/* Default ceiling for a whole-file read, matching the C++ default. Callers
 * with a declared limit of their own pass it explicitly. */
#define SEQ_IO_DEFAULT_MAX_BYTES (64u * 1024u * 1024u)

/* Reads the whole file at `relative` under `dir` into the arena.
 *
 * Fails with kSeqErrLimit if the file is larger than max_bytes (0 means
 * SEQ_IO_DEFAULT_MAX_BYTES), kSeqErrNotFound if it does not exist, and
 * kSeqErrDenied if it is a symlink or not a regular file. Refusing anything
 * but a regular file matters: opening a fifo would block the compiler
 * indefinitely, and a device could return unbounded data. */
SEQ_NODISCARD SeqStatus seq_io_read_file(SEQ_MUT SeqArena *arena, SeqDir dir,
                                         SeqStr relative, size_t max_bytes,
                                         SeqStr *out);

/* Writes `data` to `relative` under `dir`, atomically.
 *
 * The temporary sibling is created with O_EXCL under a name derived from
 * `relative`, written, flushed to disk, and renamed over the target. The
 * directory is flushed afterwards so the rename survives a crash. On any
 * failure the temporary is removed and the target is untouched.
 *
 * mode is the permission bits for a newly created file, for example 0600.
 * Run records use 0700 directories and 0600 files because they can hold
 * generated text and input excerpts; see docs/security.md. */
SEQ_NODISCARD SeqStatus seq_io_write_file_atomic(SEQ_MUT SeqArena *arena,
                                                 SeqDir dir, SeqStr relative,
                                                 SeqStr data,
                                                 unsigned int mode);

/* Reads a stream to end of input, for stdin and for a pipe from a child.
 * `fd` is borrowed: this neither closes it nor changes its flags. */
SEQ_NODISCARD SeqStatus seq_io_read_fd(SEQ_MUT SeqArena *arena, int fd,
                                       size_t max_bytes, SeqStr *out);

/* Size of a regular file, without reading it. Used to enforce the input size
 * limits before anything is read into memory. */
SEQ_NODISCARD SeqStatus seq_io_file_size(SeqDir dir, SeqStr relative,
                                         SEQ_MUT SeqArena *arena,
                                         uint64_t *out);

#endif /* SEQ_CORE_IO_H_ */
