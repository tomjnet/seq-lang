# Changelog

Versions follow [semantic versioning](https://semver.org/).

## 0.2.0 - unreleased

The compiler is now C23. Nothing a user types or reads changed on purpose: the
diagnostic codes, exit statuses, cache key inputs, and sandbox denials of 0.1.0
are the same, and the existing suites were the oracle for that. What changed is
what the compiler is made of, and what it now promises about the code it
generates.

### Changed

- `seqc` is written in C23, ported from C++20 module by module. It links
  nothing beyond the C standard library, allocates from arenas rather than the
  C allocator outside `src/core/arena.c`, returns errors through a checked
  status type, and does its filesystem work through directory descriptors
  rather than rebuilt path strings. See [docs/memory-model.md](docs/memory-model.md).
- Building `seqc` needs GCC 13 or newer, or Clang 18 or newer, in C23 mode.
  There is no C17 fallback and no C++ compiler is used or required.
- Runtime version 2. Generated tests are C against `runtime/include/seq_test.h`
  instead of C++ against Google Test, so `g++`, `libgtest-dev`, and the
  `toolchain.cxx` and `toolchain.gtest_root` settings are gone. A generated
  test is now held to the same memory-safety policy as a generated program,
  which it previously escaped entirely.
- Prompt version 2: the test prompt asks for `seq_test.h` cases. The prompt
  version is a cache key input, so builds accepted under version 1 are not
  reused.

### Added

- A memory-safety gate on generated code, in four layers: the prompt, a policy
  scan over forbidden names, a hardened compile with the memory-safety warnings
  promoted to errors individually, and a sanitizer acceptance run under ASan
  and UBSan whose report goes back to the model as a repair request. Setting
  `build.sanitize_acceptance`, default on. Each layer is proven necessary by a
  planted defect the others miss (`tests/integration/memory_safety.sh`).
- `seq_buf` and `SEQ_AT` in the runtime: bounded string building over
  caller-owned storage, and checked indexing. The prompt offers these instead
  of `strcpy`, `sprintf`, and raw subscripts.
- [SECURITY.md](SECURITY.md), [docs/threat-model.md](docs/threat-model.md), and
  [docs/asvs.md](docs/asvs.md), a requirement-by-requirement conformance table
  over the seven applicable OWASP ASVS 5.0 chapters at level 2.
- [docs/sbom.cdx.json](docs/sbom.cdx.json), a CycloneDX 1.6 inventory, and
  `scripts/vuln-scan.sh`, which scans it offline against local CISA KEV, EPSS,
  and OSV snapshots and fails on a KEV-listed CVE or EPSS at or above 0.10.
  Accepted findings need dated evidence in `docs/vuln-waivers.txt`.
- Five fuzz targets, over the UTF-8 decoder, the path validator, the JSON
  parser, the front end, and the settings reader. They assert properties rather
  than looking only for crashes, and run over a fixed corpus in every preset.

### Fixed

- Terminal escape sequences in a compiler diagnostic reached the console
  verbatim. A diagnostic quotes the model-written source line, so an escape in
  a model response could rewrite the lines above it and make a rejected build
  read as an accepted one. Untrusted text now goes through
  `seq_str_write_display`.
- A JSON number that overflows to infinity parsed, and was written back as
  `inf`, which the same parser rejects: a manifest holding one could not be
  re-read. Now rejected at parse time.
- A settings value that is not valid UTF-8 parsed, and could reach a JSON
  manifest, which has to be UTF-8. The settings file is now validated as UTF-8
  before it is parsed, as `.seq` source always has been.
- `--set limits.cpu_seconds=forever` was accepted and read as 0, which means
  *no limit*. The numeric-settings validation pass is back.
- The documented `SEQC_HOME` environment alias was honoured again, a double
  `0.0` is serialized as `0.0` rather than `0` in manifests, and a missing file
  is reported as missing rather than as unreadable.
- `vite` in the website's dependency tree moved from 8.3.1 to 8.4.6, clearing
  CVE-2026-140097, which CISA lists as exploited, and six further advisories.
  Nothing in `website/` ships with `seqc`; the first run of the new scan is
  what found it.

### Known limitations

- **Run with a real model for the first time, and the reference model fails
  the plan's thresholds.** Phase 0, 2026-12-31: plans validated 20 of 20;
  `hello` compiled 10 of 10 but was correct 0 of 10; `top3Company` compiled 0
  of 10. The compiler behaved as designed in all 20 builds and 60 generation
  attempts, with no crash, hang, leak, or sandbox failure. See
  [docs/decisions.md](docs/decisions.md#model-feasibility-phase-0-run-and-failed).
- The sandbox is proven on Ubuntu 24.04 with its stock kernel, 6.8 with
  Landlock ABI 4, which is where this was built: 129 checks on four presets.
  On ABI 4 the Landlock scoping of Unix sockets and signals does not exist, so
  the seccomp filter carries those denials alone, and the suite confirms it
  does. The WSL2 ABI 7 environment that 0.1.0 was proven on has not been
  re-run against the C implementation, and the CI runner has never run.
- The `fuzz` preset needs Clang's sanitizer runtime and has only ever been
  built in CI, which has not run.
- `scripts/vuln-scan.sh` reports no gating finding, with three waived against
  distribution changelogs and four components the offline data cannot
  version-match at all. See [SECURITY.md](SECURITY.md).

## 0.1.0 - unreleased

First implementation of the plan in seq-lang. Linux x86_64.

### Added

- The Seq language, grammar version 1: `model("...")`, `backend.C()`, `name = "..."`, and ordered `step` blocks of `ask("...")` requests, with source-located diagnostics and stable error codes.
- `seqc new`, `seqc check`, `seqc doctor`, `seqc model pull`, `seqc clean`, and `seqc <file.seq>` with `--build-only`, `--rebuild`, `--force`, and `--quiet`.
- Whole-workflow planning and C synthesis through a model adapter, with schema-constrained responses, a context budget check, and bounded repair of hygiene, compile, and link errors.
- A C backend that emits `<name>.c`, optimized assembly `<name>.s`, and a static executable linked from that assembly.
- Generated Google Test tests for every accepted build, built with bounded repair and run isolated.
- A runtime library with a step driver, path helpers, error reporting, and a bar chart helper that writes PNG.
- A build cache keyed on the source, inputs, locked model, settings, runtime, and toolchain.
- A sandbox for compilers and generated code built on Landlock and seccomp, with resource limits.
- Staged output publication with a rerun rule that never replaces a file `seqc` did not create.
- A model lock file, `seq.lock`, and pinned, hash-verified model download.
- `install.sh`, which installs a checksum-verified release package or builds from source, without root.
- A release workflow that builds, tests, packages, and publishes `seqc-linux-x86_64.tar.gz` for a `vX.Y.Z` tag.
- A website under `website/`, published to GitHub Pages.

### Known limitations

- **Never run with a real model.** The model feasibility spike and all live-model pass rates are open. See `docs/decisions.md`.
- The sandbox is proven only on WSL2 so far.
- Linux x86_64 only. No Rust backend, no remote inference, no model server argument.
- Kind checks on outputs are structural only.
