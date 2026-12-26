cmake_minimum_required(VERSION 3.13)

project(scarab C CXX ASM)

# Always emit build/<mode>/compile_commands.json. Consumed by:
#   - clangd / VS Code / any LSP-based editor for accurate include resolution.
#   - scarab-infra's `./sci --lint-scarab` (clang-tidy needs it to parse TUs).
#   - iwyu, clang-check, and other static analyzers.
# Cost is a single JSON file; does not affect compilation.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Compiler cache where installed (scarab-infra's build images); keyed on content, so checkouts share it.
# Not for in_pin: ccache's preprocessor run fails under the Pin kit's gcc specs (stddef.h not found).
find_program(SCARAB_CCACHE ccache)
if(SCARAB_CCACHE AND NOT SCARAB_IN_PIN)
  set(CMAKE_C_COMPILER_LAUNCHER ${SCARAB_CCACHE})
  set(CMAKE_CXX_COMPILER_LAUNCHER ${SCARAB_CCACHE})
endif()

option(SCARAB_ENABLE_LTO "Link-time optimization for the scarab executable" ON)
# Scarab linked into the PIN tool (pin/pin_exec/in_pin.cc, make in_pin): a static library of
# position-independent code, built with the Pin kit's runtime compilers, instead of the executable.
option(SCARAB_IN_PIN "Build scarab as a library for the PIN tool" OFF)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# HAS_LZ4: lz4_file_reader dispatch for .trace.lz4 memtraces (lz4 is already
# linked into the drmemtrace libs; lz4_istream.h hard-errors without this).
set(flags_lz4 "-DHAS_LZ4")

if(SCARAB_IN_PIN)
  # Scarab runs inside the PIN tool here, so build it like other tool code: 
  # the Pin kit's makefile.unix.config adds -fno-stack-protector to every tool object
  add_compile_options(-fPIC -DSCARAB_IN_PIN -fno-stack-protector -Wno-error=array-bounds)
  # PIN's runtime has no system include path; boost is header-only, so expose just its directory
  find_path(SCARAB_BOOST_INCLUDE boost/version.hpp PATHS /usr/include /usr/local/include NO_DEFAULT_PATH REQUIRED)
  file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/in_pin_include)
  file(CREATE_LINK ${SCARAB_BOOST_INCLUDE}/boost ${CMAKE_BINARY_DIR}/in_pin_include/boost SYMBOLIC)
  include_directories(SYSTEM ${CMAKE_BINARY_DIR}/in_pin_include)
endif()

# SCARABOPT: -O3 portable x86-64 (make opt). OPT_AVX: same + -march=haswell (make opt-avx).
#
# OPT_AVX targets haswell (256-bit AVX2, FMA, BMI2) rather than skylake-avx512.
# -march=skylake-avx512 emits AVX-512 instructions, so the resulting binary dies
# with SIGILL ("Illegal instruction") on any host without AVX-512 -- including all
# AMD Zen hosts. haswell is the widest baseline that every x86-64 machine from
# Haswell/Zen1 onward can execute, which keeps one build usable across a
# heterogeneous cluster instead of silently restricting it to Intel nodes.
set(CMAKE_C_FLAGS_SCARABOPT "-O3 -g3 -DNO_DEBUG -DLINUX -DX86_64 ${flags_lz4}")
set(CMAKE_CXX_FLAGS_SCARABOPT "-O3 -g3 -DNO_DEBUG -DLINUX -DX86_64 ${flags_lz4}")
set(CMAKE_C_FLAGS_OPT_AVX "-O3 -g3 -march=haswell -DNO_DEBUG -DLINUX -DX86_64 ${flags_lz4}")
set(CMAKE_CXX_FLAGS_OPT_AVX "-O3 -g3 -march=haswell -DNO_DEBUG -DLINUX -DX86_64 ${flags_lz4}")

set(CMAKE_C_FLAGS_VALGRIND    "-O0 -g3 -DLINUX -DX86_64 ${flags_lz4}")
set(CMAKE_CXX_FLAGS_VALGRIND  "-O0 -g3 -DLINUX -DX86_64 ${flags_lz4}")
set(CMAKE_C_FLAGS_GPROF       "${CMAKE_CXX_FLAGS_SCARABOPT} -pg -g3 ${flags_lz4}")
set(CMAKE_CXX_FLAGS_GPROF     "${CMAKE_CXX_FLAGS_SCARABOPT} -pg -g3 ${flags_lz4}")
# -Og rather than -O0: with ASan, -O0 makes the dbg simulation about twice as slow
# (issue #714); -Og keeps asserts, ASan checks and a usable gdb.
#
# ASan is almost all of what dbg costs: on the CI simulation (perlbench_r, golden_cove) dbg runs
# 7.05x the host instructions of opt, and -Og without ASan only 1.58x (issue #714). Its two stack
# checks cost the most for the bugs they find, so dbg leaves them off and keeps the heap checks,
# which cost little: use-after-scope (-fno-sanitize-address-use-after-scope, -16%) and
# use-after-return (detect_stack_use_after_return=false below, -25%). libasan is linked statically
# (-10%): the shared runtime looks up its own thread-locals through __tls_get_addr, 9% of dbg cycles.
set(CMAKE_C_FLAGS_DEBUG       "-Og -g3 -DLINUX -DX86_64 -fsanitize=address -fno-sanitize-address-use-after-scope ${flags_lz4}")
set(CMAKE_CXX_FLAGS_DEBUG     "-Og -g3 -DLINUX -DX86_64 -fsanitize=address -fno-sanitize-address-use-after-scope ${flags_lz4}")

# Default ASan runtime options (embedded; ASAN_OPTIONS in the environment still overrides, e.g.
# ASAN_OPTIONS=detect_stack_use_after_return=true to hunt a stack bug).
set(SCARAB_ASAN_DEFAULT_OPTIONS
  "check_initialization_order=true:detect_stack_use_after_return=false:strict_string_checks=true")
configure_file(
  ${CMAKE_CURRENT_SOURCE_DIR}/support/asan_default_options.cc.in
  ${CMAKE_CURRENT_BINARY_DIR}/asan_default_options.cc
  @ONLY)

# Turn off doc generation before adding the subdirectory
set(BUILD_DOCS OFF CACHE BOOL "Disable DynamoRIO doc generation" FORCE)
#build dependencies with default warn flags, otherwise dynamorio will not build
add_subdirectory(deps)

set(warn_flags -Wall -Wunused -Wno-long-long
  -Wpointer-arith
  -Werror)
set(warn_c_flags ${warn_flags}
  -Wmissing-declarations
  -Wmissing-prototypes
  -Wimplicit -Wno-unused-but-set-variable -Wno-maybe-uninitialized)
set(warn_cxx_flags ${warn_flags})

add_compile_options(
  "$<$<COMPILE_LANGUAGE:C>:${warn_c_flags}>"
  "$<$<COMPILE_LANGUAGE:CXX>:${warn_cxx_flags}>"
)

add_subdirectory(pin/pin_lib)
if(NOT SCARAB_IN_PIN)
  add_subdirectory(pin/pin_exec/testing)
endif()

set(scarab_dirs bp debug bp/template_lib dvfs frontend globals isa libs memory power prefetcher confidence .)
if(SCARAB_IN_PIN)
  set(scarab_dirs ${scarab_dirs} frontend/trace_stub)
else()
  set(scarab_dirs ${scarab_dirs} frontend/pt_memtrace)
endif()

set(srcs)
foreach(dir IN LISTS scarab_dirs) 
    file(GLOB dir_srcs CONFIGURE_DEPENDS
      ${dir}/*.h
      ${dir}/*.cc
      ${dir}/*.c
    )
    set(srcs ${srcs} ${dir_srcs})
endforeach()

if(SCARAB_IN_PIN)
  add_library(scarab STATIC ${srcs})
  set_target_properties(scarab PROPERTIES OUTPUT_NAME scarab_in_pin)
else()
  add_executable(scarab ${srcs})
endif()

target_sources(scarab PRIVATE
  $<$<CONFIG:Debug>:${CMAKE_CURRENT_BINARY_DIR}/asan_default_options.cc>
)
# Static libasan for the dbg binary (see CMAKE_C_FLAGS_DEBUG); GCC's flag, clang names it -static-libsan.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND NOT SCARAB_IN_PIN)
  target_link_options(scarab PRIVATE $<$<CONFIG:Debug>:-static-libasan>)
endif()

# The Ramulator 2 configs (src/ramulator2/*.yaml) built into the binary, so ramulator2_config can
# name one without a path: scarab-infra runs binaries away from the source tree.
file(GLOB ramulator2_yamls CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ramulator2/*.yaml)
add_custom_command(
  OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/ramulator2_configs.cc
  COMMAND ${CMAKE_COMMAND} -DDIR=${CMAKE_CURRENT_SOURCE_DIR}/ramulator2
          -DOUT=${CMAKE_CURRENT_BINARY_DIR}/ramulator2_configs.cc
          -P ${CMAKE_CURRENT_SOURCE_DIR}/ramulator2/embed_configs.cmake
  DEPENDS ${ramulator2_yamls} ${CMAKE_CURRENT_SOURCE_DIR}/ramulator2/embed_configs.cmake
  VERBATIM)
target_sources(scarab PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/ramulator2_configs.cc)

target_include_directories(scarab PRIVATE .)

target_link_libraries(scarab
    PRIVATE
        ramulator2
        pin_lib_for_scarab
)
if(NOT SCARAB_IN_PIN)
  target_link_libraries(scarab PRIVATE dynamorio pt_memtrace)
endif()

if(SCARAB_ENABLE_LTO AND NOT SCARAB_IN_PIN)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT _scarab_lto_ok OUTPUT _scarab_lto_reason LANGUAGES C CXX)
  if(_scarab_lto_ok AND CMAKE_C_COMPILER_ID STREQUAL "GNU")
    include(ProcessorCount)
    ProcessorCount(_scarab_lto_jobs)
    if(_scarab_lto_jobs EQUAL 0)
      set(_scarab_lto_jobs 1)
    endif()
    # -flto=N, not the plain -flto that INTERPROCEDURAL_OPTIMIZATION emits: the
    # serial link dominates an incremental build (2m55s vs 1m15s on 20 cores).
    # GCC only -- for clang the argument names a mode, not a job count.
    target_compile_options(scarab PRIVATE -flto=${_scarab_lto_jobs} -fno-fat-lto-objects)
    target_link_options(scarab PRIVATE -flto=${_scarab_lto_jobs})
  elseif(_scarab_lto_ok)
    set_property(TARGET scarab PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
  else()
    message(STATUS "Scarab LTO not enabled: ${_scarab_lto_reason}")
  endif()
endif()
