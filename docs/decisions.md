# Decisions and open items

Leaves choices open until stated gates. This page records what was chosen when v0.1 was implemented, what was measured, and what is still unverified. It is the place to look before trusting a claim about a real model.

## Not done: model feasibility (Phase 0)

The plan puts a model feasibility spike before any compiler work. **It has not been run.** The machine this was built on had no llama.cpp and no model weights, and neither was downloaded.

Consequences:

- No measurement exists of how often the reference model produces a valid plan, compiling C, correct behavior, or compiling tests. The plan's pass-rate thresholds (9, 8, and 7 of 10; 6 of 10 for the chart example) are untested.
- The choice of the Instruct variant, the one-function-per-step program shape, and the result policy for generated tests are the plan's proposals, carried over unconfirmed.
- The llama.cpp adapter has only been run against `tests/integration/mock_llama_server.py`. The request shape follows llama.cpp's documented OpenAI-compatible endpoint (`/v1/chat/completions` with `response_format` of type `json_schema`, `/tokenize`, `/health`, `/props`), but it has not met a real `llama-server`.
- The pinned revision and SHA-256 of the reference GGUF file were read from the Hugging Face API on 2026-09-30 and not confirmed by a download. `seqc model pull` verifies the hash, so a wrong pin fails closed.

To run the spike: install llama.cpp, run `seqc model pull` in a scaffolded project, then build the `examples/` projects at least ten times each with `--rebuild` and record the outcomes.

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
| Sandbox port | `tests/security/` must pass unchanged before `src/support/process_linux.cpp` is deleted, and `tests/security/sandbox_test.cpp` is ported in the same module, so the denials are re-proven rather than assumed. |
| Generated-code safety | Four layers: the prompt, a memory-safety policy check extending the existing hygiene scan, a hardened compile with warnings as repair triggers, and a sanitizer acceptance run. Only the last can catch a use-after-free; the first three are syntactic and evadable. |
| Sanitizer acceptance run | Before the optimized binary is accepted, the same source is built with `-fsanitize=address,undefined -fno-sanitize-recover=all` and run in the sandbox against the project's inputs. A report fails the build and returns as a repair request. Setting `build.sanitize_acceptance`, default on. Cost: one extra compile and one extra sandboxed run per build. |
| Relaxation this needs | ASan calls `fork`, so that one run uses the build-style process policy - subprocesses permitted - instead of the run policy. Network stays denied, and the ordinary run of the optimized binary is unaffected. Recorded in [security.md](security.md). |
| No C++ anywhere | Decided, and stronger than "none in the shipping path": when the port is finished no `.cpp`, `.hpp`, `.cc`, or `.hh` file remains anywhere in the repository, CMake declares `LANGUAGES C` only, and nothing invokes `g++`. This governs tests, harnesses, and fixtures as well as the compiler. Where the shortest route to a feature is C++, the longer route is taken. |
| Google Test for generated tests | **Decided: retired**, as a consequence of the rule above. Generated tests move to the project's own C harness in M10. This removes `g++`, `libgtest-dev`, `tests/fixtures/minigtest/`, the `integration.system_gtest` test, and the `-lgtest_main -lgtest -lpthread` link line, and it brings generated tests under the same memory-safety policy as generated code, which they escape today. It changes [runtime.md](runtime.md)'s generated-test contract and the test prompt, so it carries a `SEQ_RUNTIME_VERSION` bump. Cost accepted: Google Test's assertion macros, fixtures, and parameterized tests are replaced by a smaller in-house API, so the model has less to draw on when writing tests. |
| One memory model for both sides | `seqc`'s own C and the C a model writes for a workflow obey the same rules ([memory-model.md](memory-model.md)). Only the enforcement differs: review plus the sanitizer presets for `seqc`, and the policy check plus the sanitizer acceptance run for generated code, since nobody reviews generated code. The model is not relaxed for generated code on the grounds that it is disposable. |
| Style authority | `docs/Google_C_Style_Guide_20260930.md`, which is written for this project, has no upstream, and is therefore never overwritten from a reference copy. The Google C++ Style Guide supplies the principles behind it; the Rust guide and Blood supply the ownership vocabulary. See [standards.md](standards.md). |
| How a ported module coexists with unported callers | Decided during M3. "Delete as you port" cannot hold for the support layer: 18 C++ files use `Config` and 17 use `Json`, so deleting `src/support/*.cpp` breaks the build for every module not yet ported. Two alternatives were tried and rejected. A C++ facade forwarding to the C fails outright, because `core/compat.h` `#error`s under C++ by design and the C headers use C99 constructs C++ cannot parse (`[static 65]` array parameters, implicit `void *` conversions); making them C++-parseable would mean putting C++ concessions into the C. A primitive-only shim layer works but adds about ten files of hand-written cross-language boundary code that is pure throwaway and is itself a bug surface. **So the C implementation lands beside the frozen C++ one, and callers switch over module by module; each C++ file is deleted when its last caller is ported.** This knowingly suspends the "never leave both versions in the build" rule for `src/support/` only, for the span M3 to M9. It is safe because the C++ side is frozen: it receives no changes, so the two cannot drift. Every such file carries a header comment naming its C replacement. |
| Agent instructions | `AGENTS.md` at the repository root, listed in `.gitignore` at the maintainer's request. `docs/gitignore.template` is deliberately untouched: `seqc new` copies it byte for byte into user projects. |

Every existing diagnostic code, exit status, cache key input, and sandbox denial
is expected to survive the port unchanged, with the existing suites as the
oracle. Items 7 and 8 under [Open](#open) are what this gate leaves unsettled.

## Differences from the plan

- `seqc --settings` and `--set section.key=value` were added so that the settings chain has a flag level.
- `output/temp/build.json` and `output/temp/published.json` are compiler state kept beside the artifacts, in addition to the per-run manifests the plan lists.
- A source file size limit of 1 MiB was added.
- The build sandbox grants `/etc/ld.so.cache` and `/etc/alternatives` rather than nothing from `/etc`, because the dynamically linked compiler needs them.
- The CI workflow exists but has not run.

## Open

1. Run Phase 0 and record the report. Revise the model, the program shape, or the thresholds from its data.
2. Prove the sandbox on Ubuntu 24.04 with its stock kernel and on the CI runner.
3. Pin and test a llama.cpp version; confirm constrained decoding and token counting against it.
4. Decide the project naming question before publishing.
5. Publish a release tarball (`cpack` writes it with a SHA-256 checksum).
6. After v0.1: the reserved `model("<url>", "<server>")` form and the Rust backend.
7. Whether the C port changes any observable behaviour. It should not; the existing suites are the oracle.
8. Replacing Google Test with the in-house C harness costs the model its assertion macros, fixtures, and parameterized tests. Whether that measurably worsens generated tests is unknown until Phase 0 runs with a real model.
