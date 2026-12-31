#!/bin/bash
# The generated-code safety gate, end to end.
#
# Four defects are planted, one per layer that can catch one, and every one of
# them must stop the build. The point of running all four is that the layers
# are not interchangeable: a name scan cannot see a variable length array, a
# compiler cannot see a five-into-four write that is in bounds for the array it
# names, and nothing but a sanitizer can see signed overflow. A gate that only
# caught the first would look like it worked.
#
# The control at the end matters as much: a correct program must still build
# and publish with the whole gate on, or the gate is a build breaker rather
# than a safety net.
. "$SEQ_INTEGRATION/lib.sh"

project unsafe files
PLAN="$W/unsafe/plan.json"
TESTS="$W/unsafe/tests.c"

# --- 1. A forbidden name: caught by the policy scan, before any compile. -----
# Three attempts, all the same source, so the build is rejected rather than
# repaired into something that happens to pass.
script unsafe-malloc --plan "$PLAN" \
  --generate "$W/unsafe/steps_malloc.c" "$W/unsafe/steps_malloc.c" \
  "$W/unsafe/steps_malloc.c" --test "$TESTS"
seqc src/main.seq
expect_status 5
expect_out "[policy]   rejected the generated source"
expect_out "'malloc' is not memory safe"
expect_out "a fixed-size local or file-scope array"
expect_out "'strcpy' is not memory safe"
expect_out "seq_buf_append"
expect_err "was not accepted after 3 attempt(s)"
expect_no_file output/temp/unsafe.bin

# The policy runs before the compiler, so no compile happened at all.
RUN=$(latest_run)
expect_file "${RUN}attempts/generate-1/policy.log"
if [ -e "${RUN}attempts/generate-1/gcc.log" ]; then
  fail "the compiler ran on source the policy had already rejected"
fi

# --- 2. A variable length array: no forbidden name, rejected by the compiler.
reset_model_calls
script unsafe-vla --plan "$PLAN" \
  --generate "$W/unsafe/steps_vla.c" "$W/unsafe/steps_vla.c" \
  "$W/unsafe/steps_vla.c" --test "$TESTS"
seqc --rebuild src/main.seq
expect_status 5
expect_err "was not accepted after 3 attempt(s)"
RUN=$(latest_run)
# The policy scan passed it: a VLA has no name to match on, which is why the
# compiler is the layer that catches this one.
if grep -q "not memory safe" "${RUN}attempts/generate-1/policy.log" 2>/dev/null
then
  fail "the policy scan claimed to catch a variable length array"
fi
grep -qi "variable.length array\|variable-length array\|vla" \
  "${RUN}attempts/generate-1/sanitize-build.log" \
  "${RUN}attempts/generate-1/gcc.log" ||
  fail "the compiler did not report the variable length array"

# --- 3. A buffer overrun: compiles cleanly, caught by the sanitizer run. -----
reset_model_calls
script unsafe-overrun --plan "$PLAN" \
  --generate "$W/unsafe/steps_overrun.c" "$W/unsafe/steps_overrun.c" \
  "$W/unsafe/steps_overrun.c" --test "$TESTS"
seqc --rebuild src/main.seq
expect_status 5
expect_out "[compile]  ok"
expect_out "[link]     ok"
expect_out "a memory error was reported"
expect_err "was not accepted after 3 attempt(s)"
expect_no_file output/total.txt
RUN=$(latest_run)
# Either sanitizer may be the one that sees it: a constant index past the end
# of an array whose size the compiler knows is a UBSan bounds error, while a
# computed one is an ASan global-buffer-overflow. The gate does not care which.
grep -qE "AddressSanitizer|runtime error:" \
  "${RUN}attempts/generate-1/sanitize-run.log" ||
  fail "no sanitizer report was recorded"
# The acceptance run has its own staging directory: what it wrote must never
# be mistaken for the output of the run that counts.
expect_file "${RUN}attempts/generate-1/sanitize-staging/numbers.txt"

# --- 4. Signed overflow: caught by the undefined-behaviour sanitizer. --------
reset_model_calls
script unsafe-overflow --plan "$PLAN" \
  --generate "$W/unsafe/steps_overflow.c" "$W/unsafe/steps_overflow.c" \
  "$W/unsafe/steps_overflow.c" --test "$TESTS"
seqc --rebuild src/main.seq
expect_status 5
expect_out "[compile]  ok"
expect_out "a memory error was reported"
expect_err "was not accepted after 3 attempt(s)"
RUN=$(latest_run)
grep -q "runtime error:" "${RUN}attempts/generate-1/sanitize-run.log" ||
  fail "no undefined-behaviour report was recorded"

# --- The repair path: a bad first attempt, a good second one. ----------------
# The sanitizer report goes back to the model as a repair request, so a defect
# the model can fix does not fail the build.
reset_model_calls
script unsafe-repaired --plan "$PLAN" \
  --generate "$W/unsafe/steps_overrun.c" "$W/files/steps.c" --test "$TESTS"
seqc --rebuild src/main.seq
expect_status 0
expect_out "a memory error was reported"
expect_out "[repair]   attempt 2 of 3"
expect_out "[sanitize] ok"
expect_model_calls "plan generate repair test"
expect_content output/total.txt 15

# The repair prompt carried the sanitizer report, so the model was told what
# was wrong rather than only that something was.
RUN=$(latest_run)
grep -qE "AddressSanitizer|runtime error:" \
  "${RUN}attempts/generate-2.request.json" ||
  fail "the repair request did not carry the sanitizer report"

# --- The control: a correct program builds with the whole gate on. -----------
reset_model_calls
script control --plan "$PLAN" --generate "$W/files/steps.c" --test "$TESTS"
seqc --rebuild src/main.seq
expect_status 0
expect_out "[policy]   ok"
expect_out "[sanitize] ok"
expect_content output/total.txt 15
expect_model_calls "plan generate test"

# --- The gate can be turned off, and says so by its absence. -----------------
# Recorded rather than endorsed: build.sanitize_acceptance=false accepts a
# binary nothing has checked for memory errors.
reset_model_calls
script unchecked --plan "$PLAN" \
  --generate "$W/unsafe/steps_overrun.c" --test "$TESTS"
seqc --rebuild --set build.sanitize_acceptance=false src/main.seq
expect_status 0
if grep -q "sanitize" "$OUT"; then
  fail "the acceptance run happened with build.sanitize_acceptance=false"
fi
expect_model_calls "plan generate test"

echo "memory_safety: ok"
