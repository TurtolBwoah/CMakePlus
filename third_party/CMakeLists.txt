# Vendored, pinned third-party code (Doc 11 §11.5). Each directory has LICENSE
# and VERSION files. Warnings are not enabled for third-party code.

# ---- toml++ (MIT), header-only, built without exceptions (TOML_EXCEPTIONS=0)
add_library(cmakeplus_third_party_tomlplusplus INTERFACE)
target_include_directories(cmakeplus_third_party_tomlplusplus SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/tomlplusplus)
target_compile_definitions(cmakeplus_third_party_tomlplusplus INTERFACE TOML_EXCEPTIONS=0 TOML_ENABLE_FORMATTERS=0)

# ---- BLAKE3 (CC0 / Apache-2.0), C implementation with x86-64 SIMD
set(b3 ${CMAKE_CURRENT_SOURCE_DIR}/blake3)
add_library(cmakeplus_third_party_blake3 STATIC ${b3}/blake3.c ${b3}/blake3_dispatch.c ${b3}/blake3_portable.c)
target_include_directories(cmakeplus_third_party_blake3 SYSTEM PUBLIC ${b3})
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|x86_64|amd64)$")
  target_sources(cmakeplus_third_party_blake3 PRIVATE ${b3}/blake3_sse2.c ${b3}/blake3_sse41.c ${b3}/blake3_avx2.c ${b3}/blake3_avx512.c)
  if(MSVC AND NOT CMAKE_C_COMPILER_ID STREQUAL "Clang")  # clang-cl takes the -m flags
    set_source_files_properties(${b3}/blake3_avx2.c PROPERTIES COMPILE_OPTIONS "/arch:AVX2")
    set_source_files_properties(${b3}/blake3_avx512.c PROPERTIES COMPILE_OPTIONS "/arch:AVX512")
  else()
    set_source_files_properties(${b3}/blake3_sse2.c PROPERTIES COMPILE_OPTIONS "-msse2")
    set_source_files_properties(${b3}/blake3_sse41.c PROPERTIES COMPILE_OPTIONS "-msse4.1")
    set_source_files_properties(${b3}/blake3_avx2.c PROPERTIES COMPILE_OPTIONS "-mavx2")
    set_source_files_properties(${b3}/blake3_avx512.c PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512vl")
  endif()
else()
  target_compile_definitions(cmakeplus_third_party_blake3 PRIVATE BLAKE3_NO_SSE2 BLAKE3_NO_SSE41 BLAKE3_NO_AVX2 BLAKE3_NO_AVX512 BLAKE3_USE_NEON=0)
endif()

# ---- zstd (BSD-3-Clause): cache blob compression (Doc 7 §7.4)
set(zs ${CMAKE_CURRENT_SOURCE_DIR}/zstd/lib)
file(GLOB zstd_sources ${zs}/common/*.c ${zs}/compress/*.c ${zs}/decompress/*.c)
add_library(cmakeplus_third_party_zstd STATIC ${zstd_sources})
target_include_directories(cmakeplus_third_party_zstd SYSTEM PUBLIC ${zs})
target_compile_definitions(cmakeplus_third_party_zstd PRIVATE ZSTD_DISABLE_ASM)
if(MSVC)
  target_compile_options(cmakeplus_third_party_zstd PRIVATE /w)
else()
  target_compile_options(cmakeplus_third_party_zstd PRIVATE -w)
endif()

# ---- flamegrapher.h (MIT): writes .flamegraph files for `--flamegraph`
add_library(cmakeplus_third_party_flamegrapher INTERFACE)
target_include_directories(cmakeplus_third_party_flamegrapher SYSTEM INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/flamegrapher)
target_link_libraries(cmakeplus_third_party_flamegrapher INTERFACE cmakeplus_third_party_zstd)

# ---- Catch2 v3 (BSL-1.0), amalgamated
if(CMAKEPLUS_BUILD_TESTS)
  add_library(cmakeplus_third_party_catch2 STATIC ${CMAKE_CURRENT_SOURCE_DIR}/catch2/catch_amalgamated.cpp)
  target_include_directories(cmakeplus_third_party_catch2 SYSTEM PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/catch2)
endif()

# ---- Ninja (Apache-2.0), built as a separate executable shipped next to cmakeplus
if(CMAKEPLUS_BUILD_NINJA AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/ninja/CMakeLists.txt)
  set(BUILD_TESTING OFF)
  add_subdirectory(ninja EXCLUDE_FROM_ALL)
  if(TARGET ninja)
    set_target_properties(ninja PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
  endif()
endif()
