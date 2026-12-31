# Decisions and open items

Leaves choices open until stated gates. This page records what was chosen when v0.1 was implemented, what was measured, and what is still unverified. It is the place to look before trusting a claim about a real model.

## Model feasibility (Phase 0): run, and failed

The plan puts a model feasibility spike before any compiler work. It was not
run during implementation, because the machine had no llama.cpp and no
weights. **It has now been run, and the reference model does not meet the
plan's thresholds.**

Measured 2026-12-31 on Ubuntu 24.04.4, kernel 6.8.0-155-generic, CPU-only
inference, 21.8 GiB RAM free. llama.cpp built from commit `7b4e98e2`
(`llama-server` 1.3.0-dev), weights
`qwen2.5-coder-1.5b-instruct-q4_k_m.gguf` pulled by `seqc model pull` and
verified against the pinned SHA-256. Each example was scaffolded fresh and
built ten times with `--rebuild`, scored against the hand-worked oracle in
`examples/README.md` rather than by eye. About 87 s per `hello` build and
about 7 min per `top3Company` build.

| Measure | Threshold | `hello` | `top3Company` |
| --- | --- | --- | --- |
| Valid plan | 9 of 10 | **10/10** | **10/10** |
| C compiles | 8 of 10 | **10/10** | **0/10** |
| Tests compile | - | **10/10** | 0/10 |
| Correct behaviour | 7 of 10, 6 for the chart | **0/10** | **0/10** |
| Published, exit 0 | - | 0/10 | 0/10 |

Three findings, each reproducible on every run rather than observed once.

**1. `hello` prints the verb.** All ten runs emitted `print Hello from Seq`
instead of `Hello from Seq`. The step is `ask("print Hello from Seq")`, and
the model copies the whole request into the string literal. Nothing in the
pipeline is wrong here: the plan was valid, the C compiled, the policy scan
passed, the sanitizer run passed, the model-written test passed. The program
does the wrong thing, which only the oracle can see. This is the clearest
demonstration of why generated tests are reported and not enforced: the same
model that misread the request wrote the test that approved it.

**2. The plan declares `stdout` as a file, and the build dies at the last
step.** All ten `hello` runs produced `"outputs": [{"path": "stdout", "kind":
"text", "final": true}]`, then failed with exit 6, "declared output was not
produced: stdout". Two things about this are worth separating. The prompt is
not at fault: it already says "A workflow that only prints text has an empty
outputs list", and the model ignored that ten times out of ten. The
architecture is partly at fault: `stdout` is a legal relative path, so plan
validation accepts it, and the mistake surfaces only at publication, after
inference, compilation, the sanitizer run, the generated tests, and the
isolated run have all been paid for. Rejecting `stdout` and `stderr` as output
paths in `seq_plan_from_json` would turn the most expensive possible failure
into a plan rejection that the repair loop could fix on the second attempt.
Logged as open item 10.

**3. `top3Company` never compiles.** Zero of ten, and the same three policy
rejections on all thirty attempts: unbalanced braces, `seq_step_2` not
defined, `seq_step_3` not defined. It is not truncation. The JSON response is
complete and small, about 2 KB, and ends cleanly; the model writes part of
step 1, leaves `// find the top 3 companies with the highest sales total` as a
comment, and stops. It also renamed the data file to `company_sales.txt`
against a prompt that specifies `company.txt`. A three-step workflow is past
what this 1.5B model can hold together in one response.

What the spike says about the compiler, as distinct from the model: the
compiler behaved as designed throughout. Plan validation accepted 20 of 20
well-formed plans and no malformed ones. The policy scan caught every
incomplete program before a compiler ran, with a usable message. The repair
loop ran its full budget and stopped. The sandbox ran every generated binary.
No crash, no hang, no leak, and no sandbox failure in 20 builds and 60
generation attempts. The bottleneck measured here is the model, not the
pipeline.

What this does not settle: whether a larger model clears the thresholds, and
whether the one-function-per-step program shape is the right unit of
generation. Finding 3 suggests the per-response scope is the lever to try
first, since the model manages one step and fails at three. Both are open
items 1 and 11.

The pinned artifact is now confirmed rather than assumed: the SHA-256 recorded
from the Hugging Face API on 2026-09-30 matches the file that downloads today,
and `seq.lock` records revision `f86cb2c1fa58255f8052cc32aeede1b7482d4361`.

The llama.cpp adapter has now met a real `llama-server` rather than only
`tests/integration/mock_llama_server.py`. It started the server, waited on
`/health`, confirmed the loaded file through `/props`, counted tokens through
`/tokenize`, and drove 60 schema-constrained completions without a protocol
error. Note for anyone trying to substitute a different runtime: ollama will
not work, because it answers none of `/health`, `/props`, or `/tokenize`.

To repeat the spike: build llama.cpp, run `seqc model pull` in a scaffolded
project, then build the `examples/` projects at least ten times each with
`--rebuild` and score them against `examples/README.md`.

## Decided

### Before Phase 0

| Item | Decision |
| --- | --- |
| Project naming | Kept: language Seq, command `seqc`, extension `.seq`, runtime prefix `seq_`. The overlap with the archived `seq-lang/seq` project still needs a deliberate decision before anything is published. |

### Phase 1 gate

| Item | Decision |
| --- | --- |
| Inference runtime | llama.cpp `llama-server`, started by `seqc` per build on a loopback port and reached over plain HTTP. An already running loopback server can be selected with `model.endpoint`. No in-process linking. The llama.cpp version is not pinned yet: there was none to test against. |
| Model acquisition | `curl`, started by `seqc model pull` with an argument array. One pinned file, verified by SHA-256. |
| Reference toolchain | Ubuntu 24.04 LTS: GCC 13.3, CMake 3.28, Ninja 1.11. `seqc` itself needs C++20. |
| Isolation | Landlock plus a seccomp filter, `no_new_privs`, and resource limits, applied between fork and exec. Minimum Landlock ABI 3 (kernel 6.2). See [security.md](security.md). |
| Supported environments | Proven on WSL2 (kernel 6.18), both on the Linux filesystem and on a Windows drive (9p), which needed the supervisor to hold the rule descriptors open; see [security.md](security.md). Ubuntu 24.04 on a stock kernel and the CI runner are not yet proven; the gate is open until they are. |
| Linkage | Static. `seqc doctor` checks that a static program links. |
| Language limits | As proposed: name 64 characters, request 4096 bytes, 64 steps, 16 requests per step. Added: source file 1 MiB. |
| Resource limits | See the table in [security.md](security.md). All are settings. |
| Exit statuses | 0 to 8 and 130, listed in [language.md](language.md). |
| Diagnostic codes | E01xx lexical, E02xx syntax, E03xx validation, listed in [language.md](language.md). |
| Dependencies of `seqc` | None beyond the C++ standard library. JSON, the TOML subset, SHA-256, and the loopback HTTP client are in-house. |
| Unit-test framework for `seqc` | An in-house harness (`tests/unit/test_harness.hpp`), so the suite builds wherever `seqc` builds. |
| PNG encoder and font | In-house, MIT like the rest: a fixed-Huffman deflate encoder with run-length matches, and a 5 by 7 bitmap font drawn for this project. |
| Runtime header | `runtime/include/seq_runtime.h`, version 1. See [runtime.md](runtime.md). |
| Google Test | The distribution package (`libgtest-dev`, 1.14.0 on Ubuntu 24.04), or any prefix named by `toolchain.gtest_root`. The version is recorded through the compiler version and prefix in the build manifest, not pinned by `seqc`. Verified with 1.14.0: generated tests link statically, run inside the sandbox, and their results are read correctly (`integration.system_gtest`). The static link prints a harmless `getaddrinfo` warning from Google Test's unused streaming listener. **Superseded by the C port gate below: Google Test is retired in M10.** |
| `output/temp/Makefile` | Stays an unchanged copy of the template. The runtime paths are passed on the `make` command line; [runtime.md](runtime.md) shows how. |

### Phase 3 and 4 gates

| Item | Decision |
| --- | --- |
| Structured generation | JSON schema per request, enforced by the inference server. Plan as one object; source as one string member. |
| Hygiene findings | Sent back for repair within the same attempt budget as compile errors. |
| Unsupported dependency in a plan | Fails the build without repair. |
| Failing generated test cases | Reported and recorded; they do not block execution. A test file that does not compile fails the build. Unconfirmed until Phase 0 data exists. |
| Link order | `-lgtest_main -lgtest`, the reverse of the plan's representative command, because static archives resolve left to right. |

### Phase 5 gate

| Item | Decision |
| --- | --- |
| Diagnostic retention | Run records are kept until `seqc clean`. No automatic expiry. |
| Published-file record | `output/temp/published.json` accumulates every file `seqc` published with its hash. `seqc clean --all` keeps it, so reruns keep working after a clean. |

### Phase 6 gate

| Item | Decision |
| --- | --- |
| Example data | `examples/top3Company` states the exact `company.txt` format and the five transactions in its prompts, so an independent oracle has fixed data to check. |
| "Revenue" | The example asks for a per-company *sales total*, the sum of quantity times price over its transactions. That is transaction value, not accounting revenue. |
| Pass rate and fallback | Open: needs a real model. |

### C port gate

Decided 2026-12-30, before any code was ported. The compiler moves from C++20 to
C23; `runtime/` was already C. See [memory-model.md](memory-model.md) for the
model these choices commit to and [standards.md](standards.md) for the documents
they answer to.

| Item | Decision |
| --- | --- |
| Why port at all | Two reasons. A C toolchain written in C++ carries two dialects and two style guides, and the "no dependencies beyond the C++ standard library" constraint recorded at the Phase 1 gate was something the code kept working around rather than satisfying. Separately, nothing in v0.1 makes *generated* C memory safe: it is accepted after a name scan and a `gcc -Wall` compile. |
| Language | C23, required rather than preferred: `-std=c23` on Clang 18, `-std=c2x` on GCC 13.3, and a hard stop if neither is accepted. Revised during M1 after measuring the compilers: the planned C17 fallback was dropped because a C17 build loses `nullptr`, `bool`, one-argument `static_assert`, `typeof`, and all three standard attributes at once, and GCC additionally rejects a statement attribute after a case label. Emulating that is a second dialect to test, not a fallback. GCC 13 stays the floor, which is what the README already required. |
| Features not used | `constexpr` objects, `#embed`, `auto` inference, `<stdckdint.h>`. Two of these were attributed to the wrong compiler when this gate was first written: `constexpr` objects work on GCC 13.3 but **not** Clang 18, and `ckd_add` exists on Clang but **not** GCC 13.3. Checked arithmetic therefore wraps `__builtin_*_overflow`, which every supported compiler has. The measured matrix is at the top of `src/core/compat.h` and is regression-tested by `tests/core/compat_test.c`. |
| Runtime and generated code | Stay C17. `docs/runtime.md` is a published contract; raising its dialect needs a `SEQ_RUNTIME_VERSION` bump and a prompt change, which is not part of this port. |
| Memory model | Arenas plus fat-pointer slices, not owner-annotated `malloc`. `malloc`, `calloc`, `realloc`, and `free` are forbidden outside `src/core/`. Rejected alternative: a literal port keeping one `malloc`/`free` pair per former `std::string` or `std::vector`, which would have replaced destructor-backed safety with 800-odd unchecked cleanup paths. |
| Error handling | `seq_status` returned from every fallible function, marked `SEQ_NODISCARD`, propagated with `SEQ_TRY`. `assert` is for invariants only. No `setjmp`/`longjmp`, no sentinel returns, no `errno` across a module boundary. |
| Concurrency | `seqc` stays single-threaded. The arena model depends on it; revisit this section first if that changes. |
| Porting order | One module at a time, each ending green on the `dev` and `asan` presets. The `.cpp`/`.hpp` a module replaces are deleted in the same commit - no `legacy/` tree, and never both versions in the build at once. |
| Sandbox port | `tests/security/` must pass unchanged before `src/support/process_linux.cpp` is deleted, and `tests/security/sandbox_test.cpp` is ported in the same module, so the denials are re-proven rather than assumed. Done in M5: the suite is now `tests/security/sandbox_test.c`, 129 checks, every assertion from the C++ file carried over. (M5 recorded 130; the suite reports 129 and has no environment-dependent branch, so the earlier figure was a miscount, not a lost check.) `process_linux.cpp` stays, frozen, until its last caller is ported in M9, under the coexistence decision below. |
| Sandbox policies during the port | The run policy lives in `src/execution/` and the build policy in `src/toolchain/`, both still C++ at the end of M5, so `tests/security/sandbox_test.c` builds both from the same rules rather than calling them, with a comment naming the function each mirrors. Rejected alternative: moving both into `src/support/process.c` to make the test callable now. The policy is a property of what the caller is doing - running generated code, or compiling it - not of the process runner, and putting it here would have given `process.c` a reason to know about the project layout. M9 removes the duplication. |
| Generated-code safety | Four layers: the prompt, a memory-safety policy check extending the existing hygiene scan, a hardened compile with warnings as repair triggers, and a sanitizer acceptance run. Only the last can catch a use-after-free; the first three are syntactic and evadable. |
| Sanitizer acceptance run | Before the optimized binary is accepted, the same source is built with `-fsanitize=address,undefined -fno-sanitize-recover=all` and run in the sandbox against the project's inputs. A report fails the build and returns as a repair request. Setting `build.sanitize_acceptance`, default on. Cost: one extra compile and one extra sandboxed run per build. |
| Relaxation this needs | Three, all measured during M10 rather than predicted, and all confined to the acceptance run. **Process creation**, because ASan forks to stop the world. **`/proc`, read only**, because the sanitizer runtime reads `/proc/self/maps` to place its shadow and `/proc/<pid>/task` to stop the world; without it the run fails at startup with "LeakSanitizer has encountered a fatal error" rather than reporting on the program. **No address-space limit**, because ASan reserves roughly 20 TiB of shadow at startup and `RLIMIT_AS` makes it fail outright. The wall-clock limit still bounds the run, the network stays denied, and the published binary gets none of the three. `tests/security/` still proves a generated program cannot read `/proc/self/environ`. Recorded in [security.md](security.md). |
| What each layer of the gate actually catches | Measured in M10 by planting one defect per layer and checking that the others miss it, which is `tests/integration/memory_safety.sh`. **The policy scan** catches a forbidden name, and provably nothing else: it is a scan over identifiers. **The hardened compile** catches what has no name to match on - a variable length array under `-Werror=vla`, a call to an undeclared function, a pointer-integer confusion, a constant index the compiler can see past the end. **The sanitizer run** catches what compiles cleanly: a computed write past the end of an array the program legitimately names, and signed overflow. The warnings are promoted individually rather than with `-Werror`, because turning the whole set into errors spends the repair budget on unused variables and never reaches the real defects. |
| What the gate still does not catch | Worth stating because the four-layer list invites the opposite conclusion. The sanitizer run exercises one path through the program, the one the project's own inputs produce; a memory error on a path those inputs do not reach is not found. ASan does not see every error class either - uninitialized reads need MemorySanitizer, which needs an instrumented libc. And a program that is memory safe can still be wrong. The gate raises the floor; it does not certify the program. |
| No C++ anywhere | Decided, and stronger than "none in the shipping path": when the port is finished no `.cpp`, `.hpp`, `.cc`, or `.hh` file remains anywhere in the repository, CMake declares `LANGUAGES C` only, and nothing invokes `g++`. This governs tests, harnesses, and fixtures as well as the compiler. Where the shortest route to a feature is C++, the longer route is taken. |
| Google Test for generated tests | **Decided: retired**, as a consequence of the rule above. Generated tests move to the project's own C harness in M10. This removes `g++`, `libgtest-dev`, `tests/fixtures/minigtest/`, the `integration.system_gtest` test, and the `-lgtest_main -lgtest -lpthread` link line, and it brings generated tests under the same memory-safety policy as generated code, which they escape today. It changes [runtime.md](runtime.md)'s generated-test contract and the test prompt, so it carries a `SEQ_RUNTIME_VERSION` bump. Cost accepted: Google Test's assertion macros, fixtures, and parameterized tests are replaced by a smaller in-house API, so the model has less to draw on when writing tests. |
| One memory model for both sides | `seqc`'s own C and the C a model writes for a workflow obey the same rules ([memory-model.md](memory-model.md)). Only the enforcement differs: review plus the sanitizer presets for `seqc`, and the policy check plus the sanitizer acceptance run for generated code, since nobody reviews generated code. The model is not relaxed for generated code on the grounds that it is disposable. |
| Style authority | `docs/Google_C_Style_Guide_20260930.md`, which is written for this project, has no upstream, and is therefore never overwritten from a reference copy. The Google C++ Style Guide supplies the principles behind it; the Rust guide and Blood supply the ownership vocabulary. See [standards.md](standards.md). |
| How a ported module coexists with unported callers | Decided during M3. "Delete as you port" cannot hold for the support layer: 18 C++ files use `Config` and 17 use `Json`, so deleting `src/support/*.cpp` breaks the build for every module not yet ported. Two alternatives were tried and rejected. A C++ facade forwarding to the C fails outright, because `core/compat.h` `#error`s under C++ by design and the C headers use C99 constructs C++ cannot parse (`[static 65]` array parameters, implicit `void *` conversions); making them C++-parseable would mean putting C++ concessions into the C. A primitive-only shim layer works but adds about ten files of hand-written cross-language boundary code that is pure throwaway and is itself a bug surface. **So the C implementation lands beside the frozen C++ one, and callers switch over module by module; each C++ file is deleted when its last caller is ported.** This knowingly suspends the "never leave both versions in the build" rule for `src/support/` only, for the span M3 to M9. It is safe because the C++ side is frozen: it receives no changes, so the two cannot drift. Every such file carries a header comment naming its C replacement. |
| Coexistence closed | M9 deleted the last of it. `git ls-files` matches no `.cpp` or `.hpp`; nine `.cc` files remain under `tests/fixtures/`, all Google Test, which M10 removes. Three defects that the frozen C++ had been hiding surfaced the moment the C path was wired in, which is the cost of the arrangement and is worth recording: the M3 config port had dropped the documented `SEQC_HOME` alias and the whole numeric-settings validation pass, so `--set limits.cpu_seconds=forever` was accepted and then read as 0, meaning *no limit*; the M3 JSON port serialized a double 0.0 as `0`, which read back as an integer and changed the build manifest; and the M4 validator port collapsed "file not found" into "cannot read". None of the three was reachable while the C++ ran the pipeline, and none would have been found by a unit test of the module in isolation. |
| How far the coexistence arrangement reached | Widened during M6, for the same reason it was created during M3 and on the same terms. The arrangement was written for `src/support/` because `Config` and `Json` had 18 and 17 unported callers. `src/project/`, `src/cache/`, and `src/toolchain/` turn out to be in the same position: their callers are `src/cli/` and `src/execution/`, which port in M9, so deleting the C++ in M6 would mean porting M6 through M9 as one commit and losing the module boundaries the plan is built on. The terms were unchanged: the C++ was frozen, received no changes and no bug fixes, and every frozen file carried a `// FROZEN.` banner naming its C replacement, which the M3 decision asked for and which was missing until M6. What it cost is honest to state: between M6 and M9 the shipping `seqc` ran the C++ path, so the C modules were proven by their own tests rather than by the integration suite, and three real defects waited until M9 to be found. See the row above. |
| What the vulnerability scan can actually match | Measured in M11 against the snapshots that were there, not assumed. The offline data has no distribution ecosystem, so an Ubuntu package cannot be matched as such; what it does have is npm records by package, `CURL-*` records with semantic-version ranges, and glibc and llama.cpp records that enumerate release tags. So the strategy is recorded per component in `docs/sbom.cdx.json` (`seqc:scan:strategy`), and the four components nothing can match - `gcc`, `binutils`, `cmake`, and the kernel - carry a `seqc:scan:reason` and are printed as uncovered on every run. The alternative, matching KEV by product name, was rejected after trying it: KEV lists kernel CVEs with no version, so every scan would fail on "Linux Kernel" forever and the gate would be ignored within a week. |
| How a false positive is accepted | Not by lowering the threshold, which would lower it for everything after. `docs/vuln-waivers.txt` holds one line per accepted CVE with checkable evidence and a mandatory expiry; an expired waiver gates again and says so, an unused one is reported as stale, and `--no-waivers` prints the unsuppressed result. The three waivers that exist are the same case: OSV records the upstream version a fix landed in, Ubuntu backports the fix and keeps the upstream version string, so `glibc 2.39` and `curl 8.5.0` match advisories that the installed packages already carry the fix for. Each was checked against the changelog of the installed package rather than argued from plausibility. |
| The one finding the gate caught, and what was done with it | `vite` 8.3.1 in `website/package-lock.json` was affected by CVE-2026-140097, which CISA lists as exploited, and by six further vite advisories below the threshold. It was not waived: it was a real finding in a real dependency tree. It is now 8.4.6, which clears all seven, and the scan exits 0. Two things about the fix were deliberate. It was made with `npm update vite --package-lock-only`, not `npm install vite@...`: the latter adds `vite` to the website's `dependencies`, declaring a dependency the site does not have, since `vite` belongs to `astro`. And the inventory was regenerated afterwards, because the update pulled the rolldown and postcss toolchain with it and added two packages; the scan's own drift check is what would have caught that being forgotten, and it was the thing that confirmed it had not been. |
| Where the SBOM is kept honest | The scan exits 2, not 0, if `docs/sbom.cdx.json` no longer lists what `website/package-lock.json` does, or if its version disagrees with `CMakeLists.txt`. Drift is how an inventory stops being an inventory: the scan keeps passing because it is checking a shorter list than the one that ships. `--inventory-only` runs just those checks and needs no vulnerability data, so CI can run it on every push while the scan itself runs before a release. |
| Untrusted text reaching the terminal | Found in M11 while writing the ASVS table, which is the argument for writing one. `detail` and `stage` in `src/cli/build.c` printed compiler diagnostics verbatim, and a diagnostic quotes the model-written source line, so a raw escape sequence in a model response came back out through gcc and onto the terminal. Printed as-is it can clear the screen or rewrite the lines above, which is a cheap way to make a rejected build read as an accepted one. Fixed with `seq_str_write_display` in `src/core/str.c`, applied at those two funnels rather than at the hundred-odd call sites, with unit cases in `tests/core/core_test.c` and an end-to-end case in `tests/integration/repair.sh` that was confirmed to fail without the fix. Paths needed nothing: `seq_path_check_relative` already rejects a control character. |
| What the fuzz targets are for | Properties, not crashes. libFuzzer supplies interesting inputs and says nothing about what should be true of them, so each target states the invariants and the same entry point is driven over a fixed corpus in every preset. That matters more than it sounds: Clang's sanitizer runtime is not installed on the reference machine, so without the corpus driver the properties would be checked only in CI. M12 added two targets, over the front end and the settings reader, bringing it to five; the front end is fuzzed although `.seq` source is trusted, because a parser reading past the end of a buffer is a defect whatever wrote the file. |
| Two defects the new targets found, in their first run | Both were round-trip failures between a reader and the writer that feeds it, which is the class a corpus of hand-written cases does not reach. **`1e400`** parsed as a JSON number, overflowed to infinity, and serialized as `inf`, which the same parser rejects: a manifest holding one could not be re-read. Now rejected at parse time, because JSON has no spelling for an infinity. **A quoted settings value holding an unpaired surrogate** parsed fine and could reach a diagnostic and the build manifest, which is JSON and has to be UTF-8. `seq_config_parse_toml` now validates the whole file as UTF-8 up front, which is what the `.seq` front end has always done and what the other hand-written file a user edits was missing. Both have named cases in `tests/core/support_test.c` as well. |
| A property that was wrong, and was corrected rather than the code | `fuzz_config` first asserted that every key has exactly one dot. Two inputs disproved it: a `key = 1` line before any section header yields the bare `key`, and `[a.b]` yields `a.b.k`. Neither names a real setting, so both are rejected one layer up with "unknown setting in configuration file", and tightening the reader would have changed behaviour the port exists to preserve. The property now states what is actually invariant about a key. Recording it because the tempting move was to change the parser to match the assertion. |
| Prompt version 2 | The test prompt's system line still asked the model for "Google Test cases" while the contract below it described `seq_test.h`, which is the kind of inconsistency a model resolves in the wrong direction. Fixing the text means bumping `SEQ_PROMPT_VERSION`, because it is a cache key input and a build accepted under the old prompt must not be reused under the new one. The integration tests now read both versions from `seqc --version` instead of hard-coding them. |
| The fuzz preset failing early | `cmake --preset fuzz` used to configure successfully and then fail at the end of a full build with "cannot find libclang_rt.asan-x86_64.a", which is a package Clang does not bring with it. The preset now probes for the runtime at configure time and fails with the package name. The reference machine cannot install it, so the libFuzzer half of the fuzzing is proven in CI and nowhere else, which is stated rather than implied. |
| The sandbox on a stock kernel | Proven, and it turned out the environments table was describing the wrong machine. `docs/security.md` listed "Ubuntu 24.04 LTS on bare metal or a VM, stock kernel 6.8 (Landlock ABI 4)" as not yet run, while the whole C port had in fact been written and tested on exactly that: Ubuntu 24.04.4, kernel 6.8.0-155-generic, Landlock ABI 4, no virtualization detected. The suite was then run deliberately rather than incidentally: 129 checks pass on the `dev`, `release`, `asan`, and `ubsan` presets, along with `integration.failures` and `integration.memory_safety`. The table now records stock ABI 4 as the environment the C implementation is proven on, and demotes the WSL ABI 7 rows to "passed for 0.1.0, not re-run for the C implementation", because they were. Neither environment has been run against the other's code, and saying so is worth more than a table with two ticks in it. |
| Why the lower ABI was the one worth proving | Not redundancy. The ruleset is assembled from the ABI the kernel reports, so ABI 4 and ABI 7 take different paths through `seq_apply_landlock`: a two-word attribute struct instead of three, no `FS_IOCTL_DEV` right, and no `scoped` field at all, which means Landlock does not restrict abstract Unix sockets or signals to other processes on this kernel. The suite checks both of those denials and both hold, so the seccomp filter carries them alone. `security.md` had asserted that the Landlock extras are "a second layer where present, not a requirement"; this is the first run that measures it. |
| Agent instructions | `AGENTS.md` at the repository root, listed in `.gitignore` at the maintainer's request. `docs/gitignore.template` is deliberately untouched: `seqc new` copies it byte for byte into user projects. |

Every existing diagnostic code, exit status, cache key input, and sandbox denial
is expected to survive the port unchanged, with the existing suites as the
oracle. Items 7 and 8 under [Open](#open) are what this gate leaves unsettled.

## Differences from the plan

- `seqc --settings` and `--set section.key=value` were added so that the settings chain has a flag level.
- `output/temp/build.json` and `output/temp/published.json` are compiler state kept beside the artifacts, in addition to the per-run manifests the plan lists.
- A source file size limit of 1 MiB was added.
- The build sandbox grants `/etc/ld.so.cache` and `/etc/alternatives` rather than nothing from `/etc`, because the dynamically linked compiler needs them.
- The CI workflow exists but has not run. It was updated in M12 for the C-only tree: no `libgtest-dev`, cppcheck over all of `src` and the C under `tests`, a libFuzzer job, and a job that checks the component inventory still describes the tree.

## Open

1. Phase 0 is run and the reference model failed it: 0 of 10 correct on both examples, and `top3Company` never compiles. Choose between a larger model, a smaller per-response scope, and revised thresholds. The data is in the Phase 0 section above.
2. Prove the sandbox on the CI runner. Ubuntu 24.04 with its stock kernel is done: ABI 4, 129 checks, on four presets. The WSL ABI 7 environment has not been re-run against the C implementation.
3. Pin a llama.cpp version. It has now been tested against a real `llama-server`, built from commit `7b4e98e2`, and constrained decoding and token counting both worked; what is still missing is a pin, so that a future llama.cpp cannot change behaviour silently.
4. Decide the project naming question before publishing.
5. Publish a release tarball (`cpack` writes it with a SHA-256 checksum).
6. After v0.1: the reserved `model("<url>", "<server>")` form and the Rust backend.
7. Whether the C port changes any observable behaviour. It should not; the existing suites are the oracle.
8. Replacing Google Test with the in-house C harness costs the model its assertion macros, fixtures, and parameterized tests. Phase 0 gives a partial answer: the model wrote tests that compiled and ran 10 of 10 times for `hello`, so the smaller API is not an obstacle to producing *a* test. Whether those tests are any good is a different question, and finding 1 above says one of them approved a wrong program.
9. The ASVS table in `docs/asvs.md` is a self-assessment. Verification at level 2 normally means someone outside the project checked the claims; nobody has.
10. A plan may declare `stdout` as an output path. It is a legal relative path, so plan validation accepts it, and the build fails at publication with exit 6 after everything has been paid for. Reject `stdout` and `stderr` in `seq_plan_from_json` so the repair loop can fix it. Phase 0 hit this on 10 of 10 `hello` runs.
11. Whether one inference per step, rather than one for the whole program, lifts the `top3Company` compile rate. The model manages one step and fails at three, so the per-response scope is the first lever to try.
