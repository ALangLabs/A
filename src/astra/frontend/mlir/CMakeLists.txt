# Direct MLIR backend (frontend -> .mlir -> in-process lowering -> .o).
# mlir_emit_ad.cpp is the `a`-dialect emitter — the only one: it feeds both
# `a run`/`a build` and the `a.mlir-opt` round-trip path.
add_library(a_mlir STATIC mlir_emit_ad.cpp)
target_link_libraries(a_mlir PUBLIC a_type_checker a_runtime a_project_options)
add_library(a::mlir ALIAS a_mlir)
