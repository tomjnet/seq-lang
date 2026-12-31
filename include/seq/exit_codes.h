/* Stable exit statuses of seqc. docs/language.md documents the same table, and
 * the shell scripts under tests/integration assert on these numbers, so a
 * value here is a published contract. Add at the end; never renumber.
 */
#ifndef SEQ_EXIT_CODES_H_
#define SEQ_EXIT_CODES_H_

enum SeqExitCode {
  kSeqExitOk = 0,
  /* An unexpected failure inside seqc itself. */
  kSeqExitInternal = 1,
  /* Bad command line. */
  kSeqExitUsage = 2,
  /* The source file is not a valid workflow. */
  kSeqExitSource = 3,
  /* The model could not be resolved or reached, or its response was
   * unusable. */
  kSeqExitModel = 4,
  /* The generated program was rejected, or did not compile within the repair
   * limit. */
  kSeqExitCompile = 5,
  /* The generated program failed, hit a limit, or produced invalid outputs. */
  kSeqExitExecution = 6,
  /* A filesystem or security rule stopped the build: bad project layout,
   * rejected input, output collision, busy project, or unavailable
   * isolation. */
  kSeqExitFilesystem = 7,
  /* A prerequisite is missing: GCC, the runtime, or curl. */
  kSeqExitPrerequisite = 8,
};

#endif /* SEQ_EXIT_CODES_H_ */
