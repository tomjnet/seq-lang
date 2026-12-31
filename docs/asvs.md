# ASVS 5.0 conformance

Requirement by requirement, for the seven chapters that apply to `seqc`.
[standards.md](standards.md#owasp-asvs-50) records why the other ten do not:
there is no web surface, no users, no sessions, no authorization, and no TLS.

**Target: level 2.** L1 and L2 requirements get a verdict. L3 ones are listed
too, and nearly all of them got a real verdict rather than a dismissal, so the
counts below are over all 128 requirements in the seven chapters rather than a
subset chosen after the fact.

Verdicts mean exactly this:

| Verdict | Meaning |
| --- | --- |
| **Met** | Implemented, and there is a test or a reviewable place in the code |
| **No surface** | The thing the requirement protects does not exist here. The reason is given, because "not applicable" with no reason is how a real gap gets filed away |
| **Partial** | Part of it holds. What does not is stated |
| **Not met** | Applies, and is not done |
| **Out of target** | L3, beyond the declared level, and not claimed |

| Level | Met | No surface | Partial | Not met | Out of target | Total |
| --- | --- | --- | --- | --- | --- | --- |
| L1 | 14 | 8 | 0 | 0 | 0 | 22 |
| L2 | 45 | 25 | 5 | 1 | 0 | 76 |
| L3 | 15 | 11 | 1 | 1 | 2 | 30 |
| **All** | **74** | **44** | **6** | **2** | **2** | **128** |

The two **not met** rows are 16.4.3 (no separate log store) and 14.2.7 (no
automatic retention limit on run records). Both are deliberate for a local
developer tool, and both are stated in their rows rather than argued away.

The six **partial** rows are 1.3.7 (prompt templating against a model that can
be talked out of its template), 2.4.1 (no rate limiting across builds), 13.4.6
(version information is reported on purpose), 14.1.2 (no retention schedule),
16.2.5 (records quote inputs by design), and 16.4.2 (no append-only or signed
log).

## V1 Encoding and Sanitization

### V1.1 Architecture

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 1.1.1 | 2 | Met | Each untrusted form is decoded once, at its own boundary: UTF-8 validation in `src/core/str.c`, JSON in `src/support/json.c`, TOML in `src/support/config.c`. Nothing is decoded again after validation, and a path is validated as the bytes it is, never after a second unescaping (`src/core/path.h`) |
| 1.1.2 | 2 | Met | Encoding happens at the writer: JSON at `seq_json_write`, console text at `seq_str_write_display`, never earlier and never twice |

### V1.2 Injection prevention

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 1.2.1 | 1 | No surface | `seqc` emits no HTTP response, HTML, or XML. The website under `website/` is static content built by Astro and serves nothing user-supplied |
| 1.2.2 | 1 | No surface | The only URL built is the pinned model download, from a resolution table, with no untrusted component. `model.endpoint` must be a loopback address |
| 1.2.3 | 1 | Met | Every JSON document is written through `src/support/json.c`, which escapes `"` `\` and every byte below 0x20 as `\u00XX`. A prompt that embeds an input excerpt embeds it as a JSON string, encoded by the same writer |
| 1.2.4 | 1 | No surface | No database |
| 1.2.5 | 1 | Met | No shell is ever invoked: there is no `system` or `popen` anywhere in `src/`, and every child is `fork` plus `execve` with an argv array built element by element (`src/support/process_linux.c`, `src/toolchain/toolchain.c`). A model response cannot become an argument, let alone a flag |
| 1.2.6 | 2 | No surface | No LDAP |
| 1.2.7 | 2 | No surface | No XPath |
| 1.2.8 | 2 | No surface | No LaTeX |
| 1.2.9 | 2 | No surface | No regular expressions. Matching is explicit character tests and `seq_str_sorted_contains` |
| 1.2.10 | 3 | No surface | No CSV or spreadsheet export. A generated program may write CSV, and that content is the program's, not `seqc`'s |

### V1.3 Sanitization

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 1.3.1 | 1 | No surface | No HTML input |
| 1.3.2 | 1 | Met | Nothing is evaluated. The closest thing is compiling a model response, which is the whole purpose and is why it runs in the sandbox: see [threat-model.md](threat-model.md) boundaries 3 and 5 |
| 1.3.3 | 2 | Met | Each dangerous context has its own check before the value is used: `seq_path_check_relative` for paths, `seq_str_to_cstr` refusing an interior NUL for anything crossing into a POSIX call, length limits on prompts and excerpts, the kind allowlist on plan outputs |
| 1.3.4 | 2 | No surface | No SVG is accepted or served. A generated program may write PNG, which is not scriptable |
| 1.3.5 | 2 | No surface | No stylesheet or markup language is interpreted |
| 1.3.6 | 2 | Met | Nothing makes a request on behalf of untrusted input. `seqc model pull` fetches one pinned URL from a table; the inference endpoint must be loopback; sandboxed children cannot create a socket at all |
| 1.3.7 | 2 | Partial | Prompts are built from fixed templates with untrusted text inserted as delimited, labelled data, which is the structural part of the requirement. The model is a template engine that can be talked out of its template, and no amount of sanitization fixes that. The control is that the result runs in the sandbox. See "Prompt injection" in [threat-model.md](threat-model.md#not-defended-and-why) |
| 1.3.8 | 2 | No surface | No JNDI |
| 1.3.9 | 2 | No surface | No memcache |
| 1.3.10 | 2 | Met | Untrusted text is never a format string. Every variadic in `src/` is marked `SEQ_PRINTF_LIKE` and compiled with `-Wformat=2`; generated code gets `-Werror=format-security`, and `sprintf` and `vsprintf` are rejected outright by the policy scan |
| 1.3.11 | 2 | No surface | No mail |
| 1.3.12 | 3 | No surface | No regular expressions, so no backtracking to exploit |

### V1.4 Memory, string, and unmanaged code

The chapter this project exists under. [memory-model.md](memory-model.md) is
the long form.

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 1.4.1 | 2 | Met | `SeqStr` carries its length, `SeqStrBuf` grows through a checked API, and `strcpy`, `strcat`, `sprintf`, and `atoi` appear nowhere in `src/` or `runtime/`. Indexing goes through trapping accessors. Generated code gets the same treatment from the other side: the policy scan rejects those names, and `seq_buf` and `SEQ_AT` are what the prompt offers instead ([runtime.md](runtime.md#memory-safety)) |
| 1.4.2 | 2 | Met | `src/core/checked.h` wraps every size and offset arithmetic that could wrap; parsers have explicit range checks; every suite runs under UBSan, and a generated program's signed overflow is one of the four planted defects in `tests/integration/memory_safety.sh` |
| 1.4.3 | 2 | Met | There is no `free` to get wrong: `src/core/arena.c` is the only file that calls the C allocator, and a phase arena is released as a whole. Linear handles (`SeqDir`, `SeqFileLock`, `SeqBackgroundProcess`, `SeqModelAdapter`) are closed exactly once. Checked by valgrind in CI and the ASan preset |

### V1.5 Safe deserialization

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 1.5.1 | 1 | No surface | No XML parser |
| 1.5.2 | 2 | Met | Nothing is deserialized into a type. JSON is read into a tree of values, and every field is then fetched by name with an expected type and a default (`seq_json_get_string`, `seq_json_find`). A response cannot name a type, a class, or a constructor |
| 1.5.3 | 3 | Met | One JSON parser, one TOML parser, one path validator, and no second implementation of any of them. The ambiguity this requirement is about cannot arise |

## V2 Validation and Business Logic

### V2.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 2.1.1 | 1 | Met | [language.md](language.md) defines the grammar and every limit; [architecture.md](architecture.md#settings) defines the settings; the plan and response schemas are in `src/planner/planner.c` next to the code that enforces them |
| 2.1.2 | 2 | Met | The combinations that have to agree are written down where they are checked: a plan step's dependencies against the source's step order, declared outputs against what staging holds, a cache key against the five things it covers |
| 2.1.3 | 2 | Met | [security.md](security.md#limits) is the table of limits, with the setting that changes each |

### V2.2 Input validation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 2.2.1 | 1 | Met | Positive validation throughout: output kinds are an allowlist of three, paths must satisfy `seq_path_check_relative`, step names must match names already in the source, numeric settings are range-checked, and a model response that does not fit the schema is rejected rather than repaired into shape |
| 2.2.2 | 1 | Met | There is no client layer to be fooled by. Validation is in the process that acts on the value, after any transport |
| 2.2.3 | 2 | Met | Checked in `seq_plan_from_json` and `seq_validate_and_publish`: dependencies must be earlier steps, an output may be declared once, a declared output that staging does not hold fails the run, and a staged file nobody declared is not published |

### V2.3 Business logic

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 2.3.1 | 1 | Met | The pipeline is a fixed order and each phase refuses to start without the previous one's artifact. Nothing is inferred before the source and inputs validate; nothing runs before a complete build is accepted ([architecture.md](architecture.md#pipeline)) |
| 2.3.2 | 2 | Met | The limits in `security.md#limits` are enforced in `src/support/process_linux.c` and the supervisor, not only documented |
| 2.3.3 | 2 | Met | A build is accepted as a unit: artifacts are written to a staging name and renamed over the target, so an interrupted acceptance leaves the previous accepted build intact. Publication validates everything before it moves anything |
| 2.3.4 | 2 | Met | The limited resource here is the project directory, and an advisory lock in `output/temp/` makes a second `seqc` in the same project fail at once |
| 2.3.5 | 3 | No surface | No high-value flow and no second user to approve anything |

### V2.4 Anti-automation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 2.4.1 | 2 | Partial | The costly operations are bounded per build: a fixed number of inference attempts, a bounded repair count, timeouts, and the resource limits. There is no rate limit across builds, because the consumer is the user at their own terminal and `seqc` has no one to defend the user's own CPU from. A model endpoint is not protected from the user driving it in a loop |
| 2.4.2 | 3 | No surface | No human timing to enforce, and nothing here is submitted by a human |

## V5 File Handling

The chapter is written for upload features. The analogue here is `input/`,
which is enumerated rather than uploaded, and staging, which is written by an
untrusted program.

### V5.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 5.1.1 | 2 | Met | [language.md](language.md) and `security.md#other-rules` state what `input/` may contain, the size and count limits, what a rejected input does (fails before the first inference), and what publication accepts |

### V5.2 Upload and content

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 5.2.1 | 1 | Met | Input size and count limits, a whole-file read ceiling that fails rather than truncating (`seq_io_read_file`), and a staging budget |
| 5.2.2 | 1 | Met | Published outputs are checked against the kind the plan declared: a PNG signature for `png`, valid UTF-8 for `text`. Structural only, and `security.md` says so rather than implying the content is safe |
| 5.2.3 | 2 | No surface | Nothing is decompressed. `seqc` opens no archive, and a generated program cannot execute one |
| 5.2.4 | 3 | Met | There are no per-user quotas because there is one user, but the staging budget and file-size limit bound what one build can leave behind |
| 5.2.5 | 3 | Met | Stronger than asked: a symbolic link anywhere in `input/` is an error before any inference, and a generated program cannot create one in staging at all. Tested in `tests/security/sandbox_test.c` |
| 5.2.6 | 3 | Out of target | No image is accepted as input. A generated program writing an enormous PNG is bounded by the file-size limit, not by pixel count |

### V5.3 Storage

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 5.3.1 | 1 | No surface | Nothing is served over HTTP. Published files are ordinary files in `output/`, and `seqc` never executes one |
| 5.3.2 | 1 | Met | The core of this chapter for `seqc`. Paths from a plan or from `input/` go through `seq_path_check_relative`, which rejects absolute paths, `..`, `.`, empty components, backslashes, control characters, invalid UTF-8, and anything over 4096 bytes. Every filesystem operation is then descriptor-relative (`openat`, `mkdirat`, `fstatat`, `unlinkat`, `renameat`), never a rebuilt absolute string, so the check cannot be invalidated by a race between the check and the open |
| 5.3.3 | 3 | No surface | No decompression, so no zip slip |

### V5.4 Download

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 5.4.1 | 2 | No surface | Nothing is downloaded from `seqc` and no filename comes back from a consumer |
| 5.4.2 | 2 | No surface | No HTTP response header fields and no attachments |
| 5.4.3 | 2 | No surface, with a note | There is no antivirus step, and adding one would be theatre: the untrusted file here is C that `seqc` is about to compile on purpose. The control is the sandbox, not detection of known-bad content. The one file fetched from the network, the model's weights, is verified against a pinned SHA-256 |

## V13 Configuration

### V13.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 13.1.1 | 2 | Met | Two external communications, both documented: the model download by `curl` to a pinned URL, and inference to a loopback `llama-server`. `security.md` states that nothing else reaches the network and that sandboxed children cannot |
| 13.1.2 | 3 | Met | One connection at a time to one local server, and a second `seqc` in the same project is refused by the lock. `architecture.md` says so |
| 13.1.3 | 3 | Met | Timeouts are settings with documented defaults (`security.md#limits`); the inference attempt count and repair count are bounded and documented; handles are released by arena and by linear-handle discipline |
| 13.1.4 | 3 | No surface | There are no secrets to rotate. `seqc` has no credentials, no API keys, and no tokens |

### V13.2 Backend communication

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 13.2.1 | 2 | No surface | The only backend component is a local inference server `seqc` starts itself, on loopback, as the same user. There is no account to authenticate and nothing to steal a token for. Remote inference is not supported, and `model.endpoint` is required to be a loopback address precisely so that this stays true |
| 13.2.2 | 2 | Met | Least privilege is the point of the sandbox: the compiler gets the toolchain and its working directory, a generated program gets staging and read-only inputs, and nothing gets the network |
| 13.2.3 | 2 | No surface | No credentials of any kind |
| 13.2.4 | 2 | Met | Allowlists everywhere a path or host could be chosen: the model resolution table, the loopback requirement, and the Landlock policy, which is an allowlist of granted paths with everything else denied by default |
| 13.2.5 | 2 | Met | Same as above, enforced by the kernel rather than by configuration |
| 13.2.6 | 3 | Met | The documented timeouts and attempt counts are the ones the code uses; `seqc doctor` reports them |

### V13.3 Secret management

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 13.3.1 | 2 | No surface | No secrets exist. There is nothing in the source, the build artifacts, or the settings that authenticates anything. A vault would have nothing to hold |
| 13.3.2 | 2 | Met, vacuously | Nothing to grant. The adjacent concern, run records that may quote inputs, is handled by mode 0700 |
| 13.3.3 | 3 | No surface | The only cryptography is SHA-256 used for integrity and cache keys. There is no key material, so there is nothing for a module to isolate |
| 13.3.4 | 3 | No surface | Nothing to expire |

### V13.4 Unintended information leakage

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 13.4.1 | 1 | Met | The install layout carries `bin/`, `lib/seqc/`, and `share/doc/` only, and `install.sh` is tested in CI for exactly those. No `.git` is packaged. The website is a static build; its publish step uploads `dist/` |
| 13.4.2 | 2 | Met | There is no debug mode to leave on. Verbosity is `--quiet` and nothing else, the build is `-O3` for the published binary, and the sanitizer run is a separate instrumented binary that is discarded |
| 13.4.3 | 2 | No surface | No web server. The Astro build produces static files |
| 13.4.4 | 2 | No surface | No HTTP server, so no TRACE |
| 13.4.5 | 2 | Met | No monitoring endpoint exists. `seqc doctor` is a command, not a listener |
| 13.4.6 | 3 | Partial | `seqc --version` and `seqc doctor` report versions of `seqc`, the toolchain, and the kernel's Landlock ABI, by design: a bug report without them is unactionable, and the audience is the user on their own machine. There is no remote consumer to withhold them from |
| 13.4.7 | 3 | No surface | No web tier to configure |

## V14 Data Protection

### V14.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 14.1.1 | 2 | Met | Classified in [threat-model.md](threat-model.md#what-is-being-protected): project inputs, run records that may quote them, compiler-owned artifacts, published outputs, the cache and lock. There is no personal data and no regulated category, because `seqc` collects nothing about anyone |
| 14.1.2 | 2 | Partial | Each class has stated protection: 0700 on run records, hash-verified weights, descriptor-relative access, no network for generated code. What is not stated is a retention schedule, which is 14.2.7 below |

### V14.2 General data protection

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 14.2.1 | 1 | No surface | No HTTP requests carrying anything sensitive, no API key, no session token |
| 14.2.2 | 2 | Met | The caches are the build cache, keyed on content, and the model weights, keyed on their hash. Neither holds anything that is not derivable from the project itself, and both live under the user's own directories |
| 14.2.3 | 2 | Met | No telemetry, no analytics, no crash reporting, no update check. `seqc` makes exactly one network request, on `seqc model pull`, to download a pinned file |
| 14.2.4 | 2 | Met | The controls listed in 14.1.2 are implemented, not aspirational: `tests/core/project_test.c` checks the mode on run directories, and `tests/security/` checks the reachability rules |
| 14.2.5 | 3 | No surface | No HTTP cache |
| 14.2.6 | 3 | Met | Input excerpts in prompts are bounded and are the minimum the step needs, rather than whole files |
| 14.2.7 | 3 | **Not met** | Run records are kept until `seqc clean`. There is no automatic expiry, by choice: silently deleting the record of a build is worse for a developer tool than keeping it, and the records are the only evidence of what produced an output. The cost is that a record quoting a sensitive input stays until someone acts. `security.md` and `SECURITY.md` both say so where a user will see it |
| 14.2.8 | 3 | No surface | No user-submitted file is stored or served, so there is no metadata to strip |

### V14.3 Client-side

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 14.3.1 | 1 | No surface | No client, no session |
| 14.3.2 | 2 | No surface | No HTTP responses |
| 14.3.3 | 2 | No surface | No browser storage. The website stores nothing |

## V15 Secure Coding and Architecture

### V15.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 15.1.1 | 1 | Met | The remediation rule is the gate in `scripts/vuln-scan.sh`: a KEV-listed CVE or EPSS 0.10 or above fails, and an accepted finding needs a dated waiver in `docs/vuln-waivers.txt` with evidence. An expired waiver gates again, which is the time frame made enforceable rather than written down |
| 15.1.2 | 2 | Met | [docs/sbom.cdx.json](sbom.cdx.json), CycloneDX 1.6, 298 components. `seqc` links no third-party code, so the inventory is the programs it invokes plus the website's dependency tree. The scan exits 2 if the inventory no longer matches `website/package-lock.json`, so a drifted SBOM cannot pass as a clean one |
| 15.1.3 | 2 | Met | Inference, compilation, and the sanitizer acceptance run are the expensive operations; each has a documented timeout and memory bound (`security.md#limits`) and a supervisor that kills the group |
| 15.1.4 | 3 | Met | The SBOM marks the role of each component and the scan's coverage of it. The riskiest are named plainly in the threat model: the model itself, which is untrusted by definition, and the kernel, whose patch level is the operator's job |
| 15.1.5 | 3 | Met | The dangerous functionality is the whole point of the project and has its own page: compiling and running model-written C, [threat-model.md](threat-model.md) boundaries 3 and 5 |

### V15.2 Architecture and dependencies

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 15.2.1 | 1 | Met | The gate is in place, runs offline, and reports no gating finding. Three are waived with changelog evidence that the distribution has already fixed them; four components the offline data cannot version-match are printed as uncovered on every run rather than passed over. The one finding it did gate on, `vite` 8.3.1 in the website tree with a CISA KEV-listed CVE, was fixed by updating rather than waived |
| 15.2.2 | 2 | Met | See 15.1.3, and the kill of the whole process group on timeout, cancellation, or exit |
| 15.2.3 | 2 | Met | The scripted model adapter used by tests is compiled in but reachable only through a settings path a test sets; the installed layout carries no test code, no fixtures, and no sample workflows. `install.sh` is checked in CI for exactly what it lays down |
| 15.2.4 | 3 | Met | Components are pinned and verified rather than resolved: the model by SHA-256 in `seq.lock`, release packages by `SHA256SUMS` (which `install.sh` refuses to ignore, and CI proves by tampering with one), and the npm tree by a committed lockfile with integrity hashes |
| 15.2.5 | 3 | Met | This is what the project is. Landlock, seccomp, resource limits, and a supervisor around every compile and every run, with `tests/security/` proving the denials and a control for each |

### V15.3 Defensive coding

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 15.3.1 | 1 | Met | Nothing returns an object. Manifests and step records are composed field by field, so there is no over-fetch to trim |
| 15.3.2 | 2 | Met, differently | The model download does follow redirects, because the hub serves the file from one: `--location` with `--proto =https`, so a redirect cannot leave HTTPS or switch to another scheme. The control that matters is downstream of the redirect: whatever arrives is verified against the pinned SHA-256 and deleted if it does not match, so a redirect to the wrong file is a failure rather than a compromise. `src/model/pull.c` |
| 15.3.3 | 2 | Met | There is no mass assignment: every field of every structure is set explicitly from a named, type-checked JSON lookup |
| 15.3.4 | 2 | No surface | No proxy, no middleware, no client IP |
| 15.3.5 | 2 | Met | C with `-Wconversion`, `-Wsign-conversion`, `-Wswitch-enum`, and `-Werror`. JSON values are checked for their type before use (`item->type != kSeqJsonObject`), never coerced. There is no type juggling to have |
| 15.3.6 | 2 | No surface | The only JavaScript is the static website's, which builds no objects from untrusted input |
| 15.3.7 | 2 | No surface | No HTTP parameters |

### V15.4 Safe concurrency

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 15.4.1 | 3 | Met | `seqc` is single-threaded by design. The shared state is the project directory, and the advisory lock in `output/temp/` is what guards it |
| 15.4.2 | 3 | Met | Worth calling out even at L3, because it is the reason the filesystem layer looks the way it does: a check and the action that depends on it are the same descriptor. `fstatat` on a held descriptor, `openat` with `O_NOFOLLOW`, `renameat` between held directories. No path is validated and then re-resolved. The input walk was rewritten breadth-first over descriptors in M6 for exactly this |
| 15.4.3 | 3 | Met | One lock, taken and released in `src/support/process_linux.c` by the handle that owns it, never by a caller, and released when the handle closes |
| 15.4.4 | 3 | Out of target | No thread pool and no competing threads to starve |

## V16 Security Logging and Error Handling

### V16.1 Documentation

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 16.1.1 | 2 | Met | [architecture.md](architecture.md#run-records) is the inventory: what a run record contains, where it is, its mode, and that `seqc clean` is what removes it |

### V16.2 General logging

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 16.2.1 | 2 | Met | A run manifest carries the run id, the UTC timestamp, the source and input hashes, the locked model, the settings, the runtime and toolchain versions, and a record per step with its status and timing. Enough to reconstruct what happened and from what |
| 16.2.2 | 2 | Met | Every timestamp is UTC with a `Z` suffix, from `gmtime_r` and `strftime` (`src/support/util.c`). Children are started with `TZ=UTC`, so a generated program's own output agrees |
| 16.2.3 | 2 | Met | Records go to `output/temp/runs/<run-id>/` and nowhere else. There is no syslog, no remote sink, and no broadcast |
| 16.2.4 | 2 | Met | Machine-readable records are JSON, written by one writer with one encoding |
| 16.2.5 | 2 | Partial | There is no data classified as unloggable, because there are no credentials to redact. What records do hold is bounded input excerpts and model responses, which are the evidence the record exists for; the protection is the 0700 directory and the fact that nothing leaves the machine. A record can therefore quote a secret that was in an input, and `SECURITY.md` says to treat the directory accordingly |

### V16.3 Security events

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 16.3.1 | 2 | No surface | No authentication |
| 16.3.2 | 2 | No surface | No authorization decisions. The kernel's denials are the equivalent, and they are recorded as the failure that stopped the build |
| 16.3.3 | 2 | Met | The events that matter are logged with their reason: a rejected input, a rejected plan, a policy-scan rejection with the offending name, a compile or link failure, a sanitizer report, a failed denial of a declared output, a publish collision. Each lands in the run record and in the console with the same wording |
| 16.3.4 | 2 | Met | Unexpected failures are reported rather than swallowed: `SeqStatus` is `SEQ_NODISCARD` on every fallible function, so an unchecked error is a compile error, and an internal failure exits with its own status rather than continuing |

### V16.4 Log protection

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 16.4.1 | 2 | Met | Two encoders, because there are two sinks. Records are JSON, where every control byte becomes `\u00XX`. Console text goes through `seq_str_write_display`, which writes a byte a terminal would act on as `<1b>` instead: compiler diagnostics quote model-written source, and an escape sequence there could rewrite the lines above it to make a rejected build read as an accepted one. Added in M11 with cases in `tests/core/core_test.c` |
| 16.4.2 | 2 | Partial | Run directories are 0700, so another user cannot read or alter them. The user running `seqc` can, and on a single-user developer machine there is no one to protect the record from its owner. There is no append-only store and no signing |
| 16.4.3 | 2 | **Not met** | Records stay on the machine that wrote them. Shipping them elsewhere would mean sending project content off the machine, which is the one thing `security.md` promises not to do. For this tool the promise is worth more than the tamper-evidence |

### V16.5 Error handling

| # | L | Verdict | Where, or why not |
| --- | --- | --- | --- |
| 16.5.1 | 2 | Met, differently | The requirement is about not leaking internals to an untrusted consumer. The consumer here is the user on their own machine, so diagnostics are deliberately specific, down to the compiler's own output. What is never exposed is any detail to the *model*: a repair request carries the diagnostic, not the host's paths or environment |
| 16.5.2 | 2 | Met | Every external failure has a defined outcome and none of them is "continue": no model, no lock, or no sandbox stops the build with its own exit status and a message naming the command to run. There is no degraded mode, and in particular no unsandboxed fallback |
| 16.5.3 | 2 | Met | Failing closed is the rule the project is built on. If the sandbox cannot be applied, nothing executes (exit 7). If a declared output is missing, nothing is published. If the policy scan rejects the source, the compiler is not even invoked, which `tests/integration/memory_safety.sh` checks by asserting no compiler log exists |
| 16.5.4 | 3 | Met | `seq_panic` is the last resort: it prints file, line, function, and message, and aborts. It is reached only by a programming error such as an out-of-range trapping access, never by bad input, and under the sanitizer presets it aborts with a report |

## What this table is not

It is a self-assessment, written by the people who wrote the code, against the
code as of version 0.1. It has not been reviewed by anyone else, and ASVS
verification at L2 normally means someone outside the project checked these
claims.

Where a row says "Met", there is either a test named in the row or a place in
the code a reader can go and disagree with. Where the honest answer is that the
surface does not exist, the row says why rather than leaving it to be assumed,
because a chapter marked not applicable with no reason is the most common way a
real gap survives an assessment.
