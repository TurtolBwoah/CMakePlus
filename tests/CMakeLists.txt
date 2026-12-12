# Unit tests: one Catch2 executable per module (Doc 11 §11.1).
function(cmakeplus_test module)
  cmake_parse_arguments(T "" "" "SOURCES;DEPS" ${ARGN})
  list(TRANSFORM T_SOURCES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/unit/${module}/)
  add_executable(test_${module} ${T_SOURCES})
  target_link_libraries(test_${module} PRIVATE cmakeplus_third_party_catch2 ${T_DEPS})
  target_compile_definitions(test_${module} PRIVATE
    CMAKEPLUS_SOURCE_DIR="${PROJECT_SOURCE_DIR}"
    CMAKEPLUS_TEST_TMP="${CMAKE_CURRENT_BINARY_DIR}/tmp/${module}")
  cmakeplus_warnings(test_${module})
  add_test(NAME unit.${module} COMMAND test_${module})
endfunction()

cmakeplus_test(diag SOURCES diag_test.cpp DEPS cmakeplus::diag)
cmakeplus_test(platform SOURCES platform_test.cpp DEPS cmakeplus::platform)
cmakeplus_test(fp SOURCES fp_test.cpp DEPS cmakeplus::fp)
cmakeplus_test(manifest SOURCES manifest_test.cpp conformance_test.cpp cfg_test.cpp workspace_test.cpp DEPS cmakeplus::manifest)
cmakeplus_test(toolchain SOURCES toolchain_test.cpp DEPS cmakeplus::toolchain)
cmakeplus_test(model SOURCES model_test.cpp glob_test.cpp DEPS cmakeplus::model)
cmakeplus_test(graph SOURCES graph_test.cpp DEPS cmakeplus::graph)
cmakeplus_test(exec SOURCES ninja_test.cpp prepass_test.cpp DEPS cmakeplus::exec cmakeplus::export)
cmakeplus_test(testrun SOURCES testrun_test.cpp DEPS cmakeplus::testrun)

# End-to-end: builds examples/skeleton with the cmakeplus binary and checks
# acceptance items A1-A4 of Doc 16 §16.10.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_FOUND)
  add_test(NAME integration.skeleton
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/skeleton_test.py
            --cmakeplus $<TARGET_FILE:cmakeplus>
            --example ${PROJECT_SOURCE_DIR}/examples/skeleton
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration)
  add_test(NAME integration.features
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/integration/features_test.py
            --cmakeplus $<TARGET_FILE:cmakeplus>
            --work ${CMAKE_CURRENT_BINARY_DIR}/integration-features)
  # Rebuild oracle (Doc 6 §6.8): the deterministic sequence is the PR gate;
  # run tests/oracle/oracle.py with --seed for randomized sequences.
  add_test(NAME oracle.small
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/oracle/oracle.py
            --cmakeplus $<TARGET_FILE:cmakeplus>
            --corpus ${CMAKE_CURRENT_SOURCE_DIR}/oracle/small
            --work ${CMAKE_CURRENT_BINARY_DIR}/oracle-small)
endif()
