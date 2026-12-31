# The memory model

**Applies to:** `seqc` itself (C23, `src/`), and - in a reduced, C17 form - the
programs the model generates (`runtime/`, `docs/runtime.md`).

C gives you no ownership rules, so this project states them. The rules below are
borrowed from Rust and from Blood, adapted to what C23 can express and what
GCC 13.3 and Clang 18 can check. They are not advice: `src/core/` provides the
types, and the build rejects code that goes around them.

The guiding constraint is one sentence: **a `seqc` process allocates from arenas,
passes slices, returns statuses, and never calls `free`.**

## Why this, and not RAII or smart pointers

The C++ version of `seqc` leaned on `std::string`, `std::vector`, and
`std::filesystem::path` - 674, 119, and 84 uses respectively. Those gave memory
safety through destructors. Plain C has no destructors, so a literal port would
replace every one of them with a `malloc`/`free` pair and a cleanup path, and the
compiler would check none of it.

Arenas remove the problem rather than managing it. A pipeline phase takes an
arena, allocates freely, and the whole arena is released at the end of the
phase. There is no per-object lifetime to get wrong, no double free, no leak that
survives the phase, and no cleanup path to forget on an error return. Slices
remove the second half: a `{ptr, len}` pair cannot lose its length the way a
`const char*` can, so bounds checks are always possible.

What this costs: memory is held until the phase ends, and a long-lived value must
be copied into a longer-lived arena rather than referenced. Both are acceptable
for a compiler that runs once per build.

## Concept map

| Concept | Rust | Blood | This project |
| --- | --- | --- | --- |
| Region allocation | `bumpalo::Bump` | `provide { std.mem.Arena }` | `SeqArena` |
| Borrowed slice | `&[T]`, `&str` | `[T]`, `view T` | `SeqStr` |
| Trapping index | `v[i]` panics | `v[i]` traps | `seq_str_at` and `SEQ_VEC_AT` abort |
| Checked index | `.get(i)` | `.get_view(i)` | `seq_str_try_at`, `SEQ_VEC_TRY_AT` |
| Owned growable | `Vec<T>`, `String` | `Vec<T>`, `Bytes` | `SEQ_VEC_DECLARE`, `SeqStrBuf` |
| Error propagation | `?` | `f()?` | `SEQ_TRY(...)` |
| Fallible result | `Result<T, E>` | `fails { E }` | `SeqStatus` + out-param |
| Optional value | `Option<T>` | `Option<T>` | `SeqStatus` plus an out-parameter |
| Move | `move`, non-`Copy` | `move x` | `SEQ_MOVE(x)` |
| Exclusive borrow | `&mut T` | `mut x` | `SEQ_MUT` annotation |
| Shared borrow | `&T` | bare borrow | `SEQ_BORROWED` annotation |
| Affine resource | `Drop` + move | `linear struct` | `SEQ_LINEAR` handle |
| Scoped cleanup | `Drop` | `defer` / `errdefer` | `goto cleanup` |
| Checked arithmetic | `checked_mul` | `@overflow(wrap)` | `seq_checked_mul` |
| No refcount | "Avoid `Rc` and `Arc`" | zero-RC buffers | arena lifetime only |
| Allocation budget | - | `@budget(max_heap_allocs: 0)` | `seq_arena_stats` |

What C23 cannot express, and so is enforced by convention plus review: there is
no borrow checker. `SEQ_BORROWED`, `SEQ_MUT`, and `SEQ_OWNED` are documentation
that the reader and the reviewer check, backed by Clang's `ownership_*`
attributes where they apply. Say so plainly in code review rather than implying
the compiler caught it.

## The rules

### 1. Allocation

**No `malloc`, `calloc`, `realloc`, or `free` outside `src/core/`.**

```bash
grep -rn '\b\(malloc\|calloc\|realloc\|free\)[[:space:]]*(' src | grep -v '^src/core/'
```

must print nothing. `src/core/arena.c` is the one place that talks to the C
allocator; it uses `calloc`, checks every result, and guards size computations
with `seq_checked_mul` before the call
(`Google_C_Style_Guide_20260930.md` §7.3).

Each pipeline phase owns an arena. `src/cli/build.c` creates one per phase and
resets it between repair attempts, which is where the model pays off: a rejected
generation attempt leaves nothing behind.

### 2. Slices, not pointers

A `SeqStr` is `{const uint8_t *ptr; size_t len;}`. It is **not** NUL-terminated
unless a function's comment says so. Passing one to a `%s` format or to
`strlen` is a bug.

```c
/* Yes. */
seq_status seq_lexer_init(SEQ_MUT seq_lexer *lx, seq_str source);

/* No: the length is gone, and the caller's buffer may not be terminated. */
int seq_lexer_init(seq_lexer *lx, const char *source);
```

Use `seq_str_at` / `SEQ_VEC_AT` when an out-of-range index is a programmer
error - they abort, like Blood's trapping `v[i]`. Use `seq_str_try_at`, `SEQ_VEC_TRY_AT` when the
index comes from data, which in this project means almost always: model output,
`.seq` source, JSON, and `input/` are all attacker-controlled.

### 3. Errors

Every fallible function returns `SeqStatus`, marked `SEQ_NODISCARD`, with the
result in an out-parameter. Propagate with `SEQ_TRY`:

```c
seq_status seq_plan_load(SEQ_MUT seq_arena *arena, seq_str json,
                         SEQ_MUT seq_plan *out) {
  seq_json_value root;
  SEQ_TRY(seq_json_parse(arena, json, &root));
  SEQ_TRY(seq_plan_from_json(arena, &root, out));
  return kSeqOk;
}
```

Three error channels, and they do not overlap
(`Google_C_Style_Guide_20260930.md` §8, OWASP Error Handling cheat sheet,
ASVS V16):

| Situation | Mechanism |
| --- | --- |
| Bad input, I/O failure, a limit reached - anything a correct program can meet at run time | `SeqStatus`, reported to the user with a diagnostic |
| A violated invariant in `seqc`'s own logic | `SEQ_ASSERT` (debug builds) |
| A violated invariant that must still be caught in release, e.g. a bounds check | `SEQ_CHECK` (always on, aborts) |

Never `assert` on a runtime condition, never return a sentinel `int`, never use
`errno` as the channel across a module boundary, and never `setjmp`/`longjmp`.

### 4. Ownership annotations

Annotate every pointer parameter in a public header:

| Annotation | Meaning |
| --- | --- |
| `SEQ_BORROWED` | Callee reads it and must not retain it past the call. |
| `SEQ_MUT` | Callee may modify it; caller still owns it. |
| `SEQ_OWNED` | Callee takes responsibility for it. Rare - most lifetimes are the arena's. |

`SEQ_MOVE(x)` evaluates to `x` and sets `x` to `NULL`, so a moved-from variable
cannot be used by accident. For affine resources - file descriptors, the advisory
lock, a child process - use a `SEQ_LINEAR` handle, which poisons itself on move
and `SEQ_ASSERT`s on a double consume. The Landlock rule descriptors in
`src/support/process.c` are the motivating case: they must stay open until the
child exits (`docs/security.md#windows-drives-under-wsl`) and must be closed
exactly once.

### 5. Arithmetic

Every size computation that can overflow goes through `core/checked.h`:
`seq_checked_add`, `seq_checked_mul`, `seq_checked_to_int`. `-fwrapv` is on, so
signed overflow is defined rather than UB, and `-Wconversion`
`-Wsign-conversion` make implicit narrowing a build error.

An unchecked `count * sizeof(T)` passed to an allocator is the classic C heap
overflow; it is also the easiest thing for a model to emit.

### 6. Paths

All path construction goes through `core/path.h`. `seq_path_join` and
`seq_path_normalize` reject absolute paths, `..` components, empty components,
and backslashes, and filesystem access uses `openat` against a held directory
descriptor rather than a rebuilt string, so a path cannot be swapped between the
check and the use. This is the OWASP Path Traversal cheat sheet and ASVS V5
applied; the logic comes from the existing `IsSafeRelativePath`
(`src/support/util.hpp:61` in the C++ tree).

### 7. Collections

| Need | Use |
| --- | --- |
| A growable array of a known element type | `SEQ_VEC_DECLARE`, arena-backed |
| Text built up piece by piece | `SeqStrBuf` |
| A keyed lookup built at run time | `SEQ_MAP_DECLARE`, insertion-ordered |
| Set membership built at run time | `SeqStrSet`, the same implementation with a valueless payload |
| **A fixed table known at compile time** | **a sorted `static const SeqStr[]` and `seq_str_sorted_contains`** |

That last row is a real decision, not a detail. The five header allowlists and
forbidden-name tables in the C backend are fixed at compile time, and building
a hash map for them at startup would allocate, construct, and then answer
questions a binary search over rodata answers for free. This is the pattern the
Google C++ guide recommends for static collections, and it is why those tables
do not use `map.h`. `seq_str_sorted_is_ordered` checks the sortedness the
search relies on, so a hand-maintained list that falls out of order fails a
test rather than silently missing entries.

Note that a static table needs `SEQ_STR_INIT`, not `SEQ_STR_LIT`: the latter is
a compound literal, which is not a constant expression and so cannot initialize
anything with static storage duration.

Map iteration is in insertion order, always. Manifests and diagnostics have to
be byte-for-byte reproducible because the build cache key depends on them, and
hash order would make the output depend on the hash function.

### 8. No reference counting

There is no `Rc`, no `Arc`, no `shared_ptr`, and nothing resembling them. A
value's lifetime is its arena's lifetime. If a value must outlive its arena, copy
it into the longer-lived one and say so in the function comment. This follows
`rust.md` §"Avoid `Rc` and `Arc`" and Blood's zero-RC buffers.

`seqc` is single-threaded by design, which is what makes this affordable. If that
ever changes, this section is the first thing to revisit.

## Generated code

The model does not get `src/core/`. It gets the reduced, C17, self-contained
version in `runtime/include/seq_runtime.h`: `seq_buf`/`seq_slice` fat pointers, a
per-step arena, `seq_vec_*`, `seq_read_text`, checked `seq_parse_i64` /
`seq_parse_f64`, `seq_str_split`, `seq_fmt`, and bounds-checked
`seq_copy(dst, dst_cap, src)`.

Four layers hold generated C to the model, in increasing order of what they can
actually catch:

1. **Prompt.** The ownership rules are stated in the generation prompt. Weakest
   layer; a prompt is not an enforcement mechanism.
2. **Policy check.** `src/backends/c/c_backend.c` rejects `malloc`, `free`,
   `alloca`, `strcpy`, `strncpy`, `strcat`, `sprintf`, `gets`, `atoi`, `strtok`,
   `%s` in the `scanf` family, VLAs, `memcpy`/`memset`, casts that remove
   `const`, and raw pointer arithmetic. Each rejection names the `seq_*`
   replacement and feeds the existing bounded repair loop.
3. **Hardened compile.** `-Werror` across `-Wall -Wextra -Wpedantic
   -Wconversion -Wvla`, plus `-D_FORTIFY_SOURCE=3 -fstack-protector-strong
   -fstack-clash-protection -ftrivial-auto-var-init=zero -fwrapv`. A warning
   becomes a repair trigger.
4. **Sanitizer acceptance run.** Before the optimized binary is accepted, the
   same source is built again with `-fsanitize=address,undefined
   -fno-sanitize-recover=all` and run inside the sandbox against the project's
   inputs. A report fails the build and goes back as a repair request.

Layers 1-3 are syntactic and can be evaded. Layer 4 is the one that catches a
use-after-free, an out-of-bounds write, or a signed overflow in code that passed
every scan. Note the one relaxation it needs: ASan calls `fork`, so that single
run uses the build-style process policy - subprocesses permitted, network still
denied - instead of the run policy. It is recorded in `docs/security.md`.

None of this makes generated code *correct*. `README.md` says it plainly: a
program that compiles is not proof that it does what the request meant. These
layers make it memory-safe, which is a smaller claim and the only one this
project can support.

## Checklist for a ported module

- [ ] No `malloc`/`calloc`/`realloc`/`free` - the `grep` above is clean.
- [ ] Every fallible function returns `SEQ_MUST_USE seq_status`.
- [ ] Every pointer parameter in a public header is annotated.
- [ ] Every index that comes from data uses the checked accessor.
- [ ] Every size computation that can overflow uses `core/checked.h`.
- [ ] Every path goes through `core/path.h`.
- [ ] Functions acquiring more than one resource use a single `goto cleanup`.
- [ ] No VLA, no `alloca`, no `setjmp`, no cast away from `const`.
- [ ] `ctest` green on `dev` and `asan`; `cppcheck` clean.
- [ ] The `.cpp`/`.hpp` it replaces are deleted in the same commit.

## See also

- `docs/Google_C_Style_Guide_20260930.md` §5.1, §7, §8, §9.4 - normative style.
- `docs/security.md` - what the kernel enforces, which is separate from and
  stronger than anything here.
- `docs/runtime.md` - the published contract with generated code.
- `docs/standards.md` - where the external standards live.
