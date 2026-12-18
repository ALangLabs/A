add_executable(a main.cpp)
# a::mlir_core provides `a precompile`/`a mlir-opt` and the in-process MLIR
# backend the pipeline calls. Its public include dir exposes src/astra/mlir/
# so "mlir/driver.hpp" resolves.
target_include_directories(a PRIVATE ${CMAKE_SOURCE_DIR}/src/astra/mlir)
# a::mlir_core is whole-archived so every native entry point pipeline.cpp
# references is present regardless of static-lib link order.
target_link_libraries(a PRIVATE a_driver a_vm_runtime
    "$<LINK_LIBRARY:WHOLE_ARCHIVE,a::mlir_core>")
