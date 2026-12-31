# Bootstrap build of Windhover itself (stage B0, Doc 11 §11.2).
#
#   cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build
#   ctest --test-dir build
#
# Each module is its own static library. A module's include path only
# contains its own include/ directory and those of the modules it links to,
# so an include that breaks the layering rules fails to compile. The full
# rule set lives in tools/layers.toml and is checked by tools/check_layering.py.
cmake_minimum_required(VERSION 3.25)
project(windhover VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(WINDHOVER_WERROR "Treat warnings as errors when building Windhover itself" OFF)
option(WINDHOVER_BUILD_TESTS "Build the unit tests" ON)
option(WINDHOVER_BUILD_NINJA "Build the vendored Ninja next to windhover" ON)
option(WINDHOVER_FUZZ "Build libFuzzer fuzz targets (Clang only)" OFF)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND NOT WIN32)
  # windhover and ninja start faster without shared C++ libraries to load.
  add_link_options(-static-libstdc++ -static-libgcc)
endif()
# ---------------------------------------------------------------- third party
add_subdirectory(third_party)

# Options for Windhover's own code (set after third_party, which keeps its own flags).
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/permissive-> /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus> /EHsc)
endif()
if(WINDHOVER_FUZZ)
  # Coverage feedback and sanitizers in every module, not only in the fuzz
  # drivers: otherwise libFuzzer cannot see the parsers it is meant to explore.
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -g)
  add_link_options(-fsanitize=address,undefined)
endif()

# ---------------------------------------------------------------- modules
function(windhover_module name)
  cmake_parse_arguments(M "" "" "SOURCES;WIN32_SOURCES;POSIX_SOURCES;DEPS;PRIVATE_DEPS" ${ARGN})
  set(srcs ${M_SOURCES})
  if(WIN32)
    list(APPEND srcs ${M_WIN32_SOURCES})
  else()
    list(APPEND srcs ${M_POSIX_SOURCES})
  endif()
  list(TRANSFORM srcs PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/src/${name}/)
  string(REPLACE "/" "_" lib ${name})
  add_library(windhover_${lib} STATIC ${srcs})
  add_library(windhover::${lib} ALIAS windhover_${lib})
  target_include_directories(windhover_${lib} PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/${name}/include)
  target_link_libraries(windhover_${lib} PUBLIC ${M_DEPS} PRIVATE ${M_PRIVATE_DEPS})
  windhover_warnings(windhover_${lib})
endfunction()

# The script interpreter recurses (kMaxDepth in src/manifest/script.cpp) deeper than the 1 MiB
# stack of a Windows program is sure to hold; Linux and macOS give 8 MiB. The same in windhover.toml.
if(MSVC)
  add_link_options(/STACK:8388608)
endif()

function(windhover_warnings target)
  if(MSVC)
    # /we4834: discarding a [[nodiscard]] value is an error (Doc 11 §11.5).
    target_compile_options(${target} PRIVATE /W4 /we4834)
    if(WINDHOVER_WERROR)
      target_compile_options(${target} PRIVATE /WX)
    endif()
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror=unused-result)
    if(WINDHOVER_WERROR)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
endfunction()

windhover_module(diag
  SOURCES error.cpp render.cpp log.cpp codes.cpp)

windhover_module(platform
  SOURCES fs_common.cpp quote.cpp http_common.cpp
  WIN32_SOURCES win32/win32.cpp win32/http.cpp win32/channel.cpp
  POSIX_SOURCES posix/posix.cpp posix/http.cpp posix/channel.cpp posix/breakpoints.cpp
  DEPS windhover::diag)
if(WIN32)
  target_link_libraries(windhover_platform PRIVATE winhttp)
else()
  find_package(Threads REQUIRED)
  target_link_libraries(windhover_platform PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)
endif()

windhover_module(fp
  SOURCES decls.cpp glob.cpp hash.cpp path.cpp sha256.cpp tokens.cpp
  DEPS windhover::platform
  PRIVATE_DEPS windhover_third_party_blake3)

windhover_module(manifest
  SOURCES manifest.cpp cfg.cpp script.cpp script_parser.cpp workspace.cpp
  DEPS windhover::fp
  PRIVATE_DEPS windhover_third_party_tomlplusplus)

windhover_module(toolchain
  SOURCES toolchain.cpp platform.cpp discover.cpp msvc/msvc.cpp msvc/msvc_discovery.cpp gcc/gcc.cpp gcc/pch_plugin.cpp
  DEPS windhover::fp)

windhover_module(pkg
  SOURCES json.cpp vcpkg.cpp probe.cpp compat.cpp cps.cpp fileapi.cpp pkgconfig.cpp conan.cpp nuget.cpp
  DEPS windhover::manifest windhover::toolchain)

windhover_module(model
  SOURCES model.cpp modules.cpp std_headers.cpp project_pch.cpp scan_cache.cpp
  DEPS windhover::manifest windhover::toolchain windhover::pkg)

windhover_module(graph
  SOURCES graph.cpp builder.cpp serialize.cpp shared_functions.cpp
  DEPS windhover::model)

windhover_module(cache
  SOURCES store.cpp remote.cpp
  DEPS windhover::fp
  PRIVATE_DEPS windhover_third_party_zstd)

windhover_module(exec
  SOURCES ahead.cpp ninja.cpp prepass.cpp header_edits.cpp object_lines.cpp checksums.cpp objects.cpp component.cpp deploy.cpp explain.cpp cached.cpp ir.cpp restore.cpp function_edits.cpp helpers.cpp shared_functions.cpp configure.cpp
          ../../third_party/ninja/src/thin_archive.cc
  DEPS windhover::graph windhover::cache)

windhover_module(export
  SOURCES compile_commands.cpp dot.cpp visual_studio.cpp cmake_import.cpp
  DEPS windhover::graph)

windhover_module(testrun
  SOURCES testrun.cpp history.cpp footprint.cpp
  DEPS windhover::graph windhover::exec)

windhover_module(profile
  SOURCES profile.cpp templates.cpp
  DEPS windhover::graph windhover::pkg
  PRIVATE_DEPS windhover_third_party_flamegrapher)

add_executable(wind src/cli/main.cpp src/cli/build.cpp src/cli/commands.cpp src/cli/import.cpp src/cli/import_configure.cpp src/cli/cache.cpp src/cli/test.cpp src/cli/deps.cpp src/cli/explain.cpp src/cli/check.cpp src/cli/pch.cpp src/cli/templates.cpp src/cli/pgo.cpp src/cli/tune.cpp src/cli/against.cpp src/cli/flamegrapher.cpp src/cli/clang.cpp src/cli/start.cpp src/cli/add.cpp)
target_link_libraries(wind PRIVATE windhover::exec windhover::export windhover::testrun windhover::profile)
target_compile_definitions(wind PRIVATE WINDHOVER_VERSION="${PROJECT_VERSION}")
windhover_warnings(wind)
if(WIN32)
  target_sources(wind PRIVATE src/cli/wind.rc)  # the icon
endif()

if(WINDHOVER_BUILD_NINJA AND TARGET ninja)
  # Ship ninja next to windhover; windhover looks there first.
  add_dependencies(wind ninja)
endif()

# ---------------------------------------------------------------- install
# The release layout (Doc 17 Q12): bin/wind and bin/ninja side by side,
# the license and the notices of what is compiled in. tools/package.py zips
# it and writes the scoop and winget manifests.
include(GNUInstallDirs)
install(TARGETS wind RUNTIME DESTINATION bin)
if(WINDHOVER_BUILD_NINJA AND TARGET ninja)
  # third_party/ninja is EXCLUDE_FROM_ALL, which drops its own install rules.
  install(TARGETS ninja RUNTIME DESTINATION bin)
  install(FILES third_party/ninja/COPYING DESTINATION licenses RENAME ninja.txt)
endif()
install(FILES LICENSE README.md DESTINATION .)
install(FILES schemas/windhover-1.schema.json DESTINATION schemas)
install(FILES third_party/blake3/LICENSE DESTINATION licenses RENAME blake3.txt)
install(FILES third_party/tomlplusplus/LICENSE DESTINATION licenses RENAME tomlplusplus.txt)
install(FILES third_party/zstd/LICENSE DESTINATION licenses RENAME zstd.txt)

# ---------------------------------------------------------------- tests
if(WINDHOVER_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests)
endif()
