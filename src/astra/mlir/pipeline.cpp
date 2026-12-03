//===- pipeline.cpp - A MLIR pass pipeline implementation -------*- C++ -*-===//
//
// Part of the A project. See docs/mlir-architecture.md.
//
//===----------------------------------------------------------------------===//

#include "pipeline.hpp"

#include "passes/ACanonicalize.hpp"
#include "passes/ALowerToLLVM.hpp"
#include "passes/ALowerTyped.hpp"

#include "mlir/Dialect/Arith/IR/Arith.h"
#include "mlir/Dialect/ControlFlow/IR/ControlFlow.h"
#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/Index/IR/IndexDialect.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/SCF/IR/SCF.h"
#include "mlir/Dialect/Vector/IR/VectorOps.h"
#include "mlir/IR/DialectRegistry.h"
#include "mlir/IR/MLIRContext.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"

namespace mlir {
namespace a {
// Defined by the dialect workstream (src/astra/mlir/dialect/*.cpp); the
// canonical declaration lives in include/A/A.h, which cannot be included
// here because it pulls in TableGen-generated .inc headers.
void registerDialect(DialectRegistry &registry);
} // namespace a
} // namespace mlir

namespace a {

void registerADialect(mlir::MLIRContext &ctx) {
  // The `a` dialect keeps its registration hook in mlir::a (see A/A.h).
  // Forward-declared above: append its dialect allocator to the context's
  // registry, then force-load it.
  mlir::DialectRegistry registry;
  mlir::a::registerDialect(registry);
  ctx.appendDialectRegistry(registry);
  ctx.getOrLoadDialect("a");
}

void registerCoreDialectAllocators(mlir::DialectRegistry &registry) {
  registry.insert<mlir::func::FuncDialect, mlir::LLVM::LLVMDialect,
                  mlir::cf::ControlFlowDialect, mlir::scf::SCFDialect,
                  mlir::arith::ArithDialect, mlir::index::IndexDialect,
                  mlir::vector::VectorDialect>();
}

void loadCoreDialects(mlir::MLIRContext &ctx) {
  ctx.loadDialect<mlir::func::FuncDialect, mlir::LLVM::LLVMDialect,
                  mlir::cf::ControlFlowDialect, mlir::scf::SCFDialect,
                  mlir::arith::ArithDialect, mlir::index::IndexDialect,
                  mlir::vector::VectorDialect>();
}

void registerAllDialects(mlir::MLIRContext &ctx) {
  loadCoreDialects(ctx);
  registerADialect(ctx);
}

void registerAPasses() {
  static bool registered = [] {
    mlir::registerPass([] { return createACanonicalizePass(); });
    mlir::registerPass([] { return createALowerTypedPass(); });
    mlir::registerPass([] { return createALowerToLLVMPass(); });
    return true;
  }();
  (void)registered;
}

void buildAOptPipeline(mlir::PassManager &pm, int optLevel,
                       bool emitLlvmDialect) {
  pm.addPass(mlir::createCanonicalizerPass());
  pm.addPass(mlir::createCSEPass());

  if (optLevel > 0) {
    // Promote promotable alloca/loads/stores to SSA values. Legal only on
    // modules whose memory ops use standard memref/LLVM address semantics;
    // the pass leaves anything it cannot promote untouched.
    pm.addPass(mlir::createMem2Reg());
    pm.addPass(mlir::createSROA());
    pm.addPass(mlir::createCanonicalizerPass());
    pm.addPass(mlir::createCSEPass());
  }

  if (emitLlvmDialect) {
    registerAPasses();
    // Fold a-dialect boxing round-trips and constant chains before the
    // lowering passes consume them.
    pm.addPass(createACanonicalizePass());
    // a-lower-typed must run first: it consumes the M1 boxing ops
    // (a.to_aval/a.from_aval) into raw llvm dialect ops, and lowers any
    // remaining typed scalar results the a-lower-to-llvm boxed ABI cannot
    // represent.
    pm.addPass(createALowerTypedPass());
    pm.addPass(createALowerToLLVMPass());
    pm.addPass(mlir::createCanonicalizerPass());
    pm.addPass(mlir::createCSEPass());
  }
}

} // namespace a
