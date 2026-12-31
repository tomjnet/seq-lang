# Threat model

What `seqc` is defending, against whom, and where the defence actually is. The
controls themselves are described in [security.md](security.md); this page is
the reasoning that chose them, including the parts where the answer is "that is
not defended".

The short version: `seqc` asks a language model for C, compiles it, and runs
it. The model's output is attacker-controlled input to a compiler and then to a
process on the user's machine. Everything else follows from taking that
seriously.

## What is being protected

| Asset | Why it matters | Where it lives |
| --- | --- | --- |
| The user's filesystem | A generated program runs with the user's credentials. Reading `~/.ssh` or writing `~/.bashrc` needs no privilege escalation. | Everything outside the project |
| The project's inputs | A build that silently edits its own inputs produces results nobody can reproduce. | `input/` |
| Compiler-owned artifacts | If generated code can rewrite `<name>.c`, `.s`, `.bin`, or `build.json`, the record of what was built is worthless. | `output/temp/` |
| Published outputs | A file in `output/` is what the user acts on. | `output/` |
| Run records | They can quote the project's inputs and the model's responses. | `output/temp/runs/<run-id>/`, mode 0700 |
| The build cache and `seq.lock` | A forged cache entry replays an old accepted build; a forged lock points at other weights. | `output/temp/build.json`, `seq.lock`, `$XDG_CACHE_HOME/seqc/models/` |
| Availability of the user's machine | A fork bomb, a 40 GiB file, or a program that never exits are all easy for a model to write by accident. | The host |

## Who the adversary is

| Actor | Trusted | What it can do |
| --- | --- | --- |
| The user running `seqc` | Yes | Everything `seqc` can do. `seqc` defends the user from the build, not the machine from the user. |
| The `.seq` source and the settings | Yes, as authored | Written by the user. Malformed input is a diagnostics problem, not an attack. |
| The model | **No** | Returns arbitrary bytes for the plan, the step functions, and the test cases. May be a compromised local server, a swapped GGUF, or an honest model that has read a poisoned input. |
| `input/` | **No** | May be an unpacked archive, a shared directory, or anything else. Contents, names, kinds, and link targets are all attacker-controlled. |
| The generated C | **No** | Derived entirely from the two above. |
| Another process as the same user | Partly | Can race on paths `seqc` touches. This is why the filesystem work is descriptor-relative. |
| A local user without the user's privileges | **No** | Blocked by ordinary permissions; run records are 0700 for this reason. |
| The network | **No**, and barely reachable | Only `seqc model pull` uses it, over `curl`, for one pinned file. |

## Trust boundaries

```text
          (1) parse                (2) inference           (3) compile
.seq ─────────────────►  AST  ───────────────────► C text ─────────────► binary
input/ ───┐                 ▲                        │                      │
          │                 │                        │   build sandbox      │
     (4) enumerate      model server            ┌────▼──────────────┐       │
          │             (loopback)              │ gcc, as, ld       │       │
          └────────────────────────────────►    └───────────────────┘       │
                                                                     (5) run
                                                       ┌─────────────────────▼──┐
                                                       │ run sandbox: staging/  │
                                                       └───────────┬────────────┘
                                                                   │ (6) publish
                                                                   ▼
                                                               output/
```

### 1. The source, into the compiler

Trusted input, so the concern is robustness rather than attack: a parser that
reads past the end of a buffer is a defect whatever wrote the file. Grammar
limits bound the work (`language.md`), and every parse runs under ASan and
UBSan in CI. Five fuzz targets assert properties over every input to the UTF-8
decoder, the path validator, the JSON parser, the front end, and the settings
reader; they run over a fixed corpus in every preset and against libFuzzer in
the `fuzz` preset.

### 2. The model's responses, into the build

The first boundary that matters. A response is bytes with a declared schema and
no guarantee of following it.

| Crosses | Constraint |
| --- | --- |
| The plan | Parsed as JSON against a schema, then validated: step names must match the source, dependencies must be earlier steps, output paths must be relative, free of `..`, and outside `temp/` |
| Step functions | Composed into a unit `seqc` wrote the frame of. The model never supplies includes, the `main`, or the step table |
| Test cases | Same, against `seq_test.h` |
| Nothing else | A response cannot name a compiler flag, a path to link, or a file to read |

The response is never `eval`-ed, never used to build a command line, and never
interpolated into a path. It reaches the system only as the body of functions
in a file `seqc` composed, compiled under the flags `seqc` chose.

### 3. The generated C, into the compiler

A compiler is a large program reading hostile input, so it is sandboxed like
anything else. `#include "/etc/shadow"` fails because the compiler cannot open
it, not because a scan rejected the line. Four layers stand between a model
response and an accepted binary, and
[runtime.md](runtime.md#memory-safety) records which defect each one is the
only layer to catch.

The hygiene scan in `src/backends/c/c_backend.c` belongs to this boundary and
is **not** part of the defence. It keeps generated code inside the runtime
contract and gives the model a usable repair message. It can be bypassed in
ways the sandbox cannot.

### 4. `input/`, into everything

Inputs are enumerated breadth-first over directory descriptors, never by
rebuilding a path string, so a component swapped for a symbolic link between
the check and the open cannot redirect anything. A link or a special file in
`input/` is an error before the first inference. Sizes and counts are bounded.
The enumeration is sorted by byte value, which also keeps the cache key stable.

Input bytes reach prompts as delimited, labelled excerpts. That is a courtesy
to the model, not a control: see "Prompt injection" below.

### 5. The generated program, into the host

The widest boundary and the one with the least room for argument: a program
nobody reviewed, running on a developer's machine. Landlock grants the staging
directory and `input/` read-only; seccomp denies sockets, process creation,
signals to others, tracing, mounting, and namespaces; `no_new_privs` is set;
resource limits and a wall-clock supervisor bound the run. If the sandbox
cannot be applied, nothing is executed.

This is the boundary the security suite exists to check, with a control for
every denial: the same action without the sandbox has to succeed, or the test
is proving nothing.

### 6. Staging, into `output/`

Everything the program wrote is untrusted data. Publication collects what is
actually in staging, validates it against what the plan declared, and refuses
a target whose parent is a link or a file. It never replaces a file `seqc` did
not create unless `--force` is given. Kind checks are structural: a PNG
signature, valid UTF-8. Neither says the content is correct.

## By category

| Category | The case against | What answers it |
| --- | --- | --- |
| **Spoofing** | A response claiming to be a different step; a GGUF claiming to be the pinned one | Steps are matched to the source by name, not by what the response asserts. Weights are verified by SHA-256 against `seq.lock` and deleted on mismatch |
| **Tampering** | Generated code rewriting inputs, artifacts, or a neighbouring build | Landlock grants staging only; inputs are read-only; everything else is unreachable. Checked by `tests/security/sandbox_test.c` |
| | A second `seqc` in the same project racing the first | An advisory lock in `output/temp/` makes the second fail at once |
| | A path component swapped for a link mid-operation | `openat`, `mkdirat`, `fstatat`, `unlinkat`, `renameat` from a held descriptor. No path is rebuilt and re-resolved |
| **Repudiation** | No record of what produced a file | Every run writes a manifest: source hash, input hashes, locked model, settings, runtime and toolchain versions, step records, and the accepted build |
| **Information disclosure** | Generated code reading `~/.aws/credentials` and writing it to an output | It cannot open the file. Reads of `/etc/passwd`, `/proc/self/environ`, and host files are tested denials |
| | Diagnostics quoting a secret from an input | Run records are 0700; excerpts are bounded. There is no automatic expiry: `seqc clean` is the control, and the user has to run it |
| **Denial of service** | A fork bomb, a 40 GiB write, an infinite loop, a 20 GiB allocation | No process creation at all for generated programs; file-size, address-space, CPU, output, and staging limits; a wall-clock supervisor that kills the process group |
| | A model that never answers | Inference has its own timeout, and a build makes a bounded number of attempts |
| **Elevation of privilege** | A setuid helper, `ptrace` of the supervisor, a kernel attack surface | `no_new_privs`; seccomp denies `ptrace`, `bpf`, `io_uring`, `userfaultfd`, mounting, and namespaces; sockets are denied outright |

## Assumptions

1. The kernel is sound, has Landlock ABI 3 or newer, and enforces what it
   reports. `seqc doctor` refuses older kernels rather than running degraded.
2. `seqc` runs as an unprivileged user. As root, Landlock still applies but far
   more is reachable inside what the policy grants.
3. The distribution's `gcc`, `as`, `ld`, and glibc are the ones the
   distribution shipped. `seqc` sandboxes the compiler; it does not attest it.
4. The user's `.seq` source and settings express the user's intent.
5. x86_64. The seccomp filter accepts only the native system-call ABI, and a
   build for another architecture is not covered by anything here.

## Not defended, and why

- **Kernel vulnerabilities.** A Landlock or seccomp escape is outside what a
  user-space program can prevent.
- **Prompt injection.** An input can carry text that changes what the model
  writes. `seqc` labels and delimits excerpts, which helps a cooperative model
  and stops nothing else. The control is that whatever the model is talked into
  writing still runs in the sandbox, is still compiled with the hardened flags,
  and still has to pass the sanitizer run. Treat the prompt as a usability
  feature and the sandbox as the boundary.
- **Correctness of generated code.** Nothing here claims the program computes
  the right answer. The tests are generated by the same untrusted model, which
  is why they are run in the sandbox and why a passing suite is reported as
  evidence rather than proof.
- **Side channels.** Timing, cache, and speculative-execution leaks between the
  sandboxed child and the rest of the machine are not addressed.
- **A hostile user.** Someone who can edit the settings can grant the build
  more than the defaults do. `seqc` is not a multi-tenant service and has no
  administrator to answer to.
- **The model's own supply chain.** `seq.lock` proves the weights are the ones
  that were pinned. It says nothing about how they were trained, and a backdoor
  in the weights is indistinguishable from a model that writes bad C.
- **Distribution packages.** `scripts/vuln-scan.sh` reports what the offline
  data can match and says plainly what it cannot. Keeping `gcc`, glibc, and
  the kernel patched is the operator's job.

## Where each control is checked

| Control | Test |
| --- | --- |
| Run sandbox denials, with controls | `tests/security/sandbox_test.c`, 129 checks |
| Build sandbox denials | the same suite |
| The four memory-safety layers, one planted defect each | `tests/integration/memory_safety.sh` |
| Denials through the whole pipeline | `tests/integration/failures.sh` |
| Input rejection, publication rules, collisions | `tests/core/project_test.c`, `tests/core/execution_test.c` |
| Plan validation | `tests/core/backend_test.c` |
| Parser, JSON, settings, path, and UTF-8 robustness | `tests/fuzz/`, five targets, plus every suite under ASan and UBSan |
| Component inventory and known vulnerabilities | `scripts/vuln-scan.sh` against `standards/vuln-db/` |

One limitation belongs here rather than in a footnote: the security suite has
been run on the development environment and nowhere else. The kernel the
sandbox depends on varies, and a control that has not been exercised on an
environment is not proven there. [security.md](security.md#environments)
records which environments have been run and which have not.
