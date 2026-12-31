# Deterministic test suites. None of them needs a model or a network: model
# responses come from the scripted fake adapter, and generated tests are built
# against the project's own C harness in runtime/include/seq_test.h.
#
#   cli.*          smoke tests of the command line
#   core.*         the safe-C substrate and the toolchain contract
#   support.*      sha256, util, diagnostics, json, config
#   frontend.*     lexer, parser, validator
#   project.*      project paths, inputs, cache, toolchain discovery
#   model.*        seq.lock, artifact resolution, both adapters
#   backend.*      plan validation, prompts, the hygiene and safety policy
#   execution.*    step records, abnormal endings, publishing
#   runtime.*      the C runtime library, tested directly in C
#   security       denied-access tests of the sandbox (Linux)
#   integration.*  the whole pipeline, driven through seqc (Linux)

string(REPLACE "." "\\." seq_version_regex "${PROJECT_VERSION}")

add_test(NAME cli.version COMMAND seqc --version)
set_tests_properties(cli.version PROPERTIES
  PASS_REGULAR_EXPRESSION "seqc ${seq_version_regex}")

add_test(NAME cli.help COMMAND seqc --help)
set_tests_properties(cli.help PROPERTIES
  PASS_REGULAR_EXPRESSION "Usage:")

add_test(NAME cli.unknown_command COMMAND seqc frobnicate)
set_tests_properties(cli.unknown_command PROPERTIES WILL_FAIL TRUE)

# The shipped examples must stay valid workflows.
foreach(example hello top3Company)
  add_test(NAME examples.${example}
    COMMAND seqc check "${PROJECT_SOURCE_DIR}/examples/${example}/src/main.seq")
  set_tests_properties(examples.${example} PROPERTIES
    PASS_REGULAR_EXPRESSION "name:    ${example}")
endforeach()

# --- Core substrate -----------------------------------------------------------
# Checks the toolchain contract in src/core/compat.h. Most of what that header
# provides can only fail at compile time, so the build of this target is as
# much of the test as its exit status.

add_executable(seq_compat_test core/compat_test.c)
target_link_libraries(seq_compat_test PRIVATE seq_c_options)
add_test(NAME core.compat COMMAND seq_compat_test)
set_tests_properties(core.compat PROPERTIES
  PASS_REGULAR_EXPRESSION "all checks passed")

add_executable(seq_core_test core/core_test.c)
target_link_libraries(seq_core_test PRIVATE seq_core)
# The trapping accessors abort by design, so asserting that they trap needs a
# panic hook that longjmps out. GCC then warns that locals live across the
# setjmp might be clobbered. The only state read after the jump is a global,
# so the warning does not apply here; it is disabled for this target alone
# rather than project-wide.
# -Wclobbered is GCC-only; Clang rejects the flag outright under -Werror.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
  target_compile_options(seq_core_test PRIVATE -Wno-clobbered)
endif()

add_executable(seq_sha256_test core/sha256_test.c)
target_link_libraries(seq_sha256_test PRIVATE seq_core)
# Writes its one fixture file into the binary directory, which always exists,
# so this needs no setup fixture and cannot be ordered before one.
add_test(NAME support.sha256
  COMMAND seq_sha256_test "${CMAKE_CURRENT_BINARY_DIR}")
set_tests_properties(support.sha256 PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

add_executable(seq_support_test core/support_test.c)
target_link_libraries(seq_support_test PRIVATE seq_core)
add_test(NAME support.layer COMMAND seq_support_test)
set_tests_properties(support.layer PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

add_executable(seq_lexer_test core/lexer_test.c)
target_link_libraries(seq_lexer_test PRIVATE seq_core)
add_test(NAME frontend.lexer COMMAND seq_lexer_test)
set_tests_properties(frontend.lexer PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

add_executable(seq_parser_test core/parser_test.c)
target_link_libraries(seq_parser_test PRIVATE seq_core)
add_test(NAME frontend.parser COMMAND seq_parser_test)
set_tests_properties(frontend.parser PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

add_executable(seq_validator_test core/validator_test.c)
target_link_libraries(seq_validator_test PRIVATE seq_core)
add_test(NAME frontend.validator COMMAND seq_validator_test)
set_tests_properties(frontend.validator PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# Project, cache, and toolchain. Between M6 and M9 the shipping seqc still runs
# the C++ path, so the integration suite does not reach any of this and these
# tests are the only thing that proves it. They need a writable directory and
# the installed runtime and templates, so they are ordered after the
# project.prepare fixture below.
add_executable(seq_project_test core/project_test.c)
target_link_libraries(seq_project_test PRIVATE seq_core)
target_compile_definitions(seq_project_test PRIVATE
  SEQ_TEST_HOME_DIR="${SEQ_HOME_DIR}")
if(SEQ_TARGET_LINUX)
  add_dependencies(seq_project_test seqrt)
endif()

set(seq_project_work "${CMAKE_CURRENT_BINARY_DIR}/project-work")
add_test(NAME project.prepare
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${seq_project_work}")
add_test(NAME project.prepare_mkdir
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${seq_project_work}/model")
add_test(NAME project.prepare_mkdir2
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${seq_project_work}/execution")
add_test(NAME project.layer COMMAND seq_project_test "${seq_project_work}")
set_tests_properties(project.prepare PROPERTIES FIXTURES_SETUP seq_project_dir)
set_tests_properties(project.prepare_mkdir PROPERTIES
  FIXTURES_SETUP seq_project_dir DEPENDS project.prepare)
set_tests_properties(project.prepare_mkdir2 PROPERTIES
  FIXTURES_SETUP seq_project_dir DEPENDS project.prepare)
set_tests_properties(project.layer PROPERTIES
  FIXTURES_REQUIRED seq_project_dir
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# Execution: step records, abnormal endings, the run policy, and publishing.
add_executable(seq_execution_test core/execution_test.c)
target_link_libraries(seq_execution_test PRIVATE seq_core)
add_test(NAME execution.layer
  COMMAND seq_execution_test "${seq_project_work}/execution")
set_tests_properties(execution.layer PROPERTIES
  FIXTURES_REQUIRED seq_project_dir
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# Model layer. Shares the project-work fixture directory; the test points
# XDG_CACHE_HOME inside it so that it never reads or writes the developer's
# real model cache.
add_executable(seq_model_test core/model_test.c)
target_link_libraries(seq_model_test PRIVATE seq_core)
add_test(NAME model.layer COMMAND seq_model_test "${seq_project_work}/model")
set_tests_properties(model.layer PROPERTIES
  FIXTURES_REQUIRED seq_project_dir
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# Planner and C backend. The plan-validation and hygiene-scan rejection lists
# carry the weight here; both read model output.
add_executable(seq_backend_test core/backend_test.c)
target_link_libraries(seq_backend_test PRIVATE seq_core)
add_test(NAME backend.layer COMMAND seq_backend_test)
set_tests_properties(backend.layer PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# --- Fuzz targets -------------------------------------------------------------
# Each target is an LLVMFuzzerTestOneInput function asserting properties that
# hold for every input. It is built two ways.
#
#   seq_fuzzcheck_*  always, driven over a fixed corpus plus every one- and
#                    two-byte input, and registered with ctest. libFuzzer
#                    supplies inputs, not properties, so the properties are
#                    worth checking on every build. This also keeps them
#                    checked on machines without Clang's sanitizer runtime,
#                    which is not installed by default.
#
#   seq_fuzz_*       in the fuzz preset only, linked against libFuzzer for
#                    actual input generation. Not registered with ctest: a
#                    fuzz run has a time budget rather than an end.
#
# Both read the same entry point, so a crash file from the second replays
# through the first.

set(seq_fuzz_targets utf8 path json source config)

# seq_core carries the whole compiler, so utf8 and path link more than they
# need. A per-target source list would be exact and would need editing with
# every new target, which is a worse trade for a test binary.
foreach(fuzz_target ${seq_fuzz_targets})
  add_executable(seq_fuzzcheck_${fuzz_target}
    fuzz/fuzz_${fuzz_target}.c
    fuzz/fuzz_driver.c)
  target_link_libraries(seq_fuzzcheck_${fuzz_target} PRIVATE seq_core)
  add_test(NAME fuzz.${fuzz_target} COMMAND seq_fuzzcheck_${fuzz_target})
  set_tests_properties(fuzz.${fuzz_target} PROPERTIES
    PASS_REGULAR_EXPRESSION "all properties held")
endforeach()

if(SEQ_FUZZ)
  if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR
      "SEQ_FUZZ needs Clang for libFuzzer; got ${CMAKE_C_COMPILER_ID}. "
      "Use the fuzz preset, which selects it.")
  endif()
  # Clang accepts -fsanitize=fuzzer and then fails at link time if its runtime
  # archives are absent, which is a package the compiler does not bring with
  # it. Probing here turns "cannot find libclang_rt.asan-x86_64.a" after a full
  # build into one line naming the package to install.
  include(CheckCSourceCompiles)
  set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer,address,undefined")
  check_c_source_compiles(
    "#include <stddef.h>\n#include <stdint.h>\nint LLVMFuzzerTestOneInput(const uint8_t *d, size_t n);\nint LLVMFuzzerTestOneInput(const uint8_t *d, size_t n) { (void)d; (void)n; return 0; }\n"
    SEQ_HAVE_FUZZER_RUNTIME)
  unset(CMAKE_REQUIRED_FLAGS)
  if(NOT SEQ_HAVE_FUZZER_RUNTIME)
    message(FATAL_ERROR
      "SEQ_FUZZ needs Clang's sanitizer runtime, which is not installed: "
      "install the libclang-rt package matching this Clang "
      "(libclang-rt-18-dev for Clang 18). The "
      "property checks in the seq_fuzzcheck_* targets run without it in every "
      "other preset.")
  endif()
  foreach(fuzz_target ${seq_fuzz_targets})
    add_executable(seq_fuzz_${fuzz_target} fuzz/fuzz_${fuzz_target}.c)
    target_link_libraries(seq_fuzz_${fuzz_target} PRIVATE seq_core)
    # Sanitizers are part of the point: libFuzzer finds the input, ASan and
    # UBSan say what went wrong with it.
    target_compile_options(seq_fuzz_${fuzz_target} PRIVATE
      -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=all)
    target_link_options(seq_fuzz_${fuzz_target} PRIVATE
      -fsanitize=fuzzer,address,undefined)
  endforeach()
endif()
# The I/O tests need a writable directory. It is created fresh so a stale
# sample file from an earlier run cannot make a failing test pass.
set(seq_core_work "${CMAKE_CURRENT_BINARY_DIR}/core-work")
add_test(NAME core.prepare
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${seq_core_work}")
add_test(NAME core.prepare_mkdir
  COMMAND "${CMAKE_COMMAND}" -E make_directory "${seq_core_work}")
add_test(NAME core.substrate COMMAND seq_core_test "${seq_core_work}")
set_tests_properties(core.prepare PROPERTIES FIXTURES_SETUP seq_core_dir)
set_tests_properties(core.prepare_mkdir PROPERTIES
  FIXTURES_SETUP seq_core_dir DEPENDS core.prepare)
set_tests_properties(core.substrate PROPERTIES
  FIXTURES_REQUIRED seq_core_dir
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# The former `unit` suite was five C++ files over the C++ compiler. M9 deleted
# it: every case it carried now lives in one of the C suites above, which test
# the same behaviour against the C implementation.
#
#   test_language.cpp   -> frontend.lexer, frontend.parser, frontend.validator
#   test_support.cpp    -> support.layer, support.sha256
#   test_backend.cpp    -> backend.layer
#   test_pipeline.cpp   -> project.layer, model.layer, backend.layer,
#                          execution.layer

if(NOT SEQ_TARGET_LINUX)
  return()
endif()

find_package(Python3 COMPONENTS Interpreter)

# --- Runtime library ----------------------------------------------------------

add_executable(seq_runtime_test runtime/runtime_test.c)
target_link_libraries(seq_runtime_test PRIVATE seqrt m)
set_target_properties(seq_runtime_test PROPERTIES
  C_STANDARD 17 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(seq_runtime_test PRIVATE -Wall -Wextra -Wpedantic)

set(seq_runtime_work "${CMAKE_CURRENT_BINARY_DIR}/runtime-work")
add_test(NAME runtime.prepare
  COMMAND "${CMAKE_COMMAND}" -E rm -rf "${seq_runtime_work}")
add_test(NAME runtime.supervised
  COMMAND seq_runtime_test supervised "${seq_runtime_work}")
add_test(NAME runtime.manual
  COMMAND seq_runtime_test manual "${seq_runtime_work}-manual")
set_tests_properties(runtime.prepare PROPERTIES FIXTURES_SETUP seq_runtime_dir)
set_tests_properties(runtime.supervised PROPERTIES
  FIXTURES_REQUIRED seq_runtime_dir
  FIXTURES_SETUP seq_runtime_charts)
if(Python3_FOUND)
  # The PNG encoder is written for this project, so its output is decoded
  # here by an independent implementation.
  add_test(NAME runtime.png_decodes
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/check_png.py"
            "${seq_runtime_work}/out/charts/top.png" 800 480 3)
  add_test(NAME runtime.png_decodes_many
    COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/runtime/check_png.py"
            "${seq_runtime_work}/out/many.png" 800 480 6)
  set_tests_properties(runtime.png_decodes runtime.png_decodes_many PROPERTIES
    FIXTURES_REQUIRED seq_runtime_charts)
endif()

# --- Sandbox ------------------------------------------------------------------

add_executable(seq_sandbox_probe security/sandbox_probe.c)
target_link_options(seq_sandbox_probe PRIVATE -static)
set_target_properties(seq_sandbox_probe PROPERTIES
  C_STANDARD 17 C_STANDARD_REQUIRED ON)

add_executable(seq_sandbox_tests security/sandbox_test.c)
target_link_libraries(seq_sandbox_tests PRIVATE seq_core)
target_compile_definitions(seq_sandbox_tests PRIVATE
  SEQ_PROBE_PATH="$<TARGET_FILE:seq_sandbox_probe>"
  SEQ_TEST_HOME_DIR="${SEQ_HOME_DIR}")
add_dependencies(seq_sandbox_tests seq_sandbox_probe seqrt)
add_test(NAME security COMMAND seq_sandbox_tests)
set_tests_properties(security PROPERTIES
  PASS_REGULAR_EXPRESSION "all [0-9]+ checks passed")

# --- Integration --------------------------------------------------------------

if(NOT Python3_FOUND)
  message(STATUS "python3 not found: integration tests are not registered.")
  return()
endif()

set(seq_integration_tests
  check
  hello
  cache
  repair
  generated_tests
  outputs
  failures
  model_errors
  prerequisites
  housekeeping
  model_pull
  llama_server
  memory_safety)

foreach(name ${seq_integration_tests})
  add_test(NAME integration.${name}
    COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/integration/${name}.sh")
  # Generous: a build tree on a slow filesystem, such as a Windows drive
  # under WSL, takes several minutes for the larger tests.
  set_tests_properties(integration.${name} PROPERTIES
    TIMEOUT 1200
    SKIP_RETURN_CODE 77
    ENVIRONMENT "SEQC=$<TARGET_FILE:seqc>;SEQ_FIXTURES=${CMAKE_CURRENT_SOURCE_DIR}/fixtures;SEQ_INTEGRATION=${CMAKE_CURRENT_SOURCE_DIR}/integration;SEQ_SOURCE_DIR=${PROJECT_SOURCE_DIR};SEQ_WORK=${CMAKE_CURRENT_BINARY_DIR}/integration-work/${name};PYTHON=${Python3_EXECUTABLE}")
endforeach()
