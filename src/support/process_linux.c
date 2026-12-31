/* Linux implementation of process execution and the sandbox.
 *
 * The sandbox is applied by the child between fork and exec and needs no
 * privileges and no user namespaces:
 *   * Landlock restricts the filesystem view (and TCP, and signal scope, on
 *     kernels that support those),
 *   * a seccomp filter denies socket creation, signals to other processes,
 *     and, for generated programs, process creation,
 *   * no_new_privs and resource limits bound the rest.
 * See docs/security.md.
 *
 * Everything between fork and exec allocates nothing. The C++ version built
 * its failure messages with std::string, which calls malloc in a forked child;
 * that works in a single-threaded program but is not something to carry over
 * into code whose whole purpose is to be the part that does not go wrong. The
 * child here writes into fixed buffers only.
 */
#define _GNU_SOURCE

#include "support/process.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <string.h>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#include "core/checked.h"
#include "core/panic.h"
#include "core/str.h"
#include "core/vec.h"

/* Spelled out so the build does not depend on how new the installed kernel
 * headers are. A header that predates Landlock would otherwise silently drop
 * the sandbox rather than fail to compile. */
#ifndef SYS_landlock_create_ruleset
#define SYS_landlock_create_ruleset 444
#define SYS_landlock_add_rule 445
#define SYS_landlock_restrict_self 446
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif
#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#endif

/* --- Landlock -------------------------------------------------------------
 *
 * The access bits, likewise spelled out rather than taken from
 * <linux/landlock.h>. */

#define SEQ_FS_EXECUTE (UINT64_C(1) << 0)
#define SEQ_FS_WRITE_FILE (UINT64_C(1) << 1)
#define SEQ_FS_READ_FILE (UINT64_C(1) << 2)
#define SEQ_FS_READ_DIR (UINT64_C(1) << 3)
#define SEQ_FS_REMOVE_DIR (UINT64_C(1) << 4)
#define SEQ_FS_REMOVE_FILE (UINT64_C(1) << 5)
#define SEQ_FS_MAKE_DIR (UINT64_C(1) << 7)
#define SEQ_FS_MAKE_REG (UINT64_C(1) << 8)
#define SEQ_FS_TRUNCATE (UINT64_C(1) << 14) /* ABI 3 */

#define SEQ_FS_ALL_ABI1 ((UINT64_C(1) << 13) - UINT64_C(1))
#define SEQ_FS_REFER (UINT64_C(1) << 13)     /* ABI 2 */
#define SEQ_FS_IOCTL_DEV (UINT64_C(1) << 15) /* ABI 5 */

#define SEQ_NET_BIND_TCP (UINT64_C(1) << 0)        /* ABI 4 */
#define SEQ_NET_CONNECT_TCP (UINT64_C(1) << 1)    /* ABI 4 */
#define SEQ_SCOPE_ABSTRACT_UNIX (UINT64_C(1) << 0) /* ABI 6 */
#define SEQ_SCOPE_SIGNAL (UINT64_C(1) << 1)        /* ABI 6 */

/* The subset that is meaningful on a single file rather than a directory. */
#define SEQ_FS_FILE_RIGHTS                                             \
  (SEQ_FS_EXECUTE | SEQ_FS_WRITE_FILE | SEQ_FS_READ_FILE |             \
   SEQ_FS_TRUNCATE | SEQ_FS_IOCTL_DEV)

#define SEQ_LANDLOCK_CREATE_RULESET_VERSION (1U << 0)
#define SEQ_LANDLOCK_RULE_PATH_BENEATH 1

typedef struct SeqRulesetAttr {
  uint64_t handled_access_fs;
  uint64_t handled_access_net;
  uint64_t scoped;
} SeqRulesetAttr;

typedef struct __attribute__((packed)) SeqPathBeneathAttr {
  uint64_t allowed_access;
  int32_t parent_fd;
} SeqPathBeneathAttr;

/* One granted path, held open by the supervisor. */
typedef struct SeqLandlockRule {
  int fd;
  uint64_t access;
  /* Only for the failure message, so a denial names the path it came from. */
  const char *path;
} SeqLandlockRule;

SEQ_VEC_DECLARE(SeqLandlockRuleVec, SeqLandlockRule);
SEQ_VEC_CHECK_LAYOUT(SeqLandlockRuleVec);

static int seq_landlock_abi(void) {
  const long abi = syscall(SYS_landlock_create_ruleset, nullptr, (size_t)0,
                           (unsigned)SEQ_LANDLOCK_CREATE_RULESET_VERSION);
  if (abi < 0 || abi > INT_MAX) {
    return 0;
  }
  return (int)abi;
}

static uint64_t seq_handled_fs_rights(int abi) {
  uint64_t rights = SEQ_FS_ALL_ABI1;
  if (abi >= 2) {
    rights |= SEQ_FS_REFER;
  }
  if (abi >= 3) {
    rights |= SEQ_FS_TRUNCATE;
  }
  if (abi >= 5) {
    rights |= SEQ_FS_IOCTL_DEV;
  }
  return rights;
}

/* --- Child-side failure reporting -----------------------------------------
 *
 * Runs after fork. No allocation, no stdio, no strerror: a fixed buffer, a
 * manual append, and strerror_r into a second fixed buffer. */

static void seq_child_append(char *buffer, size_t capacity, size_t *len,
                             const char *text) {
  if (text == nullptr) {
    return;
  }
  while (*text != '\0' && *len + 1u < capacity) {
    buffer[*len] = *text;
    ++text;
    ++*len;
  }
}

SEQ_NORETURN static void seq_child_fail(int status_fd, const char *what,
                                        const char *detail, int error_number,
                                        int exit_code) {
  char message[512];
  size_t len = 0u;
  seq_child_append(message, sizeof(message), &len, what);
  if (detail != nullptr && detail[0] != '\0') {
    seq_child_append(message, sizeof(message), &len, " ");
    seq_child_append(message, sizeof(message), &len, detail);
  }
  if (error_number != 0) {
    char reason[160];
    seq_child_append(message, sizeof(message), &len, ": ");
    seq_child_append(message, sizeof(message), &len,
                     strerror_r(error_number, reason, sizeof(reason)));
  }
  if (status_fd >= 0 && len != 0u) {
    const ssize_t ignored = write(status_fd, message, len);
    (void)ignored;
  }
  _exit(exit_code);
}

/* --- Opening the granted paths --------------------------------------------
 *
 * The supervisor keeps these descriptors open until the child has exited. A
 * Landlock rule is attached to the kernel's in-memory object for a file, and
 * some filesystems (9p, which WSL uses for Windows drives) discard that object
 * as soon as its last user closes it. A later lookup of the same path then
 * yields a new object that no rule matches, and access is denied. Holding the
 * descriptor keeps the object, and so the rule, alive. If this ever fails the
 * result is a denial, never extra access.
 * docs/security.md#windows-drives-under-wsl. */

static void seq_landlock_rules_close(SeqLandlockRuleVec *rules) {
  for (size_t i = 0u; i < rules->len; ++i) {
    SeqLandlockRule *const rule = SEQ_VEC_AT(rules, i);
    if (rule->fd >= 0) {
      (void)close(rule->fd);
      rule->fd = -1;
    }
  }
}

static SeqStatus seq_landlock_add_paths(SeqArena *arena,
                                        const SeqStrVec *paths, uint64_t access,
                                        SeqLandlockRuleVec *rules,
                                        SeqStrBuf *error) {
  for (size_t i = 0u; i < paths->len; ++i) {
    const char *path = nullptr;
    SEQ_TRY(seq_str_to_cstr(arena, *SEQ_VEC_AT(paths, i), &path));

    const int opened = open(path, O_PATH | O_CLOEXEC);
    if (opened < 0) {
      const int open_errno = errno;
      /* A path that does not exist grants nothing, which is the safe
       * direction. */
      if (open_errno == ENOENT || open_errno == ENOTDIR) {
        continue;
      }
      SEQ_TRY(seq_strbuf_appendf(error, "sandbox: cannot open %s: %s", path,
                                 strerror(open_errno)));
      return kSeqErrIo;
    }
    /* Keep rule descriptors clear of the numbers the child rearranges. */
    const int fd = fcntl(opened, F_DUPFD_CLOEXEC, 20);
    const int dup_errno = errno;
    (void)close(opened);
    struct stat info;
    if (fd < 0 || fstat(fd, &info) != 0) {
      const int reason = fd < 0 ? dup_errno : errno;
      if (fd >= 0) {
        (void)close(fd);
      }
      SEQ_TRY(seq_strbuf_appendf(error, "sandbox: cannot hold %s: %s", path,
                                 strerror(reason)));
      return kSeqErrIo;
    }

    SeqLandlockRule *slot = nullptr;
    SEQ_TRY(SEQ_VEC_PUSH(rules, &slot));
    slot->fd = fd;
    /* Directory rights on a plain file would be refused by the kernel, so a
     * file gets only the bits that apply to one. */
    slot->access = S_ISDIR(info.st_mode) ? access : (access & SEQ_FS_FILE_RIGHTS);
    slot->path = path;
  }
  return kSeqOk;
}

static SeqStatus seq_landlock_rules_open(SeqArena *arena,
                                         const SeqSandboxPolicy *policy,
                                         SeqLandlockRuleVec *rules,
                                         SeqStrBuf *error) {
  const uint64_t read = SEQ_FS_READ_FILE | SEQ_FS_READ_DIR;
  const uint64_t write = read | SEQ_FS_WRITE_FILE | SEQ_FS_REMOVE_DIR |
                         SEQ_FS_REMOVE_FILE | SEQ_FS_MAKE_DIR |
                         SEQ_FS_MAKE_REG | SEQ_FS_TRUNCATE;
  SEQ_TRY(seq_landlock_add_paths(arena, &policy->read_only, read, rules, error));
  SEQ_TRY(seq_landlock_add_paths(arena, &policy->read_exec,
                                 read | SEQ_FS_EXECUTE, rules, error));
  SEQ_TRY(seq_landlock_add_paths(arena, &policy->read_write, write, rules,
                                 error));
  return kSeqOk;
}

/* Runs in the child, between fork and exec. */
static void seq_apply_landlock(const SeqLandlockRule *rules, size_t rule_count,
                               int abi, int status_fd) {
  SeqRulesetAttr attr = {0};
  attr.handled_access_fs = seq_handled_fs_rights(abi);
  size_t attr_size = sizeof(uint64_t);
  if (abi >= 4) {
    attr.handled_access_net = SEQ_NET_BIND_TCP | SEQ_NET_CONNECT_TCP;
    attr_size = 2u * sizeof(uint64_t);
  }
  if (abi >= 6) {
    attr.scoped = SEQ_SCOPE_ABSTRACT_UNIX | SEQ_SCOPE_SIGNAL;
    attr_size = 3u * sizeof(uint64_t);
  }
  const long created =
      syscall(SYS_landlock_create_ruleset, &attr, attr_size, 0U);
  if (created < 0 || created > INT_MAX) {
    seq_child_fail(status_fd, "sandbox: landlock_create_ruleset", "", errno,
                   126);
  }
  const int ruleset_fd = (int)created;

  for (size_t i = 0u; i < rule_count; ++i) {
    SeqPathBeneathAttr path_attr = {0};
    path_attr.allowed_access = rules[i].access & attr.handled_access_fs;
    path_attr.parent_fd = rules[i].fd;
    if (path_attr.allowed_access == 0u) {
      continue;
    }
    if (syscall(SYS_landlock_add_rule, ruleset_fd,
                SEQ_LANDLOCK_RULE_PATH_BENEATH, &path_attr, 0U) != 0) {
      seq_child_fail(status_fd, "sandbox: landlock_add_rule", rules[i].path,
                     errno, 126);
    }
  }

  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    seq_child_fail(status_fd, "sandbox: no_new_privs", "", errno, 126);
  }
  if (syscall(SYS_landlock_restrict_self, ruleset_fd, 0U) != 0) {
    seq_child_fail(status_fd, "sandbox: landlock_restrict_self", "", errno,
                   126);
  }
  (void)close(ruleset_fd);
}

/* --- seccomp --------------------------------------------------------------
 *
 * A fixed-capacity program rather than a growable one: the instruction count
 * is a property of the source, not of any input, so a vector would only move
 * a compile-time fact to run time. SEQ_CHECK catches an addition to the denied
 * list that outgrows the buffer, on the first run rather than silently. */

#define SEQ_SECCOMP_MAX_CODE 128u

typedef struct SeqSeccompFilter {
  struct sock_filter code[SEQ_SECCOMP_MAX_CODE];
  size_t len;
  /* Index of the instruction whose constant must be set to the child's pid. */
  size_t pid_index;
} SeqSeccompFilter;

static void seq_seccomp_emit(SeqSeccompFilter *filter, uint16_t code,
                             uint8_t jt, uint8_t jf, uint32_t k) {
  SEQ_CHECK_MSG(filter->len < SEQ_SECCOMP_MAX_CODE,
                "seccomp program exceeds %u instructions",
                (unsigned)SEQ_SECCOMP_MAX_CODE);
  filter->code[filter->len] =
      (struct sock_filter){.code = code, .jt = jt, .jf = jf, .k = k};
  ++filter->len;
}

static void seq_build_seccomp_filter(bool allow_process_creation,
                                     SeqSeccompFilter *filter) {
  const uint32_t deny = SECCOMP_RET_ERRNO | ((uint32_t)EPERM & SECCOMP_RET_DATA);

  filter->len = 0u;
  filter->pid_index = 0u;

  /* Only the native x86_64 ABI is accepted. A filter written for one ABI and
   * applied to another checks the wrong syscall numbers, which is how seccomp
   * policies get bypassed. */
  seq_seccomp_emit(filter, BPF_LD | BPF_W | BPF_ABS, 0, 0,
                   (uint32_t)offsetof(struct seccomp_data, arch));
  seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 1, 0, AUDIT_ARCH_X86_64);
  seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, SECCOMP_RET_KILL_PROCESS);
  seq_seccomp_emit(filter, BPF_LD | BPF_W | BPF_ABS, 0, 0,
                   (uint32_t)offsetof(struct seccomp_data, nr));
  /* x32 system calls carry bit 30. */
  seq_seccomp_emit(filter, BPF_JMP | BPF_JGE | BPF_K, 0, 1, 0x40000000U);
  seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, deny);

  /* kill and tgkill are allowed only when aimed at the caller itself, so that
   * abort() and raise() keep working. The child is single-threaded at this
   * point, so its tgid equals its pid and one comparison covers both calls. */
  seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 1, 0, (uint32_t)SYS_kill);
  seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 4,
                   (uint32_t)SYS_tgkill);
  seq_seccomp_emit(filter, BPF_LD | BPF_W | BPF_ABS, 0, 0,
                   (uint32_t)offsetof(struct seccomp_data, args[0]));
  filter->pid_index = filter->len;
  seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0U);
  seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);
  seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, deny);
  /* Fallthrough for every other system call: the accumulator still holds nr,
   * because the args[0] load above is only reached on a path that returns. */

  static const long kDenied[] = {
      /* Network. */
      SYS_socket, SYS_socketpair, SYS_connect, SYS_bind, SYS_listen,
      SYS_accept, SYS_accept4,
      /* Signals to other processes. */
      SYS_tkill, SYS_rt_sigqueueinfo, SYS_rt_tgsigqueueinfo,
      SYS_pidfd_send_signal,
      /* Inspection and control of other processes or the system. */
      SYS_ptrace, SYS_process_vm_readv, SYS_process_vm_writev, SYS_mount,
      SYS_umount2, SYS_pivot_root, SYS_chroot, SYS_unshare, SYS_setns, SYS_bpf,
      SYS_perf_event_open, SYS_userfaultfd, SYS_keyctl, SYS_add_key,
      SYS_request_key, SYS_init_module, SYS_finit_module, SYS_delete_module,
      SYS_kexec_load, SYS_reboot, SYS_swapon, SYS_swapoff, SYS_acct,
      SYS_settimeofday, SYS_clock_settime, SYS_io_uring_setup,
      SYS_io_uring_enter, SYS_io_uring_register,
  };
  static const long kProcessCalls[] = {
      SYS_fork, SYS_vfork, SYS_clone, SYS_clone3, SYS_execveat,
      SYS_memfd_create,
  };

  for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kDenied); ++i) {
    seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 1,
                     (uint32_t)kDenied[i]);
    seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, deny);
  }
  if (!allow_process_creation) {
    for (size_t i = 0u; i < SEQ_ARRAY_COUNT(kProcessCalls); ++i) {
      seq_seccomp_emit(filter, BPF_JMP | BPF_JEQ | BPF_K, 0, 1,
                       (uint32_t)kProcessCalls[i]);
      seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, deny);
    }
  }
  seq_seccomp_emit(filter, BPF_RET | BPF_K, 0, 0, SECCOMP_RET_ALLOW);
}

static void seq_apply_seccomp(SeqSeccompFilter *filter, int status_fd) {
  filter->code[filter->pid_index].k = (uint32_t)getpid();
  struct sock_fprog program = {0};
  if (filter->len > USHRT_MAX) {
    seq_child_fail(status_fd, "sandbox: seccomp program too long", "", 0, 126);
  }
  program.len = (unsigned short)filter->len;
  program.filter = filter->code;
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    seq_child_fail(status_fd, "sandbox: no_new_privs", "", errno, 126);
  }
  if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) != 0) {
    seq_child_fail(status_fd, "sandbox: seccomp filter", "", errno, 126);
  }
}

/* --- Child setup ---------------------------------------------------------- */

/* `resource` is one of the RLIMIT_* macros. It is taken as int because that is
 * what POSIX says setrlimit's first parameter is; glibc declares it as an
 * unsigned enum instead, so Clang's -Wsign-conversion flags the call that GCC
 * accepts. The cast names the type that parameter actually has rather than
 * widening the warning set for the whole file. */
#if defined(__GLIBC__)
typedef __rlimit_resource_t SeqRlimitResource;
#else
typedef int SeqRlimitResource;
#endif

static void seq_set_limit(int resource, uint64_t soft, uint64_t hard,
                          int status_fd) {
  struct rlimit limit;
  limit.rlim_cur = (rlim_t)soft;
  limit.rlim_max = (rlim_t)hard;
  if (setrlimit((SeqRlimitResource)resource, &limit) != 0) {
    seq_child_fail(status_fd, "cannot set resource limit", "", errno, 126);
  }
}

static int seq_lift_fd(int fd, int status_fd) {
  if (fd < 0) {
    return -1;
  }
  const int lifted = fcntl(fd, F_DUPFD_CLOEXEC, 10);
  if (lifted < 0 && status_fd >= 0) {
    seq_child_fail(status_fd, "cannot duplicate descriptor", "", errno, 126);
  }
  return lifted;
}

typedef struct SeqChildFds {
  int out;
  int err;
  int report;
  int status;
  int null;
  int input;
} SeqChildFds;

/* Everything the child needs, flattened into plain C types before fork so that
 * nothing after the fork has to walk a vector or touch the arena. */
typedef struct SeqChildPlan {
  const char *cwd; /* nullptr when the directory is not changed. */
  SeqProcessLimits limits;
  bool sandboxed;
  int landlock_abi;
  const SeqLandlockRule *rules;
  size_t rule_count;
  SeqSeccompFilter *seccomp;
  char *const *argv;
  char *const *envp;
} SeqChildPlan;

SEQ_NORETURN static void seq_child_main(const SeqChildPlan *plan,
                                        SeqChildFds fds) {
  (void)setpgid(0, 0);

  /* Move every descriptor we still need out of the 0-9 range before wiring up
   * the standard ones, so no dup2 can clobber a source. */
  const int status_fd = seq_lift_fd(fds.status, -1);
  if (status_fd < 0) {
    _exit(126);
  }
  const int out_fd = seq_lift_fd(fds.out, status_fd);
  const int err_fd = seq_lift_fd(fds.err, status_fd);
  const int null_fd = seq_lift_fd(fds.null, status_fd);
  const int report_fd = seq_lift_fd(fds.report, status_fd);
  const int input_fd = seq_lift_fd(fds.input, status_fd);

  if (dup2(null_fd, 0) < 0 || dup2(out_fd, 1) < 0 || dup2(err_fd, 2) < 0) {
    seq_child_fail(status_fd, "cannot set up standard streams", "", errno, 126);
  }
  if (report_fd >= 0) {
    if (dup2(report_fd, 3) < 0) {
      seq_child_fail(status_fd, "cannot set up report descriptor", "", errno,
                     126);
    }
  } else {
    (void)close(3);
  }
  if (input_fd >= 0) {
    if (dup2(input_fd, 4) < 0) {
      seq_child_fail(status_fd, "cannot set up input descriptor", "", errno,
                     126);
    }
  } else {
    (void)close(4);
  }
  /* Nothing else from the parent may leak into the child. */
  if (syscall(SYS_close_range, 5U, ~0U, 4U /* CLOSE_RANGE_CLOEXEC */) != 0) {
    for (int fd = 5; fd < 4096; ++fd) {
      const int flags = fcntl(fd, F_GETFD);
      if (flags >= 0) {
        (void)fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
      }
    }
  }

  if (plan->cwd != nullptr && chdir(plan->cwd) != 0) {
    seq_child_fail(status_fd, "cannot enter", plan->cwd, errno, 126);
  }

  seq_set_limit(RLIMIT_CORE, 0u, 0u, status_fd);
  if (plan->limits.cpu_seconds != 0u) {
    seq_set_limit(RLIMIT_CPU, plan->limits.cpu_seconds,
                  plan->limits.cpu_seconds + 1u, status_fd);
  }
  if (plan->limits.memory_bytes != 0u) {
    seq_set_limit(RLIMIT_AS, plan->limits.memory_bytes,
                  plan->limits.memory_bytes, status_fd);
  }
  if (plan->limits.file_bytes != 0u) {
    seq_set_limit(RLIMIT_FSIZE, plan->limits.file_bytes,
                  plan->limits.file_bytes, status_fd);
  }

  if (plan->sandboxed) {
    seq_set_limit(RLIMIT_NOFILE, 256u, 256u, status_fd);
    seq_apply_landlock(plan->rules, plan->rule_count, plan->landlock_abi,
                       status_fd);
    seq_apply_seccomp(plan->seccomp, status_fd);
  }

  (void)execve(plan->argv[0], plan->argv, plan->envp);
  seq_child_fail(status_fd, "cannot execute", plan->argv[0], errno, 127);
}

/* --- Supervisor helpers --------------------------------------------------- */

static void seq_set_non_blocking(int fd) {
  const int flags = fcntl(fd, F_GETFL);
  if (flags >= 0) {
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

static void seq_close_fd(int *fd) {
  if (*fd >= 0) {
    (void)close(*fd);
    *fd = -1;
  }
}

static double seq_monotonic_seconds(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
    return 0.0;
  }
  return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

static void seq_sleep_ms(long milliseconds) {
  struct timespec request;
  request.tv_sec = milliseconds / 1000L;
  request.tv_nsec = (milliseconds % 1000L) * 1000000L;
  (void)nanosleep(&request, nullptr);
}

/* --- Cancellation ---------------------------------------------------------- */

static volatile sig_atomic_t g_cancel_requested = 0;

static void seq_handle_cancel_signal(int signal_number) {
  (void)signal_number;
  g_cancel_requested = 1;
}

void seq_request_cancellation(void) { g_cancel_requested = 1; }

bool seq_cancellation_requested(void) { return g_cancel_requested != 0; }

void seq_install_cancellation_handlers(void) {
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = seq_handle_cancel_signal;
  (void)sigemptyset(&action.sa_mask);
  (void)sigaction(SIGINT, &action, nullptr);
  (void)sigaction(SIGTERM, &action, nullptr);
  /* A child that closes its pipes early must not kill the compiler. */
  (void)signal(SIGPIPE, SIG_IGN);
}

/* --- Detection ------------------------------------------------------------- */

SeqStatus seq_sandbox_detect(SeqArena *arena, SeqSandboxSupport *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqSandboxSupport){0};
  out->kernel = SEQ_STR_EMPTY;
  out->detail = SEQ_STR_EMPTY;

  struct utsname names;
  if (uname(&names) == 0) {
    SeqStrBuf kernel;
    SEQ_TRY(seq_strbuf_init(&kernel, arena, 64u));
    SEQ_TRY(seq_strbuf_append_cstr(&kernel, names.sysname));
    SEQ_TRY(seq_strbuf_push(&kernel, ' '));
    SEQ_TRY(seq_strbuf_append_cstr(&kernel, names.release));
    out->kernel = seq_strbuf_str(&kernel);
  }

#if !defined(__x86_64__)
  out->detail = SEQ_STR_LIT("the sandbox is only implemented for x86_64");
  return kSeqOk;
#else
  out->landlock_abi = seq_landlock_abi();
  out->seccomp = prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0;

  SeqStrBuf detail;
  SEQ_TRY(seq_strbuf_init(&detail, arena, 96u));
  if (out->landlock_abi == 0) {
    SEQ_TRY(seq_strbuf_append_cstr(
        &detail,
        "Landlock is not available (kernel 6.2 or newer with Landlock "
        "enabled is required)"));
  } else if (out->landlock_abi < SEQ_MIN_LANDLOCK_ABI) {
    SEQ_TRY(seq_strbuf_appendf(
        &detail,
        "Landlock ABI %d is too old; ABI %d (kernel 6.2) or newer is required",
        out->landlock_abi, SEQ_MIN_LANDLOCK_ABI));
  } else if (!out->seccomp) {
    SEQ_TRY(seq_strbuf_append_cstr(
        &detail, "seccomp filtering is not available on this kernel"));
  } else {
    out->available = true;
    SEQ_TRY(seq_strbuf_appendf(&detail, "Landlock ABI %d, seccomp filter",
                               out->landlock_abi));
  }
  out->detail = seq_strbuf_str(&detail);
  return kSeqOk;
#endif
}

/* --- Initializers ---------------------------------------------------------- */

SeqStatus seq_sandbox_policy_init(SeqSandboxPolicy *policy, SeqArena *arena) {
  SEQ_REQUIRE(policy != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  *policy = (SeqSandboxPolicy){0};
  SEQ_TRY(seq_vec_init(&policy->read_only, arena, 0u));
  SEQ_TRY(seq_vec_init(&policy->read_exec, arena, 0u));
  SEQ_TRY(seq_vec_init(&policy->read_write, arena, 0u));
  return kSeqOk;
}

SeqStatus seq_process_spec_init(SeqProcessSpec *spec, SeqArena *arena) {
  SEQ_REQUIRE(spec != nullptr);
  SEQ_REQUIRE(arena != nullptr);

  *spec = (SeqProcessSpec){0};
  spec->cwd = SEQ_STR_EMPTY;
  spec->input_dir = SEQ_STR_EMPTY;
  SEQ_TRY(seq_vec_init(&spec->argv, arena, 0u));
  SEQ_TRY(seq_vec_init(&spec->env, arena, 0u));
  return kSeqOk;
}

/* --- Running --------------------------------------------------------------- */

/* A NUL-terminated, writable copy, because execve wants char *const *. An
 * interior NUL is rejected rather than truncated: a silently shortened
 * argument is how an argument check gets bypassed. */
static SeqStatus seq_dup_cstr_mut(SeqArena *arena, SeqStr s, char **out) {
  if (s.len != 0u && memchr(s.ptr, 0, s.len) != nullptr) {
    return kSeqErrMalformed;
  }
  void *buffer = nullptr;
  SEQ_TRY(seq_arena_alloc(arena, s.len + 1u, &buffer));
  char *const text = buffer;
  if (s.len != 0u) {
    memcpy(text, s.ptr, s.len);
  }
  text[s.len] = '\0';
  *out = text;
  return kSeqOk;
}

/* argv and envp as the NULL-terminated arrays execve expects. */
static SeqStatus seq_build_cstr_array(SeqArena *arena, const SeqStrVec *parts,
                                      char ***out) {
  size_t count = 0u;
  SEQ_TRY(seq_checked_add(parts->len, 1u, &count));
  void *buffer = nullptr;
  SEQ_TRY(SEQ_ARENA_NEW_ARRAY(arena, char *, count, &buffer));
  char **const array = buffer;
  for (size_t i = 0u; i < parts->len; ++i) {
    SEQ_TRY(seq_dup_cstr_mut(arena, *SEQ_VEC_AT(parts, i), &array[i]));
  }
  array[parts->len] = nullptr;
  *out = array;
  return kSeqOk;
}

typedef struct SeqStream {
  int *fd;
  SeqStrBuf *sink;
  /* The supervisor descriptor the bytes are echoed to, or -1. */
  int live_fd;
  bool counts_toward_limit;
} SeqStream;

typedef struct SeqDrainState {
  SeqStream streams[4];
  size_t stream_count;
  uint64_t output_limit;
  /* Set once the arena cannot hold any more captured output. The run is then
   * abandoned: continuing would report a truncated transcript as complete. */
  SeqStatus capture_status;
} SeqDrainState;

static bool seq_over_output_limit(const SeqDrainState *state) {
  if (state->output_limit == 0u) {
    return false;
  }
  const size_t captured = state->streams[0].sink->len +
                          state->streams[1].sink->len;
  return (uint64_t)captured > state->output_limit;
}

static void seq_relay(int fd, const char *bytes, size_t len) {
  size_t written = 0u;
  while (written < len) {
    const ssize_t wrote = write(fd, bytes + written, len - written);
    if (wrote > 0) {
      written += (size_t)wrote;
    } else if (wrote < 0 && errno == EINTR) {
      continue;
    } else {
      /* A closed or full terminal must not stop the run; the bytes are still
       * captured in the sink. */
      return;
    }
  }
}

/* Reads whatever is available. Returns the number of streams still open.
 *
 * A child that writes as fast as it is read must not keep this loop busy
 * forever, so reading stops as soon as the output limit is passed; output
 * beyond the limit is neither kept nor relayed. */
static size_t seq_drain(SeqDrainState *state) {
  size_t open_streams = 0u;
  char buffer[8192];
  for (size_t i = 0u; i < state->stream_count; ++i) {
    SeqStream *const stream = &state->streams[i];
    if (*stream->fd < 0) {
      continue;
    }
    while (state->capture_status == kSeqOk) {
      if (stream->counts_toward_limit && seq_over_output_limit(state)) {
        break;
      }
      const ssize_t got = read(*stream->fd, buffer, sizeof(buffer));
      if (got > 0) {
        const size_t length = (size_t)got;
        state->capture_status = seq_strbuf_append(
            stream->sink, seq_str_from_bytes(buffer, length));
        if (state->capture_status != kSeqOk) {
          break;
        }
        if (stream->live_fd >= 0) {
          seq_relay(stream->live_fd, buffer, length);
        }
        continue;
      }
      if (got == 0) {
        seq_close_fd(stream->fd);
      } else if (errno == EINTR) {
        continue;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK) {
        seq_close_fd(stream->fd);
      }
      break;
    }
    if (*stream->fd >= 0) {
      ++open_streams;
    }
  }
  return open_streams;
}

SeqStatus seq_process_run(SeqArena *arena, const SeqProcessSpec *spec,
                          SeqProcessResult *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(spec != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqProcessResult){0};
  out->exit_code = -1;
  out->launch_error = SEQ_STR_EMPTY;
  out->out = SEQ_STR_EMPTY;
  out->err = SEQ_STR_EMPTY;
  out->report = SEQ_STR_EMPTY;

  if (spec->argv.len == 0u || !seq_path_is_absolute(*SEQ_VEC_AT(&spec->argv, 0u))) {
    out->launch_error = SEQ_STR_LIT("program path must be absolute");
    return kSeqOk;
  }

  /* Failure messages are built here rather than at each site so that a single
   * buffer carries whichever one fires. */
  SeqStrBuf error;
  SEQ_TRY(seq_strbuf_init(&error, arena, 128u));

  int landlock_abi = 0;
  SeqSeccompFilter seccomp;
  SeqLandlockRuleVec rules;
  SEQ_TRY(seq_vec_init(&rules, arena, 8u));
  if (spec->sandbox != nullptr) {
    SeqSandboxSupport support;
    SEQ_TRY(seq_sandbox_detect(arena, &support));
    if (!support.available) {
      out->isolation_failure = true;
      out->launch_error = support.detail;
      return kSeqOk;
    }
    landlock_abi = support.landlock_abi;
    seq_build_seccomp_filter(spec->sandbox->allow_process_creation, &seccomp);
    const SeqStatus opened =
        seq_landlock_rules_open(arena, spec->sandbox, &rules, &error);
    if (opened != kSeqOk) {
      seq_landlock_rules_close(&rules);
      if (opened != kSeqErrIo) {
        return opened;
      }
      out->isolation_failure = true;
      out->launch_error = seq_strbuf_str(&error);
      return kSeqOk;
    }
  }

  char **argv = nullptr;
  char **envp = nullptr;
  SeqStatus status = kSeqOk;
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  int report_pipe[2] = {-1, -1};
  int status_pipe[2] = {-1, -1};
  int null_fd = -1;
  int input_fd = -1;
  const char *cwd = nullptr;
  const char *input_path = nullptr;

  SEQ_TRY_GOTO(seq_build_cstr_array(arena, &spec->argv, &argv), status, cleanup);
  SEQ_TRY_GOTO(seq_build_cstr_array(arena, &spec->env, &envp), status, cleanup);
  if (!seq_str_is_empty(spec->cwd)) {
    SEQ_TRY_GOTO(seq_str_to_cstr(arena, spec->cwd, &cwd), status, cleanup);
  }
  if (!seq_str_is_empty(spec->input_dir)) {
    SEQ_TRY_GOTO(seq_str_to_cstr(arena, spec->input_dir, &input_path), status,
                 cleanup);
  }

  if (pipe2(out_pipe, O_CLOEXEC) != 0 || pipe2(err_pipe, O_CLOEXEC) != 0 ||
      pipe2(status_pipe, O_CLOEXEC) != 0) {
    SEQ_TRY_GOTO(seq_strbuf_appendf(&error, "cannot create pipe: %s",
                                    strerror(errno)),
                 status, cleanup);
    out->launch_error = seq_strbuf_str(&error);
    goto cleanup;
  }
  if (spec->report_pipe && pipe2(report_pipe, O_CLOEXEC) != 0) {
    SEQ_TRY_GOTO(seq_strbuf_appendf(&error, "cannot create pipe: %s",
                                    strerror(errno)),
                 status, cleanup);
    out->launch_error = seq_strbuf_str(&error);
    goto cleanup;
  }
  null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  if (null_fd < 0) {
    SEQ_TRY_GOTO(seq_strbuf_appendf(&error, "cannot open /dev/null: %s",
                                    strerror(errno)),
                 status, cleanup);
    out->launch_error = seq_strbuf_str(&error);
    goto cleanup;
  }
  if (input_path != nullptr) {
    input_fd =
        open(input_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (input_fd < 0) {
      SEQ_TRY_GOTO(seq_strbuf_appendf(&error, "cannot open %s: %s", input_path,
                                      strerror(errno)),
                   status, cleanup);
      out->launch_error = seq_strbuf_str(&error);
      goto cleanup;
    }
  }

  SeqStrBuf out_buf;
  SeqStrBuf err_buf;
  SeqStrBuf report_buf;
  SeqStrBuf status_buf;
  SEQ_TRY_GOTO(seq_strbuf_init(&out_buf, arena, 4096u), status, cleanup);
  SEQ_TRY_GOTO(seq_strbuf_init(&err_buf, arena, 4096u), status, cleanup);
  SEQ_TRY_GOTO(seq_strbuf_init(&report_buf, arena, 1024u), status, cleanup);
  SEQ_TRY_GOTO(seq_strbuf_init(&status_buf, arena, 256u), status, cleanup);

  const double start = seq_monotonic_seconds();
  const pid_t pid = fork();
  if (pid < 0) {
    SEQ_TRY_GOTO(
        seq_strbuf_appendf(&error, "cannot fork: %s", strerror(errno)), status,
        cleanup);
    out->launch_error = seq_strbuf_str(&error);
    goto cleanup;
  }
  if (pid == 0) {
    SeqChildFds fds;
    fds.out = out_pipe[1];
    fds.err = err_pipe[1];
    fds.report = report_pipe[1];
    fds.status = status_pipe[1];
    fds.null = null_fd;
    fds.input = input_fd;

    SeqChildPlan plan;
    plan.cwd = cwd;
    plan.limits = spec->limits;
    plan.sandboxed = spec->sandbox != nullptr;
    plan.landlock_abi = landlock_abi;
    plan.rules = rules.items;
    plan.rule_count = rules.len;
    plan.seccomp = &seccomp;
    plan.argv = argv;
    plan.envp = envp;
    seq_child_main(&plan, fds);
  }

  (void)setpgid(pid, pid);
  seq_close_fd(&out_pipe[1]);
  seq_close_fd(&err_pipe[1]);
  seq_close_fd(&report_pipe[1]);
  seq_close_fd(&status_pipe[1]);
  seq_close_fd(&null_fd);
  seq_close_fd(&input_fd);

  SeqDrainState drain = {0};
  drain.stream_count = 4u;
  drain.output_limit = spec->limits.output_bytes;
  drain.capture_status = kSeqOk;
  drain.streams[0] = (SeqStream){.fd = &out_pipe[0],
                                 .sink = &out_buf,
                                 .live_fd = spec->live_stdout ? 1 : -1,
                                 .counts_toward_limit = true};
  drain.streams[1] = (SeqStream){.fd = &err_pipe[0],
                                 .sink = &err_buf,
                                 .live_fd = spec->live_stderr ? 2 : -1,
                                 .counts_toward_limit = true};
  drain.streams[2] = (SeqStream){.fd = &report_pipe[0],
                                 .sink = &report_buf,
                                 .live_fd = -1,
                                 .counts_toward_limit = false};
  drain.streams[3] = (SeqStream){.fd = &status_pipe[0],
                                 .sink = &status_buf,
                                 .live_fd = -1,
                                 .counts_toward_limit = false};
  for (size_t i = 0u; i < drain.stream_count; ++i) {
    if (*drain.streams[i].fd >= 0) {
      seq_set_non_blocking(*drain.streams[i].fd);
    }
  }

  int wait_status = 0;
  bool exited = false;
  bool killed = false;
  while (!exited) {
    struct pollfd poll_fds[4];
    nfds_t count = 0;
    for (size_t i = 0u; i < drain.stream_count; ++i) {
      if (*drain.streams[i].fd >= 0) {
        poll_fds[count].fd = *drain.streams[i].fd;
        poll_fds[count].events = POLLIN;
        poll_fds[count].revents = 0;
        ++count;
      }
    }
    if (count > 0) {
      (void)poll(poll_fds, count, 50);
    } else {
      seq_sleep_ms(20);
    }
    (void)seq_drain(&drain);

    if (!killed) {
      const double elapsed = seq_monotonic_seconds() - start;
      if (drain.capture_status != kSeqOk) {
        killed = true;
      } else if (spec->limits.wall_seconds != 0u &&
                 elapsed > (double)spec->limits.wall_seconds) {
        out->timed_out = true;
        killed = true;
      } else if (seq_over_output_limit(&drain)) {
        out->output_limit_exceeded = true;
        killed = true;
        /* Nothing more is read from the child's output. */
        seq_close_fd(&out_pipe[0]);
        seq_close_fd(&err_pipe[0]);
      } else if (seq_cancellation_requested()) {
        out->cancelled = true;
        killed = true;
      }
      if (killed) {
        (void)kill(-pid, SIGKILL);
        (void)kill(pid, SIGKILL);
      }
    }

    const pid_t waited = waitpid(pid, &wait_status, WNOHANG);
    if (waited == pid) {
      exited = true;
    } else if (waited < 0 && errno != EINTR) {
      exited = true;
      wait_status = 0;
    }
  }

  /* Anything the child left behind in its process group dies with it; after
   * that the pipes reach end of file. */
  (void)kill(-pid, SIGKILL);
  if (seq_over_output_limit(&drain)) {
    out->output_limit_exceeded = true;
    seq_close_fd(&out_pipe[0]);
    seq_close_fd(&err_pipe[0]);
  }
  const double drain_deadline = seq_monotonic_seconds() + 2.0;
  while (seq_drain(&drain) > 0u && seq_monotonic_seconds() < drain_deadline) {
    seq_sleep_ms(5);
  }

  out->seconds = seq_monotonic_seconds() - start;
  out->out = seq_strbuf_str(&out_buf);
  out->err = seq_strbuf_str(&err_buf);
  out->report = seq_strbuf_str(&report_buf);

  if (drain.capture_status != kSeqOk) {
    status = drain.capture_status;
    goto cleanup;
  }

  const SeqStr status_text = seq_strbuf_str(&status_buf);
  if (!seq_str_is_empty(status_text)) {
    out->launched = false;
    out->launch_error = status_text;
    out->isolation_failure =
        seq_str_starts_with(status_text, SEQ_STR_LIT("sandbox:"));
    goto cleanup;
  }
  out->launched = true;
  if (WIFEXITED(wait_status)) {
    out->exit_code = WEXITSTATUS(wait_status);
  } else if (WIFSIGNALED(wait_status)) {
    out->signal = WTERMSIG(wait_status);
  }

cleanup:
  seq_close_fd(&out_pipe[0]);
  seq_close_fd(&out_pipe[1]);
  seq_close_fd(&err_pipe[0]);
  seq_close_fd(&err_pipe[1]);
  seq_close_fd(&report_pipe[0]);
  seq_close_fd(&report_pipe[1]);
  seq_close_fd(&status_pipe[0]);
  seq_close_fd(&status_pipe[1]);
  seq_close_fd(&null_fd);
  seq_close_fd(&input_fd);
  seq_landlock_rules_close(&rules);
  return status;
}

/* --- Program lookup --------------------------------------------------------- */

static bool seq_is_usable_program(const char *path) {
  struct stat info;
  if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
    return false;
  }
  return access(path, X_OK) == 0;
}

SeqStatus seq_find_program(SeqArena *arena, SeqStr name, SeqStr *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = SEQ_STR_EMPTY;
  if (seq_str_is_empty(name)) {
    return kSeqErrNotFound;
  }

  size_t slash_at = 0u;
  if (seq_str_find_byte(name, '/', &slash_at)) {
    /* A name with a slash is taken as written, made absolute against the
     * working directory if it is not already. PATH is never consulted for
     * one: a caller that wrote a path meant that path. */
    SeqStrBuf candidate;
    SEQ_TRY(seq_strbuf_init(&candidate, arena, name.len + SEQ_PATH_MAX));
    if (!seq_path_is_absolute(name)) {
      char cwd[SEQ_PATH_MAX];
      if (getcwd(cwd, sizeof(cwd)) == nullptr) {
        return kSeqErrNotFound;
      }
      SEQ_TRY(seq_strbuf_append_cstr(&candidate, cwd));
      SEQ_TRY(seq_strbuf_push(&candidate, '/'));
    }
    SEQ_TRY(seq_strbuf_append(&candidate, name));
    const char *text = nullptr;
    SEQ_TRY(seq_strbuf_to_cstr(&candidate, &text));
    if (!seq_is_usable_program(text)) {
      return kSeqErrNotFound;
    }
    *out = seq_strbuf_str(&candidate);
    return kSeqOk;
  }

  const char *const path_env = getenv("PATH");
  const SeqStr search = path_env != nullptr
                            ? seq_str_from_cstr(path_env)
                            : SEQ_STR_LIT("/usr/local/bin:/usr/bin:/bin");
  SeqStrSplit it = seq_str_split(search, SEQ_STR_LIT(":"));
  SeqStr directory;
  while (seq_str_split_next(&it, &directory)) {
    /* An empty or relative PATH entry is skipped rather than resolved against
     * the working directory: "" in PATH means the current directory, and
     * running a program found that way is the classic PATH hijack. */
    if (!seq_path_is_absolute(directory)) {
      continue;
    }
    SeqStrBuf candidate;
    SEQ_TRY(seq_strbuf_init(&candidate, arena, directory.len + name.len + 2u));
    SEQ_TRY(seq_strbuf_append(&candidate, directory));
    if (directory.ptr[directory.len - 1u] != '/') {
      SEQ_TRY(seq_strbuf_push(&candidate, '/'));
    }
    SEQ_TRY(seq_strbuf_append(&candidate, name));
    const char *text = nullptr;
    SEQ_TRY(seq_strbuf_to_cstr(&candidate, &text));
    if (seq_is_usable_program(text)) {
      *out = seq_strbuf_str(&candidate);
      return kSeqOk;
    }
  }
  return kSeqErrNotFound;
}

/* --- Background process ------------------------------------------------------ */

SeqStatus seq_background_start(SeqArena *arena, const SeqStrVec *argv,
                               SeqStr log_path, SeqBackgroundProcess *out,
                               SeqStr *out_error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(argv != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(out_error != nullptr);

  *out = SEQ_BACKGROUND_PROCESS_NONE;
  *out_error = SEQ_STR_EMPTY;
  SeqStrBuf error;
  SEQ_TRY(seq_strbuf_init(&error, arena, 128u));

  if (argv->len == 0u) {
    SEQ_TRY(seq_strbuf_append_cstr(&error, "no program given"));
    *out_error = seq_strbuf_str(&error);
    return kSeqErrInvalidArgument;
  }

  const char *log = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, log_path, &log));
  int log_fd = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (log_fd < 0) {
    SEQ_TRY(seq_strbuf_appendf(&error, "cannot open %s: %s", log,
                               strerror(errno)));
    *out_error = seq_strbuf_str(&error);
    return kSeqErrIo;
  }
  int null_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);

  /* Both descriptors are live from here on, so every exit goes through
   * cleanup. Google_C_Style_Guide 7.5. */
  SeqStatus status = kSeqOk;
  char **args = nullptr;
  SEQ_TRY_GOTO(seq_build_cstr_array(arena, argv, &args), status, cleanup);

  const pid_t pid = fork();
  if (pid < 0) {
    SEQ_TRY_GOTO(
        seq_strbuf_appendf(&error, "cannot fork: %s", strerror(errno)), status,
        cleanup);
    *out_error = seq_strbuf_str(&error);
    status = kSeqErrIo;
    goto cleanup;
  }
  if (pid == 0) {
    (void)setpgid(0, 0);
    if (null_fd >= 0) {
      (void)dup2(null_fd, 0);
    }
    (void)dup2(log_fd, 1);
    (void)dup2(log_fd, 2);
    (void)execv(args[0], args);
    _exit(127);
  }
  out->pid = (long)pid;

cleanup:
  seq_close_fd(&log_fd);
  seq_close_fd(&null_fd);
  return status;
}

bool seq_background_running(SeqBackgroundProcess *process) {
  SEQ_ASSERT(process != nullptr);
  if (process->pid <= 0) {
    return false;
  }
  int status = 0;
  const pid_t waited = waitpid((pid_t)process->pid, &status, WNOHANG);
  if (waited == 0) {
    return true;
  }
  process->pid = -1;
  return false;
}

void seq_background_stop(SeqBackgroundProcess *process) {
  SEQ_ASSERT(process != nullptr);
  if (process->pid <= 0) {
    return;
  }
  const pid_t pid = (pid_t)process->pid;
  (void)kill(pid, SIGTERM);
  for (int attempt = 0; attempt < 60; ++attempt) {
    int status = 0;
    if (waitpid(pid, &status, WNOHANG) != 0) {
      process->pid = -1;
      (void)kill(-pid, SIGKILL);
      return;
    }
    seq_sleep_ms(50);
  }
  (void)kill(-pid, SIGKILL);
  (void)kill(pid, SIGKILL);
  int status = 0;
  (void)waitpid(pid, &status, 0);
  process->pid = -1;
}

/* --- File lock ---------------------------------------------------------------- */

SeqStatus seq_file_lock_acquire(SeqArena *arena, SeqStr path, SeqFileLock *out,
                                bool *out_busy, SeqStr *out_error) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);
  SEQ_REQUIRE(out_busy != nullptr);
  SEQ_REQUIRE(out_error != nullptr);

  *out = SEQ_FILE_LOCK_INVALID;
  *out_busy = false;
  *out_error = SEQ_STR_EMPTY;

  const char *text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, path, &text));
  SeqStrBuf error;
  SEQ_TRY(seq_strbuf_init(&error, arena, 128u));

  const int fd = open(text, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) {
    SEQ_TRY(seq_strbuf_appendf(&error, "cannot open %s: %s", text,
                               strerror(errno)));
    *out_error = seq_strbuf_str(&error);
    return kSeqErrIo;
  }
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int lock_errno = errno;
    *out_busy = lock_errno == EWOULDBLOCK;
    SEQ_TRY(seq_strbuf_appendf(&error, "cannot lock %s: %s", text,
                               strerror(lock_errno)));
    *out_error = seq_strbuf_str(&error);
    (void)close(fd);
    return kSeqErrDenied;
  }
  out->fd = fd;
  return kSeqOk;
}

void seq_file_lock_release(SeqFileLock *lock) {
  SEQ_ASSERT(lock != nullptr);
  if (lock->fd >= 0) {
    /* Closing the descriptor releases the flock. */
    (void)close(lock->fd);
  }
  /* Poisoned rather than reset to -1 alone, so a second release is a visible
   * bug in a debug build rather than a silent no-op. */
  SEQ_ASSERT(lock->fd != -2);
  lock->fd = -1;
}

/* --- HTTP ----------------------------------------------------------------------
 *
 * Just enough HTTP/1.1 to talk to a local inference server: one request, one
 * response, connection closed. The response is parsed with explicit sizes
 * throughout, because an inference server's output is not more trustworthy
 * than any other network peer. */

static bool seq_wait_for(int fd, short events, double deadline) {
  while (true) {
    const double remaining = deadline - seq_monotonic_seconds();
    if (remaining <= 0.0 || seq_cancellation_requested()) {
      return false;
    }
    const double remaining_ms = remaining * 1000.0;
    struct pollfd item;
    item.fd = fd;
    item.events = events;
    item.revents = 0;
    const int ready =
        poll(&item, 1, remaining_ms < 200.0 ? (int)remaining_ms : 200);
    if (ready > 0) {
      return true;
    }
    if (ready < 0 && errno != EINTR) {
      return false;
    }
  }
}

/* Hex prefix of a chunk-size line. Stops at the first byte that is not a hex
 * digit, which is how a chunk extension such as "1a;name=value" is skipped,
 * and requires at least one digit. */
static bool seq_parse_chunk_size(SeqStr line, size_t *out) {
  size_t value = 0u;
  size_t digits = 0u;
  for (size_t i = 0u; i < line.len; ++i) {
    const unsigned char c = line.ptr[i];
    unsigned digit;
    if (c >= '0' && c <= '9') {
      digit = (unsigned)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      digit = (unsigned)(c - 'a') + 10u;
    } else if (c >= 'A' && c <= 'F') {
      digit = (unsigned)(c - 'A') + 10u;
    } else {
      break;
    }
    if (seq_checked_mul(value, 16u, &value) != kSeqOk ||
        seq_checked_add(value, digit, &value) != kSeqOk) {
      return false;
    }
    ++digits;
  }
  if (digits == 0u) {
    return false;
  }
  *out = value;
  return true;
}

static SeqStatus seq_decode_chunked(SeqStr raw, SeqStrBuf *body, bool *out_ok) {
  *out_ok = false;
  size_t pos = 0u;
  while (true) {
    SeqStr rest = seq_str_from(raw, pos);
    size_t line_end = 0u;
    if (!seq_str_find(rest, SEQ_STR_LIT("\r\n"), &line_end)) {
      return kSeqOk;
    }
    size_t size = 0u;
    if (!seq_parse_chunk_size(seq_str_take(rest, line_end), &size)) {
      return kSeqOk;
    }
    SEQ_TRY(seq_checked_add(pos, line_end + 2u, &pos));
    if (size == 0u) {
      *out_ok = true;
      return kSeqOk;
    }
    size_t end = 0u;
    SEQ_TRY(seq_checked_add(pos, size, &end));
    if (end > raw.len) {
      return kSeqOk;
    }
    SEQ_TRY(seq_strbuf_append(body, seq_str_slice(raw, pos, size)));
    SEQ_TRY(seq_checked_add(end, 2u, &pos));
  }
}

/* The three status digits of a response line such as "HTTP/1.1 200 OK". */
static bool seq_parse_http_status(SeqStr raw, int *out) {
  size_t space_at = 0u;
  if (!seq_str_find_byte(raw, ' ', &space_at)) {
    return false;
  }
  SeqStr digits = seq_str_from(raw, space_at + 1u);
  if (digits.len < 3u) {
    return false;
  }
  digits = seq_str_take(digits, 3u);
  int value = 0;
  for (size_t i = 0u; i < 3u; ++i) {
    const unsigned char c = digits.ptr[i];
    if (c < '0' || c > '9') {
      return false;
    }
    value = value * 10 + (int)(c - '0');
  }
  *out = value;
  return true;
}

SeqStatus seq_http_request(SeqArena *arena, SeqStr host, int port,
                           SeqStr method, SeqStr path, SeqStr body,
                           int timeout_seconds, SeqHttpResponse *out) {
  SEQ_REQUIRE(arena != nullptr);
  SEQ_REQUIRE(out != nullptr);

  *out = (SeqHttpResponse){0};
  out->error = SEQ_STR_EMPTY;
  out->body = SEQ_STR_EMPTY;

  SeqStrBuf error;
  SEQ_TRY(seq_strbuf_init(&error, arena, 128u));
  const double deadline = seq_monotonic_seconds() + (double)timeout_seconds;

  const char *host_text = nullptr;
  SEQ_TRY(seq_str_to_cstr(arena, host, &host_text));
  char service[16];
  const int service_len = snprintf(service, sizeof(service), "%d", port);
  if (service_len <= 0 || (size_t)service_len >= sizeof(service)) {
    return kSeqErrInvalidArgument;
  }

  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo *addresses = nullptr;
  if (getaddrinfo(host_text, service, &hints, &addresses) != 0 ||
      addresses == nullptr) {
    SEQ_TRY(seq_strbuf_appendf(&error, "cannot resolve %s", host_text));
    out->error = seq_strbuf_str(&error);
    return kSeqOk;
  }

  int fd = -1;
  const char *connect_error = "cannot connect";
  for (struct addrinfo *a = addresses; a != nullptr; a = a->ai_next) {
    fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK,
                a->ai_protocol);
    if (fd < 0) {
      continue;
    }
    if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) {
      break;
    }
    if (errno == EINPROGRESS && seq_wait_for(fd, POLLOUT, deadline)) {
      int so_error = 0;
      socklen_t length = sizeof(so_error);
      (void)getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_error, &length);
      if (so_error == 0) {
        break;
      }
      connect_error = strerror(so_error);
    } else {
      connect_error = strerror(errno);
    }
    (void)close(fd);
    fd = -1;
  }
  freeaddrinfo(addresses);
  if (fd < 0) {
    SEQ_TRY(seq_strbuf_appendf(&error, "cannot connect to %s:%s: %s", host_text,
                               service, connect_error));
    out->error = seq_strbuf_str(&error);
    return kSeqOk;
  }

  SeqStrBuf request;
  SeqStatus status = seq_strbuf_init(&request, arena, 512u + body.len);
  if (status != kSeqOk) {
    (void)close(fd);
    return status;
  }
#define SEQ_HTTP_APPEND(expr)       \
  do {                              \
    status = (expr);                \
    if (status != kSeqOk) {         \
      (void)close(fd);              \
      return status;                \
    }                               \
  } while (0)
  SEQ_HTTP_APPEND(seq_strbuf_append(&request, method));
  SEQ_HTTP_APPEND(seq_strbuf_push(&request, ' '));
  SEQ_HTTP_APPEND(seq_strbuf_append(&request, path));
  SEQ_HTTP_APPEND(seq_strbuf_append_cstr(&request, " HTTP/1.1\r\nHost: "));
  SEQ_HTTP_APPEND(seq_strbuf_append(&request, host));
  SEQ_HTTP_APPEND(seq_strbuf_push(&request, ':'));
  SEQ_HTTP_APPEND(seq_strbuf_append_cstr(&request, service));
  SEQ_HTTP_APPEND(seq_strbuf_append_cstr(
      &request, "\r\nConnection: close\r\nAccept: application/json\r\n"));
  if (!seq_str_is_empty(body) || seq_str_eq(method, SEQ_STR_LIT("POST"))) {
    SEQ_HTTP_APPEND(seq_strbuf_append_cstr(
        &request, "Content-Type: application/json\r\nContent-Length: "));
    SEQ_HTTP_APPEND(seq_strbuf_append_u64(&request, (uint64_t)body.len));
    SEQ_HTTP_APPEND(seq_strbuf_append_cstr(&request, "\r\n"));
  }
  SEQ_HTTP_APPEND(seq_strbuf_append_cstr(&request, "\r\n"));
  SEQ_HTTP_APPEND(seq_strbuf_append(&request, body));

  const SeqStr wire = seq_strbuf_str(&request);
  size_t sent = 0u;
  while (sent < wire.len) {
    const ssize_t wrote =
        send(fd, wire.ptr + sent, wire.len - sent, MSG_NOSIGNAL);
    if (wrote > 0) {
      sent += (size_t)wrote;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      if (!seq_wait_for(fd, POLLOUT, deadline)) {
        SEQ_HTTP_APPEND(
            seq_strbuf_append_cstr(&error, "timed out sending request"));
        out->error = seq_strbuf_str(&error);
        (void)close(fd);
        return kSeqOk;
      }
    } else {
      SEQ_HTTP_APPEND(
          seq_strbuf_appendf(&error, "send failed: %s", strerror(errno)));
      out->error = seq_strbuf_str(&error);
      (void)close(fd);
      return kSeqOk;
    }
  }

  SeqStrBuf raw_buf;
  SEQ_HTTP_APPEND(seq_strbuf_init(&raw_buf, arena, 16384u));
  char buffer[16384];
  while (true) {
    const ssize_t got = recv(fd, buffer, sizeof(buffer), 0);
    if (got > 0) {
      SEQ_HTTP_APPEND(
          seq_strbuf_append(&raw_buf, seq_str_from_bytes(buffer, (size_t)got)));
      if (raw_buf.len > SEQ_HTTP_MAX_RESPONSE_BYTES) {
        SEQ_HTTP_APPEND(
            seq_strbuf_append_cstr(&error, "response too large"));
        out->error = seq_strbuf_str(&error);
        (void)close(fd);
        return kSeqOk;
      }
    } else if (got == 0) {
      break;
    } else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
      if (!seq_wait_for(fd, POLLIN, deadline)) {
        SEQ_HTTP_APPEND(seq_strbuf_append_cstr(
            &error, seq_cancellation_requested()
                        ? "cancelled"
                        : "timed out waiting for response"));
        out->error = seq_strbuf_str(&error);
        (void)close(fd);
        return kSeqOk;
      }
    } else {
      SEQ_HTTP_APPEND(
          seq_strbuf_appendf(&error, "receive failed: %s", strerror(errno)));
      out->error = seq_strbuf_str(&error);
      (void)close(fd);
      return kSeqOk;
    }
  }
  (void)close(fd);
  fd = -1;
#undef SEQ_HTTP_APPEND

  const SeqStr raw = seq_strbuf_str(&raw_buf);
  size_t header_end = 0u;
  if (!seq_str_find(raw, SEQ_STR_LIT("\r\n\r\n"), &header_end) ||
      !seq_str_starts_with(raw, SEQ_STR_LIT("HTTP/")) ||
      !seq_parse_http_status(seq_str_take(raw, header_end), &out->status)) {
    SEQ_TRY(seq_strbuf_append_cstr(&error, "malformed HTTP response"));
    out->error = seq_strbuf_str(&error);
    return kSeqOk;
  }

  SeqStr headers_lower = SEQ_STR_EMPTY;
  SEQ_TRY(seq_str_ascii_lower(arena, seq_str_take(raw, header_end),
                              &headers_lower));
  const SeqStr payload = seq_str_from(raw, header_end + 4u);

  if (seq_str_contains(headers_lower,
                       SEQ_STR_LIT("transfer-encoding: chunked"))) {
    SeqStrBuf decoded;
    SEQ_TRY(seq_strbuf_init(&decoded, arena, payload.len + 1u));
    bool complete = false;
    SEQ_TRY(seq_decode_chunked(payload, &decoded, &complete));
    if (!complete) {
      SEQ_TRY(seq_strbuf_append_cstr(&error, "malformed chunked response"));
      out->error = seq_strbuf_str(&error);
      return kSeqOk;
    }
    out->body = seq_strbuf_str(&decoded);
  } else {
    out->body = payload;
    size_t length_at = 0u;
    if (seq_str_find(headers_lower, SEQ_STR_LIT("content-length:"),
                     &length_at)) {
      SeqStr value =
          seq_str_trim(seq_str_from(headers_lower, length_at + 15u));
      size_t line_end = 0u;
      if (seq_str_find(value, SEQ_STR_LIT("\r\n"), &line_end)) {
        value = seq_str_take(value, line_end);
      }
      uint64_t declared = 0u;
      if (seq_str_parse_u64(seq_str_trim(value), &declared) == kSeqOk) {
        if ((uint64_t)out->body.len < declared) {
          SEQ_TRY(seq_strbuf_append_cstr(&error, "truncated HTTP response"));
          out->error = seq_strbuf_str(&error);
          return kSeqOk;
        }
        out->body = seq_str_take(out->body, (size_t)declared);
      }
    }
  }
  out->ok = true;
  return kSeqOk;
}

int seq_find_free_loopback_port(void) {
  const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) {
    return 0;
  }
  struct sockaddr_in address;
  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  int port = 0;
  socklen_t length = sizeof(address);
  /* A union rather than a cast: -Wcast-align rejects reinterpreting a
   * sockaddr_in* as a sockaddr*, and the union is what makes the alignment
   * requirement explicit instead of assumed. */
  union {
    struct sockaddr base;
    struct sockaddr_in in;
  } storage;
  storage.in = address;
  if (bind(fd, &storage.base, sizeof(storage.in)) == 0 &&
      getsockname(fd, &storage.base, &length) == 0) {
    port = ntohs(storage.in.sin_port);
  }
  (void)close(fd);
  return port;
}
