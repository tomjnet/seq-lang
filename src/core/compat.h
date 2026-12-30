/* Compiler and dialect compatibility for seqc's own C.
 *
 * seqc is C23. This header is the single place that knows what a given
 * compiler provides; code elsewhere uses the SEQ_* spellings below and never
 * tests __STDC_VERSION__ or a compiler macro directly.
 *
 * Support was measured, not assumed, on the reference toolchains with
 * -Wall -Wextra -Wpedantic -Werror:
 *
 *                        gcc 13.3   gcc 13.3   clang 18   clang 18
 *                        -std=c2x   -std=c17   -std=c23   -std=c17
 *   nullptr                 yes        no         yes        no
 *   bool/true/false         yes        no         yes        no
 *   static_assert(1 arg)    yes        no         yes        no
 *   typeof                  yes        no         yes        no
 *   [[nodiscard]]           yes        no         yes        no
 *   [[maybe_unused]]        yes        no         yes        no
 *   [[fallthrough]]         yes        no         yes        no
 *   enum E : type           yes        no         yes        no
 *   empty init {}           yes        no         yes        no
 *   __builtin_*_overflow    yes        yes        yes        yes
 *   warn_unused_result      yes        yes        yes        yes
 *   constexpr objects       yes        no         NO         no
 *   <stdckdint.h> ckd_*     NO         NO         yes        yes
 *   #embed                  NO         NO         NO         NO
 *
 * Why C23 is required rather than preferred: a C17 build loses nullptr, bool,
 * one-argument static_assert, typeof, and all three attributes at once, and
 * GCC additionally rejects a statement attribute after a case label in C17.
 * Emulating that much is a second dialect to test, not a fallback, so the
 * build requires -std=c23 or -std=c2x and stops otherwise. GCC 13 is the
 * floor, which is the minimum the README already documents.
 *
 * Two findings worth stating, because both invert the obvious guess:
 *
 *   - constexpr objects work on GCC 13.3 but NOT on Clang 18. The limiting
 *     compiler is Clang, not GCC. Do not use them.
 *   - ckd_add/ckd_sub/ckd_mul from <stdckdint.h> exist on Clang but not on
 *     GCC 13.3. Checked arithmetic uses __builtin_*_overflow, which every
 *     supported compiler has and which is pedantic-clean because those names
 *     are in the implementation namespace.
 *
 * Nothing here is used by runtime/ or by generated programs. Those are plain
 * C17 and have their own, smaller contract in runtime/include/seq_runtime.h.
 */
#ifndef SEQ_CORE_COMPAT_H_
#define SEQ_CORE_COMPAT_H_

/* seqc is C. No C++ belongs anywhere in this project, so a C++ compiler
 * reaching this header means a target was misconfigured. Say so here rather
 * than emitting puzzling errors later.
 *
 * An editor or language server that guesses C++ for a .h file will show this
 * as an error. Point it at build/dev/compile_commands.json, which the build
 * exports, and it will use the right language. */
#ifdef __cplusplus
#error "seqc is C, not C++. Check the target's LANGUAGES and compile_commands.json."
#endif

/* C23 is __STDC_VERSION__ 202311L. GCC 13's -std=c2x reports 202000L, which is
 * why this is a > comparison against C17 rather than an equality test. */
#if !defined(__STDC_VERSION__) || __STDC_VERSION__ <= 201710L
#error "seqc requires C23. Build with -std=c23 (clang 18, gcc 14+) or -std=c2x (gcc 13)."
#endif

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

#if defined(__GNUC__) || defined(__clang__)
#define SEQ_GNU 1
#else
#define SEQ_GNU 0
#endif

/* --- Attributes ----------------------------------------------------------- */

/* The result of a fallible function must never be dropped. Every function
 * returning seq_status carries this. */
#define SEQ_NODISCARD [[nodiscard]]
#define SEQ_MAYBE_UNUSED [[maybe_unused]]

/* Deliberate fall-through in a switch. Without it -Wimplicit-fallthrough,
 * which -Wextra enables, treats the case as a mistake. */
#define SEQ_FALLTHROUGH [[fallthrough]]

#define SEQ_NORETURN [[noreturn]]

#if SEQ_GNU
#define SEQ_PRINTF_LIKE(fmt_index, first_arg) \
  __attribute__((format(printf, fmt_index, first_arg)))
#define SEQ_UNLIKELY(cond) __builtin_expect(!!(cond), 0)
#else
#define SEQ_PRINTF_LIKE(fmt_index, first_arg)
#define SEQ_UNLIKELY(cond) (cond)
#endif

/* --- Ownership annotations ------------------------------------------------ */

/* These document what happens to a pointer parameter. C has no borrow checker,
 * so they are checked by the reader and the reviewer, not by the compiler.
 * Never claim in review that the compiler enforced one.
 *
 *   SEQ_BORROWED  callee reads it and must not retain it past the call
 *   SEQ_MUT       callee may modify it; the caller still owns it
 *   SEQ_OWNED     callee takes responsibility for it
 *
 * They expand to nothing. Their value is at the call site and in the header,
 * which is where the Google C++ guide asks for ownership to be visible.
 * See docs/memory-model.md. */
#define SEQ_BORROWED
#define SEQ_MUT
#define SEQ_OWNED

/* --- Checked arithmetic primitives ---------------------------------------- */

/* Thin wrappers over the builtins, used by core/checked.h. They live here so
 * that every dialect decision stays in one file. Each evaluates to true on
 * overflow and leaves *out unspecified in that case. */
#if SEQ_GNU
#define SEQ_ADD_OVERFLOW(a, b, out) __builtin_add_overflow((a), (b), (out))
#define SEQ_SUB_OVERFLOW(a, b, out) __builtin_sub_overflow((a), (b), (out))
#define SEQ_MUL_OVERFLOW(a, b, out) __builtin_mul_overflow((a), (b), (out))
#else
#error "seqc needs __builtin_*_overflow. Build with GCC or Clang."
#endif

/* --- Static assertions ----------------------------------------------------- */

/* C23 makes the message optional, but one is always supplied: a named
 * assertion reads better in the error output. */
#define SEQ_STATIC_ASSERT(cond, msg) static_assert(cond, msg)

SEQ_STATIC_ASSERT(sizeof(size_t) >= 4, "size_t is narrower than 32 bits");
SEQ_STATIC_ASSERT(sizeof(void *) >= 4, "pointers are narrower than 32 bits");
SEQ_STATIC_ASSERT(CHAR_BIT == 8, "char is not 8 bits");

/* --- Deliberately absent --------------------------------------------------- */

/* Do not add shims for these. The rule is to not use them at all.
 *
 *   constexpr objects    Clang 18 rejects them in -std=c23.
 *   #embed               No supported compiler implements it.
 *   auto type inference  Hides the type from the reader, which the style
 *                        guide discourages.
 *   <stdckdint.h>        Absent on GCC 13.3. Use SEQ_*_OVERFLOW above.
 *   VLAs                 Banned: stack overflow on untrusted sizes.
 *                        Google_C_Style_Guide 9.4, enforced by -Wvla.
 *   setjmp/longjmp       Not an error channel. Google_C_Style_Guide 8.
 */

#endif /* SEQ_CORE_COMPAT_H_ */
