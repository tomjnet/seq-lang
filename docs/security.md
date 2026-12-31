# Security and isolation

`seqc` treats three things as untrusted: the model's responses, the C built from them, and the contents of `input/`. Prompting and source inspection do not enforce anything. The kernel does.

Three companion pages: [threat-model.md](threat-model.md) for what is being defended and against whom, [asvs.md](asvs.md) for the requirement-by-requirement conformance table, and [SECURITY.md](../SECURITY.md) for how to report something and what counts as a vulnerability.

## What is enforced

Every compiler invocation and every run of generated code is a child process that sandboxes itself between `fork` and `exec`. No privileges and no user namespaces are needed.

| Mechanism | Effect |
| --- | --- |
| Landlock | The child can reach only the paths it was granted. Everything else on the filesystem is denied, whatever the file permissions say. |
| seccomp filter | Denies creating sockets, signalling other processes, tracing, mounting, namespaces, `bpf`, `io_uring`, and similar. For generated programs it also denies creating processes. |
| `no_new_privs` | A setuid program cannot raise privileges. |
| Resource limits | CPU time, address space, file size, open files, no core dumps. |
| Supervisor | Wall-clock limit, limit on stdout plus stderr, and a kill of the whole process group on timeout, cancellation, or exit. |

If the sandbox cannot be applied, the child is not executed and the build stops with exit status 7. There is no fallback to unrestricted execution.

### Run sandbox: generated programs and generated tests

| Access | Granted |
| --- | --- |
| Read and execute | The program's own executable, and nothing else. |
| Read | The project's `input/` directory. |
| Read, write, create, remove | The run's staging directory: regular files and directories only. |
| Network | None. |
| New processes | None. `fork`, `vfork`, `clone`, and `clone3` fail with `EPERM`; no other program can be executed. |
| Signals | Only to itself, so `abort()` still works. |

It follows that a generated program cannot read the project source, the generated C, assembly, or binary of other builds, run records, the model cache, credentials, or any other host file. It cannot modify inputs or compiler-owned artifacts. It cannot create symbolic links, hard links to inputs, devices, sockets, or pipes in staging.

The process starts with no arguments, `/dev/null` as standard input, an environment of exactly `LC_ALL=C` and `TZ=UTC`, and no descriptors other than 0 to 4.

### Build sandbox: gcc

Malicious C can try to read host files through `#include` or exhaust the compiler, so the compiler is sandboxed too.

| Access | Granted |
| --- | --- |
| Read and execute | `/usr`, `/bin`, `/lib`, `/lib64`, and the compiler's own prefix. |
| Read | `/etc/ld.so.cache`, `/etc/alternatives`, the seqc runtime header and library. |
| Read and write | The attempt's working directory, and `/dev/null`. |
| Network | None. |
| New processes | Allowed: the compiler driver starts `cc1`, `as`, and `ld`. |

Generated code is compiled with the warning set in `push_safety_flags` (`src/toolchain/toolchain.c`), in which the memory-safety-relevant warnings are individually promoted to errors: `-Werror=vla`, `-Werror=implicit-function-declaration`, `-Werror=incompatible-pointer-types`, `-Werror=array-bounds`, and others. The published binary additionally gets `-fstack-protector-strong`, `-fstack-clash-protection`, and `-D_FORTIFY_SOURCE=3`.

The compiler gets a clean environment (`PATH`, `LC_ALL`, `TMPDIR` only), so variables such as `CPATH` or `LIBRARY_PATH` cannot redirect it. It cannot read the user's home directory, the rest of `/etc`, `/proc`, the project's inputs, or other attempts.

### Limits

| Limit | Default | Setting |
| --- | --- | --- |
| CPU time | 30 s | `limits.cpu_seconds` |
| Wall-clock time | 60 s | `limits.wall_seconds` |
| Address space | 1024 MiB | `limits.memory_mb` |
| Largest file | 64 MiB | `limits.file_mb` |
| stdout plus stderr | 8 MiB | `limits.output_mb` |
| Total left in staging | 256 MiB | `limits.staging_mb` |
| One compiler invocation | 180 s, 4096 MiB | `build.compile_timeout_seconds`, `build.compile_memory_mb` |
| Sanitizer acceptance run | On | `build.sanitize_acceptance` |

### Other rules

- **Inputs.** `input/` is enumerated without following links. A symbolic link or a special file in it is an error before any inference. Size and count limits apply.
- **Paths.** A plan may only declare relative output paths without `..` and outside `temp/`. Publishing refuses a target whose parent is a link or a file, and never replaces a file `seqc` did not create unless `--force` is given.
- **Downloads.** Only `seqc model pull` downloads, and only the one pinned file, verified against its SHA-256. Nothing from a repository is executed. Model access and generated-program network access are unrelated: generated programs never have a network.
- **Remote inference.** Not available in v0.1. `model.endpoint` must be a loopback address. No project content leaves the machine.
- **Prompt injection.** Input excerpts are delimited and labelled as data in prompts. This is not relied on: whatever the model is talked into writing still runs in the sandbox.
- **Records.** Run directories are created with mode 0700 because they can hold generated text and input excerpts. They are kept until `seqc clean`: there is no automatic expiry, which is recorded as not met against ASVS 14.2.7 rather than presented as a feature.
- **Untrusted text on the terminal.** Compiler diagnostics quote model-written source, and a generated test case name comes out of a generated program. Both reach the console through `seq_str_write_display`, which writes any byte a terminal would act on as `<1b>` instead. Without it an escape sequence in a model response could rewrite the lines above it and make a rejected build read as an accepted one. Paths need no such treatment: `seq_path_check_relative` rejects a control character outright.
- **Components.** `seqc` links no third-party code. What it invokes, and the website's dependency tree, are inventoried in `docs/sbom.cdx.json` and scanned offline by `scripts/vuln-scan.sh`, which gates on a KEV-listed CVE or EPSS 0.10 and upwards. See [standards.md](standards.md#vulnerability-data).
- **Concurrency.** An advisory lock in `output/temp/` makes a second `seqc` in the same project fail at once.

## What was tested

Acceptance of isolation requires real denials, not warnings or keyword scans. `tests/security/` runs a statically linked probe under the same policies `seqc` uses and checks what the kernel let it do. Each denial has a control: the same action without the sandbox succeeds.

The suite is `tests/security/sandbox_test.c`, 129 checks. It was ported from C++ in M5 along with the sandbox itself, with every assertion carried over; the probe, `sandbox_probe.c`, was already C and is unchanged. One limitation worth knowing before reaching for a tool: the suite cannot be run under Valgrind, which does not implement the `landlock_*` system calls and so reports the sandbox as unavailable. Valgrind is therefore run for leaks and the suite for denials, as two separate runs, and neither substitutes for the other.

| Area | Checked |
| --- | --- |
| Reads | `/etc/passwd`, `/proc/self/environ`, a file elsewhere on the host, directory listings of `/` and the parent of staging: denied. Own files and inputs: allowed. |
| Compiler artifacts | Read, write, truncate, unlink, and create next to them: denied. |
| Inputs | Write, truncate, unlink, rename, create: denied. |
| Writes | Outside staging by absolute and by relative path: denied. |
| Links | Symbolic links in staging, hard links to inputs: denied. |
| Network | TCP, UDP, and Unix sockets: denied. |
| Processes | `fork`, executing `/bin/true` and `/bin/sh`: denied. |
| Memory safety of generated code | Four layers, each with a planted defect proving the others miss it: a forbidden name (policy scan), a variable length array (compiler), a write past the end of a named array (sanitizer run), signed overflow (sanitizer run). A correct program still builds and publishes with all four on. `tests/integration/memory_safety.sh`. |
| Signals | To the supervisor: denied. To itself: allowed. |
| Limits | CPU, wall clock, output size, file size, address space: enforced. |
| Environment | Arguments, environment, working directory, standard input, descriptors: exactly as specified, with nothing inherited. |
| Build sandbox | Subprocesses and reads of the system toolchain allowed; network, `/etc/passwd`, `/proc`, the user's files, inputs, and writes outside the working directory denied. |
| Generated tests | A memory-safety violation in a generated *test* is rejected too. Under Google Test the test file escaped the policy entirely; as of runtime version 2 it is C and is held to the same rules. |
| Process group | A child left behind by an exiting program is killed. |

`tests/integration/failures.sh` repeats the main denials through the whole pipeline, with a generated program that calls plain `fopen`, and runs the same binary unsandboxed as a control.

### Environments

| Environment | Result |
| --- | --- |
| Ubuntu 24.04.4 LTS, stock kernel 6.8.0-155-generic (Landlock ABI 4), GCC 13.3, ext4 | **All suites pass.** 129 checks in `security`, on the `dev`, `release`, `asan`, and `ubsan` presets; `integration.failures` and `integration.memory_safety` also pass. This is where the C implementation was written and tested. |
| WSL2 on Windows 11, Ubuntu 24.04 userland, kernel 6.18 (Landlock ABI 7), GCC 13.3, ext4 | All suites passed for 0.1.0, the C++ implementation. **Not re-run for the C implementation.** |
| The same, with the build tree and projects on a Windows drive (`/mnt/d`, a 9p mount) | Passed for 0.1.0, several times slower. See "Windows drives under WSL" below. **Not re-run for the C implementation.** |
| GitHub-hosted `ubuntu-24.04` runner | **Not yet run.** `.github/workflows/ci.yml` runs the suites there on the first push. |

The two rows that are proven are proven for different implementations, which is
worth stating rather than blurring: ABI 7 under WSL was the environment for the
C++ 0.1.0, and stock ABI 4 is the environment for the C 0.2.0. Neither has been
run against the other's code.

### What a lower ABI actually changes

Worth recording because it is the reason running on the stock kernel proves
something the development environment could not. The ruleset is built from the
ABI the kernel reports (`seq_apply_landlock` in `src/support/process_linux.c`),
so ABI 4 and ABI 7 are different code paths, not the same one twice:

| Feature | Needs | ABI 4 | ABI 7 |
| --- | --- | --- | --- |
| `FS_REFER`, `FS_TRUNCATE` | ABI 2, 3 | yes | yes |
| `FS_IOCTL_DEV` | ABI 5 | no | yes |
| TCP bind and connect rules | ABI 4 | yes | yes |
| `scoped`: abstract Unix sockets and signals | ABI 6 | no | yes |
| Size of the attribute struct passed to `landlock_create_ruleset` | | 2 words | 3 words |

On ABI 4 the Landlock scoping of Unix sockets and of signals to other processes
is simply not available, so those denials rest on the seccomp filter alone. The
suite checks both, and both are denied. That is the measured form of the claim
in "Requirements and known limits" below, that the Landlock extras are a second
layer where present rather than a requirement.

### Windows drives under WSL

A Landlock rule is attached to the kernel's in-memory object for a file or directory. The 9p filesystem that WSL uses for Windows drives discards that object as soon as its last user closes it, so a rule added from a descriptor that is then closed stops matching: the next lookup of the same path produces a new object, and access is denied. The first version of the sandbox did exactly that, and every sandboxed program on `/mnt/d` failed to start with "Permission denied".

The supervisor now opens every granted path itself and holds those descriptors until the child has exited. The child adds its rules from the same descriptors. That keeps the objects, and so the rules, alive. The failure mode of this arrangement is a denial, never extra access: an object that no rule matches is always refused.

It works, and the whole suite passes there, but a Windows drive is slow for this workload. Keep build trees and projects on the Linux filesystem, for example under `~`, when you can.

### The sanitizer acceptance run

Before an optimized binary is accepted, the same source is built again with `-fsanitize=address,undefined -fno-sanitize-recover=all` and run once, against the project's own inputs, in its own staging directory. A report fails the build and goes back to the model as a repair request. Setting `build.sanitize_acceptance`, default on.

That run needs three relaxations the ordinary run does not get, and all three are confined to it:

| Relaxation | Why | What stays |
| --- | --- | --- |
| Process creation permitted | ASan forks to stop the world | The build policy already permits it; the network is still denied |
| `/proc` readable | The sanitizer runtime reads `/proc/self/maps` to place its shadow and `/proc/<pid>/task` for the leak check. Without it the run fails at startup rather than reporting on the program | Read only. `tests/security/` still proves that a *generated program* cannot read `/proc/self/environ` |
| No address-space limit | ASan reserves roughly 20 TiB of shadow memory at startup and fails outright under `RLIMIT_AS` | The wall-clock limit still bounds the run |

The binary that is published is the `-O3` one, which gets none of these. The instrumented binary is run once and discarded.

What the run does not cover is as important as what it does: it exercises the one path the project's inputs produce. A memory error on a path those inputs do not reach is not found, and uninitialized reads need MemorySanitizer, which needs an instrumented C library. See [decisions.md](decisions.md).

## Requirements and known limits

- **Kernel.** Landlock ABI 3 or newer, which means Linux 6.2 or newer with Landlock enabled. ABI 3 added control over truncation; without it a program could truncate its read-only inputs. `seqc doctor` reports the ABI and refuses older kernels.
- **Older ABIs get weaker extras.** TCP rules need ABI 4 and signal scoping needs ABI 6. The seccomp filter denies all socket creation and all signals to other processes on every supported kernel, so these Landlock features are a second layer where present, not a requirement.
- **x86_64 only.** The seccomp filter accepts only the native x86_64 system call ABI.
- **No process-count limit for the compiler.** `RLIMIT_NPROC` counts all of a user's processes, so it cannot bound one sandbox. The build sandbox is bounded by time and memory per process, and the whole group is killed at the end. Generated programs cannot create processes at all.
- **Address-space limit, not resident memory.** `limits.memory_mb` bounds virtual address space. A program that reserves a lot and touches little is stopped earlier than its real use would suggest.
- **Hygiene checks are not security.** The scan for names such as `system` is there to keep generated code inside the runtime contract and to give the model a clear repair message. It can be bypassed in ways the sandbox cannot.
- **Other network and FUSE filesystems are untested.** Only ext4 and WSL's 9p mounts were tried. On a filesystem where rules do not hold, programs are denied access; they are not given more.
- **Kernel bugs.** A sandbox escape through a kernel vulnerability is outside what `seqc` can prevent. Run it as an unprivileged user.
- **Outputs are untrusted data.** A published file is whatever the program wrote. Kind checks are structural only: a PNG signature for images, valid UTF-8 for text.
