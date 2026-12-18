# In-process MLIR infrastructure for the A toolchain (KGEN-style):
# `a` dialect, pass pipeline, bytecode (.ambc) packaging, and the in-process
# LLVM backend — the only codegen path in the toolchain. MLIR/LLVM dev files
# are a hard build requirement; there is no reduced/stub configuration.
# See docs/mlir-architecture.md.
#
# Sources are added by the workstream that owns them; this file lists the
# expected set and is kept in sync at integration time.

# MLIR/LLVM dev files are installed system-wide but not on CMake's
# default search path (only LLVMConfig is, via LLVM_DIR). Probe the standard
# llvm-<ver> prefixes — and Homebrew's llvm prefix — before find_package so
# distro installs Just Work. LLVM_DIR must be set BEFORE find_package(MLIR):
# MLIRConfig.cmake does find_dependency(LLVM) and fails outright when no
# LLVM config is locatable.
set(_A_LLVM_PREFIXES
    /usr/lib/llvm-18 /usr/lib/llvm-17 /usr/lib/llvm-16 /usr/lib/llvm
    /usr/local /opt/homebrew/opt/llvm /opt/homebrew /usr/local/opt/llvm)
# Any other /usr/lib/llvm-<ver> install (distro default toolchains, apt.llvm.org)
# is probed too, after the preferred versions above.
file(GLOB _A_LLVM_EXTRA_PREFIXES "/usr/lib/llvm-*")
list(APPEND _A_LLVM_PREFIXES ${_A_LLVM_EXTRA_PREFIXES})
list(REMOVE_DUPLICATES _A_LLVM_PREFIXES)
# Distro layouts differ: Debian/Ubuntu <=24.04 use <prefix>/lib/cmake/<pkg>,
# newer releases and Homebrew-adjacent installs use <prefix>/cmake/<pkg> or
# <prefix>/cmake. Probe all of them.
set(_A_LLVM_CFG_RELPATHS
    lib/cmake/llvm cmake/llvm cmake .)
set(_A_MLIR_CFG_RELPATHS
    lib/cmake/mlir cmake/mlir cmake .)
if(NOT LLVM_DIR OR LLVM_DIR STREQUAL "LLVM_DIR-NOTFOUND")
    foreach(_prefix IN LISTS _A_LLVM_PREFIXES)
        foreach(_rel IN LISTS _A_LLVM_CFG_RELPATHS)
            if(EXISTS "${_prefix}/${_rel}/LLVMConfig.cmake")
                set(LLVM_DIR "${_prefix}/${_rel}" CACHE PATH "Directory containing LLVMConfig.cmake" FORCE)
                break()
            endif()
        endforeach()
        if(LLVM_DIR AND NOT LLVM_DIR STREQUAL "LLVM_DIR-NOTFOUND")
            break()
        endif()
    endforeach()
endif()
# llvm-config knows its own cmake dir on every distro layout; use it as a
# last-resort probe when the prefix guesses above missed. Versioned names
# first so an LLVM 18 install wins over a newer default toolchain (MLIR and
# LLVM must be the same major version).
if(NOT LLVM_DIR OR LLVM_DIR STREQUAL "LLVM_DIR-NOTFOUND")
    find_program(_A_LLVM_CONFIG NAMES llvm-config-18 llvm-config-17
                 llvm-config-16 llvm-config)
    if(_A_LLVM_CONFIG)
        execute_process(COMMAND ${_A_LLVM_CONFIG} --cmakedir
                        OUTPUT_VARIABLE _A_LLVM_CMAKEDIR
                        OUTPUT_STRIP_TRAILING_WHITESPACE
                        ERROR_QUIET)
        if(_A_LLVM_CMAKEDIR AND EXISTS "${_A_LLVM_CMAKEDIR}/LLVMConfig.cmake")
            get_filename_component(_A_LLVM_CMAKEDIR "${_A_LLVM_CMAKEDIR}" ABSOLUTE)
            set(LLVM_DIR "${_A_LLVM_CMAKEDIR}" CACHE PATH "Directory containing LLVMConfig.cmake" FORCE)
        endif()
    endif()
endif()
find_package(LLVM CONFIG QUIET)
if(NOT MLIR_DIR OR MLIR_DIR STREQUAL "MLIR_DIR-NOTFOUND")
    foreach(_prefix IN LISTS _A_LLVM_PREFIXES)
        foreach(_rel IN LISTS _A_MLIR_CFG_RELPATHS)
            if(EXISTS "${_prefix}/${_rel}/MLIRConfig.cmake")
                set(MLIR_DIR "${_prefix}/${_rel}" CACHE PATH "Directory containing MLIRConfig.cmake" FORCE)
                break()
            endif()
        endforeach()
        if(MLIR_DIR AND NOT MLIR_DIR STREQUAL "MLIR_DIR-NOTFOUND")
            break()
        endif()
    endforeach()
endif()
# MLIR's cmake dir sits next to LLVM's on every layout we support: derive
# the install prefix from LLVM_DIR and re-probe for MLIRConfig there.
if((NOT MLIR_DIR OR MLIR_DIR STREQUAL "MLIR_DIR-NOTFOUND")
   AND LLVM_DIR AND NOT LLVM_DIR STREQUAL "LLVM_DIR-NOTFOUND")
    get_filename_component(_A_LLVM_CFG "${LLVM_DIR}" DIRECTORY)   # .../cmake[/llvm]
    get_filename_component(_A_LLVM_PREFIX "${_A_LLVM_CFG}" DIRECTORY)
    # LLVM_DIR may point at <prefix>/cmake (configs directly inside) or
    # <prefix>/lib/cmake/llvm — normalize to the package prefix.
    if(NOT EXISTS "${_A_LLVM_PREFIX}/lib")
        get_filename_component(_A_LLVM_PREFIX "${_A_LLVM_CFG}" DIRECTORY)
    endif()
    foreach(_rel IN LISTS _A_MLIR_CFG_RELPATHS)
        if(EXISTS "${_A_LLVM_PREFIX}/${_rel}/MLIRConfig.cmake")
            set(MLIR_DIR "${_A_LLVM_PREFIX}/${_rel}" CACHE PATH "Directory containing MLIRConfig.cmake" FORCE)
            break()
        endif()
    endforeach()
endif()
find_package(MLIR CONFIG QUIET)
message(STATUS "a mlir: LLVM_DIR=${LLVM_DIR} MLIR_DIR=${MLIR_DIR} "
               "LLVM_FOUND=${LLVM_FOUND} MLIR_FOUND=${MLIR_FOUND}")

# The `a` dialect, its lowering passes, and the in-process LLVM backend are
# the only codegen path (`a run`/`a build`/`a test`/`a precompile`), so MLIR
# and LLVM development files must be installed. Fail here with the packages
# to install rather than configuring a compiler that cannot compile A.
if(NOT (MLIR_FOUND AND LLVM_FOUND))
    message(FATAL_ERROR
        "A requires the LLVM/MLIR ${LLVM_VERSION_MAJOR} development files "
        "(no reduced build exists).\n"
        "Install them, or point CMake at an existing install with "
        "-DLLVM_DIR=<prefix>/lib/cmake/llvm -DMLIR_DIR=<prefix>/lib/cmake/mlir.\n"
        "  Debian/Ubuntu: sudo apt-get install -y llvm-18-dev libmlir-18-dev "
        "clang-18\n"
        "  Fedora:        sudo dnf install llvm-devel mlir-devel clang\n"
        "  macOS:         brew install llvm  (then use the prefix it prints)\n"
        "  Windows:       install the LLVM release with MLIR (LLVM_DIR/MLIR_DIR "
        "as above)\n"
        "Probed: LLVM_DIR=${LLVM_DIR} MLIR_DIR=${MLIR_DIR}")
endif()

# The imported LLVM targets and the MLIR archives are one install. A mixed pair
# still configures and then fails in the link with a page of "undefined
# reference to llvm::Instruction::setNonNeg" style errors that never mention
# the mismatch, so catch it here with both resolved paths.
include(${CMAKE_SOURCE_DIR}/cmake/ARequireMlirMatch.cmake)
a_require_matching_llvm_mlir("${LLVM_DIR}" "${MLIR_DIR}"
                             "${LLVM_PACKAGE_VERSION}" "${MLIR_VERSION}")

if(MLIR_FOUND)
    # MLIRConfig.cmake sets MLIR_TABLEGEN_EXE to the bare "mlir-tblgen" name;
    # resolve it against the LLVM tools dir / PATH so the custom commands work
    # when llvm-18/bin is not on PATH.
    find_program(MLIR_TABLEGEN_EXE_ABS NAMES ${MLIR_TABLEGEN_EXE} mlir-tblgen
        PATHS ${LLVM_TOOLS_BINARY_DIR} /usr/lib/llvm-18/bin /usr/bin
              /opt/homebrew/opt/llvm/bin /opt/homebrew/bin
              /usr/local/opt/llvm/bin /usr/local/bin
        NO_DEFAULT_PATH)
    if(MLIR_TABLEGEN_EXE_ABS)
        set(MLIR_TABLEGEN_EXE ${MLIR_TABLEGEN_EXE_ABS})
    endif()
endif()

# Core sources: everything that does not depend on the frontend.
# package.cpp/package_cli.cpp are the exception - they call back into the
# checked-AST pipeline (runFrontendPipeline/emitMLIRDialect), so a_mlir_core links
# a::pipeline + a::mlir (frontend emitter) PUBLICly; the frontend never links
# back (pipeline.cpp forward-declares the native entry points and the `a`
# executable resolves them from a_mlir_core).
set(A_MLIR_CORE_SOURCES
    ambc.cpp
    ambc_modules.cpp
    bytecode.cpp
    codegen.cpp
    native.cpp
    pipeline.cpp
    driver.cpp
    dialect/ADialect.cpp
    dialect/AOps.cpp
    dialect/ATypes.cpp
    passes/ALowerToLLVM.cpp
    passes/ALowerTyped.cpp
    passes/ACanonicalize.cpp
)

# Frontend-coupled sources: they call back into the checked-AST pipeline.
set(A_MLIR_PACKAGE_SOURCES
    package.cpp
    package_cli.cpp
)

# ---- TableGen: `a` dialect .inc files ---------------------------------
# The dialect .td files live under include/A/; generated headers land in
# ${CMAKE_CURRENT_BINARY_DIR}/include/A/ so `#include "A/AOps.h.inc"`
# resolves. mlir-tblgen needs -I <dir containing mlir/... .td> plus the
# dialect include dir for the relative "A/*.td" includes.
set(A_DIALECT_TD_DIR ${CMAKE_CURRENT_SOURCE_DIR}/include)
set(A_TD_INCLUDES -I ${A_DIALECT_TD_DIR} -I ${MLIR_INCLUDE_DIRS})
set(A_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/include/A)
file(MAKE_DIRECTORY ${A_GEN_DIR})

set(A_TD_DEFS
    ADialect.td   # dialect decls/defs
    ATypes.td     # type decls/defs
    AOps.td       # op decls/defs + enum attr decls/defs
)
# (output-file, mlir-tblgen args...) — '|' separated: ';' cannot appear
# inside a CMake list element, so foreach would otherwise split the
# rules into their parts.
set(A_TG_RULES
    "ADialect.h.inc|-gen-dialect-decls|-dialect=a|ADialect.td"
    "ADialect.cpp.inc|-gen-dialect-defs|-dialect=a|ADialect.td"
    "ATypes.h.inc|-gen-typedef-decls|-typedefs-dialect=a|ATypes.td"
    "ATypes.cpp.inc|-gen-typedef-defs|-typedefs-dialect=a|ATypes.td"
    "AOps.h.inc|-gen-op-decls|AOps.td"
    "AOps.cpp.inc|-gen-op-defs|AOps.td"
    "AEnums.h.inc|-gen-enum-decls|AOps.td"
    "AEnums.cpp.inc|-gen-enum-defs|AOps.td"
)
set(A_TG_OUTPUTS "")
foreach(rule ${A_TG_RULES})
    string(REPLACE "|" ";" rule_parts "${rule}")
    list(GET rule_parts 0 ofn)
    list(LENGTH rule_parts nparts)
    math(EXPR argend "${nparts} - 2")
    list(SUBLIST rule_parts 1 ${argend} args)  # drop trailing .td input
    set(out ${A_GEN_DIR}/${ofn})
    list(APPEND A_TG_OUTPUTS ${out})
    # The .td input is the last arg.
    list(GET rule_parts -1 tdfile)
    add_custom_command(
        OUTPUT ${out}
        COMMAND ${MLIR_TABLEGEN_EXE} ${args} ${A_TD_INCLUDES}
                ${A_DIALECT_TD_DIR}/A/${tdfile}
                -o ${out}
        DEPENDS ${A_DIALECT_TD_DIR}/A/${tdfile}
        COMMENT "Building ${ofn}"
        VERBATIM)
endforeach()
add_custom_target(a_dialect_tablegen DEPENDS ${A_TG_OUTPUTS})

add_library(a_mlir_core STATIC ${A_MLIR_CORE_SOURCES} ${A_MLIR_PACKAGE_SOURCES})
add_dependencies(a_mlir_core a_dialect_tablegen)
# MLIR/LLVM headers are not -Wpedantic/-Wall clean (e.g. unused-parameter
# in template instantiation); mark them SYSTEM so the project's
# -Werror flags don't fire inside upstream headers.
target_include_directories(a_mlir_core SYSTEM PUBLIC
    ${MLIR_INCLUDE_DIRS} ${LLVM_INCLUDE_DIRS})
# Debian's llvm-18-dev headers reach <ciso646> from an include path that
# SYSTEM does not cover, and libstdc++ 15 emits a #warning for it. Keep
# that one warning class out of -Werror for this target only.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
  target_compile_options(a_mlir_core PRIVATE -Wno-error=cpp)
endif()
target_include_directories(a_mlir_core PUBLIC
    ${CMAKE_SOURCE_DIR}/src/astra
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_BINARY_DIR}/include)
target_link_libraries(a_mlir_core PUBLIC
    MLIRIR MLIRParser MLIRBytecodeReader MLIRBytecodeWriter
    MLIRPass MLIRTransforms
    MLIRBuiltinToLLVMIRTranslation MLIRLLVMToLLVMIRTranslation
    MLIRTargetLLVMIRExport MLIRToLLVMIRTranslationRegistration
    MLIRFromLLVMIRTranslationRegistration MLIRTargetCpp
    MLIRSPIRVTranslateRegistration MLIRIndexDialect
    LLVMSupport)
# package.cpp/package_cli.cpp call the frontend pipeline + emitter;
# a::mlir_core is self-contained for consumers (the `a` binary links it
# after a_driver, which pulls in a_pipeline/a_mlir anyway).
target_link_libraries(a_mlir_core PUBLIC
    a::pipeline a::mlir)
target_compile_features(a_mlir_core PUBLIC cxx_std_20)
# TableGen-generated op/attr/type .inc files are known to trip
# -Wunused-parameter under -Wextra (they emit unused `loc`/`odsBuilder`
# parameters in verifiers). LLVM's own build disables this warning for
# generated code; do the same for the whole mlir infra target.
if(NOT MSVC)
    target_compile_options(a_mlir_core PRIVATE -Wno-unused-parameter)
endif()
add_library(a::mlir_core ALIAS a_mlir_core)
