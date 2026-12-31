# Security policy

## Reporting a vulnerability

Use GitHub's private vulnerability reporting: **Security → Report a
vulnerability** on <https://github.com/tomjnet/seq-lang>. That keeps the report
private until there is a fix. Please do not open a public issue for something
exploitable.

A useful report says what you got past, on what kernel and Landlock ABI, and
how to reproduce it. A program that escapes the sandbox is best reported as the
C it ran, the policy it ran under, and what it reached.

This is a single-maintainer project with no service behind it and no
service-level agreement. Expect an acknowledgement within a week. A fix for a
sandbox escape takes priority over everything else in the plan; anything else
is scheduled with the rest of the work.

## Supported versions

| Version | Supported |
| --- | --- |
| 0.2.x | Yes, as the current line |
| 0.1.x | No. It is the C++ implementation, which 0.2.0 replaced |

`seqc` is pre-1.0. Fixes land on the current line; there are no backports.

## What counts as a vulnerability

In scope, in rough order of severity:

- **A sandbox escape.** Generated code or a sandboxed compiler reaching a file,
  a socket, a process, or a signal that
  [security.md](docs/security.md#what-is-enforced) says it cannot.
- **A way past the memory-safety gate.** Generated code that is accepted and
  published while containing a defect one of the four layers is meant to catch
  ([runtime.md](docs/runtime.md#memory-safety)).
- **Publication writing outside `output/`,** replacing a file `seqc` did not
  create without `--force`, or following a symbolic link out of the project.
- **An input that is read as more than data:** a path in `input/` or in a model
  response that escapes the directory it is confined to.
- **Memory unsafety in `seqc` itself,** reachable from a `.seq` source, a
  settings file, an input, or a model response.
- **A cache or lock forgery** that makes `seqc` reuse or run something other
  than what the key describes, or load weights that do not match `seq.lock`.
- **A denial of service that outlives the build:** a process, a file, or a lock
  left behind after `seqc` exits.

Out of scope, with the reasoning in
[threat-model.md](docs/threat-model.md#not-defended-and-why):

- **Prompt injection as such.** An input that persuades the model to write
  hostile C is expected, and the sandbox is the answer. A report that the
  hostile C then *did* something is in scope; a report that the model can be
  persuaded is not.
- **Generated code being wrong.** `seqc` does not claim the program is correct.
- **The hygiene scan being incomplete.** The scan for names such as `system` is
  a contract check with a repair message attached, not a boundary. Bypassing it
  is expected; what the bypass then does is the question.
- **Kernel vulnerabilities,** side channels, and anything requiring the
  attacker to already be the user running `seqc`.
- **Vulnerabilities in `gcc`, glibc, `curl`, `llama-server`, or the kernel.**
  Report those upstream. If `seqc` uses one of them in a way that makes a known
  vulnerability reachable when it otherwise would not be, that part is ours.
- **The website's dependencies** (`website/`), which are not shipped with
  `seqc`. They are inventoried and scanned anyway; see below.

## What the project does about it

- The boundaries and the reasoning: [docs/threat-model.md](docs/threat-model.md).
- The controls and what has been tested where:
  [docs/security.md](docs/security.md).
- Requirement-by-requirement conformance against OWASP ASVS 5.0:
  [docs/asvs.md](docs/asvs.md).
- Component inventory, CycloneDX 1.6: [docs/sbom.cdx.json](docs/sbom.cdx.json).

### Known vulnerabilities in components

`seqc` links no third-party code: everything it uses is either the C standard
library or a separate program it invokes. The components and the website's
dependency tree are inventoried in the SBOM and scanned offline:

```bash
scripts/vuln-scan.sh
```

The scan reads CISA KEV, EPSS, and OSV snapshots from `standards/vuln-db/`,
which is not in the repository (it is about a gigabyte and regenerable;
`standards/scripts/update-vuln-db.sh` fetches it). It gates on a matched
advisory whose CVE is KEV-listed or scored at EPSS 0.10 or above. Accepted
findings live in [docs/vuln-waivers.txt](docs/vuln-waivers.txt), each with
evidence and an expiry; `--no-waivers` shows the unsuppressed result.

Two things the scan is deliberately loud about rather than quiet: components
the offline data cannot version-match (the kernel, `gcc`, `binutils`, and
`cmake`, each with the reason recorded in the SBOM), and an inventory that no
longer matches `website/package-lock.json`, which exits 2 rather than passing a
shorter list.

**Open findings as of the last run, 2026-12-31: none.** The scan exits 0, with
three waived and 120 matched below the threshold.

The one finding it did gate on is worth recording because it is what the gate
is for. `vite` 8.3.1, reached through `astro`, was affected by CVE-2026-140097,
which CISA lists as exploited, and by six further advisories below the
threshold. It is now 8.4.6, which clears all seven, updated with
`npm update vite --package-lock-only` so that only the lockfile changed:
`vite` is a dependency of `astro`, not of the website, and adding it to
`package.json` would have declared a dependency the site does not have.

## Running `seqc` safely

- Run it as an unprivileged user, never as root.
- Keep the kernel current. Landlock ABI 3 (Linux 6.2) is the minimum, and
  `seqc doctor` refuses anything older rather than running degraded.
- Treat `output/temp/runs/` as sensitive: run records can quote inputs and
  model responses. They are mode 0700 and are removed by `seqc clean`, never
  automatically.
- Leave `build.sanitize_acceptance` on. Turning it off accepts a binary that
  nothing has checked for memory errors.
- Keep `model.endpoint` on loopback. There is no remote-inference support, and
  project content is not meant to leave the machine.
