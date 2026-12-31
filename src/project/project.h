/* Project layout, scaffolding, input enumeration, and housekeeping.
 *
 * Two things here are security boundaries rather than conveniences, and both
 * are why this module does not simply build path strings and call open():
 *
 *   - `input/` holds whatever the user put there, and its contents are
 *     excerpted into a model prompt. A symbolic link, a device, or a path with
 *     a control character in it is rejected rather than followed, and the walk
 *     goes through directory descriptors so a component cannot be swapped for
 *     a link between the check and the read. OWASP Path Traversal, ASVS V5.
 *
 *   - `seqc clean` deletes. Everything it removes is named relative to a
 *     descriptor on the project root, extensions are matched rather than a
 *     directory being emptied wholesale, and a symlink is unlinked rather than
 *     descended into. Published outputs, `input/`, the templates, and the
 *     record of published files are never touched.
 *
 * Paths are kept in two forms on purpose. The absolute strings are for
 * display, for manifests, and for the sandbox policy, which the kernel needs
 * as absolute paths. Access goes through `root`, a SeqDir, with the fixed
 * relative names below. Nothing re-resolves an absolute string to open it.
 */
#ifndef SEQ_PROJECT_PROJECT_H_
#define SEQ_PROJECT_PROJECT_H_

#include "core/arena.h"
#include "core/compat.h"
#include "core/path.h"
#include "core/result.h"
#include "core/slice.h"
#include "support/config.h"
#include "support/json.h"
#include "support/util.h"

/* --- Installation ---------------------------------------------------------
 *
 * Where the compiler-owned runtime and templates live on this machine. */
typedef struct SeqInstallation {
  SeqStr home;
  SeqStr include_dir;   /* seq_runtime.h */
  SeqStr lib_dir;       /* libseqrt.a */
  SeqStr templates_dir; /* gitignore.template, Makefile.template */
} SeqInstallation;

#define SEQ_GITIGNORE_TEMPLATE "gitignore.template"
#define SEQ_MAKEFILE_TEMPLATE "Makefile.template"

/* Resolves the installation from the `paths.home` setting (SEQC_HOME) or, by
 * default, <directory of seqc>/../lib/seqc. */
SEQ_NODISCARD SeqStatus seq_installation_locate(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqConfig *config,
    SeqInstallation *out);

/* Checks that the two project templates are present. On failure `*error`
 * names the missing file. */
SEQ_NODISCARD SeqStatus seq_installation_has_templates(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqInstallation *install,
    SeqStr *error);

/* Checks that the runtime header and library are present. */
SEQ_NODISCARD SeqStatus seq_installation_has_runtime(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqInstallation *install,
    SeqStr *error);

/* --- Project paths --------------------------------------------------------
 *
 * The relative names, as constants, so that the absolute strings and the
 * descriptor-relative access cannot disagree about where something is. */
#define SEQ_REL_SOURCE "src/main.seq"
#define SEQ_REL_INPUT "input"
#define SEQ_REL_OUTPUT "output"
#define SEQ_REL_TEMP "output/temp"
#define SEQ_REL_TEST "output/temp/test"
#define SEQ_REL_RUNS "output/temp/runs"
#define SEQ_REL_LOCK_FILE "seq.lock"
#define SEQ_REL_BUILD_FILE "output/temp/build.json"
#define SEQ_REL_PUBLISHED "output/temp/published.json"
#define SEQ_REL_BUSY_LOCK "output/temp/.seqc.lock"

typedef struct SeqProjectPaths {
  SeqStr root;
  SeqStr source;     /* src/main.seq */
  SeqStr input;      /* input/ */
  SeqStr output;     /* output/ */
  SeqStr temp;       /* output/temp/ */
  SeqStr test;       /* output/temp/test/ */
  SeqStr runs;       /* output/temp/runs/ */
  SeqStr lock_file;  /* seq.lock */
  SeqStr build_file; /* output/temp/build.json */
  SeqStr published;  /* output/temp/published.json */
  SeqStr busy_lock;  /* output/temp/.seqc.lock */
} SeqProjectPaths;

/* Derives every path from an absolute project root. The root is not required
 * to exist: `seqc new` calls this for a directory it is about to create. */
SEQ_NODISCARD SeqStatus seq_project_paths_for_root(SEQ_MUT SeqArena *arena,
                                                   SeqStr root,
                                                   SeqProjectPaths *out);

/* Derives the project from its entry point, which must be
 * <project>/src/main.seq. On failure `*error` says why. */
SEQ_NODISCARD SeqStatus seq_project_resolve(SEQ_MUT SeqArena *arena,
                                            SeqStr source_file,
                                            SeqProjectPaths *out,
                                            SeqStr *error);

/* Opens the project root as a directory handle. Close it with
 * seq_dir_close. */
SEQ_NODISCARD SeqStatus seq_project_open_root(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    SeqDir *out);

/* The starter workflow written by `seqc new`. */
SEQ_NODISCARD SeqStatus seq_project_starter_source(SEQ_MUT SeqArena *arena,
                                                   SeqStr name, SeqStr *out);

/* --- Scaffolding and layout -----------------------------------------------
 *
 * `report` receives one line per created path, in the order they are created,
 * and is what the CLI prints. Passing nullptr suppresses it; the C++ version
 * took an ostream, and a buffer is the C equivalent that does not drag a
 * stream type through the interface. */

/* Implements `seqc new <name>` in `parent`. Returns a status and, on failure,
 * removes anything it created; an existing destination is refused and left
 * untouched. */
SEQ_NODISCARD SeqStatus seq_project_scaffold(
    SEQ_MUT SeqArena *arena, SeqStr name, SeqStr parent,
    SEQ_BORROWED const SeqInstallation *install, SEQ_MUT SeqStrBuf *report,
    SeqStr *error);

/* Creates output/temp/ and output/temp/test/ and restores a missing
 * .gitignore or Makefile from the templates. Existing copies are never
 * overwritten. */
SEQ_NODISCARD SeqStatus seq_project_ensure_layout(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    SEQ_BORROWED const SeqInstallation *install, SeqStr *error);

/* --- Input enumeration ----------------------------------------------------- */

typedef struct SeqInputFile {
  /* Relative to input/, with forward slashes. */
  SeqStr path;
  uint64_t size;
  /* "text", "png", or "binary". */
  SeqStr type;
  SeqStr sha256;
  /* Leading bytes of a text file that are shown to the model. */
  SeqStr preview;
  bool preview_truncated;
} SeqInputFile;

typedef struct SeqExcludedInput {
  SeqStr path;
  SeqStr reason;
} SeqExcludedInput;

SEQ_VEC_DECLARE(SeqInputFileVec, SeqInputFile);
SEQ_VEC_DECLARE(SeqExcludedInputVec, SeqExcludedInput);

typedef struct SeqInputManifest {
  SeqInputFileVec files;
  SeqExcludedInputVec excluded;
  uint64_t total_bytes;
  uint64_t preview_bytes;
} SeqInputManifest;

/* Enumerates input/ recursively in a stable order. Symbolic links, special
 * files, and exceeded limits are errors; the `.empty` marker is excluded.
 *
 * A missing input/ is not an error: a workflow may have no inputs. */
SEQ_NODISCARD SeqStatus seq_inputs_enumerate(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    SEQ_BORROWED const SeqConfig *config, SeqInputManifest *out, SeqStr *error);

/* Full manifest, written to the run directory. */
SEQ_NODISCARD SeqStatus seq_input_manifest_to_json(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqInputManifest *manifest,
    SeqJson **out);

/* Only what identifies the inputs (paths and hashes), for the cache key. */
SEQ_NODISCARD SeqStatus seq_input_manifest_identity(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqInputManifest *manifest,
    SeqJson **out);

/* --- Housekeeping ---------------------------------------------------------- */

/* Implements `seqc clean`: removes output/temp/runs/, and with `all` also the
 * build artifacts. Published outputs, input/, the templates, and the record of
 * published files are never touched. One line per removal goes to `report`. */
SEQ_NODISCARD SeqStatus seq_project_clean(
    SEQ_MUT SeqArena *arena, SEQ_BORROWED const SeqProjectPaths *paths,
    bool all, SEQ_MUT SeqStrBuf *report, SeqStr *error);

#endif /* SEQ_PROJECT_PROJECT_H_ */
