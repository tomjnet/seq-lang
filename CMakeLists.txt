cmake_minimum_required(VERSION 3.28)

project(seq-lang
  VERSION 0.1.0
  DESCRIPTION "Seq workflow language and its compiler, seqc"
  # CXX is here only for the C++ that has not been ported yet. No C++ belongs
  # in this project; M12 removes the language entirely. Do not add a C++
  # target. See docs/decisions.md, "C port gate".
  LANGUAGES C CXX)

# Let clangd and clang-tidy see the real flags, including the C dialect and the
# include paths. Without this a language server guesses C++ for a .h file and
# reports the #error in src/core/compat.h as a real failure.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# C++20, for the not-yet-ported files only.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# The project does not use C++20 modules; skip the per-file dependency scan.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(SEQ_SANITIZE "Build seqc with address and undefined-behavior sanitizers" OFF)
option(SEQ_UBSAN_ONLY "Build seqc with the undefined-behavior sanitizer only" OFF)
# Off by default on purpose: install.sh builds from source on machines whose
# compiler is newer than the one this was developed against, and a brand new
# warning must not stop someone installing. The dev, asan, and ubsan presets
# and CI all turn it on.
option(SEQ_WERROR "Treat warnings as errors" OFF)

# --- C dialect ----------------------------------------------------------------
# seqc is C23. src/core/compat.h explains why there is no C17 fallback: a C17
# build loses nullptr, bool, one-argument static_assert, typeof, and all three
# standard attributes at once. Clang 18 spells it c23; GCC 13 spells it c2x.
include(CheckCCompilerFlag)
set(SEQ_C_DIALECT_FLAG "")
foreach(candidate c23 c2x)
  if(NOT SEQ_C_DIALECT_FLAG)
    check_c_compiler_flag("-std=${candidate}" SEQ_HAVE_STD_${candidate})
    if(SEQ_HAVE_STD_${candidate})
      set(SEQ_C_DIALECT_FLAG "-std=${candidate}")
    endif()
  endif()
endforeach()
if(NOT SEQ_C_DIALECT_FLAG)
  message(FATAL_ERROR
    "seqc requires C23. No tested dialect flag was accepted by "
    "${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}; GCC 13 or Clang 18 "
    "or newer is needed.")
endif()
message(STATUS "Seq C dialect: ${SEQ_C_DIALECT_FLAG}")

# Versions reported by `seqc --version` and recorded in seq.lock (docs/).
set(SEQ_GRAMMAR_VERSION 1)
set(SEQ_PROMPT_VERSION 1)

set(SEQ_GIT_COMMIT "unknown")
find_package(Git QUIET)
if(GIT_FOUND)
  execute_process(
    COMMAND "${GIT_EXECUTABLE}" rev-parse --short HEAD
    WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    OUTPUT_VARIABLE seq_git_commit
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET
    RESULT_VARIABLE seq_git_result)
  if(seq_git_result EQUAL 0 AND seq_git_commit)
    set(SEQ_GIT_COMMIT "${seq_git_commit}")
  endif()
endif()

configure_file(
  cmake/version.hpp.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/seq/version.hpp"
  @ONLY)

# The build tree mirrors the install layout, so seqc runs from either:
#   bin/seqc
#   lib/seqc/include/seq_runtime.h
#   lib/seqc/lib/libseqrt.a
#   lib/seqc/templates/{gitignore,Makefile}.template
# seqc finds lib/seqc relative to its own location (or through SEQC_HOME).
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(SEQ_HOME_DIR "${CMAKE_BINARY_DIR}/lib/seqc")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(SEQ_TARGET_LINUX ON)
else()
  set(SEQ_TARGET_LINUX OFF)
  message(STATUS
    "Seq targets Linux x86_64. On this platform seqc can scaffold, check, "
    "and clean projects, but cannot build or run them.")
endif()

# Compile settings shared by the compiler's own C++ targets.
add_library(seq_options INTERFACE)
target_include_directories(seq_options INTERFACE
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
if(MSVC)
  target_compile_options(seq_options INTERFACE /W4 /permissive- /utf-8)
  target_compile_definitions(seq_options INTERFACE _CRT_SECURE_NO_WARNINGS NOMINMAX)
else()
  target_compile_options(seq_options INTERFACE -Wall -Wextra -Wpedantic)
endif()

# Compile settings for the project's own C. This is deliberately a separate
# target from seq_options: the strict set below, in particular -Wconversion,
# does not pass on the C++ that is still being ported, and weakening it to
# suit code that is on its way out would defeat the point. Every new C target
# links this; nothing adds a warning flag of its own.
add_library(seq_c_options INTERFACE)
target_include_directories(seq_c_options INTERFACE
  "${CMAKE_CURRENT_BINARY_DIR}/generated"
  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(seq_c_options INTERFACE
  ${SEQ_C_DIALECT_FLAG}
  -Wall -Wextra -Wpedantic
  # Silent narrowing and sign flips are how a length becomes an overflow.
  -Wconversion -Wsign-conversion
  -Wshadow
  # Casting away const breaks the SEQ_BORROWED contract.
  -Wcast-qual -Wcast-align
  # A missing prototype means an unchecked call; both are errors in C.
  -Wstrict-prototypes -Wmissing-prototypes -Wold-style-definition
  # Banned by Google_C_Style_Guide 9.4: stack overflow on untrusted sizes.
  -Wvla
  -Wwrite-strings -Wdouble-promotion -Wformat=2 -Wundef
  -Wswitch-enum -Wredundant-decls)
if(SEQ_WERROR)
  target_compile_options(seq_c_options INTERFACE -Werror)
endif()

# --- Hardening ----------------------------------------------------------------
# Applied to seqc itself. _FORTIFY_SOURCE needs an optimizing build, so the
# whole set is gated on a non-Debug configuration rather than applied blindly
# and producing a warning in every Debug build. All of these were checked
# against GCC 13.3 and Clang 18.
add_library(seq_hardening INTERFACE)
if(NOT MSVC)
  target_compile_options(seq_hardening INTERFACE
    -fstack-protector-strong
    -fstack-clash-protection
    -fcf-protection
    # Uninitialized locals read as zero rather than as whatever was on the
    # stack, which turns a class of bug into a deterministic one.
    -ftrivial-auto-var-init=zero
    # seqc parses untrusted bytes; type-punning optimizations are not worth
    # the risk, and signed overflow is defined rather than undefined.
    -fno-strict-aliasing
    -fwrapv
    "$<$<NOT:$<CONFIG:Debug>>:-D_FORTIFY_SOURCE=3>")
  target_link_options(seq_hardening INTERFACE
    -Wl,-z,relro,-z,now -Wl,-z,noexecstack)
endif()

# Sanitizers apply to seqc and its tests only. The runtime library is linked
# into generated programs and must stay free of sanitizer dependencies.
if(SEQ_SANITIZE AND SEQ_UBSAN_ONLY)
  message(FATAL_ERROR "Set either SEQ_SANITIZE or SEQ_UBSAN_ONLY, not both.")
endif()
if(SEQ_SANITIZE OR SEQ_UBSAN_ONLY)
  if(MSVC)
    message(WARNING "Sanitizers are only supported with GCC and Clang; ignoring.")
  else()
    if(SEQ_SANITIZE)
      set(seq_sanitizers address,undefined)
    else()
      set(seq_sanitizers undefined)
    endif()
    foreach(target seq_options seq_c_options)
      target_compile_options(${target} INTERFACE
        -fsanitize=${seq_sanitizers} -fno-omit-frame-pointer
        -fno-sanitize-recover=undefined)
      target_link_options(${target} INTERFACE -fsanitize=${seq_sanitizers})
    endforeach()
  endif()
endif()

set(seq_core_sources
  src/backends/c/c_backend.cpp
  src/cache/cache.cpp
  src/cli/build.cpp
  src/cli/commands.cpp
  src/execution/execution.cpp
  src/lexer/lexer.cpp
  src/model/fake_adapter.cpp
  src/model/llama_server_adapter.cpp
  src/model/model.cpp
  src/model/pull.cpp
  src/parser/parser.cpp
  src/planner/planner.cpp
  src/project/project.cpp
  src/support/config.cpp
  src/support/diagnostics.cpp
  src/support/json.cpp
  src/support/sha256.cpp
  src/support/util.cpp
  src/toolchain/toolchain.cpp
  src/validation/validator.cpp)
if(SEQ_TARGET_LINUX)
  list(APPEND seq_core_sources src/support/process_linux.cpp)
else()
  list(APPEND seq_core_sources src/support/process_stub.cpp)
endif()

# The safe-C substrate. Everything ported from C++ is built on this, and it is
# the only part of src/ allowed to call the C allocator. Built with the strict
# C warning set rather than the looser C++ one.
add_library(seq_core STATIC
  src/core/arena.c
  src/core/io.c
  src/core/map.c
  src/core/panic.c
  src/core/path.c
  src/core/result.c
  src/core/str.c
  src/core/vec.c
  src/lexer/lexer.c
  src/parser/parser.c
  src/validation/validator.c
  src/support/config.c
  src/support/diagnostics.c
  src/support/json.c
  src/support/sha256.c
  src/support/util.c)
target_link_libraries(seq_core PUBLIC seq_c_options PRIVATE seq_hardening)
set_target_properties(seq_core PROPERTIES C_EXTENSIONS OFF)

add_library(seqcore STATIC ${seq_core_sources})
target_link_libraries(seqcore PUBLIC seq_options PRIVATE seq_hardening)

add_executable(seqc src/cli/main.cpp)
target_link_libraries(seqc PRIVATE seqcore seq_hardening)

# The two project templates have a single source in docs/. They are copied
# byte for byte; `seqc new` and every build read them from lib/seqc/templates.
configure_file(docs/gitignore.template
  "${SEQ_HOME_DIR}/templates/gitignore.template" COPYONLY)
configure_file(docs/Makefile.template
  "${SEQ_HOME_DIR}/templates/Makefile.template" COPYONLY)

# Runtime library linked into every generated program. Plain C17, always
# optimized, independent of the build type of seqc itself.
if(SEQ_TARGET_LINUX)
  add_library(seqrt STATIC
    runtime/src/seq_chart.c
    runtime/src/seq_font.c
    runtime/src/seq_png.c
    runtime/src/seq_runtime.c)
  target_include_directories(seqrt PUBLIC runtime/include)
  set_target_properties(seqrt PROPERTIES
    C_STANDARD 17
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
    ARCHIVE_OUTPUT_DIRECTORY "${SEQ_HOME_DIR}/lib")
  target_compile_options(seqrt PRIVATE -O2 -Wall -Wextra -Wpedantic)
  configure_file(runtime/include/seq_runtime.h
    "${SEQ_HOME_DIR}/include/seq_runtime.h" COPYONLY)
  add_dependencies(seqc seqrt)
endif()

include(GNUInstallDirs)
install(TARGETS seqc RUNTIME DESTINATION bin)
install(FILES docs/gitignore.template docs/Makefile.template
  DESTINATION lib/seqc/templates)
if(SEQ_TARGET_LINUX)
  install(TARGETS seqrt ARCHIVE DESTINATION lib/seqc/lib)
  install(FILES runtime/include/seq_runtime.h DESTINATION lib/seqc/include)
endif()
install(FILES LICENSE THIRD_PARTY_NOTICES.md README.md
  DESTINATION share/doc/seqc)

# Release tarball: `cpack` in the build directory writes
# seqc-<version>-Linux-x86_64.tar.gz and its SHA-256 checksum file.
set(CPACK_GENERATOR TGZ)
set(CPACK_PACKAGE_NAME seqc)
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_FILE_NAME
  "seqc-${PROJECT_VERSION}-${CMAKE_SYSTEM_NAME}-${CMAKE_SYSTEM_PROCESSOR}")
set(CPACK_PACKAGE_CHECKSUM SHA256)
set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
include(CPack)

include(CTest)
if(BUILD_TESTING)
  add_subdirectory(tests)
endif()
