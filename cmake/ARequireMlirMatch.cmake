include_guard(GLOBAL)

# Install prefix of the directory holding a package's *Config.cmake: strips
# <prefix>/lib{,64,32}/cmake/<pkg>, <prefix>/lib/<arch>/cmake/<pkg> and
# <prefix>/cmake/<pkg> alike, so distro layouts (/usr/lib/llvm-18/lib/cmake),
# Homebrew's (/opt/homebrew/opt/llvm/lib/cmake) and bare <prefix>/cmake all
# reduce to the prefix itself.
function(_a_config_install_prefix config_dir out_var)
  get_filename_component(_dir "${config_dir}" ABSOLUTE)
  get_filename_component(_dir "${_dir}" DIRECTORY)  # drop the package name
  while(_dir MATCHES "/([Cc][Mm][Aa][Kk][Ee])$")
    get_filename_component(_dir "${_dir}" DIRECTORY)
  endwhile()
  if(_dir MATCHES "/(lib|lib64|lib32)(/[^/]+)?$")
    get_filename_component(_dir "${_dir}" DIRECTORY)
  endif()
  set(${out_var} "${_dir}" PARENT_SCOPE)
endfunction()

# Fail the configure when LLVM and MLIR do not come from one install.
#
# The LLVM imported targets and the MLIR archives are built as a set. Mixing
# them (e.g. LLVM 17 imported targets beside MLIR 18 archives) still links far
# enough to produce a page of "undefined reference to llvm::Instruction::
# setNonNeg" style errors in which nothing names the cause, so the mismatch is
# caught here instead, with both resolved paths.
function(a_require_matching_llvm_mlir llvm_dir mlir_dir llvm_version mlir_version)
  if(NOT llvm_dir OR NOT mlir_dir)
    return()
  endif()
  _a_config_install_prefix("${llvm_dir}" _a_llvm_prefix)
  _a_config_install_prefix("${mlir_dir}" _a_mlir_prefix)
  string(REGEX MATCH "^[0-9]+" _a_llvm_major "${llvm_version}")
  string(REGEX MATCH "^[0-9]+" _a_mlir_major "${mlir_version}")

  string(CONCAT _a_report
      "  LLVM: ${_a_llvm_prefix} (version ${llvm_version}, LLVM_DIR=${llvm_dir})\n"
      "  MLIR: ${_a_mlir_prefix} (version ${mlir_version}, MLIR_DIR=${mlir_dir})\n"
      "Pass -DLLVM_DIR and -DMLIR_DIR from a single install, e.g.\n"
      "  -DLLVM_DIR=/usr/lib/llvm-18/lib/cmake/llvm -DMLIR_DIR=/usr/lib/llvm-18/lib/cmake/mlir\n")

  if(NOT _a_llvm_prefix STREQUAL _a_mlir_prefix)
    message(FATAL_ERROR
      "LLVM and MLIR must come from the same install, but these are two prefixes:\n"
      "${_a_report}")
  endif()
  if(_a_llvm_major AND _a_mlir_major AND NOT _a_llvm_major STREQUAL _a_mlir_major)
    message(FATAL_ERROR
      "LLVM and MLIR must come from the same install; these are two major versions:\n"
      "${_a_report}")
  endif()
endfunction()
