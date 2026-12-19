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
  # docs/builtins.json is generated from the builtin tables, the LSP doc table
  # and `a doc --json` over stdlib/std; --check keeps it from going stale and
  # --coverage fails when a builtin or stdlib export appears with no doc entry,
  # when a doc entry names something gone, or when a documented arity
  # contradicts the runtime. Both halves run in one entry.
  add_test(NAME builtin-index
    COMMAND ${CMAKE_SOURCE_DIR}/tests/tooling/run_builtin_index_tests.sh $<TARGET_FILE:a>)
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

# Runtime-mode coverage. The A runtime has three switches that select a
# different allocator/reclaimer path (A_REGIONS=0 → pure mark-sweep, A_GC=0 →
# no collector at all, A_PAR=1 → serial kernel pool), and no other test sets
# any of them. One ctest entry per mode so a failure names the mode.
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/integration/run_env_modes.sh")
  foreach(_mode regions0 gc0 par1)
    add_test(NAME env-modes-${_mode}
      COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_env_modes.sh
              $<TARGET_FILE:a> ${_mode})
  endforeach()
endif()

# Sanitizer self-test, only in a configure whose runtime is instrumented
# (ASTRA_RT_SAN_FLAGS comes from cmake/aruntime.cmake). It asserts that a
# deliberate out-of-bounds write *inside* libaruntime.a is reported, which is
# the only evidence that the runtime — not just the C++ frontend — is covered.
if(ASTRA_RT_SAN_FLAGS)
  add_test(NAME sanitizer-runtime-probe
    COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/integration/run_sanitizer_probe.sh
            ${CMAKE_BINARY_DIR})
endif()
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
