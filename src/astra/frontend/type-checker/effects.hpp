#pragma once
// Effect summaries for scheduling decisions.
//
// Auto-parfor and fiber scheduling must not reorder or overlap work that
// writes state visible outside the work item, performs ordered I/O, or calls
// something whose effects are unknown. Identifier spellings cannot answer
// that (a user function named `work` may write a global), so this pass
// summarizes effects from *resolved* symbols: CallExpr::calleeFunction for A
// functions and CallExpr::calleeBuiltin for runtime builtins, transitively
// through callees.
//
// The summary is a conservative over-approximation lifted over a small
// lattice. Unknown or dynamic calls are kEffectUnknown, which bars
// reordering; a function is only "parallel-safe" when nothing in its
// transitive body sets a barrier bit.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ast/fwd.hpp"

namespace a {

struct Expr;
struct CallExpr;
struct ModuleGraph;
struct SemaResult;

using Effects = std::uint32_t;

enum EffectBit : Effects {
  kEffectNone = 0u,
  // Writes bindings that are local to the analyzed function, or writes to an
  // array through an index the caller proved disjoint.
  kEffectLocalWrite = 1u << 0,
  // Writes state visible outside the work item: globals, captured bindings,
  // fields or elements of parameters, raw memory.
  kEffectSharedWrite = 1u << 1,
  // Observable, order-sensitive effects: printing, filesystem/net writes,
  // process control, shared counters/metrics/logs.
  kEffectIo = 1u << 2,
  // Can suspend the current fiber or be offloaded to the blocking pool
  // (sleep, pollable I/O, channels, joins). This is the only effect that
  // makes fiber-based parallelism profitable.
  kEffectMayYield = 1u << 3,
  // Unresolved callee, dynamic dispatch, or a builtin with no metadata.
  kEffectUnknown = 1u << 5,
};

// Effects that make overlapping or reordering unsafe.
inline constexpr Effects kEffectBarrier =
    kEffectSharedWrite | kEffectIo | kEffectUnknown;

// Effects of calling an A function or a runtime builtin, computed from
// resolved symbols and memoized. Const methods so an analysis can be held by
// a const emitter; the memo is an implementation detail.
class EffectAnalysis {
 public:
  EffectAnalysis(const ModuleGraph& graph, const SemaResult& sema);

  // Transitive body effects of `fn` (memoized; SCCs converge by fixpoint).
  Effects fn(const FnDecl* fn) const;
  // Effects of one call site: resolved A function, runtime builtin, or
  // kEffectUnknown for dynamic dispatch.
  Effects call(const CallExpr& call) const;
  // Effects of a statement list. `disjointVar` names a loop variable for
  // which `base[disjointVar] = ...` is already proven disjoint by the caller.
  Effects body(const std::vector<StmtPtr>& stmts,
               const std::string& disjointVar = std::string()) const;
  Effects expr(const Expr& e) const;

  // Effect metadata for a runtime builtin name (empty name => unknown).
  static Effects builtinEffects(const std::string& name);
  // "shared-write|io", for diagnostics; empty for a pure summary.
  static std::string describe(Effects e);

 private:
  const ModuleGraph& graph_;
  const SemaResult& sema_;
  mutable std::unordered_map<const FnDecl*, Effects> memo_;
  mutable std::unordered_set<const FnDecl*> onStack_;
  mutable bool closing_ = false;  // inside the post-DFS fixpoint sweep

  Effects resolveFn(const FnDecl* fn) const;
  void close_() const;
  friend struct EffectWalker;
};

}  // namespace a
