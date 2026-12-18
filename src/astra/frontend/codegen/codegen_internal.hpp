#pragma once
// Internal shared types/helpers for the MLIR emitter
// (frontend/mlir/mlir_emit_ad.cpp). Not part of the public codegen.hpp
// interface.
#include <cstdint>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "ast/builtins.hpp"
#include "name-resolution/module_loader.hpp"
#include "strings/float_text.hpp"
#include "strings/utf8.hpp"

namespace a {

// Builtin name/BuiltinId -> runtime id tables. Generated from the A_BI_*
// enum order in src/astra/runtime/a_runtime.h by
// tooling/gen/gen_builtin_ids.py; `ctest -R codegen-tables` fails when the
// checked-in copy is stale.
#include "builtin_ids.inc"

// Follow `from "x.astra" import name` re-exports (package __init__ modules) to
// the module that actually declares `name`. Returns {moduleId, name};
// unchanged when there is no re-export. Moved here from codegen.cpp when
// the assembly backend was removed; the LLVM emitter is the only consumer.
inline std::pair<int, std::string> resolveModuleMember(
    const ModuleGraph& graph, int moduleId, const std::string& name) {
  std::string cur = name;
  for (int depth = 0; moduleId >= 0 && depth < 16; ++depth) {
    if (moduleId >= (int)graph.modules.size()) break;
    const Module& mod = graph.at(moduleId);
    if (!mod.program) break;
    bool declared = false;
    for (const StmtPtr& s : mod.program->statements) {
      if ((s->kind == StmtKind::FnDecl &&
           static_cast<const FnDecl*>(s.get())->name == cur) ||
          (s->kind == StmtKind::StructDecl &&
           static_cast<const StructDecl*>(s.get())->name == cur) ||
          (s->kind == StmtKind::EnumDecl &&
           static_cast<const EnumDecl*>(s.get())->name == cur) ||
          (s->kind == StmtKind::Let &&
           static_cast<const LetStmt*>(s.get())->name == cur)) {
        declared = true;
        break;
      }
    }
    if (declared) break;
    int nextId = -1;
    std::string nextName;
    for (const StmtPtr& s : mod.program->statements) {
      if (s->kind != StmtKind::FromImport) continue;
      const FromImportStmt* im = static_cast<const FromImportStmt*>(s.get());
      if (im->nativeModule || im->pythonModuleImport || im->moduleId < 0)
        continue;
      for (const auto& item : im->items) {
        if (item.name == cur || (!item.alias.empty() && item.alias == cur)) {
          nextId = im->moduleId;
          nextName = item.name;
          break;
        }
      }
      if (nextId >= 0) break;
    }
    if (nextId < 0) break;
    moduleId = nextId;
    cur = nextName;
  }
  return {moduleId, cur};
}

}  // namespace a
