# Runtime sanitizer flags, shared by every place that compiles runtime C code.
#
# The `sanitizers` CI job configures with
#   -DCMAKE_CXX_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer"
# which instruments the C++ frontend and nothing else: the A runtime is built
# by explicit compiler invocations (cmake/aruntime.cmake) and by the
# a_vm_runtime target, neither of which inherits CMAKE_CXX_FLAGS. Every runtime
# bug — the allocator, the collector, the region write barrier — was therefore
# invisible to ASan, which made the job cosmetic for this codebase.
#
# Detect once, here, before any subdirectory adds runtime targets:
#   ASTRA_RT_SAN_FLAGS  the flags to compile runtime C with (empty in Release)
# A Release build carries no -fsanitize=…, so its flags stay empty and nothing
# about a Release compile or link changes.
if(NOT DEFINED ASTRA_RT_SAN_FLAGS)
  set(ASTRA_RT_SAN_FLAGS "")
  foreach(_san_var CMAKE_C_FLAGS CMAKE_CXX_FLAGS)
    if(DEFINED ${_san_var})
      string(REGEX MATCHALL "-fsanitize=[^ ]+" _san_hits "${${_san_var}}")
      foreach(_hit IN LISTS _san_hits)
        list(FIND ASTRA_RT_SAN_FLAGS "${_hit}" _san_idx)
        if(_san_idx EQUAL -1)
          list(APPEND ASTRA_RT_SAN_FLAGS "${_hit}")
        endif()
      endforeach()
      if("${${_san_var}}" MATCHES "-fno-omit-frame-pointer")
        list(FIND ASTRA_RT_SAN_FLAGS "-fno-omit-frame-pointer" _san_idx)
        if(_san_idx EQUAL -1)
          list(APPEND ASTRA_RT_SAN_FLAGS "-fno-omit-frame-pointer")
        endif()
      endif()
    endif()
  endforeach()
  if(ASTRA_RT_SAN_FLAGS)
    string(REPLACE ";" " " _san_text "${ASTRA_RT_SAN_FLAGS}")
    message(STATUS "A runtime sanitizers: ${_san_text}")
  endif()
endif()
