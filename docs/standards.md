# External standards

Which outside documents govern this repository, where they live, and which parts
of them apply. Nothing here is a rule of its own; it is an index.

## Where they live

Reference material is kept under `standards/` at the repository root. It is not
authored here and is listed in `.gitignore`, so it stays out of the published
project:

```text
standards/
├── style-guides/            Style guides, one Markdown file per language
├── security/
│   ├── cheatsheets/         OWASP Cheat Sheets
│   └── asvs/                OWASP ASVS 5.0, 17 chapters, 345 requirements
├── vuln-db/                 Offline OSV, CISA KEV, and EPSS data
├── scripts/                 Helpers, such as refreshing the vulnerability data
└── LLM_USAGE_METRICS.md     Effort tracker, one row per module
```

A fresh clone has no `standards/` directory. Nothing in the build or the test
suite depends on it; it is for reading while working, and for
`scripts/vuln-scan.sh`. The copies of the style guides under `docs/` are tracked
and are the ones the project actually commits to.

## Style

| Document | Status here |
| --- | --- |
| `docs/Google_C_Style_Guide_20260930.md` | **Normative for all C in this repository.** Written for this project: Google publishes no official C guide, so this adapts the C++ one, with rules marked **[C adaptation]** where no C++ equivalent exists. It has no upstream, so do not overwrite it from a copy under `standards/`. |
| `docs/Google_Cpp_Style_Guide_20260925.md` | A verbatim offline copy of the Google C++ Style Guide, the source of the principles the C guide adapts: self-contained headers, include order, internal linkage, narrowest scope, no surprising constructs, ownership visible at the call site. Consult it when the C guide is silent. Marked do-not-edit; regenerate rather than patch. |
| `docs/Rustfmt_Style_Guide_20260930.md` | Written for this project, based on the official Rust Style Guide, the Rust API Guidelines, and Clippy. Design guidance borrowed by `docs/memory-model.md`: ownership and borrowing (avoid `Rc`/`Arc`, prefer borrows over deep copies), reporting errors, preferring `enum` over `bool` in APIs, preferring named fields over tuples. No Rust is built here yet; a Rust backend is listed as open in `decisions.md`. |

`docs/memory-model.md` also borrows ownership and effect vocabulary from the
Blood language: arena regions, linear types, move and borrow modes, `?`
propagation, trapping versus checked indexing, scoped cleanup, and allocation
budgets. Blood is pre-alpha and is not a dependency of this project.

The two standing deviations from the C guide are recorded in
`runtime.md#style`: lower-case public runtime types, and the over-wide glyph
table in `runtime/src/seq_font.c`.

## Security

### OWASP Cheat Sheets

Those that bear on this project, and where:

| Cheat sheet | Applies to |
| --- | --- |
| Path Traversal Prevention | `src/core/path.c`, output publishing, `seq_output_open` / `seq_input_open` |
| Input Validation | `.seq` source, `input/` enumeration, model responses, settings |
| OS Command Injection Defense | every `argv` array: `gcc`, `as`, `ld`, `curl`, `llama-server` |
| Error Handling | the three error channels in `memory-model.md#3-errors` |
| Logging | run records under `output/temp/runs/<run-id>/`, mode 0700 |
| Secrets Management | settings and the environment passed to child processes |
| Denial of Service | every parser limit, and the resource limits in `security.md#limits` |
| Secure Code Review | the review checklist for each ported module |
| LLM Prompt Injection Prevention | input excerpts in prompts, mitigated but not prevented; the sandbox is the control |
| Software Supply Chain Security | `seqc model pull`, the pinned GGUF and its SHA-256, release packaging |
| Vulnerable Dependency Management, Dependency Graph/SBOM | `docs/sbom.cdx.json` and `scripts/vuln-scan.sh` |

### OWASP ASVS 5.0

| Chapter | Applies | Why |
| --- | --- | --- |
| V1 Encoding and Sanitization | Yes | Prompt composition, diagnostics, manifests, published-output kind checks. |
| V2 Validation and Business Logic | Yes | Grammar limits, plan validation, cache-key integrity. |
| V5 File Handling | Yes | `input/` enumeration, staging, the publish-collision rules. |
| V13 Configuration | Yes | The `--set`, environment, TOML, default chain. |
| V14 Data Protection | Yes | Run records may hold input excerpts; 0700, no automatic expiry. |
| V15 Secure Coding and Architecture | Yes | The memory model, the trust boundaries, the sandbox. |
| V16 Security Logging and Error Handling | Yes | Step records, manifests, exit statuses, what is never logged. |
| V3 Web Frontend, V4 API, V6 Authentication, V7 Session, V8 Authorization, V9 Tokens, V10 OAuth, V11 Cryptography, V12 Secure Communication, V17 WebRTC | No | `seqc` has no web surface, no users, no sessions, no authorization, and no TLS. Inference is loopback-only by design (`security.md`), and SHA-256 is used for integrity, not as a security protocol. |

The requirement-by-requirement conformance table for those seven chapters is
[asvs.md](asvs.md), written in module M11 of the C port. It is its own page
rather than a section of `security.md` because it is 128 rows and would bury
the page that describes the controls. Target level 2; the counts and the two
requirements that are not met are at the top of it.

### Vulnerability data

`standards/vuln-db/` holds OSV, CISA KEV, and EPSS snapshots offline
(`MANIFEST.txt` records when each was fetched). `seqc` links nothing beyond the
C standard library, so there is no dependency tree of its own to scan. What is
scanned instead:

- the external tools `seqc` invokes: `gcc`, `binutils`, `glibc`, `curl`,
  `llama.cpp`'s `llama-server`, and the Linux kernel whose Landlock and seccomp
  the sandbox depends on;
- `website/package-lock.json`, the one real dependency tree, against the npm
  advisory set.

`scripts/vuln-scan.sh` reads `docs/sbom.cdx.json`, queries the local database,
and fails on a KEV-listed CVE or an EPSS score at or above 0.10. Refresh the
data with `standards/scripts/update-vuln-db.sh`. The OSV portion is large and
regenerable; it is not required for the build or the tests.

What the offline data can and cannot match is decided per component and
recorded in the SBOM, not left to the reader: npm packages by ecosystem,
`curl` by the semantic-version ranges in its OSV records, glibc by the release
tags its records enumerate, and `gcc`, `binutils`, `cmake`, and the kernel not
at all, each with its reason in a `seqc:scan:reason` property. The scan prints
those as uncovered rather than passing over them. Accepted findings go in
`docs/vuln-waivers.txt` with evidence and an expiry; `--no-waivers` shows the
result without them, and `--inventory-only` checks that the SBOM still
describes the tree without needing the database at all.

## Reporting

Effort per module is recorded in `standards/LLM_USAGE_METRICS.md`. That document
defines its own measurement rules, blank for unknown, `0` only for a measured
zero, `partial` where run data is missing, and they take precedence over any
summary written here.
