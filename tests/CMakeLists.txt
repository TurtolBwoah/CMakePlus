# Unit tests: one Catch2 executable per module (Doc 11 §11.1).
function(windhover_test module)
  cmake_parse_arguments(T "" "" "SOURCES;DEPS" ${ARGN})
  list(TRANSFORM T_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/unit/${module}/)
  add_executable(test_${module} ${T_SOURCES})
  target_link_libraries(test_${module} PRIVATE windhover_third_party_catch2 ${T_DEPS})
  target_compile_definitions(test_${module} PRIVATE
    WINDHOVER_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    WINDHOVER_TEST_TMP="${CMAKE_CURRENT_BINARY_DIR}/tmp/${module}")
  windhover_warnings(test_${module})
  # --durations: after a timeout, the last case listed is the one before the hang.
  add_test(NAME unit.${module} COMMAND test_${module} --durations yes)
endfunction()

windhover_test(diag SOURCES diag_test.cpp DEPS windhover::diag)
windhover_test(platform SOURCES platform_test.cpp DEPS windhover::platform)
windhover_test(fp SOURCES decls_test.cpp fp_test.cpp glob_test.cpp tokens_test.cpp DEPS windhover::fp)
windhover_test(manifest SOURCES manifest_test.cpp conformance_test.cpp cfg_test.cpp workspace_test.cpp script_test.cpp DEPS windhover::manifest)
windhover_test(toolchain SOURCES toolchain_test.cpp DEPS windhover::toolchain)
windhover_test(pkg SOURCES pkg_test.cpp DEPS windhover::pkg)
windhover_test(model SOURCES model_test.cpp std_headers_test.cpp project_pch_test.cpp modules_test.cpp DEPS windhover::model)
windhover_test(graph SOURCES graph_test.cpp DEPS windhover::graph)
windhover_test(cache SOURCES cache_test.cpp DEPS windhover::cache)
windhover_test(exec SOURCES ninja_test.cpp prepass_test.cpp header_edits_test.cpp function_edits_test.cpp checksums_test.cpp objects_test.cpp component_test.cpp shared_functions_test.cpp deploy_test.cpp explain_test.cpp cmake_import_test.cpp configure_test.cpp DEPS windhover::exec windhover::export)
windhover_test(testrun SOURCES testrun_test.cpp DEPS windhover::testrun)
windhover_test(profile SOURCES profile_test.cpp DEPS windhover::profile)

# End-to-end: builds examples/skeleton with the windhover binary and checks
# acceptance items A1-A4 of Doc 16 §16.10.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME integration.skeleton
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/skeleton_test.py
            --wind $<TARGET_FILE:wind>
            --example ${PROJECT_SOURCE_DIR}/examples/skeleton
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration)
  add_test(NAME integration.features
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/features_test.py
            --wind $<TARGET_FILE:wind>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-features)
  # Stage B2 self-hosting (Doc 11 §11.2): slow, so it has its own label.
  add_test(NAME selfhost
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/selfhost/selfhost_test.py
            --wind $<TARGET_FILE:wind>
            --source ${PROJECT_SOURCE_DIR}
            --work ${CMAKE_CURRENT_BINARY_DIR}/selfhost)
  set_tests_properties(selfhost PROPERTIES TIMEOUT 3600 LABELS slow)
  # vcpkg provider with a local overlay port; skipped (77) without VCPKG_ROOT.
  add_test(NAME integration.vcpkg
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/vcpkg_test.py
            --wind $<TARGET_FILE:wind>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-vcpkg)
  set_tests_properties(integration.vcpkg PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
  # `--platform`: every system whose compiler is installed; skipped (77) without one.
  add_test(NAME integration.platforms
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/platform_test.py
            --wind $<TARGET_FILE:wind>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-platforms)
  set_tests_properties(integration.platforms PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1800)
  # `wind import cmake` on a configured CMake project; skipped (77) without cmake.
  add_test(NAME integration.import
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/import_test.py
            --wind $<TARGET_FILE:wind>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-import)
  set_tests_properties(integration.import PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
  # Acceptance A6: clangd resolves every file from compile_commands.json; skipped (77) without clangd.
  add_test(NAME integration.clangd
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/clangd_test.py
            --wind $<TARGET_FILE:wind>
            --source ${PROJECT_SOURCE_DIR}
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-clangd)
  set_tests_properties(integration.clangd PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
  # Windhover Clang: install with checksum, discovery order, the install prompts.
  add_test(NAME integration.clang_install
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/clang_install_test.py
            --wind $<TARGET_FILE:wind>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-clang-install)
  set_tests_properties(integration.clang_install PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
  # Every diagnostic code has an entry in the error index (`wind explain E0101`).
  add_test(NAME diag.codes COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/check_codes.py)
  # The user guide (docs/guide) names every manifest key, command, option and variable.
  add_test(NAME docs.guide COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/tools/check_guide.py $<TARGET_FILE:wind>)
  # The JSON Schema of the manifest matches the parser; skipped (77) without jsonschema.
  add_test(NAME manifest.schema
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/manifest/schema_test.py)
  set_tests_properties(manifest.schema PROPERTIES SKIP_RETURN_CODE 77)
  # Release packaging (tools/package.py): zip layout, reproducibility, manifests.
  add_test(NAME integration.package
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/package_test.py
            --build ${PROJECT_BINARY_DIR} --config $<CONFIG>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-package)
  set_tests_properties(integration.package PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 900)
  # Rebuild oracle (Doc 6 §6.8): the deterministic sequence is the PR gate;
  # run tests/oracle/oracle.py with --seed for randomized sequences.
  add_test(NAME oracle.small
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind>
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small)
  # The same sequence with Windhover's own cache on (Doc 7 §7.5: the oracle runs
  # with the cache on); each clean reference build gets an empty cache.
  add_test(NAME oracle.small.cache
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind> --cache
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small-cache)
  # Component builds (Doc 19 P8): consumers relink only when a library's
  # interface changes.
  add_test(NAME oracle.small.component
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind> --component
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small-component)
  # Link-time optimization: ThinLTO with its cache on Clang, GCC's LTO.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    foreach(_lto_tc gcc clang)
      find_program(_lto_${_lto_tc} ${_lto_tc})
      if(_lto_${_lto_tc})
        add_test(NAME oracle.small.lto.${_lto_tc}
          COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
                  --wind $<TARGET_FILE:wind> --lto
                  --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
                  --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small-lto-${_lto_tc})
        set_tests_properties(oracle.small.lto.${_lto_tc} PROPERTIES ENVIRONMENT WINDHOVER_TOOLCHAIN=${_lto_tc})
      endif()
    endforeach()
  endif()
  add_test(NAME oracle.unity
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind>
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/unity
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-unity)
  add_test(NAME oracle.project_pch
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind> --project-pch
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/unity
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-project-pch)
  add_test(NAME oracle.project_pch.cache
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --wind $<TARGET_FILE:wind> --project-pch --cache
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/unity
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-project-pch-cache)
  # C++20 modules: the small corpus with modules on top. GCC 13 and older miss exported names.
  set(_modules_tc "")
  if(WIN32)
    set(_modules_tc msvc)
  elseif(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 14)
    set(_modules_tc gcc)
  endif()
  if(_modules_tc)
    add_test(NAME oracle.modules
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
              --wind $<TARGET_FILE:wind> --modules
              --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
              --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-modules)
    set_tests_properties(oracle.modules PROPERTIES ENVIRONMENT "WINDHOVER_TOOLCHAIN=${_modules_tc};CXX=${CMAKE_CXX_COMPILER}")
  endif()
  # The benchmark harness (bench/harness, Doc 13) on a tiny project, so it keeps working.
  add_test(NAME bench.smoke
    COMMAND ${Python3_EXECUTABLE} ${PROJECT_SOURCE_DIR}/bench/harness/bench.py
            --wind $<TARGET_FILE:wind> --work ${CMAKE_CURRENT_BINARY_DIR}/bench-smoke
            --size 2,3,2 --reps 1 --only 1,2,3a --no-cmake)
  # M4: the second toolchain on this OS runs the same acceptance checks and
  # oracle (Linux: Clang next to GCC; Windows: clang-cl next to MSVC).
  if(WIN32)
    set(_alt clang-cl)
    find_program(_alt_compiler clang-cl)
  else()
    set(_alt clang)
    find_program(_alt_compiler clang++)
  endif()
  if(_alt_compiler)
    add_test(NAME integration.skeleton.${_alt}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/skeleton_test.py
              --wind $<TARGET_FILE:wind>
              --example ${PROJECT_SOURCE_DIR}/examples/skeleton
              --work ${CMAKE_CURRENT_BINARY_DIR}/integration-${_alt})
    add_test(NAME integration.project_pch.${_alt}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/features_test.py
              --wind $<TARGET_FILE:wind> --only project_pch
              --work ${CMAKE_CURRENT_BINARY_DIR}/integration-project-pch-${_alt})
    add_test(NAME oracle.small.${_alt}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
              --wind $<TARGET_FILE:wind>
              --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
              --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small-${_alt})
    add_test(NAME oracle.project_pch.${_alt}
      COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
              --wind $<TARGET_FILE:wind> --project-pch
              --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/unity
              --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-project-pch-${_alt})
    set_tests_properties(integration.skeleton.${_alt} integration.project_pch.${_alt} oracle.small.${_alt} oracle.project_pch.${_alt}
      PROPERTIES ENVIRONMENT WINDHOVER_TOOLCHAIN=${_alt})
    if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")  # it has no modules
      add_test(NAME oracle.modules.${_alt}
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
                --wind $<TARGET_FILE:wind> --modules
                --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
                --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-modules-${_alt})
      set_tests_properties(oracle.modules.${_alt} PROPERTIES ENVIRONMENT WINDHOVER_TOOLCHAIN=${_alt})
    endif()
  endif()
endif()

# Fuzz targets (Doc 12 M2). With Clang and WINDHOVER_FUZZ=ON they link
# libFuzzer with ASan/UBSan (run e.g. `fuzz_manifest -max_total_time=600
# tests/manifest/format-1`); otherwise a replay driver runs the seed corpora
# as ordinary tests.
function(windhover_fuzz name source corpus)
  set(T_DEPS ${ARGN})
  if(WINDHOVER_FUZZ)
    add_executable(fuzz_${name} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/${source})
    target_compile_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined -g)
    target_link_options(fuzz_${name} PRIVATE -fsanitize=fuzzer,address,undefined)
    if(CMAKE_CXX_FLAGS MATCHES "-stdlib=libc\\+\\+")
      # The libFuzzer runtime is built against libstdc++: link the driver's
      # default (libstdc++, after the runtime) and libc++ for our code.
      target_link_options(fuzz_${name} PRIVATE -stdlib=libstdc++)
      target_link_libraries(fuzz_${name} PRIVATE ${T_DEPS} c++ c++abi)
    endif()
  else()
    add_executable(fuzz_${name} ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/${source}
                                ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/replay_main.cpp)
    add_test(NAME fuzz.${name}.replay COMMAND fuzz_${name} ${corpus})
  endif()
  target_link_libraries(fuzz_${name} PRIVATE ${T_DEPS})
  windhover_warnings(fuzz_${name})
endfunction()

windhover_fuzz(manifest manifest_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/manifest windhover::manifest)
windhover_fuzz(cfg cfg_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/cfg windhover::model)
windhover_fuzz(pkg pkg_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/pkg windhover::pkg)
windhover_fuzz(ninja_deps ninja_deps_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/deps windhover::exec windhover::profile)
windhover_fuzz(cache cache_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/cache windhover::exec)
windhover_fuzz(script script_fuzz.cpp ${CMAKE_CURRENT_SOURCE_DIR}/fuzz/corpus/script windhover::manifest)
