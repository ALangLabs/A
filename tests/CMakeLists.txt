if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_tests.sh")
  add_test(NAME language-suite
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_tests.sh $<TARGET_FILE:a>)
endif()
add_test(NAME mlir-tests
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/mlir/run_tests.sh $<TARGET_FILE:a>)
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  # The hand-written MLIR fast-path mirror must stay in step with fastpath.c
  # and with the NaN-box layout in a_runtime.h.
  add_test(NAME fastpath-mirror
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_SOURCE_DIR}/tooling/gen/gen_fastpath_mlir.py --check)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/stdlib/run_selftests.sh")
  add_test(NAME stdlib-selftests
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/stdlib/run_selftests.sh $<TARGET_FILE:a>)
endif()
find_program(A_TEST_C_COMPILER NAMES clang cc)
if(A_TEST_C_COMPILER AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/integration/c_abi/run_cabi_test.sh")
  add_test(NAME c-abi
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/c_abi/run_cabi_test.sh
      $<TARGET_FILE:a>)
endif()
add_executable(a-tooling-tests tooling/tooling_tests.cpp)
target_link_libraries(a-tooling-tests PRIVATE a_tooling)
add_test(NAME tooling-tests COMMAND a-tooling-tests)
add_test(NAME tooling-cli
  COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tooling/run_cli_tests.sh $<TARGET_FILE:a>)
if(Python3_Interpreter_FOUND)
  # No exported a_* runtime symbol may become dead weight.
  add_test(NAME runtime-exports
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_SOURCE_DIR}/tooling/gen/find_unreferenced_runtime_exports.py --check)
endif()
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
  add_test(NAME language-server-smoke
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_SOURCE_DIR}/tools/lsp/smoke_test.py
      $<TARGET_FILE:a-lsp>)
  add_test(NAME language-server-apm-smoke
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_SOURCE_DIR}/tools/lsp/apm_smoke_test.py
      $<TARGET_FILE:a-lsp>)
  # Checked-in generated sources must still match their generator's output.
  add_test(NAME codegen-tables
    COMMAND ${Python3_EXECUTABLE}
      ${CMAKE_SOURCE_DIR}/tooling/gen/gen_builtin_ids.py --check)
endif()
