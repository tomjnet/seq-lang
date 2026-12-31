#include "core/result.h"

const char *seq_status_name(SeqStatus status) {
  /* No default case on purpose: -Wswitch-enum then makes a new SeqStatus
   * value a build error here, which is the only place that has to change. */
  switch (status) {
    case kSeqOk:
      return "ok";
    case kSeqErrInvalidArgument:
      return "invalid argument";
    case kSeqErrOutOfMemory:
      return "out of memory";
    case kSeqErrIo:
      return "I/O error";
    case kSeqErrMalformed:
      return "malformed input";
    case kSeqErrLimit:
      return "limit exceeded";
    case kSeqErrNotFound:
      return "not found";
    case kSeqErrDenied:
      return "denied";
  }
  return "unknown status";
}
