// `a`-dialect MLIR emitter (A -> .mlir -> a-lower-to-llvm -> LLVM IR).
// The `a`-dialect emitter: the only MLIR text emitter in the toolchain.
// Exposed under the emitMLIRDialect entry point for the in-process pipeline.
//
// DIALECT STATUS (verified against `a mlir-opt`, MLIR 18 + this tree's
// src/astra/mlir): this emitter produces the llvm-dialect op stream with the
// `a`-dialect ops that ARE text-expressible and semantics-preserving:
//   * every `a_*` runtime call (helpers callI64/callI64T/callI32T,
//     pin, frame push/pop, gc roots, a_runtime_init, a_fib_main,
//     a_test_main) emits `a.runtime.call "sym"(args) {signature = ...} :
//     (types) -> ret`. a-lower-to-llvm lowers it to `llvm.call @sym` with
//     the same signature inferred from lowered operand/result types.
//   * pointers that exclusively feed `a.runtime.call` pointer arguments
//     (cstrPtr/stringLiteralAval/char-literal globals, %gr0 in emitMain)
//     emit `a.addressof @g : !a.ptr` (lowers to llvm.mlir.addressof).
// Everything else stays llvm.* on purpose:
//   * a.func/a.return: the emitter's aval domain is raw i64 bit patterns;
//     a.func param unpack produces !a.aval/typed results and canonicalize
//     hoists llvm.mlir.constant out of a.func regions, breaking
//     a-lower-to-llvm (constant defined outside region).
//   * a.store/a.load/a.gep/a.alloca: verifiers require !a.ptr pointers and
//     a.store requires !a.aval/!a.ptr values; the emitter stores raw i64.
//   * a.const: result is always !a.aval; cannot feed i64 consumers.
//   * a.call: callee type must match operand/result types; A-fn ABI is the
//     packed argv pointer (callAFunction), which a.call cannot express.
//   * llvm.mlir.global, llvm.mlir.constant, control flow, llvm.return, and
//     addressof sites feeding llvm.load/store/ptrtoint stay llvm.*.
//
// Coverage: entry points, plain `fn` declarations and
// direct calls, let/assign/expr/return/if/while/do-while/for/loop/
// break/continue, literals (int/float/bool/char/string/array/tuple/map/set/
// range), unary and binary operators through the boxed runtime slow paths,
// indexing, field access, builtins via a_bi_call, top-level lets as globals.
// Deferred (clear error): extern fns, generics/comptime params.
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <cctype>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ast/ast.hpp"
#include "codegen/codegen_internal.hpp"
#include "fastpath_mlir.hpp"
#include "mlir/mlir_util.hpp"
#include "mlir/runtime_sigs.hpp"
#include "name-resolution/module_loader.hpp"
#include "name-resolution/native_modules.hpp"
#include "type-checker/sema.hpp"

namespace a {
namespace {

// Shared helpers live in mlir_util.hpp.
using mlirutil::avalIntEncode;
using mlirutil::kAvalTag;
using mlirutil::kInlineLim;
using mlirutil::parforEnabled;
using mlirutil::pfDenyName;
using mlirutil::runtimeDeclText;
using mlirutil::stemOf;

struct MlBinding {
  std::string slot;   // alloca SSA name (a !llvm.ptr value)
  std::string dropFn; // cname of struct `drop` method, "" if none
  // "aval" (default): slot holds a raw i64 aval word. Otherwise the MLIR
  // scalar type of the unboxed value stored in the slot ("i64"/"f64"/"i1");
  // only produced when Sema proves a scalar binding.
  std::string type = "aval";
  // Top-level global shadow (typed bindings only): when shadowSym is
  // non-empty, `slot` caches the typed value and `avalSlot` the boxed aval
  // word of the module global `shadowSym`. Stores keep both slots in sync;
  // the authoritative global is only rewritten at observation points
  // (flushShadows: scope pops, function ends, and calls that can run A
  // code). The slots stay valid because globals in globalWriteSyms_ are
  // never shadowed — only A code can write A globals.
  std::string shadowSym;
  std::string avalSlot;
};

// Typed scalar SSA value produced by evalExprT.
// kind == "aval": `name` is a raw i64 aval word (phase-1 representation).
// kind == "i64"/"f64"/"i1": `name` is an unboxed MLIR scalar of that type.
// isConst marks literal/constant-folded values so boxToAval can re-emit the
// cheap aval constant encoding instead of the range-checked box sequence.
struct TypedVal {
  std::string name;
  std::string kind = "aval";
  bool isConst = false;
  std::int64_t iConst = 0;
  double fConst = 0.0;
};

// ---- inlined a_*_fast runtime fast paths ------------------------------------
// The a_*_fast exports (src/astra/runtime/fastpath.c) are re-emitted here as
// llvm.func definitions so the LLVM inliner folds the NaN-box tag checks and
// the inline-int arithmetic into callers instead of paying a runtime call
// per operator. Semantics mirror fastpath.c exactly: every case the C fast
// path defers goes to the same *_slow export. linkonce_odr keeps the defs
// discardable and conflict-free if libaruntime.a's fastpath.o is ever pulled
// (its strong symbols simply win; behaviour is identical either way).

namespace {
// kFastPathMLIR packs all a_*_fast defs into one blob; split it into
// per-function fragments (lazily, once) so the emitter can append only the
// defs the module actually calls — the full blob is ~2.3k MLIR ops and
// parsing/optimizing unused defs dominated compile time.
struct FastPathFrag {
  std::string name;
  std::string text;
};
const std::vector<FastPathFrag>& fastPathFrags() {
  static const std::vector<FastPathFrag> v = [] {
    std::vector<FastPathFrag> out;
    const std::string s = fastpathmlir::kFastPathMLIR;
    std::vector<size_t> starts;
    for (size_t p = s.find("llvm.func @"); p != std::string::npos;
         p = s.find("llvm.func @", p + 1))
      starts.push_back(p);
    for (size_t i = 0; i < starts.size(); ++i) {
      const size_t b = starts[i];
      const size_t e = (i + 1 < starts.size()) ? starts[i + 1] : s.size();
      const size_t ns = b + 11;  // strlen("llvm.func @")
      const size_t ne = s.find('(', ns);
      if (ne == std::string::npos) continue;
      out.push_back({s.substr(ns, ne - ns), s.substr(b, e - b)});
    }
    return out;
  }();
  return v;
}
}  // namespace

class MlirDialectEmitter {
 public:
  MlirDialectEmitter(const ModuleGraph& graph, const SemaResult& sema,
              bool testMode = false, const std::string& testFilter = "")
      : graph_(graph), sema_(sema), testMode_(testMode),
        testFilter_(testFilter) {}

  bool run(std::string& out, std::string& error) {
    (void)sema_;
    error_ = &error;
    collectTopLevel();
    resolveInheritance();
    emitModuleOpen();
    emitDecls();
    emitExternDecls();
    emitGlobals();
    resolveImpls();
    collectGlobalWrites();
    collectCleanElemArrays();
    emitFunctions();
    emitStructCtors();
    emitMainBody();
    emitGcRoots();
    emitMain();
    emitLambdas();  // drain last: lambdas may be created anywhere
    // Inline-able a_*_fast fast-path definitions (fastpath.c semantics as
    // llvm.func bodies) so the LLVM optimizer folds tag checks into callers.
    // Emitted only for symbols the module actually calls: the full blob is
    // ~2.3k MLIR ops and parsing+optimizing unused defs dominated compile
    // time. Must run after emitLambdas (lambdas can emit _fast calls).
    emitUsedFastPaths();
    if (failed_) return false;
    out = pre_.str() + body_.str() + "}\n";
    return true;
  }

  // Per-module emission (Mojo-style .ambc prerequisite): emit ONLY the decls
  // owned by `moduleId` — its functions, struct ctors, globals, and a
  // `__a_m<id>_init` fn holding its global inits + top-level stmts. All
  // cross-module symbol tables are still collected (collectTopLevel scans the
  // whole graph), so calls/globals/methods in other modules resolve to the
  // same mangled symbols the whole-graph emitter produces. Program-global
  // pieces (runtime decls, __a_gc_root_mark, __a_main_body orchestration,
  // main/a_test_main) are NOT emitted; the consumer re-declares them.
  // Per-module emission: one standalone `module { }` per module.
  bool runModule(int moduleId, std::string& out, std::string& error) {
    if (moduleId < 0 || moduleId >= (int)graph_.modules.size()) {
      error = "mlir-a backend: emitModuleMLIR: invalid module id " +
              std::to_string(moduleId);
      return false;
    }
    emitOnlyModule_ = moduleId;
    error_ = &error;
    collectTopLevel();
    resolveInheritance();
    emitModuleOpen();
    // Per-module units parse standalone (package.cpp parseMlirText), so they
    // need the same runtime/intrinsic decls run() emits — llvm.call
    // @llvm.*.with.overflow.* callees are invisible to the @ident scan in
    // emitModuleDecls (dotted names), and the .ambc consumer only
    // re-declares kRuntimeSigs, not the kAdExtraSigs intrinsics. Duplicate
    // decls are removed by dedupLlvmFuncOps at merge time.
    emitDecls();
    emitExternDecls();
    resolveImpls();
    collectGlobalWrites();
    collectCleanElemArrays();
    emitGlobals();
    emitFunctions();
    emitStructCtors();
    emitModuleInit();
    emitLambdas();  // drain lambdas/parfors created by this module's code
    // Inline-able a_*_fast definitions for the ops this module calls. Without
    // these the optimizer only ever sees the libaruntime.a declaration and
    // every +,-,*,< in compiled code stays an out-of-line C call (~10 ns).
    // linkonce_odr keeps the copies mergeable across the package's modules.
    emitUsedFastPaths();
    emitModuleDecls();  // last: scans emitted text for foreign @symbol refs
    if (failed_) return false;
    out = pre_.str() + body_.str() + "}\n";
    return true;
  }

  // Entry-body emission for per-module .ambc packages: `out` = the entry
  // fn's body statements (splice-ready for the consumer's synthesized
  // __a_main_body), `support` = a `module { ... }` document with the
  // module-level ops the body created (literal globals, auto-vivified
  // __a_g_ globals, lambda/parfor helpers) for the precompile step to merge
  // into the entry module's .ambc. Mirrors MlirEmitter::runEntryBody.
  bool runEntryBody(std::string& out, std::string& support,
                    std::string& error);

 private:
  const ModuleGraph& graph_;
  const SemaResult& sema_;
  std::string* error_ = nullptr;
  bool failed_ = false;

  std::ostringstream pre_;   // module { ... decls + globals
  std::ostringstream body_;  // llvm.func definitions (outside module? no—inside)
  std::ostringstream fn_;    // current function body
  std::ostringstream fnAllocs_;  // hoisted entry-block allocas
  std::unordered_set<const Stmt*> redeclLets_;  // redeclared top-level `x: T = v`
  std::string curFnName_, curFnFile_;
  int curFnLine_ = 0;

  std::unordered_map<std::string, std::string> fnCnames_;
  std::unordered_map<std::string, std::string> globals_;
  // import aliases: local name -> native module name (for mod.member calls)
  std::unordered_map<std::string, std::string> nativeAliases_;
  // from-imported builtin members: local name -> builtin name
  std::unordered_map<std::string, std::string> builtinAliases_;
  // from-imported native constants: local name -> constant name (PI/E/...)
  std::unordered_map<std::string, std::string> constAliases_;
  // A-module support: (moduleId, fnName) -> FnDecl* ; local alias -> FnDecl*
  std::map<std::pair<int, std::string>, const FnDecl*> moduleFns_;
  std::unordered_map<std::string, const FnDecl*> aModuleFnAliases_;
  // import "foo.astra" [as x]: alias -> moduleId
  std::unordered_map<std::string, int> aModuleAliases_;
  // per-module top-level lets: (moduleId, name) -> global symbol, for
  // module-member value resolution (os.name, os.path, ...)
  std::map<std::pair<int, std::string>, std::string> moduleGlobals_;
  int curModuleId_ = -1;  // module owning the code currently being emitted
  // moduleId -> exported local name -> (source moduleId, original name)
  std::map<int, std::map<std::string, std::pair<int, std::string>>> moduleReexports_;
  // from-imported module-level values: local name -> (moduleId, member name);
  // resolved lazily to a global symbol at use sites (covers `let`/implicit
  // globals re-exported through __init__ chains)
  std::unordered_map<std::string, std::pair<int, std::string>> moduleGlobalAliases_;
  // (moduleId, structName) -> ctor cname
  std::map<std::pair<int, std::string>, std::string> moduleStructCtors_;
  // python module aliases: local name -> python module path
  std::unordered_map<std::string, std::string> pythonAliases_;
  // from python:x import f: local name -> (module, member)
  std::unordered_map<std::string, std::pair<std::string, std::string>> pyMemberAliases_;
  struct GlobalInit {
    int moduleId;
    const LetStmt* stmt;
  };
  std::vector<GlobalInit> globalInits_;
  struct TopStmt {
    int moduleId;
    const Stmt* stmt;
  };
  std::vector<TopStmt> topStmts_;
  const FnDecl* entry_ = nullptr;
  // fn decls in emission order
  std::vector<std::pair<const FnDecl*, int>> fnDecls_;
  std::unordered_map<const FnDecl*, std::string> fnDeclCnames_;
  std::unordered_map<std::string, const FnDecl*> fnByCname_;
  struct MlStruct {
    std::string displayName;
    std::string ctorCname;
    int moduleId = -1;
    std::string baseName;  // `class C(Base)`; empty when no base class
    std::vector<std::string> fieldNames;
    std::vector<std::pair<std::string, std::string>> methods;  // name -> cname
  };
  struct MlVariant {
    int tag = 0;
    bool algebraic = false;
    std::vector<std::string> payloadFields;
    std::int64_t value = 0;
  };
  std::unordered_map<std::string, MlVariant> enumVariants_;  // "Enum.Variant" -> info
  std::vector<MlStruct> structs_;
  std::unordered_map<std::string, std::string> structCtors_;
  // method FnDecls to emit: (decl, cname)
  std::vector<std::pair<const FnDecl*, std::string>> methodFns_;
  std::unordered_map<std::string, const FnDecl*> methodDecls_;  // cname -> decl
  std::vector<const ImplDecl*> pendingImpls_;
  struct PendingLambda {
    const LambdaExpr* expr;
    std::vector<std::string> captures;  // names, sorted
    std::string cname;
    int moduleId = -1;
  };
  std::vector<PendingLambda> pendingLambdas_;
  int lamCounter_ = 0;
  struct PendingParfor {
    const ForStmt* stmt;
    std::vector<std::string> capNames;
    std::string cname;
    int moduleId = -1;
    bool unitStep = false;    // step is the literal +-1 (worker fast advance)
  };
  std::vector<PendingParfor> pendingParfors_;
  int parforCounter_ = 0;
  // memo for "may this function park a fiber", per candidate-body scan
  std::map<const FnDecl*, bool> pfBlockMemo_;
  std::set<const FnDecl*> pfBlockStack_;
  // >=0 restricts emission to one module's owned decls (runModule path);
  // symbol tables still cover the whole graph so cross-module references
  // resolve to identical mangled names. -1 = whole-graph mode.
  int emitOnlyModule_ = -1;
  // ImplDecl -> owning module, and impl method FnDecl -> owning module
  // (Sema leaves impl methods at moduleId=-1; only consulted in split mode).
  std::unordered_map<const ImplDecl*, int> implModule_;
  std::unordered_map<const FnDecl*, int> implMethodModule_;
  // Entry-body mode (runEntryBody): emitter-private symbols get
  // "__a_e"-flavored names (__a_estr/__a_echr/__a_ecstr/__a_elam_/
  // __a_epf_) so they cannot collide with the per-module units'
  // __a_str/__a_chr/__a_cstr/__a_lam_/__a_pf_ counters (which restart per
  // module). privPrefix() yields "__a_e" in this mode, "__a_" otherwise.
  bool entryBodyMode_ = false;
  // The consumer's synthesized __a_main_body has no a_frame_push, so the
  // entry body's own `return` must not emit a_frame_pop (whole-graph
  // __a_main_body pushes one frame for itself). Only suppresses the pop
  // while emitting the entry body's statements — helper funcs keep
  // balanced push/pop.
  bool suppressFramePop_ = false;
  std::string privPrefix() const { return entryBodyMode_ ? "__a_e" : "__a_"; }
  bool inFnBody_ = false;
  bool inUserFn_ = false;  // inside a user fn/lambda/parfor body (not main_body)
  // Enclosing loop statements around the statement being emitted. Auto-parfor
  // only fires at depth 0: a loop nested in another loop runs its workers
  // once per outer iteration, which costs more than the serial loop.
  int loopNestDepth_ = 0;
  bool inEntryBody_ = false;  // inside the entry fn's body in __a_main_body
  // Unboxed i64/f64/i1 scalars for Sema-proven Int/Float/Bool exprs are the
  // only representation: the boxed llvm-dialect emitter and the flag that
  // selected it were removed, so every typed path below is always live.
  static constexpr bool typed_ = true;
  // Per-function assign-kind safety scan for typed bindings: bitmask of the
  // scalar kinds (`scalarKindBit`) seen in AssignStmt values targeting each
  // name anywhere in the function body. A binding may only be typed when
  // every recorded assign kind equals the binding kind (unannotated A
  // bindings rebind freely, so `x = 5; x = "s"` must stay aval).
  std::unordered_map<std::string, int> assignKindMask_;
  bool assignScanPending_ = false;
  // Top-level global shadows (typed_ only): a scalar module global cached in
  // a typed stack slot while top-level statements run. globalWriteSyms_
  // holds every global symbol any function body may write (collected once
  // per run by collectGlobalWrites); a global in that set is never shadowed.
  // Only A code can write A globals — C builtins and Python interop have no
  // handle to the global table — so a shadowed global's slot stays in sync
  // with its write-through global for the scope's whole lifetime.
  std::unordered_set<std::string> globalWriteSyms_;
  // names written by functions whose module id is unknown: block shadowing
  // by name everywhere (conservative).
  std::unordered_set<std::string> globalWriteNamesAny_;
  // Typed-call ABI: eligible fns emit a `__a_tc_<cname>` core taking/returning
  // raw scalars plus a boxed-ABI thunk under `<cname>`. inTypedCore_ marks
  // body emission inside a core (typed returns, no argv params).
  bool inTypedCore_ = false;
  // A typed core whose body cannot call anything, allocate, or trap needs no
  // frame hooks: there is no young object to track, no traceback to enrich,
  // and no stack overflow risk. Skipping a_frame_push/pop on these leaf cores
  // lets LLVM fully inline them (the calls are opaque side effects otherwise)
  // — without this, a call in a hot loop keeps two runtime calls per iteration
  // even after the callee body is inlined (100x+ slowdown on call-heavy code).
  bool curFnFrameFree_ = false;
  // Recursive typed cores: their body is proven free of runtime calls (so
  // nothing inside can panic and no traceback frame is ever read), but the
  // recursion itself still has to raise stack overflow instead of faulting.
  // They keep the inline guard and skip the push/pop bookkeeping.
  bool curFnGuardOnly_ = false;
  std::unordered_map<const FnDecl*, bool> frameFreeMemo_;
  std::unordered_set<const FnDecl*> frameCyclic_;  // in a recursive call cycle
  std::unordered_set<const FnDecl*> frameFreeVisiting_;
  std::string typedCoreRetKind_;
  std::unordered_map<const FnDecl*, int> typedCoreCache_;  // 1=yes, -1=no
  bool testMode_ = false;
  std::string testFilter_;

  // current function state
  std::vector<std::map<std::string, MlBinding>> scopes_;
  // RAII drops: per-scope list of (slot, dropFnCname), emitted LIFO at
  // scope exit — mirrors LlvmEmitter's DropRec frames.
  std::vector<std::vector<std::pair<std::string, std::string>>> dropStack_;
  // struct display/full name -> MlStruct index for drop lookup
  std::unordered_map<std::string, size_t> structByName_;
  std::vector<std::string> rootSyms_;  // global syms registered as GC roots
  std::unordered_map<std::int64_t, std::string> constCache_;
  int vCounter_ = 0;
  int labelCounter_ = 0;
  int strCounter_ = 0;
  std::vector<std::string> breakLabels_;
  std::vector<std::string> contLabels_;
  std::vector<const Stmt*> pendingDefers_;  // function-scope defer (MVP)
  bool terminated_ = false;  // current block already has a terminator

  void fail(const std::string& msg) {
    if (failed_) return;
    failed_ = true;
    *error_ = "mlir-a backend: " + msg;
  }
  void failAt(const std::string& msg, const Expr* e) {
    (void)e;
    fail(msg);
  }
  void failAt(const std::string& msg, const Stmt* s) {
    if (s) {
      std::ostringstream ss;
      ss << msg << " (stmt kind " << (int)s->kind << " @line " << s->span.line << ")";
      fail(ss.str());
      return;
    }
    fail(msg);
  }

  std::string nv() { return "%v" + std::to_string(vCounter_++); }
  std::string nl() { return "L" + std::to_string(labelCounter_++); }

  // ---- constants -------------------------------------------------------------
  std::string c64(std::int64_t v) {
    // No cross-block caching: a constant defined in one MLIR block does not
    // dominate sibling blocks. Fresh constant per use site; canonicalize
    // dedupes later. (constCache_ kept for potential dominator-aware reuse.)
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.constant(" << v << " : i64) : i64\n";
    return r;
  }
  std::string avalInt(std::int64_t v) {
    if (v >= -kInlineLim && v < kInlineLim) return c64(avalIntEncode(v));
    return callI64("a_i64n", {c64(v)});
  }
  std::string avalDbl(double d) {
    if (d != d) return c64(9221120237041090560LL);
    std::uint64_t u;
    std::memcpy(&u, &d, 8);
    return c64((std::int64_t)u);
  }
  std::string avalBool(bool b) { return c64(b ? (std::int64_t)kAvalTag + 6 : (std::int64_t)kAvalTag + 4); }

  // ---- memory ------------------------------------------------------------------
  std::string allocaI64() {
    std::string r = nv();
    std::string sz = nv();
    fnAllocs_ << "  " << sz << " = llvm.mlir.constant(1 : i64) : i64\n";
    fnAllocs_ << "  " << r << " = llvm.alloca " << sz
              << " x !llvm.array<1 x i64> : (i64) -> !llvm.ptr\n";
    return r;
  }
  std::string allocaArr(int n) {
    int m = n > 0 ? n : 1;
    std::string r = nv();
    std::string sz = nv();
    fnAllocs_ << "  " << sz << " = llvm.mlir.constant(" << m << " : i64) : i64\n";
    fnAllocs_ << "  " << r << " = llvm.alloca " << sz
              << " x !llvm.array<" << m << " x i64> : (i64) -> !llvm.ptr\n";
    return r;
  }
  std::string gepIdx(const std::string& p, const std::string& idx) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.getelementptr " << p << "[" << idx
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i64\n";
    return r;
  }
  void store(const std::string& p, const std::string& v) {
    fn_ << "  llvm.store " << v << ", " << p << " : i64, !llvm.ptr\n";
  }
  std::string load(const std::string& p) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.load " << p << " : !llvm.ptr -> i64\n";
    return r;
  }
  void pin(const std::string& p) {
    fn_ << "  a.runtime.call \"a_pin_slot\"(" << p
        << ") {signature = \"(!llvm.ptr) -> ()\"} : (!llvm.ptr) -> ()\n";
  }
  std::string nullPtr() {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.zero : !llvm.ptr\n";
    return r;
  }

  // ---- calls -------------------------------------------------------------------
  // `a.runtime.call` form: callee is the C symbol name (StrAttr); the
  // `signature` attr documents the LLVM-level signature (lowering infers the
  // call type from the already-lowered operand/result types).
  std::string runtimeSig(const std::string& args, const std::string& ret) {
    return "(" + args + ") -> " + ret;
  }

  // all-i64 args -> i64 result
  // runtime symbols that can execute A code (fn values, builtins with
  // callbacks, methods, fibers): their callees read module globals
  // directly, so active top-level shadows must flush first. C-only helpers
  // (arith, containers, attr/index on structs, python interop) cannot see
  // A globals and need no flush.
  static bool callRunsACode(const std::string& s) {
    return s == "a_call" || s == "a_bi_call" || s == "a_builtin" ||
           s == "a_method" || s == "a_call_method" ||
           s == "a_fib_spawn" || s == "a_fib_spawn_handle" ||
           s == "a_fnon_call";
  }
  std::string callI64(const std::string& sym, const std::vector<std::string>& args) {
    if (callRunsACode(sym)) flushShadows();
    std::string r = nv();
    std::string s = "  " + r + " = a.runtime.call \"" + sym + "\"(";
    std::string tys;
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) { s += ", "; tys += ", "; }
      s += args[i];
      tys += "i64";
    }
    s += ") {signature = \"" + runtimeSig(tys, "i64")
         + "\"} : (" + tys + ") -> i64\n";
    fn_ << s;
    return r;
  }
  // typed args -> i64 result
  // aval-ish i64 args -> f64 result (the unboxed double map read).
  std::string callF64(const std::string& sym, const std::vector<std::string>& args) {
    if (callRunsACode(sym)) flushShadows();
    std::string r = nv();
    std::string s = "  " + r + " = a.runtime.call \"" + sym + "\"(";
    std::string tys;
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) { s += ", "; tys += ", "; }
      s += args[i];
      tys += "i64";
    }
    s += ") {signature = \"" + runtimeSig(tys, "f64")
         + "\"} : (" + tys + ") -> f64\n";
    fn_ << s;
    return r;
  }
  std::string callI64T(const std::string& sym,
                       const std::vector<std::pair<std::string, std::string>>& args) {
    if (callRunsACode(sym)) flushShadows();
    std::string r = nv();
    std::string s = "  " + r + " = a.runtime.call \"" + sym + "\"(";
    std::string tys;
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) { s += ", "; tys += ", "; }
      s += args[i].second;
      tys += args[i].first;
    }
    s += ") {signature = \"" + runtimeSig(tys, "i64")
         + "\"} : (" + tys + ") -> i64\n";
    fn_ << s;
    return r;
  }
  // typed args -> i32 result
  std::string callI32T(const std::string& sym,
                       const std::vector<std::pair<std::string, std::string>>& args) {
    if (callRunsACode(sym)) flushShadows();
    std::string r = nv();
    std::string s = "  " + r + " = a.runtime.call \"" + sym + "\"(";
    std::string tys;
    for (size_t i = 0; i < args.size(); ++i) {
      if (i) { s += ", "; tys += ", "; }
      s += args[i].second;
      tys += args[i].first;
    }
    s += ") {signature = \"" + runtimeSig(tys, "i32")
         + "\"} : (" + tys + ") -> i32\n";
    fn_ << s;
    return r;
  }
  // pack aval args into [n x i64] argv array, return ptr
  std::string argvPack(const std::vector<std::string>& args) {
    int n = (int)args.size();
    std::string av = allocaArr(n > 0 ? n : 1);
    for (int i = 0; i < n; ++i) store(gepIdx(av, c64(i)), args[i]);
    return av;
  }
  // A-function call: argv[0]=env(kNone), argv[1..]=args
  std::string callAFunction(const std::string& cname,
                            const std::vector<std::string>& args) {
    int n = (int)args.size() + 1;
    std::string av = allocaArr(n);
    store(gepIdx(av, c64(0)), c64((std::int64_t)kAvalTag | 0x2));  // A_NONE env
    for (int i = 0; i < (int)args.size(); ++i)
      store(gepIdx(av, c64(i + 1)), args[i]);
    flushShadows();  // user fn reads globals directly
    std::string r = nv();
    fn_ << "  " << r << " = llvm.call @" << cname << "(" << av
        << ") : (!llvm.ptr) -> i64\n";
    return r;
  }
  // builtin call: a_bi_call(id, argc, argv)
  std::string callBuiltin(int id, const std::vector<std::string>& args) {
    std::string av = argvPack(args);
    return callI64T("a_bi_call",
                    {{"i64", c64(id)}, {"i64", c64((std::int64_t)args.size())},
                     {"!llvm.ptr", av}});
  }
  // generic value call: a_call(fn, argc, argv)
  std::string callValue(const std::string& fnval, const std::vector<std::string>& args) {
    std::string av = argvPack(args);
    return callI64T("a_call",
                    {{"i64", fnval}, {"i64", c64((std::int64_t)args.size())},
                     {"!llvm.ptr", av}});
  }

  // ---- scope --------------------------------------------------------------------
  void pushScope() { scopes_.emplace_back(); dropStack_.emplace_back(); }
  void emitDropAt(const std::string& slot, const std::string& fn) {
    if (fn.empty() || failed_) return;
    std::string self;
    if (slot.rfind("g:", 0) == 0) {
      std::string r = nv();
      fn_ << "  " << r << " = llvm.mlir.addressof @" << slot.substr(2) << " : !llvm.ptr\n";
      self = load(r);
    } else self = load(slot);
    callAFunction(fn, {self});
  }
  void removeDrop(const std::string& slot) {
    for (auto& f : dropStack_)
      f.erase(std::remove_if(f.begin(), f.end(),
          [&](const std::pair<std::string,std::string>& r){ return r.first == slot; }), f.end());
  }
  // pop a top-level module scope without dropping "g:" global-drop records
  // early: they must live until __a_main_body's emitAllDrops, exactly as if
  // the module boundary hadn't introduced a scope.
  void popModuleScope() {
    if (dropStack_.size() >= 2) {
      auto& top = dropStack_.back();
      auto& parent = dropStack_[dropStack_.size() - 2];
      for (auto it = top.begin(); it != top.end();) {
        if (it->first.rfind("g:", 0) == 0) {
          parent.push_back(*it);
          it = top.erase(it);
        } else ++it;
      }
    }
    popScope();
  }
  void popScope() {
    flushScopeShadows();  // dying shadows must reach their globals
    if (!dropStack_.empty()) {
      auto& dr = dropStack_.back();
      for (auto it = dr.rbegin(); it != dr.rend(); ++it)
        emitDropAt(it->first, it->second);
      dr.clear();
    }
    dropStack_.pop_back();
    scopes_.pop_back();
  }
  // drops for all live frames (return paths)
  void emitAllDrops() {
    flushShadows();  // deferred assigns may have updated shadow slots
    for (auto fi = dropStack_.rbegin(); fi != dropStack_.rend(); ++fi)
      for (auto it = fi->rbegin(); it != fi->rend(); ++it)
        emitDropAt(it->first, it->second);
    for (auto& f : dropStack_) f.clear();
  }
  MlBinding* lookup(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      auto f = it->find(name);
      if (f != it->end()) return &f->second;
    }
    return nullptr;
  }
  // const variant for analysis helpers (resolveCallFn): does a local/param
  // binding shadow this name in the current function?
  bool hasLocal(const std::string& name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
      if (it->find(name) != it->end()) return true;
    return false;
  }
  void bindLocal(const std::string& name, const std::string& aval) {
    std::string slot = allocaI64();
    store(slot, aval);
    MlBinding b;
    b.slot = slot;
    scopes_.back()[name] = b;
  }
  // global symbol for `name` visible from the current module, "" if none.
  // Globals are module-scoped: inside module M only M's top-level lets are
  // visible by bare name (cross-module access goes through mod.member).
  std::string globalSymFor(const std::string& name) {
    if (curModuleId_ >= 0) {
      auto mg = moduleGlobals_.find({curModuleId_, name});
      if (mg != moduleGlobals_.end()) return mg->second;
      return "";
    }
    auto g = globals_.find(name);
    return g != globals_.end() ? g->second : "";
  }
  // load a binding's current value as an aval i64 word. Typed bindings are
  // loaded unboxed then re-boxed (boxToAval), so every existing aval
  // consumer stays correct.
  std::string bindingValue(const std::string& name, bool& isGlobal) {
    // shadowed global: the aval slot already holds the boxed word — skip
    // the typed load + re-box round-trip.
    if (MlBinding* b = lookup(name); b && !b->avalSlot.empty()) {
      isGlobal = false;
      return load(b->avalSlot);
    }
    TypedVal tv = bindingValueT(name, isGlobal);
    return tv.kind == "aval" ? tv.name : boxToAval(tv);
  }
  // store an aval i64 word into a binding; typed bindings decode it back to
  // their scalar kind first (unchecked: Sema + the assign-kind scan prove
  // the dynamic type).
  void storeBinding(const std::string& name, const std::string& val) {
    if (MlBinding* b = lookup(name)) {
      if (b->type != "aval") {
        storeTypedFromAval(*b, val);
        if (!b->avalSlot.empty()) store(b->avalSlot, val);
        return;
      }
      store(b->slot, val);
      return;
    }
    std::string sym = globalSymFor(name);
    if (sym.empty()) {
      // auto-vivify: treat first write to an unbound name as a new global
      // (covers from-imported/module-level bindings the MVP doesn't model).
      sym = curModuleId_ >= 0
                ? "__a_g_" + std::to_string(curModuleId_) + "_" + name
                : "__a_g_" + name;
      if (curModuleId_ >= 0) moduleGlobals_[{curModuleId_, name}] = sym;
      globals_[name] = sym;
      rootSyms_.push_back(sym);
      pre_ << "  llvm.mlir.global @" << sym << "(0 : i64) : i64\n";
    }
    {
      std::string r = nv();
      fn_ << "  " << r << " = llvm.mlir.addressof @" << sym << " : !llvm.ptr\n";
      store(r, val);
    }
  }

  // ---- top-level global shadows ----------------------------------------------
  // A scalar global written only by top-level statements can be cached in a
  // typed stack slot for the duration of its module's top-level code: every
  // store writes through to the authoritative global (functions and other
  // modules keep reading it), and reads use the unboxed slot. The slot is
  // reloaded from the global whenever an intervening call may have run user
  // code that could have written it (epoch check).

  // write the authoritative aval global backing a shadow binding
  void storeShadowGlobal(const MlBinding& b, const std::string& aval) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << b.shadowSym
        << " : !llvm.ptr\n";
    store(r, aval);
  }
  // push every active shadow's current aval into its authoritative global.
  // Required before any call that can execute A code (callees read globals
  // directly, bypassing the slots) and at function exits. Inside function
  // bodies no binding carries shadowSym, so this emits nothing.
  void flushShadows() {
    for (auto& scope : scopes_)
      for (auto& kv : scope) {
        MlBinding& b = kv.second;
        if (b.shadowSym.empty()) continue;
        storeShadowGlobal(b, load(b.avalSlot));
      }
  }
  // scope-pop variant: only shadows declared in the scope being destroyed
  // need flushing — outer shadows stay alive and are flushed at their own
  // observation points, so loop bodies don't pay a flush per iteration.
  void flushScopeShadows() {
    if (scopes_.empty()) return;
    for (auto& kv : scopes_.back()) {
      MlBinding& b = kv.second;
      if (!b.shadowSym.empty())
        storeShadowGlobal(b, load(b.avalSlot));
    }
  }
  // a `mod.name = v` store wrote global `gsym` directly, bypassing
  // storeBinding: resync any active shadow slots caching it.
  void resyncShadowGlobal(const std::string& gsym, const std::string& aval) {
    for (auto& scope : scopes_)
      for (auto& kv : scope) {
        MlBinding& b = kv.second;
        if (b.shadowSym != gsym) continue;
        storeTypedFromAval(b, aval);
        store(b.avalSlot, aval);
      }
  }
  // create a typed shadow for a top-level scalar global. Returns true when
  // the binding was installed (typed + aval slots seeded, global primed).
  bool tryShadowBind(const std::string& name, const TypedVal& tv) {
    if (!typed_ || tv.kind == "aval" || !canTypeBind(name, tv.kind)) return false;
    if (!inTopLevelStmts()) return false;
    std::string gsym = globalSymFor(name);
    if (gsym.empty()) {
      auto g = globals_.find(name);
      if (g != globals_.end()) gsym = g->second;
    }
    if (gsym.empty() || globalWriteSyms_.count(gsym) ||
        globalWriteNamesAny_.count(name)) return false;
    MlBinding b;
    b.type = tv.kind;
    b.shadowSym = gsym;
    b.avalSlot = allocaI64();
    if (tv.kind == "f64") b.slot = allocaF64();
    else b.slot = allocaI64();
    storeTypedVal(b, tv);
    std::string av = boxToAval(tv);
    store(b.avalSlot, av);
    storeShadowGlobal(b, av);  // prime the global for pre-flush observers
    scopes_.back()[name] = b;
    return true;
  }
  bool inTopLevelStmts() const {
    return !inUserFn_ && !inFnBody_ && !inEntryBody_ && !entryBodyMode_;
  }

  // ---- global write scan -------------------------------------------------------
  // Record every global symbol a function body may write, so top-level
  // shadows never cache a global that functions can mutate. Mirrors the
  // storeBinding/global-field-store resolution: bare `x = v` in module M's
  // fn writes M's {M,x} global (auto-vivified when absent); `mod.x = v`
  // writes the resolved module member global.
  void noteWriteName(const std::string& name, int modId) {
    if (modId < 0) { globalWriteNamesAny_.insert(name); return; }
    std::string sym;
    auto mg = moduleGlobals_.find({modId, name});
    sym = mg != moduleGlobals_.end() ? mg->second
          : "__a_g_" + std::to_string(modId) + "_" + name;
    globalWriteSyms_.insert(sym);
  }
  void scanWriteTarget(const Expr& t, int modId) {
    if (t.kind == ExprKind::Ident) {
      noteWriteName(static_cast<const IdentExpr&>(t).name, modId);
    } else if (t.kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(t);
      if (fx.object->kind == ExprKind::Ident) {
        auto ma = aModuleAliases_.find(
            static_cast<const IdentExpr&>(*fx.object).name);
        if (ma != aModuleAliases_.end()) {
          std::string gsym = moduleGlobalSym(ma->second, fx.field);
          if (!gsym.empty()) globalWriteSyms_.insert(gsym);
        }
      }
    }
    // Index targets mutate objects, not globals — nothing to record.
  }
  void scanStmtWrites(const Stmt& s, int modId) {
    switch (s.kind) {
      case StmtKind::Assign: {
        const AssignStmt& as = static_cast<const AssignStmt&>(s);
        scanWriteTarget(*as.target, modId);
        break;
      }
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(s);
        for (const auto& br : is.branches) scanWritesIn(br.body, modId);
        scanWritesIn(is.elseBody, modId);
        break;
      }
      case StmtKind::While:
        scanWritesIn(static_cast<const WhileStmt&>(s).body, modId); break;
      case StmtKind::DoWhile:
        scanWritesIn(static_cast<const DoWhileStmt&>(s).body, modId); break;
      case StmtKind::For:
        scanWritesIn(static_cast<const ForStmt&>(s).body, modId); break;
      case StmtKind::Loop:
        scanWritesIn(static_cast<const LoopStmt&>(s).body, modId); break;
      case StmtKind::Defer: {
        const DeferStmt& ds = static_cast<const DeferStmt&>(s);
        if (ds.body) scanStmtWrites(*ds.body, modId);
        break;
      }
      default: break;
    }
  }
  void scanWritesIn(const std::vector<StmtPtr>& stmts, int modId) {
    for (const StmtPtr& s : stmts) if (s) scanStmtWrites(*s, modId);
  }
  void collectGlobalWrites() {
    globalWriteSyms_.clear();
    for (const auto& p : fnDecls_) {
      if (p.first && !p.first->body.empty())
        scanWritesIn(p.first->body, p.first->moduleId);
    }
    for (const auto& p : methodFns_) {
      if (p.first && !p.first->body.empty())
        scanWritesIn(p.first->body, p.first->moduleId);
    }
    if (entry_ && !entry_->body.empty())
      scanWritesIn(entry_->body, entry_->moduleId);
  }

  // ---- provably element-typed arrays -----------------------------------------
  // cleanElemNames_: bare global name -> scalar elem kind ("i1"/"i64"/"f64")
  // when the WHOLE program proves every array bound to that name only ever
  // holds that element kind:
  //   * exactly one binding write, whose value is Array{scalar-elem}
  //   * the name never escapes — every Ident use is an IndexExpr object
  //     (reads `name[i]` and stores `name[i] = v` both qualify; aliasing,
  //     calls, iteration, rebinding, slices, method calls all disqualify)
  //   * every index-store value has the same scalar kind
  //   * the name never appears as a struct-field/module-member name
  //     (Field/SafeNav) — that channel could mutate the array invisibly
  // Name-based and deliberately over-conservative: a same-named violation
  // in any scope or module disqualifies the name everywhere, which is
  // always the safe direction. Use sites additionally require the Ident
  // to resolve to a module global (no local binding shadows it).
  std::unordered_map<std::string, std::string> cleanElemNames_;
  // Per-body variant for fn-local arrays: a local can't be named outside
  // its own body, so the escape/store-kind proof only needs that body's
  // statements. Keyed by the FnDecl being emitted; synthetic contexts
  // (lambdas, parfors, thunks) use throwaway FnDecls that never match.
  std::unordered_map<const FnDecl*, std::unordered_map<std::string, std::string>>
      cleanLocalElem_;
  // Per body: locals that are only ever used as the object of an index
  // expression (never passed, returned, aliased or iterated bare). Their
  // Sema map type is therefore the only way values got in, which is what
  // licenses the unboxed map read.
  std::unordered_map<const FnDecl*, std::unordered_set<std::string>> noEscapeLocal_;
  const FnDecl* curFnDecl_ = nullptr;
  // Subset of the clean proofs whose binding value is a FRESH array
  // constructor (literal/comprehension/repeat/concat — see
  // isFreshArrayCtor). Fresh + no-escape means the AArr object is
  // uniquely owned, so its header fields cannot change during the
  // function and loads of them may carry !invariant.load. Names bound
  // from calls/aliases (`a = f()`, `a = shared`) stay clean for the
  // per-access flag-checked path but are excluded here: the aliased
  // object could be mutated through another name.
  std::unordered_set<std::string> invHdrNames_;
  std::unordered_map<const FnDecl*, std::unordered_set<std::string>>
      invHdrLocal_;

  // Element-kind classifier shared by the clean-array proof and the
  // use-site gate. "i64"/"f64" name the RUNTIME storage kind (packed i64 /
  // raw-double word), not the semantic bit width — so any Int/Float maps
  // regardless of bits. Still-unresolved numeric type variables count too:
  // int/float literals infer as Var{Integer|Floating} and may never receive
  // a concrete link, but their constraint already fixes the storage kind.
  static std::string elemScalarKindOf(TypePtr t) {
    if (!t) return "";
    t = resolveType(t);
    if (!t) return "";
    switch (t->kind) {
      case TypeKind::Bool: return "i1";
      case TypeKind::Int: return "i64";
      // "f32" names the ELEMENT STORAGE of an `[f32]` array (binary32
      // words in AArr.iitems), not a scalar value kind: an element read
      // promotes to an f64 double aval exactly like every other float.
      // Both the read and the store fast paths still gate on the runtime
      // flag, so a `[f32]`-typed name whose value is an f64 list keeps
      // working through the aval fallback.
      case TypeKind::Float: return t->bits == 32 ? "f32" : "f64";
      case TypeKind::Var:
        if (t->constraint == Constraint::Integer) return "i64";
        if (t->constraint == Constraint::Floating) return "f64";
        return "";
      default: return "";
    }
  }

  static std::string arrayElemKindOf(const TypePtr& t) {
    TypePtr r = resolveType(t);
    if (!r || r->kind != TypeKind::Array || !r->elem) return "";
    return elemScalarKindOf(r->elem);
  }

  // True when an array type's element storage is binary32 (`[f32]`). Such
  // arrays are built through a_list_to_f32 so the storage matches the
  // declared type instead of starting life as an aval f64 list.
  static bool arrayElemIsF32(const TypePtr& t) {
    return arrayElemKindOf(t) == "f32";
  }

  // Does a store of a `vk`-valued expression preserve an array's `ek`
  // element storage? Every numeric store into an [f32] array keeps
  // binary32 storage (the store rounds), so f64/i64 lookups and results
  // are as good as an f32 one; a bool store converts it to aval elements.
  static bool storeKindCompatible(const std::string& ek,
                                  const std::string& vk) {
    if (vk == ek) return true;
    return ek == "f32" && (vk == "f64" || vk == "i64");
  }

  // Sema's array type is the join of every use of the name (a list built from
  // float literals that later took an int through `xs[i] = 7` is typed [i64])
  // and says nothing about the storage `arr_try_scalar`/`arr_to_packed` gave
  // it, so the clean-element proof below needs a kind derived from the
  // expressions themselves. Unification rewrites even a literal expression's
  // inferred type, so only the literal form is trustworthy.
  static std::string litScalarKind(const Expr* e) {
    if (!e) return "";
    switch (e->kind) {
      case ExprKind::IntLit: return "i64";
      case ExprKind::FloatLit: return "f64";
      case ExprKind::BoolLit: return "i1";
      default: return "";
    }
  }
  // Element kind the runtime densifier will give a fresh array expression:
  // an all-of-one-literal-kind `[a, b, c]` or `[v] * n`, "" otherwise.
  static std::string arrayCtorElemKind(const Expr* e) {
    if (!e) return "";
    if (e->kind == ExprKind::ArrayLit) {
      const auto& lit = static_cast<const ArrayLitExpr&>(*e);
      if (lit.elements.empty()) return "";
      std::string k = litScalarKind(lit.elements[0].get());
      if (k.empty()) return "";
      for (const ExprPtr& el : lit.elements)
        if (litScalarKind(el.get()) != k) return "";
      return k;
    }
    if (e->kind == ExprKind::Binary) {
      // `[v] * n` repeats one element n times; `+` concat is not densified.
      const auto& b = *static_cast<const BinaryExpr*>(e);
      if (b.binop == BinOp::Mul) {
        if (b.lhs->kind == ExprKind::ArrayLit) return arrayCtorElemKind(b.lhs.get());
        if (b.rhs->kind == ExprKind::ArrayLit) return arrayCtorElemKind(b.rhs.get());
      }
    }
    return "";
  }

  struct ElemArrScan {
    std::unordered_map<std::string, int> writes;
    std::unordered_map<std::string, std::string> initEk;
    // storage kind the runtime densifier gives the initialiser (see
    // arrayCtorElemKind), "" when it cannot be proven
    std::unordered_map<std::string, std::string> initStorageEk;
    std::unordered_map<std::string, std::vector<std::string>> storeKinds;
    std::unordered_set<std::string> bad;
    std::unordered_set<std::string> fields;
    // names whose single binding value is a freshly-allocated array
    // (literal/comprehension/repeat/concat) — un-aliased by construction,
    // so combined with the no-escape proof the AArr header is invariant.
    std::unordered_set<std::string> fresh;
    bool sawLambda = false;  // lambda captures every in-scope local by value
    // Map licence pass: the object of an index or of a map METHOD call is a
    // checked receiver, not an escape — the callee can only put values in
    // that Sema type-checked against the map's own value type. Any other
    // bare use (argument, return, alias, container) still escapes.
    bool mapMode = false;
  };

  void elemScanPattern(const Pattern& p, ElemArrScan& sc) {
    if (p.kind == Pattern::Kind::Binding && !p.name.empty())
      sc.writes[p.name]++;  // match capture rebinds the name
    if (p.value) elemScanExpr(*p.value, false, sc);
    if (p.rangeStart) elemScanExpr(*p.rangeStart, false, sc);
    if (p.rangeEnd) elemScanExpr(*p.rangeEnd, false, sc);
    if (p.ctor) elemScanExpr(*p.ctor, false, sc);
    for (const Pattern& sub : p.subpatterns) elemScanPattern(sub, sc);
  }

  // Every method a statically-typed map can take. Dispatch goes through the
  // receiver's own type, so a value that enters through one of these was
  // checked by Sema against the map's value type — they are not escapes.
  static bool mapMethodName(const std::string& n) {
    static const char* names[] = {"keys",   "values",     "items",
                                  "get",    "contains",   "len",
                                  "copy",   "reserve",    "pop",
                                  "remove_at", "clear",   "update",
                                  "setdefault"};
    for (const char* m : names)
      if (n == m) return true;
    return false;
  }

  void elemScanExpr(const Expr& e, bool idxObjPos, ElemArrScan& sc) {
    switch (e.kind) {
      case ExprKind::Ident: {
        if (!idxObjPos)
          sc.bad.insert(static_cast<const IdentExpr&>(e).name);
        return;
      }
      case ExprKind::Index: {
        const IndexExpr& ix = static_cast<const IndexExpr&>(e);
        elemScanExpr(*ix.object, true, sc);
        elemScanExpr(*ix.index, false, sc);
        return;
      }
      case ExprKind::Unary:
        elemScanExpr(*static_cast<const UnaryExpr&>(e).operand, false, sc);
        return;
      case ExprKind::Binary: {
        const BinaryExpr& b = static_cast<const BinaryExpr&>(e);
        elemScanExpr(*b.lhs, false, sc);
        elemScanExpr(*b.rhs, false, sc);
        return;
      }
      case ExprKind::Call: {
        const CallExpr& c = static_cast<const CallExpr&>(e);
        if (sc.mapMode && c.callee && c.callee->kind == ExprKind::Field) {
          const FieldExpr& f = static_cast<const FieldExpr&>(*c.callee);
          if (f.object && f.object->kind == ExprKind::Ident && mapMethodName(f.field)) {
            elemScanExpr(*f.object, true, sc);   // checked receiver
          } else {
            elemScanExpr(*c.callee, false, sc);
          }
        } else {
          elemScanExpr(*c.callee, false, sc);
        }
        for (const CallArg& a : c.args)
          if (a.value) elemScanExpr(*a.value, false, sc);
        return;
      }
      case ExprKind::Slice: {
        const SliceExpr& s = static_cast<const SliceExpr&>(e);
        elemScanExpr(*s.object, false, sc);
        if (s.start) elemScanExpr(*s.start, false, sc);
        if (s.end) elemScanExpr(*s.end, false, sc);
        if (s.step) elemScanExpr(*s.step, false, sc);
        return;
      }
      case ExprKind::SliceSpec: {
        const SliceSpecExpr& s = static_cast<const SliceSpecExpr&>(e);
        if (s.start) elemScanExpr(*s.start, false, sc);
        if (s.end) elemScanExpr(*s.end, false, sc);
        if (s.step) elemScanExpr(*s.step, false, sc);
        return;
      }
      case ExprKind::Field: {
        const FieldExpr& f = static_cast<const FieldExpr&>(e);
        sc.fields.insert(f.field);
        elemScanExpr(*f.object, false, sc);
        return;
      }
      case ExprKind::SafeNav: {
        const SafeNavExpr& f = static_cast<const SafeNavExpr&>(e);
        sc.fields.insert(f.field);
        elemScanExpr(*f.object, false, sc);
        return;
      }
      case ExprKind::ArrayLit:
        for (const ExprPtr& el : static_cast<const ArrayLitExpr&>(e).elements)
          elemScanExpr(*el, false, sc);
        return;
      case ExprKind::Tuple:
        for (const ExprPtr& el : static_cast<const TupleExpr&>(e).elements)
          elemScanExpr(*el, false, sc);
        return;
      case ExprKind::SetLit:
        for (const ExprPtr& el : static_cast<const SetLitExpr&>(e).elements)
          elemScanExpr(*el, false, sc);
        return;
      case ExprKind::MapLit:
        for (const auto& kv : static_cast<const MapLitExpr&>(e).entries) {
          elemScanExpr(*kv.first, false, sc);
          elemScanExpr(*kv.second, false, sc);
        }
        return;
      case ExprKind::Range: {
        const RangeExpr& r = static_cast<const RangeExpr&>(e);
        if (r.start) elemScanExpr(*r.start, false, sc);
        if (r.end) elemScanExpr(*r.end, false, sc);
        if (r.step) elemScanExpr(*r.step, false, sc);
        return;
      }
      case ExprKind::Ternary: {
        const TernaryExpr& t = static_cast<const TernaryExpr&>(e);
        elemScanExpr(*t.cond, false, sc);
        elemScanExpr(*t.thenValue, false, sc);
        elemScanExpr(*t.elseValue, false, sc);
        return;
      }
      case ExprKind::Lambda:
        sc.sawLambda = true;
        elemScanExpr(*static_cast<const LambdaExpr&>(e).body, false, sc);
        return;
      case ExprKind::Comprehension: {
        const ComprehensionExpr& c = static_cast<const ComprehensionExpr&>(e);
        elemScanExpr(*c.element, false, sc);
        elemScanExpr(*c.iterable, false, sc);
        if (c.condition) elemScanExpr(*c.condition, false, sc);
        return;
      }
      case ExprKind::Match: {
        const MatchExpr& m = static_cast<const MatchExpr&>(e);
        elemScanExpr(*m.subject, false, sc);
        for (const MatchArm& arm : m.arms) {
          elemScanPattern(arm.pattern, sc);
          if (arm.guard) elemScanExpr(*arm.guard, false, sc);
          elemScanExpr(*arm.result, false, sc);
        }
        return;
      }
      case ExprKind::Try:
        elemScanExpr(*static_cast<const TryExpr&>(e).operand, false, sc);
        return;
      default:
        return;  // literals carry no Ident uses
    }
  }

  // Is this type ANNOTATION the array type `[f32]`? Read from the syntax
  // (an ArrayTypeExpr over an unqualified Named "f32"), never from the
  // unified/instantiated type: the annotation is what the declaration asked
  // for, and it is what decides the storage of a freshly built array.
  static bool isF32ArrayAnnotation(const TypeExpr* te) {
    const auto* at = dynamic_cast<const ArrayTypeExpr*>(te);
    if (!at || !at->element) return false;
    const auto* nt = dynamic_cast<const NamedTypeExpr*>(at->element.get());
    return nt && nt->qualifiers.empty() && nt->name == "f32";
  }

  // Wrap a freshly constructed array value in a_list_to_f32 when a
  // declaration typed it `[f32]`. Only fresh ctors qualify: an in-place
  // conversion of a SHARED array would round values its other owner still
  // sees at full precision.
  std::string f32ConvertFresh(const Expr* init, const std::string& v,
                              bool annotated = false) {
    if (!init || !isFreshArrayCtor(init)) return v;
    if (!annotated && !arrayElemIsF32(init->inferredType)) return v;
    return callI64("a_list_to_f32", {v});
  }

  // Does `e` evaluate to a freshly-allocated array that no other name can
  // alias? Array literals, comprehensions, and array `*`/`+` ops all build
  // a new AArr in the runtime; calls, idents, indexing, and fields can
  // return shared storage and are excluded.
  static bool isFreshArrayCtor(const Expr* e) {
    if (!e) return false;
    switch (e->kind) {
      case ExprKind::ArrayLit:
      case ExprKind::Comprehension:
        return true;
      case ExprKind::Binary: {
        const BinaryExpr& b = static_cast<const BinaryExpr&>(*e);
        // `*` repeats get the arr_try_scalar densify post-pass; `+`
        // concat does not, so concat results keep aval storage and are
        // excluded (their flag check is load-bearing).
        if (b.binop != BinOp::Mul) return false;
        TypePtr t = resolveType(e->inferredType);
        return t && t->kind == TypeKind::Array;
      }
      default:
        return false;
    }
  }

  void elemScanStmt(const Stmt& s, ElemArrScan& sc) {
    switch (s.kind) {
      case StmtKind::Let: {
        const LetStmt& l = static_cast<const LetStmt&>(s);
        sc.writes[l.name]++;
        sc.initEk[l.name] =
            l.init ? arrayElemKindOf(l.init->inferredType) : "";
        sc.initStorageEk[l.name] =
            l.init ? arrayCtorElemKind(l.init.get()) : "";
        // An `[f32]` binding whose initialiser is a fresh array ctor gets
        // binary32 storage from the emitter's a_list_to_f32 post-pass, so
        // the storage kind is known even though the literal syntax is not.
        // The declaration's annotation decides the element kind here (a
        // literal of f64-typed expressions unifies to f64 even under an
        // `[f32]` annotation, and the storage the emitter builds is f32).
        if (l.init && isFreshArrayCtor(l.init.get()) &&
            (arrayElemIsF32(l.init->inferredType) ||
             isF32ArrayAnnotation(l.type.get()))) {
          sc.initEk[l.name] = "f32";
          sc.initStorageEk[l.name] = "f32";
        }
        if (l.init && isFreshArrayCtor(l.init.get())) sc.fresh.insert(l.name);
        if (l.init) elemScanExpr(*l.init, false, sc);
        return;
      }
      case StmtKind::Assign: {
        const AssignStmt& a = static_cast<const AssignStmt&>(s);
        const Expr& t = *a.target;
        if (t.kind == ExprKind::Ident) {
          const std::string& nm = static_cast<const IdentExpr&>(t).name;
          sc.writes[nm]++;
          sc.initEk[nm] = a.value ? arrayElemKindOf(a.value->inferredType)
                                  : "";
          sc.initStorageEk[nm] = a.value ? arrayCtorElemKind(a.value.get()) : "";
          if (a.value && isFreshArrayCtor(a.value.get()) &&
              arrayElemIsF32(t.inferredType)) {
            sc.initEk[nm] = "f32";
            sc.initStorageEk[nm] = "f32";
          }
          if (a.value && isFreshArrayCtor(a.value.get())) sc.fresh.insert(nm);
          if (a.value) elemScanExpr(*a.value, false, sc);
          return;
        }
        if (t.kind == ExprKind::Index) {
          const IndexExpr& ix = static_cast<const IndexExpr&>(t);
          if (ix.object->kind == ExprKind::Ident && a.value) {
            const std::string& on =
                static_cast<const IdentExpr&>(*ix.object).name;
            if (a.binop != BinOp::Invalid) {
              sc.bad.insert(on);  // compound index store: result type unproven
            } else {
              // The stored kind must be the kind the emitter actually
              // writes: an int literal assigned to a float-typed element
              // still stores an i64 word (which clears ARR_F_F64), so a
              // literal's syntax wins over its unified type.
              std::string vk = litScalarKind(a.value.get());
              if (vk.empty()) vk = elemScalarKindOf(a.value->inferredType);
              if (vk.empty()) sc.bad.insert(on);
              else sc.storeKinds[on].push_back(vk);
            }
            elemScanExpr(*ix.object, true, sc);
            elemScanExpr(*ix.index, false, sc);
            elemScanExpr(*a.value, false, sc);
            return;
          }
        }
        elemScanExpr(t, false, sc);
        if (a.value) elemScanExpr(*a.value, false, sc);
        return;
      }
      case StmtKind::Destructure: {
        const DestructureStmt& d = static_cast<const DestructureStmt&>(s);
        for (const std::string& nm : d.names) sc.writes[nm]++;
        elemScanExpr(*d.value, false, sc);
        return;
      }
      case StmtKind::Expr:
        elemScanExpr(*static_cast<const ExprStmt&>(s).expr, false, sc);
        return;
      case StmtKind::Return:
        if (static_cast<const ReturnStmt&>(s).value)
          elemScanExpr(*static_cast<const ReturnStmt&>(s).value, false, sc);
        return;
      case StmtKind::Defer:
        if (static_cast<const DeferStmt&>(s).body)
          elemScanStmt(*static_cast<const DeferStmt&>(s).body, sc);
        return;
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(s);
        for (const auto& br : is.branches) {
          elemScanExpr(*br.cond, false, sc);
          elemScanStmts(br.body, sc);
        }
        elemScanStmts(is.elseBody, sc);
        return;
      }
      case StmtKind::While: {
        const WhileStmt& w = static_cast<const WhileStmt&>(s);
        elemScanExpr(*w.cond, false, sc);
        elemScanStmts(w.body, sc);
        return;
      }
      case StmtKind::DoWhile: {
        const DoWhileStmt& w = static_cast<const DoWhileStmt&>(s);
        elemScanStmts(w.body, sc);
        elemScanExpr(*w.cond, false, sc);
        return;
      }
      case StmtKind::For: {
        const ForStmt& f = static_cast<const ForStmt&>(s);
        if (!f.var.empty()) sc.writes[f.var]++;  // loop var rebinds the name
        elemScanExpr(*f.iterable, false, sc);
        elemScanStmts(f.body, sc);
        return;
      }
      case StmtKind::Loop:
        elemScanStmts(static_cast<const LoopStmt&>(s).body, sc);
        return;
      case StmtKind::FnDecl: case StmtKind::StructDecl:
      case StmtKind::TraitDecl: case StmtKind::ImplDecl:
      case StmtKind::TypeAlias: case StmtKind::Break:
      case StmtKind::Continue:
        return;  // fn/method bodies are scanned via fnDecls_/methodFns_
      case StmtKind::Import: {
        const ImportStmt& im = static_cast<const ImportStmt&>(s);
        if (!im.alias.empty()) sc.bad.insert(im.alias);
        else if (!im.bareName.empty()) sc.bad.insert(im.bareName);
        return;
      }
      case StmtKind::FromImport: {
        const FromImportStmt& fi = static_cast<const FromImportStmt&>(s);
        for (const auto& it : fi.items)
          sc.bad.insert(it.alias.empty() ? it.name : it.alias);
        return;
      }
      case StmtKind::EnumDecl: {
        const EnumDecl& en = static_cast<const EnumDecl&>(s);
        for (const EnumVariant& v : en.variants)
          if (v.value) elemScanExpr(*v.value, false, sc);
        return;
      }
      default:
        return;
    }
  }
  void elemScanStmts(const std::vector<StmtPtr>& stmts, ElemArrScan& sc) {
    for (const StmtPtr& s : stmts) if (s) elemScanStmt(*s, sc);
  }

  void collectCleanElemArrays() {
    cleanElemNames_.clear();
    invHdrNames_.clear();
    ElemArrScan sc;
    for (const auto& p : fnDecls_)
      if (p.first && !p.first->body.empty()) elemScanStmts(p.first->body, sc);
    for (const auto& p : methodFns_)
      if (p.first && !p.first->body.empty()) elemScanStmts(p.first->body, sc);
    for (const auto& ts : topStmts_) elemScanStmt(*ts.stmt, sc);
    if (entry_ && !entry_->body.empty()) elemScanStmts(entry_->body, sc);
    // enum variant values live outside topStmts_ — scan them for escapes
    for (const Module* mp : orderedModules()) {
      if (!mp->program) continue;
      for (const StmtPtr& s : mp->program->statements)
        if (s->kind == StmtKind::EnumDecl) elemScanStmt(*s, sc);
    }
    for (const auto& kv : sc.writes) {
      const std::string& name = kv.first;
      if (kv.second != 1) continue;  // unbound or rebound
      auto ekit = sc.initEk.find(name);
      if (ekit == sc.initEk.end() || ekit->second.empty()) continue;
      if (sc.bad.count(name) || sc.fields.count(name)) continue;
      const std::string& ek = ekit->second;
      bool ok = true;
      auto sk = sc.storeKinds.find(name);
      if (sk != sc.storeKinds.end())
        for (const std::string& vk : sk->second)
          if (!storeKindCompatible(ek, vk)) { ok = false; break; }
      if (ok) {
        cleanElemNames_[name] = ek;
        // Header invariance additionally needs the storage the runtime
        // actually built to be `ek` right now — otherwise the raw
        // element-pointer load would read a buffer of another kind.
        const auto sik = sc.initStorageEk.find(name);
        if (sc.fresh.count(name) && sik != sc.initStorageEk.end() &&
            sik->second == ek)
          invHdrNames_.insert(name);
      }
    }
    // Per-body proofs for fn-local arrays. A body's local `xs` is only
    // visible inside that body, so a fresh scan of just its statements is
    // sufficient — PROVIDED the body contains no lambda: evalLambda captures
    // every in-scope local's aval into the closure env unconditionally, and
    // an escaping closure could mutate the array invisibly to the scan.
    cleanLocalElem_.clear();
    invHdrLocal_.clear();
    noEscapeLocal_.clear();
    auto scanBody = [&](const FnDecl* fn) {
      if (!fn || fn->body.empty()) return;
      ElemArrScan ls;
      elemScanStmts(fn->body, ls);
      if (ls.sawLambda) return;
      // Map licence pass: same traversal, mapMode on. A local written once,
      // never passed/returned/aliased and never a param takes the unboxed
      // map read (the binding's Sema type is then the only way values got
      // in).
      ElemArrScan ms;
      ms.mapMode = true;
      elemScanStmts(fn->body, ms);
      if (!ms.sawLambda) {
        std::unordered_set<std::string> mp;
        for (const ParamDecl& pr : fn->params) mp.insert(pr.name);
        for (const auto& kv : ms.writes)
          if (kv.second == 1 && !mp.count(kv.first) && !ms.bad.count(kv.first))
            noEscapeLocal_[fn].insert(kv.first);
      }
      // Params are bound before the body runs: a param reassigned exactly
      // once still exposes the caller's value to earlier uses, so param
      // names can never qualify as clean locals.
      std::unordered_set<std::string> pnames;
      for (const ParamDecl& pr : fn->params) pnames.insert(pr.name);
      for (const auto& kv : ls.writes) {
        const std::string& name = kv.first;
        if (kv.second != 1 || pnames.count(name)) continue;
        auto ekit = ls.initEk.find(name);
        if (ekit == ls.initEk.end() || ekit->second.empty()) continue;
        if (ls.bad.count(name) || ls.fields.count(name)) continue;
        const std::string& ek = ekit->second;
        bool ok = true;
        auto sk = ls.storeKinds.find(name);
        if (sk != ls.storeKinds.end())
          for (const std::string& vk : sk->second)
            if (!storeKindCompatible(ek, vk)) { ok = false; break; }
        if (ok) {
          cleanLocalElem_[fn][name] = ek;
          const auto sik = ls.initStorageEk.find(name);
          if (ls.fresh.count(name) && sik != ls.initStorageEk.end() &&
              sik->second == ek)
            invHdrLocal_[fn].insert(name);
        }
      }
    };
    for (const auto& p : fnDecls_) scanBody(p.first);
    for (const auto& p : methodFns_) scanBody(p.first);
    if (entry_) scanBody(entry_);
  }

  // ---- module/function collection ----------------------------------------------
  // integer literal (possibly unary-negated) for enum variant values
  bool evalEnumLit(const Expr& e, std::int64_t& out) {
    if (e.kind == ExprKind::IntLit) {
      out = static_cast<const IntLitExpr&>(e).value;
      return true;
    }
    if (e.kind == ExprKind::Unary) {
      const UnaryExpr& u = static_cast<const UnaryExpr&>(e);
      if (u.op == "-" && evalEnumLit(*u.operand, out)) { out = -out; return true; }
      if (u.op == "+" && evalEnumLit(*u.operand, out)) return true;
    }
    return false;
  }

  // modules in dependency order (imports before importers), matching
  // LlvmEmitter — top-level stmts/global inits must run in this order
  std::vector<const Module*> orderedModules() {
    std::vector<const Module*> out;
    std::vector<char> seen(graph_.modules.size(), 0);
    for (int id : graph_.order) {
      if (id >= 0 && id < (int)graph_.modules.size() && !seen[id]) {
        seen[id] = 1;
        out.push_back(&graph_.at(id));
      }
    }
    for (const Module& m : graph_.modules)
      if (m.id >= 0 && m.id < (int)seen.size() && !seen[m.id]) {
        seen[m.id] = 1;
        out.push_back(&m);
      }
    return out;
  }

  void collectTopLevel() {
    // Pre-pass: register every module's top-level fns so from-imports can
    // resolve members regardless of module visitation order.
    for (const Module* mp : orderedModules()) {
      const Module& mod = *mp;
      if (!mod.program) continue;
      for (const StmtPtr& s : mod.program->statements)
        if (s->kind == StmtKind::FnDecl) {
          const FnDecl* fn = static_cast<const FnDecl*>(s.get());
          moduleFns_[{mod.id, fn->name}] = fn;
        }
    }
    for (const Module* mp : orderedModules()) {
      const Module& mod = *mp;
      if (!mod.program) continue;
      for (const StmtPtr& s : mod.program->statements) {
        if (s->kind == StmtKind::FnDecl) {
          const FnDecl* fn = static_cast<const FnDecl*>(s.get());
          if (fn->isEntry) {
            if (entry_) { fail("multiple entry points"); return; }
            entry_ = fn;
          } else if (fn->comptimeParams.empty()) {
            // An `extern fn` is a C symbol, not an A-body: it keeps the
            // declared C name (or the A name) as its callee, so the call site
            // can emit a direct llvm.call and the declaration can be emitted
            // with the flat scalar signature.
            std::string cn = fn->isExtern
                ? (fn->externName.empty() ? fn->name : fn->externName)
                : "__a_f_m" + std::to_string(mod.id) + "_" + fn->name + "_" +
                      std::to_string(fnDecls_.size());
            fnCnames_[fn->name] = cn;
            fnDeclCnames_[fn] = cn;
            fnByCname_[cn] = fn;
            fnDecls_.push_back({fn, mod.id});
            moduleFns_[{mod.id, fn->name}] = fn;
          }
        } else if (s->kind == StmtKind::Let) {
          const LetStmt* ls = static_cast<const LetStmt*>(s.get());
          std::string gsym = "__a_g_" + std::to_string(mod.id) + "_" + ls->name;
          if (globals_.count(ls->name)) {
            /* Re-declaring an existing top-level name must reset it in
               place; a hoisted global init silently kept the old value. */
            redeclLets_.insert(s.get());
            topStmts_.push_back({mod.id, s.get()});
          } else {
            moduleGlobals_[{mod.id, ls->name}] = gsym;
            globals_[ls->name] = gsym;
            globalInits_.push_back({mod.id, ls});
          }
        } else if (s->kind == StmtKind::Import) {
          const ImportStmt* im = static_cast<const ImportStmt*>(s.get());
          if (im->pythonModuleImport || !im->pythonModule.empty()) {
            std::string alias = !im->alias.empty() ? im->alias
                             : (!im->bareName.empty() ? im->bareName : im->pythonModule);
            pythonAliases_[alias] = im->pythonModule;
            continue;
          }
          std::string modName = im->nativeModule ? im->bareName
                              : (!im->stdModule.empty() ? im->stdModule : "");
          // native module only when the spec actually exists; std:/bare
          // imports that resolve to A-source modules fall through to
          // aModuleAliases_ via moduleId.
          if (!modName.empty() && nativeModuleSpec(modName)) {
            std::string alias = !im->alias.empty() ? im->alias
                             : (!im->bareName.empty() ? im->bareName
                                                      : stemOf(im->path));
            nativeAliases_[alias] = modName;
            continue;
          }
          if (im->moduleId >= 0) {
            std::string alias = !im->alias.empty() ? im->alias
                             : (!im->bareName.empty() ? im->bareName
                                                      : stemOf(im->path));
            if (!alias.empty()) aModuleAliases_[alias] = im->moduleId;
          }
        } else if (s->kind == StmtKind::EnumDecl) {
          const EnumDecl* ed = static_cast<const EnumDecl*>(s.get());
          int tag = 0;
          std::int64_t next = 0;
          for (const EnumVariant& v : ed->variants) {
            MlVariant mv;
            mv.tag = tag++;
            mv.algebraic = ed->isAlgebraic();
            if (v.value) {
              std::int64_t ev = 0;
              if (!evalEnumLit(*v.value, ev)) {
                fail("enum variant value must be an integer literal");
                return;
              }
              mv.value = ev;
            } else {
              mv.value = next;
            }
            next = mv.value + 1;
            for (const FieldDecl& f : v.fields) mv.payloadFields.push_back(f.name);
            enumVariants_[ed->name + "." + v.name] = mv;
          }
        } else if (s->kind == StmtKind::StructDecl) {
          const StructDecl* sd = static_cast<const StructDecl*>(s.get());
          {
            MlStruct ms;
            std::string disp = sd->name;
            std::size_t sep = disp.rfind("::");
            if (sep != std::string::npos) disp = disp.substr(sep + 2);
            ms.displayName = disp;
            ms.ctorCname = "__a_ctor_" + std::to_string(structs_.size());
            ms.baseName = sd->baseClass;
            for (const FieldDecl& f : sd->fields) ms.fieldNames.push_back(f.name);
            for (const auto& m : sd->methods) {
              std::string mc = "__a_m" + std::to_string(methodFns_.size());
              ms.methods.push_back({m->name, mc});
              methodFns_.push_back({m.get(), mc});
              methodDecls_[mc] = m.get();
            }
            ms.moduleId = mod.id;
            structByName_[sd->name] = structs_.size();
            structByName_[disp] = structs_.size();
            structByName_[shortName(sd->name)] = structs_.size();
            structByName_[shortName(disp)] = structs_.size();
            structCtors_[sd->name] = ms.ctorCname;
            structCtors_[disp] = ms.ctorCname;
            moduleStructCtors_[{mod.id, sd->name}] = ms.ctorCname;
            moduleStructCtors_[{mod.id, disp}] = ms.ctorCname;
            structs_.push_back(ms);
          }
        } else if (s->kind == StmtKind::ImplDecl) {
          const ImplDecl* impl = static_cast<const ImplDecl*>(s.get());
          pendingImpls_.push_back(impl);
          implModule_[impl] = mod.id;
        } else if (s->kind == StmtKind::FromImport) {
          const FromImportStmt* fi = static_cast<const FromImportStmt*>(s.get());
          if (fi->pythonModuleImport || !fi->pythonModule.empty()) {
            for (const auto& item : fi->items) {
              std::string local = !item.alias.empty() ? item.alias : item.name;
              pyMemberAliases_[local] = {fi->pythonModule, item.name};
            }
            continue;
          }
          std::string modName = fi->nativeModule ? fi->bareName
                              : (!fi->stdModule.empty() ? fi->stdModule : "");
          // native spec wins when it exists; std:/bare A-module imports fall
          // through to moduleFns_/re-export resolution below.
          if (!modName.empty() && nativeModuleSpec(modName)) {
            const NativeModuleSpec* spec = nativeModuleSpec(modName);
            for (const auto& item : fi->items) {
              std::string local = !item.alias.empty() ? item.alias : item.name;
              auto f = spec->functions.find(item.name);
              if (f != spec->functions.end()) builtinAliases_[local] = f->second;
              auto cn = spec->constants.find(item.name);
              if (cn != spec->constants.end()) constAliases_[local] = cn->second;
            }
            continue;
          }
          if (fi->moduleId >= 0 && !fi->nativeModule && fi->pythonModule.empty() &&
              !fi->pythonModuleImport) {
            for (const auto& item : fi->items) {
              std::string local = !item.alias.empty() ? item.alias : item.name;
              auto it = moduleFns_.find({fi->moduleId, item.name});
              if (getenv("A_DEBUG_MOD")) fprintf(stderr, "[mod] from-import mod=%d item=%s local=%s hit=%d\n", fi->moduleId, item.name.c_str(), local.c_str(), it!=moduleFns_.end()?1:0);
              if (it != moduleFns_.end()) aModuleFnAliases_[local] = it->second;
              moduleGlobalAliases_[local] = {fi->moduleId, item.name};
              // re-export: this module exposes `local` -> (fi->moduleId, item.name)
              moduleReexports_[mod.id][local] = {fi->moduleId, item.name};
            }
            continue;
          }
        } else {
          // Top-level `name = ...` assigns to an implicit global; pre-register
          // so functions emitted earlier can resolve it.
          if (s->kind == StmtKind::Assign) {
            const AssignStmt* as = static_cast<const AssignStmt*>(s.get());
            if (as->target->kind == ExprKind::Ident && as->binop == BinOp::Invalid) {
              const std::string& nm = static_cast<const IdentExpr*>(as->target.get())->name;
              std::string gsym = "__a_g_" + std::to_string(mod.id) + "_" + nm;
              moduleGlobals_[{mod.id, nm}] = gsym;
              if (globals_.find(nm) == globals_.end()) globals_[nm] = gsym;
            }
          }
          if (s->kind != StmtKind::StructDecl && s->kind != StmtKind::EnumDecl &&
              s->kind != StmtKind::TraitDecl && s->kind != StmtKind::ImplDecl &&
              s->kind != StmtKind::TypeAlias) {
            topStmts_.push_back({mod.id, s.get()});
          }
        }
      }
    }
  }

  void emitModuleOpen() { pre_ << "module {\n"; }

  void emitDecls() {
    // Shared signatures come from runtime_sigs::kRuntimeSigs (single source
    // of truth with mlir_emit.cpp / ambc_modules.cpp). The a_*_fast exports
    // are DEFINED (not declared) via fastpathmlir::kFastPathMLIR appended to
    // body_ in run(), so they are skipped here; kAdExtraSigs covers the
    // ad-dialect-only decls (slow paths, libm/intrinsic helpers).
    static const std::pair<const char*, const char*> kAdExtraSigs[] = {
        {"a_add_slow", "(i64, i64) -> i64"}, {"a_sub_slow", "(i64, i64) -> i64"},
        {"a_mul_slow", "(i64, i64) -> i64"}, {"a_div_slow", "(i64, i64) -> i64"},
        {"a_floordiv_slow", "(i64, i64) -> i64"},
        {"a_mod_slow", "(i64, i64) -> i64"}, {"a_pow", "(i64, i64) -> i64"},
        {"a_eq_slow", "(i64, i64) -> i64"}, {"a_ne_slow", "(i64, i64) -> i64"},
        {"a_lt_slow", "(i64, i64) -> i64"}, {"a_le_slow", "(i64, i64) -> i64"},
        {"a_gt_slow", "(i64, i64) -> i64"}, {"a_ge_slow", "(i64, i64) -> i64"},
        {"a_band_slow", "(i64, i64) -> i64"}, {"a_bor_slow", "(i64, i64) -> i64"},
        {"a_bxor_slow", "(i64, i64) -> i64"}, {"a_shl_slow", "(i64, i64) -> i64"},
        {"a_shr_slow", "(i64, i64) -> i64"}, {"a_neg_slow", "(i64) -> i64"},
        {"a_bnot_slow", "(i64) -> i64"}, {"a_not", "(i64) -> i64"},
        {"a_truthy_raw_slow", "(i64) -> i64"},
        {"floor", "(f64) -> f64"}, {"fmod", "(f64, f64) -> f64"},
        {"llvm.sadd.with.overflow.i64",
         "(i64, i64) -> !llvm.struct<(i64, i1)>"},
        {"llvm.ssub.with.overflow.i64",
         "(i64, i64) -> !llvm.struct<(i64, i1)>"},
        {"llvm.smul.with.overflow.i64",
         "(i64, i64) -> !llvm.struct<(i64, i1)>"},
    };
    for (const auto& kv : kAdExtraSigs)
      pre_ << runtimeDeclText(kv.first, kv.second) << "\n";
    for (const auto& kv : runtime_sigs::kRuntimeSigs) {
      const std::string n = kv.first;
      if (n.size() > 5 && n.compare(n.size() - 5, 5, "_fast") == 0) continue;
      pre_ << runtimeDeclText(kv.first, kv.second) << "\n";
    }
    if (typed_) {
      // aval -> f64 decode for typed float slots (core_util.c num_to_double:
      // int avals convert, double avals bitcast, else panic).
      pre_ << "  llvm.func @num_to_double(%a0: i64) -> f64\n";
    }
  }

  void emitGlobals() {
    rootSyms_.clear();
    std::vector<std::string> syms;
    if (emitOnlyModule_ < 0) {
      // whole-graph: globals_ + moduleGlobals_ (dedup below)
      for (const auto& kv : globals_) syms.push_back(kv.second);
    }
    for (const auto& kv : moduleGlobals_) {
      // per-module mode: only this module's globals are defined here; other
      // modules' globals are declared by their own .ambc units (and by the
      // consumer's synthesized tail). globals_ is keyed by bare name across
      // the whole graph, so it is whole-graph-only.
      if (emitOnlyModule_ >= 0 && kv.first.first != emitOnlyModule_) continue;
      syms.push_back(kv.second);
    }
    std::sort(syms.begin(), syms.end());
    syms.erase(std::unique(syms.begin(), syms.end()), syms.end());
    rootSyms_ = syms;
    for (const std::string& sym : syms)
      pre_ << "  llvm.mlir.global @" << sym << "(0 : i64) : i64\n";
  }

  // GC roots: dedup and emit the marker fn (defined before main so the
  // registration call in main can reference it).
  void emitGcRoots() {
    std::sort(rootSyms_.begin(), rootSyms_.end());
    rootSyms_.erase(std::unique(rootSyms_.begin(), rootSyms_.end()),
                    rootSyms_.end());
    if (rootSyms_.empty()) return;
    body_ << "llvm.func @__a_gc_root_mark() -> () {\n";
    for (const std::string& sym : rootSyms_) {
      body_ << "  %r_" << sym << " = llvm.mlir.addressof @" << sym << " : !llvm.ptr\n";
      body_ << "  %v_" << sym << " = llvm.load %r_" << sym << " : !llvm.ptr -> i64\n";
      body_ << "  a.runtime.call \"a_gc_mark_aval\"(" << "%v_" << sym
             << ") {signature = \"(i64) -> ()\"} : (i64) -> ()\n";
    }
    body_ << "  llvm.return\n}\n\n";
  }

  // ---- functions ------------------------------------------------------------------
  void beginFunction(const std::string& sym, const FnDecl* fn) {
    curModuleId_ = fn->moduleId;
    curFnDecl_ = fn;
    curFnName_ = (fn && !fn->name.empty()) ? fn->name : sym;
    curFnFile_ = (fn && fn->moduleId >= 0 &&
                  fn->moduleId < (int)graph_.modules.size())
                     ? graph_.at(fn->moduleId).path : "";
    curFnLine_ = (fn && fn->span.line > 0) ? fn->span.line : 0;
    fn_.str("");
    fnAllocs_.str("");
    constCache_.clear();
    vCounter_ = 0;
    labelCounter_ = 0;
    scopes_.clear();
    breakLabels_.clear();
    contLabels_.clear();
    pendingDefers_.clear();
    terminated_ = false;
    inTypedCore_ = false;
    curFnFrameFree_ = false;
    curFnGuardOnly_ = false;
    loopNestDepth_ = 0;
    // typed-binding safety scan runs on the first emitStatements of this fn
    assignScanPending_ = true;
    assignKindMask_.clear();
    // nullPtr uses a function-local cache; reset by scoping it per call site
    pushScope();
    { const std::string ia = inlinePassthrough(fn ? fn->inlineHint : FnDecl::InlineHint::Default);
      fn_ << "llvm.func @" << sym << "(%argv: !llvm.ptr) -> i64" << (ia.empty() ? "" : (" attributes {" + ia + "}")) << " {\n"; }
    // Run the assign-kind scan before binding params so canTypeBind sees
    // reassignments of annotated params (scan is idempotent; emitStatements
    // re-runs it on the same body).
    if (typed_ && fn && assignScanPending_) scanAssignKinds(fn->body);
    for (size_t i = 0; i < fn->params.size(); ++i) {
      const ParamDecl& pr = fn->params[i];
      std::string aval = load(gepIdx("%argv", c64((std::int64_t)i + 1)));
      // Explicitly annotated params with no default may bind a typed slot
      // (unannotated params stay dynamically rebindable aval; defaults need
      // the A_MISSING sentinel which typed slots cannot represent).
      std::string pkind;
      if (typed_ && pr.type && !pr.defaultValue && !pr.variadic && fn) {
        auto it = sema_.fnParamTypes.find(fn);
        if (it != sema_.fnParamTypes.end() && i < it->second.size())
          pkind = scalarKindOfT(it->second[i]);
      }
      if (!pkind.empty() && canTypeBind(pr.name, pkind)) {
        MlBinding b;
        b.type = pkind;
        if (pkind == "f64") b.slot = allocaF64();
        else b.slot = allocaI64();
        storeTypedVal(b, unboxFromAval(aval, pkind));
        scopes_.back()[pr.name] = b;
        continue;
      }
      std::string slot = allocaI64();
      store(slot, aval);
      MlBinding b;
      b.slot = slot;
      scopes_.back()[pr.name] = b;
    }
    // defaults: param == A_MISSING -> evaluate default in callee scope
    // (defaults may reference earlier params; processed in order).
    for (size_t i = 0; i < fn->params.size(); ++i) {
      const ParamDecl& pr = fn->params[i];
      if (!pr.defaultValue) continue;
      auto it = scopes_.back().find(pr.name);
      if (it == scopes_.back().end()) continue;
      std::string cur = load(it->second.slot);
      std::string km = c64(kAvalTag);
      std::string isMiss = nv();
      fn_ << "  " << isMiss << " = llvm.icmp \"eq\" " << cur << ", " << km << " : i64\n";
      std::string ldef = nl(), lskip = nl(), ldm = nl();
      fn_ << "  llvm.cond_br " << isMiss << ", ^" << ldef << ", ^" << lskip << "\n";
      fn_ << "^" << ldef << ":\n";
      terminated_ = false;
      pushScope();
      {
        std::string dv = evalExpr(*pr.defaultValue);
        store(it->second.slot, dv);
      }
      popScope();
      if (!terminated_) fn_ << "  llvm.br ^" << ldm << "\n";
      fn_ << "^" << lskip << ":\n";
      terminated_ = false;
      fn_ << "  llvm.br ^" << ldm << "\n";
      fn_ << "^" << ldm << ":\n";
      terminated_ = false;
    }
    emitFramePush();
  }
  // Emits a copy of the deferred stmts (LIFO). Does NOT clear: every return
  // site needs its own copy; the registry lives for the whole function.
  void emitPendingDefers() {
    for (auto it = pendingDefers_.rbegin(); it != pendingDefers_.rend(); ++it)
      emitStmt(**it);
  }
  // ---- inlined frame tracking --------------------------------------------
  // a_frame_push/a_frame_pop cost two extern calls per invocation — the
  // dominant overhead on call-heavy code (fib: ~2/3 of runtime). The fast
  // path is emitted inline against the runtime's TLS frame globals; only
  // the cold paths (stack-guard check, frame-array growth, region leave)
  // remain runtime calls. Requires A_RT_TLS == __thread, i.e. the system-C
  // runtime build (A_PAR_REAL) used on every supported host.
  bool frameTLSDecls_ = false;
  void emitFrameTLSDecls() {
#if !defined(_WIN32)
    if (frameTLSDecls_) return;
    frameTLSDecls_ = true;
    pre_ << "  llvm.mlir.global external thread_local @g_frames() "
            "{addr_space = 0 : i32} : !llvm.ptr<0>\n"
         << "  llvm.mlir.global external thread_local @g_nframes() "
            "{addr_space = 0 : i32} : i64\n"
         << "  llvm.mlir.global external thread_local @g_capframes() "
            "{addr_space = 0 : i32} : i64\n"
         << "  llvm.mlir.global external thread_local @a_region_frame_depth() "
            "{addr_space = 0 : i32} : i32\n";
#if defined(__linux__) && !defined(_WIN32)
    // Stack-guard fast-path state — exists only in the Linux runtime build
    // (core_util.c gates g_stack_lo/g_stack_have_bounds the same way).
    pre_ << "  llvm.mlir.global external thread_local @g_stack_lo() "
            "{addr_space = 0 : i32} : !llvm.ptr<0>\n"
         << "  llvm.mlir.global external thread_local @g_stack_have_bounds() "
            "{addr_space = 0 : i32} : i32\n"
         << "  llvm.mlir.global external thread_local @g_stack_guard_init() "
            "{addr_space = 0 : i32} : i32\n"
         << "  llvm.mlir.global external thread_local @a_fib_current() "
            "{addr_space = 0 : i32} : !llvm.ptr<0>\n";
#endif
#endif
  }
  std::string tlsAddr(const char* sym) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << sym << " : !llvm.ptr\n";
    return r;
  }
  std::string tlsLoad(const char* sym, const char* ty) {
    std::string a = tlsAddr(sym), r = nv();
    fn_ << "  " << r << " = llvm.load " << a << " : !llvm.ptr -> " << ty << "\n";
    return r;
  }
  std::string tlsLoadAt(const std::string& p, const char* ty) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.load " << p << " : !llvm.ptr -> " << ty << "\n";
    return r;
  }
  void tlsStore(const char* sym, const char* ty, const std::string& v) {
    std::string a = tlsAddr(sym);
    fn_ << "  llvm.store " << v << ", " << a << " : " << ty << ", !llvm.ptr\n";
  }
  // GEP at a constant byte offset into the AFrame record (i8 elements).
  std::string frameField(const std::string& base, int off) {
    if (off == 0) return base;
    std::string r = nv(), c = nv();
    fn_ << "  " << c << " = llvm.mlir.constant(" << off << " : i64) : i64\n";
    fn_ << "  " << r << " = llvm.getelementptr " << base << "[" << c
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    return r;
  }

  // ---- fast list/tuple indexing -------------------------------------------
  // x[i] / x[i] = v on aval values: an inline-int index into a T_LIST/T_TUPLE
  // object with in-bounds index hits items[]/iitems[] directly; every other
  // shape falls back to a_getitem/a_setitem so errors, promotions, views,
  // dicts, strings and region barriers stay identical. Packed int arrays
  // (ARR_F_PACKED) store raw int64 — no aval decode, no GC barrier needed.
  // AArr/AObj layout (a_runtime_internal.h): type@0 i32, len@4 u32,
  // items@16 ptr, iitems@24 ptr, flags@32 i32 (ARR_F_PACKED=1, _F64=4).
  std::string i64c(uint64_t v) { return c64((std::int64_t)v); }
  std::string ld(const std::string& p, const char* ty) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.load " << p << " : !llvm.ptr -> " << ty << "\n";
    return r;
  }
  // !invariant.load: the pointee is never written during this function
  // invocation, so LLVM may hoist/sink/CSE the load. Only sound for
  // provably-clean arrays (see cleanElemNames_/cleanLocalElem_): their
  // AArr header (type/len/cap/items/iitems/flags) is written once at
  // construction and no proven use can realloc, convert storage, or
  // unmark flags.
  std::string ldInv(const std::string& p, const char* ty) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.load " << p << " {invariant} : !llvm.ptr -> "
        << ty << "\n";
    return r;
  }
  void st(const std::string& p, const char* ty, const std::string& v) {
    fn_ << "  llvm.store " << v << ", " << p << " : " << ty << ", !llvm.ptr\n";
  }
  // byte-offset field pointer into a heap object (i8 elements)
  std::string objField(const std::string& op, int off) {
    if (off == 0) return op;
    std::string r = nv(), cc = nv();
    fn_ << "  " << cc << " = llvm.mlir.constant(" << off << " : i64) : i64\n";
    fn_ << "  " << r << " = llvm.getelementptr " << op << "[" << cc
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    return r;
  }
  // element pointer: base + idx*8 (i64 elements)
  std::string elemPtr(const std::string& base, const std::string& idx) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.getelementptr " << base << "[" << idx
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i64\n";
    return r;
  }
  // decode a tagged inline-int aval to i64 (mirrors a_int_val)
  std::string decodeInlineInt(const std::string& v) {
    std::string pm = i64c(0x0000FFFFFFFFFFFFULL), one = i64c(1);
    std::string pay = nv(), sh = nv(), sgn = nv(), isneg = nv();
    std::string ext = i64c(0xFFFF800000000000ULL), orr = nv();
    fn_ << "  " << pay << " = llvm.and " << v << ", " << pm << " : i64\n";
    fn_ << "  " << sh << " = llvm.lshr " << pay << ", " << one << " : i64\n";
    std::string l46 = i64c(1ULL << 46);
    fn_ << "  " << sgn << " = llvm.and " << sh << ", " << l46 << " : i64\n";
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    fn_ << "  " << isneg << " = llvm.icmp \"ne\" " << sgn << ", " << z
        << " : i64\n";
    std::string zext = nv();
    fn_ << "  " << zext << " = llvm.select " << isneg << ", " << ext << ", "
        << z << " : i1, i64\n";
    fn_ << "  " << orr << " = llvm.or " << sh << ", " << zext << " : i64\n";
    return orr;
  }
  // a_is_int(v): tagged && payload bit0 — emits the i1
  std::string isInlineInt(const std::string& v) {
    std::string tag = i64c((uint64_t)kAvalTag), one = i64c(1);
    std::string t = nv(), b = nv(), r = nv();
    fn_ << "  " << t << " = llvm.and " << v << ", " << tag << " : i64\n";
    fn_ << "  " << b << " = llvm.icmp \"eq\" " << t << ", " << tag << " : i64\n";
    fn_ << "  " << r << " = llvm.and " << v << ", " << one << " : i64\n";
    std::string b1 = nv(), z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    fn_ << "  " << b1 << " = llvm.icmp \"ne\" " << r << ", " << z << " : i64\n";
    std::string rr = nv();
    fn_ << "  " << rr << " = llvm.and " << b << ", " << b1 << " : i1\n";
    return rr;
  }
  // a_is_ptr(v): tagged && low nibble 0 && payload != 0
  std::string isPtrAval(const std::string& v) {
    std::string tag = i64c((uint64_t)kAvalTag), nib = i64c(0xF), pm =
        i64c(0x0000FFFFFFFFFFFFULL);
    std::string t = nv(), pay = nv(), nb = nv(), pz = nv();
    fn_ << "  " << t << " = llvm.and " << v << ", " << tag << " : i64\n";
    std::string be = nv();
    fn_ << "  " << be << " = llvm.icmp \"eq\" " << t << ", " << tag << " : i64\n";
    fn_ << "  " << pay << " = llvm.and " << v << ", " << pm << " : i64\n";
    fn_ << "  " << nb << " = llvm.and " << v << ", " << nib << " : i64\n";
    std::string zb = nv();
    fn_ << "  " << zb << " = llvm.mlir.zero : i64\n";
    std::string nze = nv();
    fn_ << "  " << nze << " = llvm.icmp \"eq\" " << nb << ", " << zb << " : i64\n";
    std::string pze = nv();
    fn_ << "  " << pze << " = llvm.icmp \"ne\" " << pay << ", " << zb
        << " : i64\n";
    std::string r1 = nv(), r2 = nv();
    fn_ << "  " << r1 << " = llvm.and " << be << ", " << nze << " : i1\n";
    fn_ << "  " << r2 << " = llvm.and " << r1 << ", " << pze << " : i1\n";
    return r2;
  }
  // aval -> heap object pointer (payload), assumes isPtrAval held
  std::string avalPayload(const std::string& v) {
    std::string pm = i64c(0x0000FFFFFFFFFFFFULL), r = nv();
    fn_ << "  " << r << " = llvm.and " << v << ", " << pm << " : i64\n";
    std::string rp = nv();
    fn_ << "  " << rp << " = llvm.inttoptr " << r << " : i64 to !llvm.ptr\n";
    return rp;
  }

  // Fast getitem: returns the result aval via the trailing ^DONE(%r) block
  // arg. Slow shapes tail-call a_getitem from ^SLOW.
  std::string emitIndexGet(const std::string& obj, const std::string& idx) {
    std::string rdone = nv();
    std::string lslow = nl(), ldone = nl();
    // B0: idx must be an inline int
    std::string ii = isInlineInt(idx);
    std::string g1 = nl(), g2 = nl(), g3 = nl();
    fn_ << "  llvm.cond_br " << ii << ", ^" << g1 << ", ^" << lslow << "\n";
    fn_ << "^" << g1 << ":\n";
    // B1: obj must be a heap pointer
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << g2 << ", ^" << lslow << "\n";
    fn_ << "^" << g2 << ":\n";
    std::string op = avalPayload(obj);
    // type @0 i32 must be T_LIST(2) or T_TUPLE(3)
    std::string tp = objField(op, 0);
    std::string ty = ld(tp, "i32");
    std::string c2 = nv(), c3 = nv(), e2 = nv(), e3 = nv(), islt = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    fn_ << "  " << c3 << " = llvm.mlir.constant(3 : i32) : i32\n";
    fn_ << "  " << e2 << " = llvm.icmp \"eq\" " << ty << ", " << c2 << " : i32\n";
    fn_ << "  " << e3 << " = llvm.icmp \"eq\" " << ty << ", " << c3 << " : i32\n";
    fn_ << "  " << islt << " = llvm.or " << e2 << ", " << e3 << " : i1\n";
    fn_ << "  llvm.cond_br " << islt << ", ^" << g3 << ", ^" << lslow << "\n";
    fn_ << "^" << g3 << ":\n";
    // len @4 u32 -> i64
    std::string lp = objField(op, 4);
    std::string len32 = ld(lp, "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    // decode + normalize index
    std::string iv = decodeInlineInt(idx);
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv << ", " << z
        << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ", "
        << iv << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z
        << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len
        << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lget4 = nl(), ig = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lget4 << "(" << inorm
        << " : i64), ^" << lslow << "\n";
    fn_ << "^" << lget4 << "(" << ig << ": i64):\n";
    // flags @32 i32: packed = flags & 1
    std::string fl = objField(op, 32);
    std::string flv = ld(fl, "i32");
    std::string fone = nv(), fz = nv(), fpk = nv();
    fn_ << "  " << fone << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << fpk << " = llvm.and " << flv << ", " << fone << " : i32\n";
    std::string fpkb = nv();
    fn_ << "  " << fpkb << " = llvm.icmp \"ne\" " << fpk << ", " << fz
        << " : i32\n";
    std::string lpk = nl(), lbb = nl(), lunp = nl(), lnpk = nl();
    std::string ipk = nv(), ibb = nv(), iup = nv();
    fn_ << "  llvm.cond_br " << fpkb << ", ^" << lpk << "(" << ig
        << " : i64), ^" << lnpk << "\n";
    // not packed: boolb = flags & 16 -> byte elems -> A_TRUE/A_FALSE;
    // f32 = flags & 32 -> binary32 elems, promoted to a double aval.
    std::string lf32 = nl();
    fn_ << "^" << lnpk << ":\n";
    {
      std::string fl3 = objField(op, 32);
      std::string fv3 = ld(fl3, "i32");
      std::string f16 = nv(), fz3 = nv(), fbb = nv();
      fn_ << "  " << f16 << " = llvm.mlir.constant(16 : i32) : i32\n";
      fn_ << "  " << fz3 << " = llvm.mlir.zero : i32\n";
      fn_ << "  " << fbb << " = llvm.and " << fv3 << ", " << f16 << " : i32\n";
      std::string fbbb = nv();
      fn_ << "  " << fbbb << " = llvm.icmp \"ne\" " << fbb << ", " << fz3
          << " : i32\n";
      std::string ln32 = nl();
      fn_ << "  llvm.cond_br " << fbbb << ", ^" << lbb << "(" << ig
          << " : i64), ^" << ln32 << "\n";
      fn_ << "^" << ln32 << ":\n";
      std::string c32 = nv(), f32b = nv(), f32bb = nv();
      fn_ << "  " << c32 << " = llvm.mlir.constant(32 : i32) : i32\n";
      fn_ << "  " << f32b << " = llvm.and " << fv3 << ", " << c32 << " : i32\n";
      fn_ << "  " << f32bb << " = llvm.icmp \"ne\" " << f32b << ", " << fz3
          << " : i32\n";
      std::string lhalf = nl();
      fn_ << "  llvm.cond_br " << f32bb << ", ^" << lf32 << "(" << ig
          << " : i64), ^" << lhalf << "\n";
      // f16/bf16 storage (256|512) must reach neither the raw aval buffer
      // (items is NULL) nor the f32 decoder below (it would reinterpret a
      // 2-byte buffer as float32): it takes the promoting slow path.
      fn_ << "^" << lhalf << ":\n";
      std::string chalf = nv(), halfb = nv(), halfbb = nv();
      fn_ << "  " << chalf << " = llvm.mlir.constant(768 : i32) : i32\n";
      fn_ << "  " << halfb << " = llvm.and " << fv3 << ", " << chalf << " : i32\n";
      fn_ << "  " << halfbb << " = llvm.icmp \"ne\" " << halfb << ", " << fz3
          << " : i32\n";
      fn_ << "  llvm.cond_br " << halfbb << ", ^" << lslow << ", ^" << lunp
          << "(" << ig << " : i64)\n";
    }
    // f32: iitems @24 as float32 -> fpext -> aval. A double aval IS the
    // IEEE-754 bit pattern of the double, so the bitcast is the box.
    std::string if32 = nv();
    fn_ << "^" << lf32 << "(" << if32 << ": i64):\n";
    {
      std::string ipv = ld(objField(op, 24), "!llvm.ptr");
      std::string ep = nv();
      fn_ << "  " << ep << " = llvm.getelementptr " << ipv << "[" << if32
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, f32\n";
      std::string w = ld(ep, "f32");
      std::string dv = nv(), av = nv();
      fn_ << "  " << dv << " = llvm.fpext " << w << " : f32 to f64\n";
      fn_ << "  " << av << " = llvm.bitcast " << dv << " : f64 to i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << av << " : i64)\n";
    }
    // packed: iitems @24 -> i64 elem -> inline-range check -> a_mkint
    fn_ << "^" << lpk << "(" << ipk << ": i64):\n";
    {
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, ipk);
      std::string e = ld(ep, "i64");
      // in inline range? e + 2^46 <u 2^47
      std::string l46 = i64c(1ULL << 46), l47 = i64c(1ULL << 47);
      std::string es = nv(), eok = nv();
      fn_ << "  " << es << " = llvm.add " << e << ", " << l46 << " : i64\n";
      fn_ << "  " << eok << " = llvm.icmp \"ult\" " << es << ", " << l47
          << " : i64\n";
      std::string lmk = nl(), emk = nv();
      fn_ << "  llvm.cond_br " << eok << ", ^" << lmk << "(" << e
          << " : i64), ^" << lslow << "\n";
      fn_ << "^" << lmk << "(" << emk << ": i64):\n";
      // a_mkint(e): ((e<<1)|1) & 0xFFFFFFFFFFFF | TAG
      std::string one = i64c(1), pm = i64c(0x0000FFFFFFFFFFFFULL);
      std::string sh = nv(), o1 = nv(), pl = nv(), res = nv();
      fn_ << "  " << sh << " = llvm.shl " << emk << ", " << one << " : i64\n";
      fn_ << "  " << o1 << " = llvm.or " << sh << ", " << one << " : i64\n";
      fn_ << "  " << pl << " = llvm.and " << o1 << ", " << pm << " : i64\n";
      std::string tg = i64c((uint64_t)kAvalTag);
      fn_ << "  " << res << " = llvm.or " << pl << ", " << tg << " : i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << res << " : i64)\n";
    }
    // boolb: iitems @24 reinterpreted as u8 -> select A_TRUE/A_FALSE
    fn_ << "^" << lbb << "(" << ibb << ": i64):\n";
    {
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      // gep i8
      std::string p8 = nv();
      fn_ << "  " << p8 << " = llvm.getelementptr " << ipv << "[" << ibb
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
      std::string by = ld(p8, "i8");
      std::string bi = nv();
      fn_ << "  " << bi << " = llvm.zext " << by << " : i8 to i64\n";
      std::string bz = nv();
      fn_ << "  " << bz << " = llvm.mlir.zero : i64\n";
      std::string bne = nv();
      fn_ << "  " << bne << " = llvm.icmp \"ne\" " << bi << ", " << bz
          << " : i64\n";
      // A_FALSE = TAG|4, A_TRUE = TAG|6. i64c() emits its own
      // llvm.mlir.constant line, so the constants must be materialized
      // before the streams below start — calling it inside the << chain
      // interleaves the constant op into the middle of the statement.
      std::string tg = i64c((uint64_t)kAvalTag);
      std::string c4 = i64c(4), c6 = i64c(6);
      std::string f4 = nv(), f6 = nv(), sel = nv();
      fn_ << "  " << f4 << " = llvm.or " << tg << ", " << c4 << " : i64\n";
      fn_ << "  " << f6 << " = llvm.or " << tg << ", " << c6 << " : i64\n";
      fn_ << "  " << sel << " = llvm.select " << bne << ", " << f6 << ", "
          << f4 << " : i1, i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << sel << " : i64)\n";
    }
    // unpacked: items @16 -> aval elem
    fn_ << "^" << lunp << "(" << iup << ": i64):\n";
    {
      /* A strided view addresses element i as items[i*stride]; the raw load
         here is only valid for stride 1, so bail to a_getitem (which reads
         through the stride) whenever ARR_F_STRIDED is set. */
      std::string fl4 = objField(op, 32);
      std::string fv4 = ld(fl4, "i32");
      std::string fs = nv(), fsz = nv(), fst = nv(), lst = nl();
      fn_ << "  " << fs << " = llvm.mlir.constant(128 : i32) : i32\n";
      fn_ << "  " << fsz << " = llvm.mlir.zero : i32\n";
      std::string band = nv();
      fn_ << "  " << band << " = llvm.and " << fv4 << ", " << fs << " : i32\n";
      fn_ << "  " << fst << " = llvm.icmp \"ne\" " << band << ", " << fsz
          << " : i32\n";
      fn_ << "  llvm.cond_br " << fst << ", ^" << lslow << ", ^" << lst
          << "\n";
      fn_ << "^" << lst << ":\n";
      std::string ip = objField(op, 16);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, iup);
      std::string ev = ld(ep, "i64");
      fn_ << "  llvm.br ^" << ldone << "(" << ev << " : i64)\n";
    }
    // slow: full a_getitem (raises proper errors)
    fn_ << "^" << lslow << ":\n";
    {
      std::string sr = callI64("a_getitem", {obj, idx});
      fn_ << "  llvm.br ^" << ldone << "(" << sr << " : i64)\n";
    }
    fn_ << "^" << ldone << "(" << rdone << ": i64):\n";
    return rdone;
  }

  // Fast setitem (result discarded): T_LIST + inline-int index + in-bounds.
  // Packed arrays accept inline-int values -> raw iitems store. Unpacked
  // arrays accept any non-pointer value when ARR_F_F64 is clear -> raw
  // items store (a_region_store no-ops for non-pointers). Everything else —
  // boxed indices/values, tuples, views, dicts, F64 lists, pointer values
  // needing the region barrier, packed->mixed promotion — falls back to
  // a_setitem so semantics stay identical.
  void emitIndexSet(const std::string& obj, const std::string& idx,
                    const std::string& val) {
    std::string lslow = nl(), ldone = nl();
    std::string l1 = nl(), l2 = nl(), l3 = nl();
    std::string ii = isInlineInt(idx);
    fn_ << "  llvm.cond_br " << ii << ", ^" << l1 << ", ^" << lslow << "\n";
    fn_ << "^" << l1 << ":\n";
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << l2 << ", ^" << lslow << "\n";
    fn_ << "^" << l2 << ":\n";
    std::string op = avalPayload(obj);
    std::string tp = objField(op, 0);
    std::string ty = ld(tp, "i32");
    std::string c2 = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    std::string islist = nv();
    fn_ << "  " << islist << " = llvm.icmp \"eq\" " << ty << ", " << c2
        << " : i32\n";
    fn_ << "  llvm.cond_br " << islist << ", ^" << l3 << ", ^" << lslow
        << "\n";
    fn_ << "^" << l3 << ":\n";
    std::string lp = objField(op, 4);
    std::string len32 = ld(lp, "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    std::string iv = decodeInlineInt(idx);
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv << ", " << z
        << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ","
        << " " << iv << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z
        << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len
        << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lset4 = nl(), is = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lset4 << "(" << inorm
        << " : i64), ^" << lslow << "\n";
    fn_ << "^" << lset4 << "(" << is << ": i64):\n";
    // flags @32: packed = &1
    std::string fl = objField(op, 32);
    std::string flv = ld(fl, "i32");
    std::string f1 = nv(), fz = nv();
    fn_ << "  " << f1 << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
    // store = &64: the element buffer is owned by a shared copy-on-write store
    // (a slice view, or an array a view was taken from). A raw store here would
    // be visible through every other header on that store, so detach through
    // a_setitem instead.
    std::string fst = nv(), fstb = nv(), lnostore = nl(), isstore = nv();
    fn_ << "  " << fst << " = llvm.mlir.constant(64 : i32) : i32\n";
    fn_ << "  " << fstb << " = llvm.and " << flv << ", " << fst << " : i32\n";
    fn_ << "  " << isstore << " = llvm.icmp \"ne\" " << fstb << ", " << fz
        << " : i32\n";
    fn_ << "  llvm.cond_br " << isstore << ", ^" << lslow << ", ^" << lnostore
        << "\n";
    fn_ << "^" << lnostore << ":\n";
    std::string fpk = nv();
    fn_ << "  " << fpk << " = llvm.and " << flv << ", " << f1 << " : i32\n";
    std::string fpkb = nv();
    fn_ << "  " << fpkb << " = llvm.icmp \"ne\" " << fpk << ", " << fz
        << " : i32\n";
    std::string lpk = nl(), lbb = nl(), lunp = nl(), lnpk = nl();
    std::string isp = nv(), isb = nv(), isu = nv();
    fn_ << "  llvm.cond_br " << fpkb << ", ^" << lpk << "(" << is
        << " : i64), ^" << lnpk << "\n";
    // not packed: boolb = flags & 16 -> byte store for A_TRUE/A_FALSE;
    // f32 = flags & 32 -> a_setitem (it truncates a numeric value into
    // binary32 and widens the storage for anything else).
    fn_ << "^" << lnpk << ":\n";
    {
      std::string fl3 = objField(op, 32);
      std::string fv3 = ld(fl3, "i32");
      std::string f16 = nv(), fz3 = nv(), fbb = nv();
      fn_ << "  " << f16 << " = llvm.mlir.constant(16 : i32) : i32\n";
      fn_ << "  " << fz3 << " = llvm.mlir.zero : i32\n";
      fn_ << "  " << fbb << " = llvm.and " << fv3 << ", " << f16 << " : i32\n";
      std::string fbbb = nv();
      fn_ << "  " << fbbb << " = llvm.icmp \"ne\" " << fbb << ", " << fz3
          << " : i32\n";
      std::string ln32 = nl();
      fn_ << "  llvm.cond_br " << fbbb << ", ^" << lbb << "(" << is
          << " : i64), ^" << ln32 << "\n";
      fn_ << "^" << ln32 << ":\n";
      std::string c32 = nv(), f32b = nv(), f32bb = nv();
      fn_ << "  " << c32 << " = llvm.mlir.constant(800 : i32) : i32\n";  // 800 = 32|256|512: every typed element storage that lives in
      // iitems (f32, f16, bf16). The raw aval load/store below assumes
      // items[] holds avals, so any of these must take the slow path
      // (a_getitem/a_setitem), which promotes. Strided buffers (128) are
      // tested separately above; a new ARR_F_* typed kind must be added
      // to this mask.
      fn_ << "  " << f32b << " = llvm.and " << fv3 << ", " << c32 << " : i32\n";
      fn_ << "  " << f32bb << " = llvm.icmp \"ne\" " << f32b << ", " << fz3
          << " : i32\n";
      fn_ << "  llvm.cond_br " << f32bb << ", ^" << lslow << ", ^" << lunp
          << "(" << is << " : i64)\n";
    }
    // packed: iitems @24 store decoded val (val must be inline int)
    fn_ << "^" << lpk << "(" << isp << ": i64):\n";
    {
      std::string viv = isInlineInt(val);
      std::string lsv = nl();
      fn_ << "  llvm.cond_br " << viv << ", ^" << lsv << ", ^"
          << lslow << "\n";
      fn_ << "^" << lsv << ":\n";
      std::string vv = decodeInlineInt(val);
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, isp);
      st(ep, "i64", vv);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // boolb: store byte when val is exactly A_TRUE/A_FALSE, else slow path
    // (a_setitem materializes the array then stores the aval).
    fn_ << "^" << lbb << "(" << isb << ": i64):\n";
    {
      // see above: materialize every constant before streaming the ops
      std::string tg = i64c((uint64_t)kAvalTag);
      std::string c4 = i64c(4), c6 = i64c(6), c0 = i64c(0), c1 = i64c(1);
      std::string f4 = nv(), f6 = nv(), e4 = nv(), e6 = nv(), eb = nv();
      fn_ << "  " << f4 << " = llvm.or " << tg << ", " << c4 << " : i64\n";
      fn_ << "  " << f6 << " = llvm.or " << tg << ", " << c6 << " : i64\n";
      fn_ << "  " << e4 << " = llvm.icmp \"eq\" " << val << ", " << f4
          << " : i64\n";
      fn_ << "  " << e6 << " = llvm.icmp \"eq\" " << val << ", " << f6
          << " : i64\n";
      fn_ << "  " << eb << " = llvm.or " << e4 << ", " << e6 << " : i1\n";
      std::string lbbw = nl();
      fn_ << "  llvm.cond_br " << eb << ", ^" << lbbw << ", ^" << lslow
          << "\n";
      fn_ << "^" << lbbw << ":\n";
      // byte = (val == A_TRUE) ? 1 : 0
      std::string byt = nv();
      fn_ << "  " << byt << " = llvm.select " << e6 << ", " << c1 << ", "
          << c0 << " : i1, i64\n";
      std::string bi8 = nv();
      fn_ << "  " << bi8 << " = llvm.trunc " << byt << " : i64 to i8\n";
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string p8 = nv();
      fn_ << "  " << p8 << " = llvm.getelementptr " << ipv << "[" << isb
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
      st(p8, "i8", bi8);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // unpacked: reject F64 lists and pointer values (region barrier),
    // else items @16 store val raw.
    fn_ << "^" << lunp << "(" << isu << ": i64):\n";
    {
      // reload flags (same address as before the branch)
      std::string fl2 = objField(op, 32);
      std::string fv2 = ld(fl2, "i32");
      std::string f4b = nv(), fzb = nv();
      // ARR_F_F64 or ARR_F_F32: items[] is not an aval slot for this value
      // (a_setitem decides whether to truncate or to widen the storage).
      fn_ << "  " << f4b << " = llvm.mlir.constant(996 : i32) : i32\n";  // 996 = 4|32|64|128|256|512: F64-aval, f32, store, strided and the two
      // half kinds -- every storage where the raw aval/f64 read below is wrong.
      fn_ << "  " << fzb << " = llvm.mlir.zero : i32\n";
      std::string ff = nv(), ffb = nv();
      fn_ << "  " << ff << " = llvm.and " << fv2 << ", " << f4b << " : i32\n";
      fn_ << "  " << ffb << " = llvm.icmp \"ne\" " << ff << ", " << fzb
          << " : i32\n";
      std::string vptr = isPtrAval(val);
      std::string lstor = nl(), lchk = nl();
      fn_ << "  llvm.cond_br " << ffb << ", ^" << lslow << ", ^" << lchk
          << "\n";
      fn_ << "^" << lchk << ":\n";
      fn_ << "  llvm.cond_br " << vptr << ", ^" << lslow << ", ^" << lstor
          << "\n";
      fn_ << "^" << lstor << ":\n";
      std::string ip = objField(op, 16);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, isu);
      st(ep, "i64", val);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // slow: full a_setitem (promotion, barriers, errors)
    fn_ << "^" << lslow << ":\n";
    callI64("a_setitem", {obj, idx, val});
    fn_ << "  llvm.br ^" << ldone << "\n";
    fn_ << "^" << ldone << ":\n";
  }

  // i64-typed index variants: the index arrives as a raw i64 (Sema-typed
  // Int), so the fast path skips aval boxing, isInlineInt, and
  // decodeInlineInt entirely. Only the object side is still checked.
  // `it` is the TypedVal index (kind=="i64"); the slow path re-boxes it
  // for the runtime call. Same storage dispatch as the aval versions.
  std::string emitIndexGetI64(const std::string& obj, const TypedVal& it) {
    std::string rdone = nv();
    std::string lslow = nl(), ldone = nl();
    std::string iv0 = it.isConst ? c64(it.iConst) : it.name;
    // B0: obj must be a heap pointer
    std::string ip = isPtrAval(obj);
    std::string g2 = nl(), g3 = nl();
    fn_ << "  llvm.cond_br " << ip << ", ^" << g2 << ", ^" << lslow << "\n";
    fn_ << "^" << g2 << ":\n";
    std::string op = avalPayload(obj);
    // type @0 i32 must be T_LIST(2) or T_TUPLE(3)
    std::string tp = objField(op, 0);
    std::string ty = ld(tp, "i32");
    std::string c2 = nv(), c3 = nv(), e2 = nv(), e3 = nv(), islt = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    fn_ << "  " << c3 << " = llvm.mlir.constant(3 : i32) : i32\n";
    fn_ << "  " << e2 << " = llvm.icmp \"eq\" " << ty << ", " << c2 << " : i32\n";
    fn_ << "  " << e3 << " = llvm.icmp \"eq\" " << ty << ", " << c3 << " : i32\n";
    fn_ << "  " << islt << " = llvm.or " << e2 << ", " << e3 << " : i1\n";
    fn_ << "  llvm.cond_br " << islt << ", ^" << g3 << ", ^" << lslow << "\n";
    fn_ << "^" << g3 << ":\n";
    // len @4 u32 -> i64
    std::string lp = objField(op, 4);
    std::string len32 = ld(lp, "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    // normalize index (raw i64, no aval decode)
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv0 << ", " << z
        << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv0 << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ", "
        << iv0 << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z
        << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len
        << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lget4 = nl(), ig = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lget4 << "(" << inorm
        << " : i64), ^" << lslow << "\n";
    fn_ << "^" << lget4 << "(" << ig << ": i64):\n";
    // flags @32 i32: packed = flags & 1
    std::string fl = objField(op, 32);
    std::string flv = ld(fl, "i32");
    std::string fone = nv(), fz = nv(), fpk = nv();
    fn_ << "  " << fone << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << fpk << " = llvm.and " << flv << ", " << fone << " : i32\n";
    std::string fpkb = nv();
    fn_ << "  " << fpkb << " = llvm.icmp \"ne\" " << fpk << ", " << fz
        << " : i32\n";
    std::string lpk = nl(), lbb = nl(), lunp = nl(), lnpk = nl();
    std::string ipk = nv(), ibb = nv(), iup = nv();
    fn_ << "  llvm.cond_br " << fpkb << ", ^" << lpk << "(" << ig
        << " : i64), ^" << lnpk << "\n";
    // not packed: boolb = flags & 16 -> byte elems -> A_TRUE/A_FALSE;
    // f32 = flags & 32 -> binary32 elems, promoted to a double aval.
    std::string lf32 = nl();
    fn_ << "^" << lnpk << ":\n";
    {
      std::string fl3 = objField(op, 32);
      std::string fv3 = ld(fl3, "i32");
      std::string f16 = nv(), fz3 = nv(), fbb = nv();
      fn_ << "  " << f16 << " = llvm.mlir.constant(16 : i32) : i32\n";
      fn_ << "  " << fz3 << " = llvm.mlir.zero : i32\n";
      fn_ << "  " << fbb << " = llvm.and " << fv3 << ", " << f16 << " : i32\n";
      std::string fbbb = nv();
      fn_ << "  " << fbbb << " = llvm.icmp \"ne\" " << fbb << ", " << fz3
          << " : i32\n";
      std::string ln32 = nl();
      fn_ << "  llvm.cond_br " << fbbb << ", ^" << lbb << "(" << ig
          << " : i64), ^" << ln32 << "\n";
      fn_ << "^" << ln32 << ":\n";
      std::string c32 = nv(), f32b = nv(), f32bb = nv();
      fn_ << "  " << c32 << " = llvm.mlir.constant(32 : i32) : i32\n";
      fn_ << "  " << f32b << " = llvm.and " << fv3 << ", " << c32 << " : i32\n";
      fn_ << "  " << f32bb << " = llvm.icmp \"ne\" " << f32b << ", " << fz3
          << " : i32\n";
      std::string lhalf = nl();
      fn_ << "  llvm.cond_br " << f32bb << ", ^" << lf32 << "(" << ig
          << " : i64), ^" << lhalf << "\n";
      // f16/bf16 storage (256|512) must reach neither the raw aval buffer
      // (items is NULL) nor the f32 decoder below (it would reinterpret a
      // 2-byte buffer as float32): it takes the promoting slow path.
      fn_ << "^" << lhalf << ":\n";
      std::string chalf = nv(), halfb = nv(), halfbb = nv();
      fn_ << "  " << chalf << " = llvm.mlir.constant(768 : i32) : i32\n";
      fn_ << "  " << halfb << " = llvm.and " << fv3 << ", " << chalf << " : i32\n";
      fn_ << "  " << halfbb << " = llvm.icmp \"ne\" " << halfb << ", " << fz3
          << " : i32\n";
      fn_ << "  llvm.cond_br " << halfbb << ", ^" << lslow << ", ^" << lunp
          << "(" << ig << " : i64)\n";
    }
    // f32: iitems @24 as float32 -> fpext -> aval. A double aval IS the
    // IEEE-754 bit pattern of the double, so the bitcast is the box.
    std::string if32 = nv();
    fn_ << "^" << lf32 << "(" << if32 << ": i64):\n";
    {
      std::string ipv = ld(objField(op, 24), "!llvm.ptr");
      std::string ep = nv();
      fn_ << "  " << ep << " = llvm.getelementptr " << ipv << "[" << if32
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, f32\n";
      std::string w = ld(ep, "f32");
      std::string dv = nv(), av = nv();
      fn_ << "  " << dv << " = llvm.fpext " << w << " : f32 to f64\n";
      fn_ << "  " << av << " = llvm.bitcast " << dv << " : f64 to i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << av << " : i64)\n";
    }
    // packed: iitems @24 -> i64 elem -> inline-range check -> a_mkint
    fn_ << "^" << lpk << "(" << ipk << ": i64):\n";
    {
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, ipk);
      std::string e = ld(ep, "i64");
      // in inline range? e + 2^46 <u 2^47
      std::string l46 = i64c(1ULL << 46), l47 = i64c(1ULL << 47);
      std::string es = nv(), eok = nv();
      fn_ << "  " << es << " = llvm.add " << e << ", " << l46 << " : i64\n";
      fn_ << "  " << eok << " = llvm.icmp \"ult\" " << es << ", " << l47
          << " : i64\n";
      std::string lmk = nl(), emk = nv();
      fn_ << "  llvm.cond_br " << eok << ", ^" << lmk << "(" << e
          << " : i64), ^" << lslow << "\n";
      fn_ << "^" << lmk << "(" << emk << ": i64):\n";
      // a_mkint(e): ((e<<1)|1) & 0xFFFFFFFFFFFF | TAG
      std::string one = i64c(1), pm = i64c(0x0000FFFFFFFFFFFFULL);
      std::string sh = nv(), o1 = nv(), pl = nv(), res = nv();
      fn_ << "  " << sh << " = llvm.shl " << emk << ", " << one << " : i64\n";
      fn_ << "  " << o1 << " = llvm.or " << sh << ", " << one << " : i64\n";
      fn_ << "  " << pl << " = llvm.and " << o1 << ", " << pm << " : i64\n";
      std::string tg = i64c((uint64_t)kAvalTag);
      fn_ << "  " << res << " = llvm.or " << pl << ", " << tg << " : i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << res << " : i64)\n";
    }
    // boolb: iitems @24 reinterpreted as u8 -> select A_TRUE/A_FALSE
    fn_ << "^" << lbb << "(" << ibb << ": i64):\n";
    {
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string p8 = nv();
      fn_ << "  " << p8 << " = llvm.getelementptr " << ipv << "[" << ibb
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
      std::string by = ld(p8, "i8");
      std::string bi = nv();
      fn_ << "  " << bi << " = llvm.zext " << by << " : i8 to i64\n";
      std::string bz = nv();
      fn_ << "  " << bz << " = llvm.mlir.zero : i64\n";
      std::string bne = nv();
      fn_ << "  " << bne << " = llvm.icmp \"ne\" " << bi << ", " << bz
          << " : i64\n";
      // A_FALSE = TAG|4, A_TRUE = TAG|6
      std::string tg = i64c((uint64_t)kAvalTag);
      std::string c4 = i64c(4), c6 = i64c(6);
      std::string f4 = nv(), f6 = nv(), sel = nv();
      fn_ << "  " << f4 << " = llvm.or " << tg << ", " << c4 << " : i64\n";
      fn_ << "  " << f6 << " = llvm.or " << tg << ", " << c6 << " : i64\n";
      fn_ << "  " << sel << " = llvm.select " << bne << ", " << f6 << ", "
          << f4 << " : i1, i64\n";
      fn_ << "  llvm.br ^" << ldone << "(" << sel << " : i64)\n";
    }
    // unpacked: items @16 -> aval elem
    fn_ << "^" << lunp << "(" << iup << ": i64):\n";
    {
      /* A strided view addresses element i as items[i*stride]; the raw load
         here is only valid for stride 1, so bail to a_getitem (which reads
         through the stride) whenever ARR_F_STRIDED is set. */
      std::string fl4 = objField(op, 32);
      std::string fv4 = ld(fl4, "i32");
      std::string fs = nv(), fsz = nv(), fst = nv(), lst = nl();
      fn_ << "  " << fs << " = llvm.mlir.constant(128 : i32) : i32\n";
      fn_ << "  " << fsz << " = llvm.mlir.zero : i32\n";
      std::string band = nv();
      fn_ << "  " << band << " = llvm.and " << fv4 << ", " << fs << " : i32\n";
      fn_ << "  " << fst << " = llvm.icmp \"ne\" " << band << ", " << fsz
          << " : i32\n";
      fn_ << "  llvm.cond_br " << fst << ", ^" << lslow << ", ^" << lst
          << "\n";
      fn_ << "^" << lst << ":\n";
      std::string ip = objField(op, 16);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, iup);
      std::string ev = ld(ep, "i64");
      fn_ << "  llvm.br ^" << ldone << "(" << ev << " : i64)\n";
    }
    // slow: full a_getitem (re-box the i64 index)
    fn_ << "^" << lslow << ":\n";
    {
      std::string iav = boxToAval(it);
      std::string sr = callI64("a_getitem", {obj, iav});
      fn_ << "  llvm.br ^" << ldone << "(" << sr << " : i64)\n";
    }
    fn_ << "^" << ldone << "(" << rdone << ": i64):\n";
    return rdone;
  }

  // Typed element load: `x[i]` where Sema proved the array's element type
  // is Bool/Int64/Float64 (`ek` = "i1"/"i64"/"f64"). The runtime storage
  // flags still gate every fast path — packed/boolb/f64 arrays can
  // materialize to aval storage at any non-matching write, so the slow
  // branch re-enters a_getitem and converts with the same unboxFromAval
  // sequence typed consumers already use. Returns kind=="" to bail BEFORE
  // anything is emitted (caller falls back to the aval path).
  // `invHdr`: the object is a provably-clean array (cleanElemNames_/
  // cleanLocalElem_ proof at the use site), so its AArr header fields —
  // type, len, flags, and the items/iitems data pointer — cannot change
  // during this function. Header loads then carry !invariant.load so LLVM
  // hoists them out of loops; element loads stay ordinary.
  TypedVal emitIndexGetElem(const std::string& obj, const TypedVal& it,
                            const std::string& ek, bool invHdr = false) {
    auto ldh = [&](const std::string& p, const char* ty) -> std::string {
      return invHdr ? ldInv(p, ty) : ld(p, ty);
    };
    // An f32 element is stored as binary32 and PROMOTED on read: the fast
    // path loads the float and fpext's it, so the value handed to the rest
    // of the expression (and the returned kind) is the ordinary f64 double.
    const std::string resK = ek == "f32" ? "f64" : ek;
    const char* lty = kindLLVMType(resK);
    std::string lslow = nl(), ldone = nl();
    std::string iv0 = it.isConst ? c64(it.iConst) : it.name;
    // B0: obj must be a heap pointer
    std::string ip = isPtrAval(obj);
    std::string g2 = nl(), g3 = nl();
    fn_ << "  llvm.cond_br " << ip << ", ^" << g2 << ", ^" << lslow << "\n";
    fn_ << "^" << g2 << ":\n";
    std::string op = avalPayload(obj);
    // type @0 i32 must be T_LIST(2) or T_TUPLE(3)
    std::string tp = objField(op, 0);
    std::string ty = ldh(tp, "i32");
    std::string c2 = nv(), c3 = nv(), e2 = nv(), e3 = nv(), islt = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    fn_ << "  " << c3 << " = llvm.mlir.constant(3 : i32) : i32\n";
    fn_ << "  " << e2 << " = llvm.icmp \"eq\" " << ty << ", " << c2 << " : i32\n";
    fn_ << "  " << e3 << " = llvm.icmp \"eq\" " << ty << ", " << c3 << " : i32\n";
    fn_ << "  " << islt << " = llvm.or " << e2 << ", " << e3 << " : i1\n";
    fn_ << "  llvm.cond_br " << islt << ", ^" << g3 << ", ^" << lslow << "\n";
    fn_ << "^" << g3 << ":\n";
    // len @4 u32 -> i64
    std::string lp = objField(op, 4);
    std::string len32 = ldh(lp, "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    // flags @32 i32 and the element-data pointer are header fields too:
    // load them HERE, unconditionally, before any data-dependent branch.
    // Loads inside the conditional fast/slow blocks cannot be hoisted by
    // LICM (they'd have to be speculated onto paths where the object may
    // not be a list at all); emitted unconditionally they are ordinary
    // loop-invariant candidates — and with invHdr they carry
    // !invariant.load so LLVM lifts them out of the loop entirely.
    //   i1/i64 -> iitems @24;  f64 -> items @16 (raw-double aval words)
    int fmask = ek == "i1" ? 16 : ek == "i64" ? 1 : ek == "f32" ? 32 : 4;
    std::string flv;
    if (!invHdr) {
      std::string fl = objField(op, 32);
      flv = ldh(fl, "i32");
    }
    std::string dpo = objField(op, ek == "f64" ? 16 : 24);
    std::string dp = ldh(dpo, "!llvm.ptr");
    // normalize index (raw i64, no aval decode)
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv0 << ", " << z
        << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv0 << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ", "
        << iv0 << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z
        << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len
        << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lget4 = nl(), ig = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lget4 << "(" << inorm
        << " : i64), ^" << lslow << "\n";
    fn_ << "^" << lget4 << "(" << ig << ": i64):\n";
    std::string lfast = nl(), ifa = nv();
    if (invHdr) {
      // Fresh+clean arrays are densified to `ek`'s storage kind by
      // arr_try_scalar at construction and every proven store preserves
      // it — the flag check cannot fail, so go straight to the raw load.
      fn_ << "  llvm.br ^" << lfast << "(" << ig << " : i64)\n";
    } else {
      // the storage kind matching `ek` gets a raw load.
      //   i1  -> ARR_F_BOOLB(16): iitems bytes
      //   i64 -> ARR_F_PACKED(1):  iitems int64
      //   f64 -> ARR_F_F64(4):     items aval words holding raw f64 bits
      std::string fm = nv(), fz = nv(), fhit = nv();
      fn_ << "  " << fm << " = llvm.mlir.constant(" << fmask << " : i32) : i32\n";
      fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
      fn_ << "  " << fhit << " = llvm.and " << flv << ", " << fm << " : i32\n";
      std::string fhb = nv();
      fn_ << "  " << fhb << " = llvm.icmp \"ne\" " << fhit << ", " << fz
          << " : i32\n";
      fn_ << "  llvm.cond_br " << fhb << ", ^" << lfast << "(" << ig
          << " : i64), ^" << lslow << "\n";
    }
    std::string rdone = nv();
    // fast: raw element load -> ek-typed value
    fn_ << "^" << lfast << "(" << ifa << ": i64):\n";
    {
      std::string raw;
      if (ek == "i1") {
        std::string p8 = nv();
        fn_ << "  " << p8 << " = llvm.getelementptr " << dp << "[" << ifa
            << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
        std::string by = ld(p8, "i8");
        std::string zb8 = nv();
        fn_ << "  " << zb8 << " = llvm.mlir.zero : i8\n";
        raw = nv();
        fn_ << "  " << raw << " = llvm.icmp \"ne\" " << by << ", " << zb8
            << " : i8\n";
      } else if (ek == "i64") {
        std::string ep = elemPtr(dp, ifa);
        raw = ld(ep, "i64");
      } else if (ek == "f32") {
        // iitems @24 holds binary32 words; the read promotes to f64.
        std::string ep = nv();
        fn_ << "  " << ep << " = llvm.getelementptr " << dp << "[" << ifa
            << "] : (!llvm.ptr, i64) -> !llvm.ptr, f32\n";
        std::string w = ld(ep, "f32");
        raw = nv();
        fn_ << "  " << raw << " = llvm.fpext " << w << " : f32 to f64\n";
      } else {  // f64: items @16 holds raw-double aval words
        std::string ep = elemPtr(dp, ifa);
        std::string w = ld(ep, "i64");
        raw = nv();
        fn_ << "  " << raw << " = llvm.bitcast " << w << " : i64 to f64\n";
      }
      fn_ << "  llvm.br ^" << ldone << "(" << raw << " : " << lty << ")\n";
    }
    // slow: a_getitem + the same aval->scalar unbox typed consumers use
    fn_ << "^" << lslow << ":\n";
    {
      std::string iav = boxToAval(it);
      std::string av = callI64("a_getitem", {obj, iav});
      TypedVal uv = unboxFromAval(av, resK);
      fn_ << "  llvm.br ^" << ldone << "(" << uv.name << " : " << lty
          << ")\n";
    }
    fn_ << "^" << ldone << "(" << rdone << ": " << lty << "):\n";
    return {rdone, resK};
  }

  // `x[i]` whose element is a *boxed* value (a row of a list-of-lists, a
  // string, a struct, ...): load items[i] straight out of the AArr when its
  // storage is plain avals, otherwise call a_getitem. The guards are the ones
  // emitIndexGetElem uses — heap pointer, list/tuple, bounds (negative indices
  // normalized exactly like a_setitem), and element storage kind — so an array
  // densified to raw ints, bools or doubles, or a view/string/dict receiver,
  // keeps the generic call. The result is always the element aval itself.
  std::string emitIndexGetAval(const std::string& obj, const TypedVal& it) {
    std::string lslow = nl(), ldone = nl();
    std::string iv0 = it.isConst ? c64(it.iConst) : it.name;
    std::string ip = isPtrAval(obj);
    std::string g2 = nl(), g3 = nl();
    fn_ << "  llvm.cond_br " << ip << ", ^" << g2 << ", ^" << lslow << "\n";
    fn_ << "^" << g2 << ":\n";
    std::string op = avalPayload(obj);
    std::string ty = ld(objField(op, 0), "i32");
    std::string c2 = nv(), c3 = nv(), e2 = nv(), e3 = nv(), islt = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    fn_ << "  " << c3 << " = llvm.mlir.constant(3 : i32) : i32\n";
    fn_ << "  " << e2 << " = llvm.icmp \"eq\" " << ty << ", " << c2 << " : i32\n";
    fn_ << "  " << e3 << " = llvm.icmp \"eq\" " << ty << ", " << c3 << " : i32\n";
    fn_ << "  " << islt << " = llvm.or " << e2 << ", " << e3 << " : i1\n";
    fn_ << "  llvm.cond_br " << islt << ", ^" << g3 << ", ^" << lslow << "\n";
    fn_ << "^" << g3 << ":\n";
    std::string len32 = ld(objField(op, 4), "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    std::string flv = ld(objField(op, 32), "i32");
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv0 << ", " << z << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv0 << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ", " << iv0
        << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lget4 = nl(), ig = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lget4 << "(" << inorm << " : i64), ^"
        << lslow << "\n";
    fn_ << "^" << lget4 << "(" << ig << ": i64):\n";
    // aval element storage only: a packed (1), f64-marked (4), boolb (16)
    // or f32 (32) array keeps its values in iitems/bits, so items[] is not
    // readable here.
    std::string fm = nv(), fz = nv(), fhit = nv(), fhb = nv();
    fn_ << "  " << fm << " = llvm.mlir.constant(949 : i32) : i32\n";  // 949 = 1|4|16|32|128|256|512: packed, F64, bool, f32, strided and the
      // half kinds -- every storage that is not a plain aval items[] buffer.
    fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << fhit << " = llvm.and " << flv << ", " << fm << " : i32\n";
    fn_ << "  " << fhb << " = llvm.icmp \"eq\" " << fhit << ", " << fz << " : i32\n";
    std::string lfast = nl();
    fn_ << "  llvm.cond_br " << fhb << ", ^" << lfast << ", ^" << lslow << "\n";
    fn_ << "^" << lfast << ":\n";
    std::string dp = ld(objField(op, 16), "!llvm.ptr");
    std::string v = ld(elemPtr(dp, ig), "i64");
    fn_ << "  llvm.br ^" << ldone << "(" << v << " : i64)\n";
    fn_ << "^" << lslow << ":\n";
    {
      std::string iav = boxToAval(it);
      std::string av = callI64("a_getitem", {obj, iav});
      fn_ << "  llvm.br ^" << ldone << "(" << av << " : i64)\n";
    }
    std::string rdone = nv();
    fn_ << "^" << ldone << "(" << rdone << ": i64):\n";
    return rdone;
  }

  // `vt` is the value TypedVal: constant i64/bool values specialize the
  // packed/boolb stores (no isInlineInt/bool-compare sequence needed).
  // `storeF32`: Sema typed the receiver `[f32]`, so a numeric value is
  // truncated into binary32 storage instead of being boxed. The runtime
  // flag still decides: only an ARR_F_F32 receiver takes the store, and
  // every other storage kind (a list that degraded to avals, an int list,
  // a tuple) keeps going through a_setitem.
  void emitIndexSetI64(const std::string& obj, const TypedVal& it,
                       const TypedVal& vt, bool storeF32 = false) {
    // val is boxed lazily inside each block that needs the aval form —
    // the i64->packed and i1->boolb specializations never touch it, and a
    // top-level box would emit a call LLVM cannot prove dead (a_i64n may
    // allocate).
    std::string lslow = nl(), ldone = nl();
    std::string l2 = nl(), l3 = nl();
    std::string iv0 = it.isConst ? c64(it.iConst) : it.name;
    // obj must be a heap pointer
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << l2 << ", ^" << lslow << "\n";
    fn_ << "^" << l2 << ":\n";
    std::string op = avalPayload(obj);
    std::string tp = objField(op, 0);
    std::string ty = ld(tp, "i32");
    std::string c2 = nv();
    fn_ << "  " << c2 << " = llvm.mlir.constant(2 : i32) : i32\n";
    std::string islist = nv();
    fn_ << "  " << islist << " = llvm.icmp \"eq\" " << ty << ", " << c2
        << " : i32\n";
    fn_ << "  llvm.cond_br " << islist << ", ^" << l3 << ", ^" << lslow
        << "\n";
    fn_ << "^" << l3 << ":\n";
    std::string lp = objField(op, 4);
    std::string len32 = ld(lp, "i32");
    std::string len = nv();
    fn_ << "  " << len << " = llvm.zext " << len32 << " : i32 to i64\n";
    std::string z = nv();
    fn_ << "  " << z << " = llvm.mlir.zero : i64\n";
    std::string ineg = nv(), isum = nv(), inorm = nv();
    fn_ << "  " << ineg << " = llvm.icmp \"slt\" " << iv0 << ", " << z
        << " : i64\n";
    fn_ << "  " << isum << " = llvm.add " << iv0 << ", " << len << " : i64\n";
    fn_ << "  " << inorm << " = llvm.select " << ineg << ", " << isum << ","
        << " " << iv0 << " : i1, i64\n";
    std::string b1 = nv(), b2 = nv(), inb = nv();
    fn_ << "  " << b1 << " = llvm.icmp \"sge\" " << inorm << ", " << z
        << " : i64\n";
    fn_ << "  " << b2 << " = llvm.icmp \"slt\" " << inorm << ", " << len
        << " : i64\n";
    fn_ << "  " << inb << " = llvm.and " << b1 << ", " << b2 << " : i1\n";
    std::string lset4 = nl(), is = nv();
    fn_ << "  llvm.cond_br " << inb << ", ^" << lset4 << "(" << inorm
        << " : i64), ^" << lslow << "\n";
    fn_ << "^" << lset4 << "(" << is << ": i64):\n";
    // flags @32: packed = &1
    std::string fl = objField(op, 32);
    std::string flv = ld(fl, "i32");
    std::string f1 = nv(), fz = nv();
    fn_ << "  " << f1 << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << fz << " = llvm.mlir.zero : i32\n";
    // store = &64: the element buffer is owned by a shared copy-on-write store
    // (a slice view, or an array a view was taken from). A raw store here would
    // be visible through every other header on that store, so detach through
    // a_setitem instead.
    std::string fst = nv(), fstb = nv(), lnostore = nl(), isstore = nv();
    fn_ << "  " << fst << " = llvm.mlir.constant(64 : i32) : i32\n";
    fn_ << "  " << fstb << " = llvm.and " << flv << ", " << fst << " : i32\n";
    fn_ << "  " << isstore << " = llvm.icmp \"ne\" " << fstb << ", " << fz
        << " : i32\n";
    fn_ << "  llvm.cond_br " << isstore << ", ^" << lslow << ", ^" << lnostore
        << "\n";
    fn_ << "^" << lnostore << ":\n";
    std::string fpk = nv();
    fn_ << "  " << fpk << " = llvm.and " << flv << ", " << f1 << " : i32\n";
    std::string fpkb = nv();
    fn_ << "  " << fpkb << " = llvm.icmp \"ne\" " << fpk << ", " << fz
        << " : i32\n";
    std::string lpk = nl(), lbb = nl(), lunp = nl(), lnpk = nl();
    std::string isp = nv(), isb = nv(), isu = nv();
    fn_ << "  llvm.cond_br " << fpkb << ", ^" << lpk << "(" << is
        << " : i64), ^" << lnpk << "\n";
    // not packed: boolb = flags & 16 -> byte store for A_TRUE/A_FALSE;
    // f32 = flags & 32 -> truncating binary32 store for a numeric value,
    // a_setitem otherwise (and for every non-[f32] receiver).
    std::string lf32 = nl();
    fn_ << "^" << lnpk << ":\n";
    {
      std::string fl3 = objField(op, 32);
      std::string fv3 = ld(fl3, "i32");
      std::string f16 = nv(), fz3 = nv(), fbb = nv();
      fn_ << "  " << f16 << " = llvm.mlir.constant(16 : i32) : i32\n";
      fn_ << "  " << fz3 << " = llvm.mlir.zero : i32\n";
      fn_ << "  " << fbb << " = llvm.and " << fv3 << ", " << f16 << " : i32\n";
      std::string fbbb = nv();
      fn_ << "  " << fbbb << " = llvm.icmp \"ne\" " << fbb << ", " << fz3
          << " : i32\n";
      std::string ln32 = nl();
      fn_ << "  llvm.cond_br " << fbbb << ", ^" << lbb << "(" << is
          << " : i64), ^" << ln32 << "\n";
      fn_ << "^" << ln32 << ":\n";
      std::string c32 = nv(), f32b = nv(), f32bb = nv();
      fn_ << "  " << c32 << " = llvm.mlir.constant(800 : i32) : i32\n";  // 800 = 32|256|512: every typed element storage that lives in
      // iitems (f32, f16, bf16). The raw aval load/store below assumes
      // items[] holds avals, so any of these must take the slow path
      // (a_getitem/a_setitem), which promotes. Strided buffers (128) are
      // tested separately above; a new ARR_F_* typed kind must be added
      // to this mask.
      fn_ << "  " << f32b << " = llvm.and " << fv3 << ", " << c32 << " : i32\n";
      fn_ << "  " << f32bb << " = llvm.icmp \"ne\" " << f32b << ", " << fz3
          << " : i32\n";
      if (storeF32) {
        fn_ << "  llvm.cond_br " << f32bb << ", ^" << lf32 << "(" << is
            << " : i64), ^" << lunp << "(" << is << " : i64)\n";
      } else {
        // Not an [f32] receiver: binary32 storage here means Sema's type
        // for the name disagrees with the value, so keep the generic call.
        fn_ << "  llvm.cond_br " << f32bb << ", ^" << lslow << ", ^" << lunp
            << "(" << is << " : i64)\n";
      }
    }
    // f32: one rounding cast into the binary32 element buffer.
    std::string isf = nv();
    fn_ << "^" << lf32 << "(" << isf << ": i64):\n";
    if (vt.kind == "f64" || vt.kind == "i64") {
      std::string rv = tvalSSA(vt);
      std::string fv = nv();
      if (vt.kind == "f64")
        fn_ << "  " << fv << " = llvm.fptrunc " << rv << " : f64 to f32\n";
      else
        fn_ << "  " << fv << " = llvm.sitofp " << rv << " : i64 to f32\n";
      std::string ipv = ld(objField(op, 24), "!llvm.ptr");
      std::string ep = nv();
      fn_ << "  " << ep << " = llvm.getelementptr " << ipv << "[" << isf
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, f32\n";
      st(ep, "f32", fv);
      fn_ << "  llvm.br ^" << ldone << "\n";
    } else {
      fn_ << "  llvm.br ^" << lslow << "\n";
    }
    // packed: iitems @24. An i64-typed value IS the raw int64 — store it
    // directly (int_val_full of its boxed form is identical), skipping
    // isInlineInt + decodeInlineInt. Other kinds keep the aval checks.
    fn_ << "^" << lpk << "(" << isp << ": i64):\n";
    if (vt.kind == "i64") {
      std::string rv = vt.isConst ? c64(vt.iConst) : vt.name;
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, isp);
      st(ep, "i64", rv);
      fn_ << "  llvm.br ^" << ldone << "\n";
    } else {
      std::string val = boxToAval(vt);
      std::string viv = isInlineInt(val);
      std::string lsv = nl();
      fn_ << "  llvm.cond_br " << viv << ", ^" << lsv << ", ^"
          << lslow << "\n";
      fn_ << "^" << lsv << ":\n";
      std::string vv = decodeInlineInt(val);
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, isp);
      st(ep, "i64", vv);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // boolb: i1-typed values store their bit directly; other constant
    // non-bool values must materialize (a_setitem); aval values keep the
    // A_TRUE/A_FALSE compare sequence.
    fn_ << "^" << lbb << "(" << isb << ": i64):\n";
    if (vt.isConst && vt.kind != "i1") {
      fn_ << "  llvm.br ^" << lslow << "\n";
    } else if (vt.kind == "i1") {
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string p8 = nv();
      fn_ << "  " << p8 << " = llvm.getelementptr " << ipv << "[" << isb
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
      if (vt.isConst) {
        std::string kb = i64c(vt.iConst ? 1 : 0);
        std::string bi8 = nv();
        fn_ << "  " << bi8 << " = llvm.trunc " << kb << " : i64 to i8\n";
        st(p8, "i8", bi8);
      } else {
        std::string zi = nv(), bi8 = nv();
        fn_ << "  " << zi << " = llvm.zext " << vt.name << " : i1 to i64\n";
        fn_ << "  " << bi8 << " = llvm.trunc " << zi << " : i64 to i8\n";
        st(p8, "i8", bi8);
      }
      fn_ << "  llvm.br ^" << ldone << "\n";
    } else {
      std::string val = boxToAval(vt);
      // see above: materialize every constant before streaming the ops
      std::string tg = i64c((uint64_t)kAvalTag);
      std::string c4 = i64c(4), c6 = i64c(6), c0 = i64c(0), c1 = i64c(1);
      std::string f4 = nv(), f6 = nv(), e4 = nv(), e6 = nv(), eb = nv();
      fn_ << "  " << f4 << " = llvm.or " << tg << ", " << c4 << " : i64\n";
      fn_ << "  " << f6 << " = llvm.or " << tg << ", " << c6 << " : i64\n";
      fn_ << "  " << e4 << " = llvm.icmp \"eq\" " << val << ", " << f4
          << " : i64\n";
      fn_ << "  " << e6 << " = llvm.icmp \"eq\" " << val << ", " << f6
          << " : i64\n";
      fn_ << "  " << eb << " = llvm.or " << e4 << ", " << e6 << " : i1\n";
      std::string lbbw = nl();
      fn_ << "  llvm.cond_br " << eb << ", ^" << lbbw << ", ^" << lslow
          << "\n";
      fn_ << "^" << lbbw << ":\n";
      // byte = (val == A_TRUE) ? 1 : 0
      std::string byt = nv();
      fn_ << "  " << byt << " = llvm.select " << e6 << ", " << c1 << ", "
          << c0 << " : i1, i64\n";
      std::string bi8 = nv();
      fn_ << "  " << bi8 << " = llvm.trunc " << byt << " : i64 to i8\n";
      std::string ip = objField(op, 24);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string p8 = nv();
      fn_ << "  " << p8 << " = llvm.getelementptr " << ipv << "[" << isb
          << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
      st(p8, "i8", bi8);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // unpacked: reject F64 lists and pointer values (region barrier),
    // else items @16 store val raw. An f64-typed value IS the raw-double
    // aval F64 items hold, so it may store into F64 lists directly (the
    // all-doubles invariant is preserved); every other kind must
    // materialize via a_setitem to clear ARR_F_F64.
    fn_ << "^" << lunp << "(" << isu << ": i64):\n";
    {
      std::string val = boxToAval(vt);
      std::string vptr = isPtrAval(val);
      std::string lstor = nl(), lchk = nl();
      {
        /* An f64-typed value may store into an all-double list directly only
           while that list owns a contiguous aval buffer. A store-backed or
           strided list (a CoW view) must go through a_setitem, which detaches
           first; writing items[] there would mutate the array the view was
           sliced from. */
        // reload flags (same address as before the branch)
        std::string fl2 = objField(op, 32);
        std::string fv2 = ld(fl2, "i32");
        std::string f4b = nv(), fzb = nv();
        // ARR_F_F64 or ARR_F_F32 storage: a_setitem owns both.
        fn_ << "  " << f4b << " = llvm.mlir.constant(996 : i32) : i32\n";  // 996 = 4|32|64|128|256|512: F64-aval, f32, store, strided and the two
      // half kinds -- every storage where the raw aval/f64 read below is wrong.
        fn_ << "  " << fzb << " = llvm.mlir.zero : i32\n";
        std::string ff = nv(), ffb = nv();
        fn_ << "  " << ff << " = llvm.and " << fv2 << ", " << f4b << " : i32\n";
        fn_ << "  " << ffb << " = llvm.icmp \"ne\" " << ff << ", " << fzb
            << " : i32\n";
        fn_ << "  llvm.cond_br " << ffb << ", ^" << lslow << ", ^" << lchk
            << "\n";
      }
      fn_ << "^" << lchk << ":\n";
      fn_ << "  llvm.cond_br " << vptr << ", ^" << lslow << ", ^" << lstor
          << "\n";
      fn_ << "^" << lstor << ":\n";
      std::string ip = objField(op, 16);
      std::string ipv = ld(ip, "!llvm.ptr");
      std::string ep = elemPtr(ipv, isu);
      st(ep, "i64", val);
      fn_ << "  llvm.br ^" << ldone << "\n";
    }
    // slow: full a_setitem (re-box the i64 index)
    fn_ << "^" << lslow << ":\n";
    {
      std::string iav = boxToAval(it);
      std::string val = boxToAval(vt);
      callI64("a_setitem", {obj, iav, val});
    }
    fn_ << "  llvm.br ^" << ldone << "\n";
    fn_ << "^" << ldone << ":\n";
  }

  // Index load/store dispatch: when the index expr is Sema-typed Int
  // (evalExprT kind "i64") the raw scalar feeds the i64 fast path,
  // skipping aval boxing + isInlineInt + decodeInlineInt. Every other
  // kind takes the original aval path — evalExprT+boxToAval is exactly
  // what evalExpr did, so semantics are unchanged.
  // True when Sema resolved the indexed object to a map. The emitter only
  // uses this to *choose a candidate entry*: the emitted block still checks
  // the receiver's runtime kind and falls back to a_getitem/a_setitem, so a
  // name whose runtime value is not a dict (a `var`, a re-typed binding)
  // keeps the generic contract and its error text.
  bool dictTyped(const Expr* e) {
    if (!e || !e->inferredType) return false;
    TypePtr t = resolveType(e->inferredType);
    return t && t->kind == TypeKind::Map;
  }

  // `d[k]` / `d[k] = v` on a dict-typed receiver: one inlined object-type
  // guard picks a_dict_at / a_dict_set, skipping a_getitem/a_setitem's kind
  // switch, index unbox and dict-key re-check. The slow block keeps the
  // generic call. `val` empty means a read.
  std::string emitDictAccess(const std::string& obj, const std::string& key,
                             const std::string& val) {
    const bool store = !val.empty();
    std::string lguard = nl(), lfast = nl(), lslow = nl(), ldone = nl();
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << lguard << ", ^" << lslow << "\n";
    fn_ << "^" << lguard << ":\n";
    std::string op = avalPayload(obj);
    std::string tyv = ld(objField(op, 0), "i32");
    std::string tc = nv();
    fn_ << "  " << tc << " = llvm.mlir.constant(4 : i32) : i32\n";
    std::string ok = icmp("eq", tyv, tc, "i32");
    fn_ << "  llvm.cond_br " << ok << ", ^" << lfast << ", ^" << lslow << "\n";
    fn_ << "^" << lfast << ":\n";
    std::string r1 = store ? callI64("a_dict_set", {obj, key, val})
                           : callI64("a_dict_at", {obj, key});
    fn_ << "  llvm.br ^" << ldone << "(" << r1 << " : i64)\n";
    fn_ << "^" << lslow << ":\n";
    std::string r2 = store ? callI64("a_setitem", {obj, key, val})
                           : callI64("a_getitem", {obj, key});
    fn_ << "  llvm.br ^" << ldone << "(" << r2 << " : i64)\n";
    std::string rres = nv();
    fn_ << "^" << ldone << "(" << rres << ": i64):\n";
    return rres;
  }

  // ---- hoisted map reads --------------------------------------------------
  // `while ... : acc = acc + m[k]` reloads the receiver's three header fields
  // through an opaque call on every get. When the loop body cannot reach `m`
  // except as `m[...]` reads, those three loads can be hoisted into the loop's
  // pre-header once (measured: 16.7 -> 8.5 ns/get int, 28.9 -> 22.6 str on an
  // idle box; inlining the probe without the hoist is worth 0.0).
  //
  // THE LICENCE. A hoisted `d->slots`/`d->pairs`/`d->scap` is stale if the map
  // is rehashed or freed inside the loop, so the hoist is emitted only when
  // dictHoistClean() proves the whole loop body cannot reach the binding:
  //   - no Call anywhere in the body (a callee may hold an alias: `f(m)`, a
  //     method call, an iterator, print, a builtin — all disqualify),
  //   - no Lambda and no nested FnDecl (captures the binding),
  //   - no `m` outside the receiver position of an Index read (`f(m)`,
  //     `return m`, `x = m`, `m.keys()` all disqualify),
  //   - no `m[k] = v`, no `m.pop/update/clear/reserve/...` (a method call, so
  //     covered above), no rebinding of `m`,
  //   - no Defer (runs later, at scope exit) and no `for` (a user iterable's
  //     __next__ can write the map).
  // Anything unrecognised disqualifies: the conservative default is today's
  // per-get call. The guard is structural: every read still tests `%hok` (the
  // receiver was a dict when the pre-header ran), so a non-dict receiver keeps
  // the exact a_getitem/a_dict_at path, panic text included.
  struct DictHoist {
    std::string ok, scap, slots, pairs;
  };
  std::vector<std::map<std::string, DictHoist>> dictHoistScopes_;
  // A_DEBUG_HOIST=1 prints, per while loop, which bindings were candidates and
  // what disqualified them — the same shape as A_DEBUG_ELEM above.
  static bool hoistDebug() {
    static const bool on = std::getenv("A_DEBUG_HOIST") != nullptr;
    return on;
  }

  const DictHoist* lookupDictHoist(const std::string& name) {
    for (auto it = dictHoistScopes_.rbegin(); it != dictHoistScopes_.rend(); ++it) {
      auto f = it->find(name);
      if (f != it->end()) return &f->second;
    }
    return nullptr;
  }

  static void dictHoistExpr(const Expr& e, const std::string& name, bool recv,
                            bool& ok) {
    if (!ok) return;
    switch (e.kind) {
      case ExprKind::Ident:
        if (!recv && static_cast<const IdentExpr&>(e).name == name) ok = false;
        return;
      case ExprKind::Index: {
        const IndexExpr& ix = static_cast<const IndexExpr&>(e);
        dictHoistExpr(*ix.object, name, true, ok);
        dictHoistExpr(*ix.index, name, false, ok);
        return;
      }
      case ExprKind::Call:      // any call may hold an alias of the map
      case ExprKind::Lambda:
        if (hoistDebug())
          fprintf(stderr, "[hoist]     disqualified by expr kind %d\n", (int)e.kind);
        ok = false;
        return;
      case ExprKind::Unary:
        dictHoistExpr(*static_cast<const UnaryExpr&>(e).operand, name, false, ok);
        return;
      case ExprKind::Binary: {
        const BinaryExpr& b = static_cast<const BinaryExpr&>(e);
        dictHoistExpr(*b.lhs, name, false, ok);
        dictHoistExpr(*b.rhs, name, false, ok);
        return;
      }
      // Literals are values, not uses of the binding.
      case ExprKind::IntLit:
      case ExprKind::FloatLit:
      case ExprKind::BoolLit:
      case ExprKind::CharLit:
      case ExprKind::StringLit:
      case ExprKind::Range:
      case ExprKind::Slice:
        return;
      case ExprKind::Ternary: {
        const TernaryExpr& t = static_cast<const TernaryExpr&>(e);
        if (t.cond) dictHoistExpr(*t.cond, name, false, ok);
        if (t.thenValue) dictHoistExpr(*t.thenValue, name, false, ok);
        if (t.elseValue) dictHoistExpr(*t.elseValue, name, false, ok);
        return;
      }
      default:
        // Every other expression kind is treated as a bare use: unrecognised
        // is disqualifying.
        if (hoistDebug())
          fprintf(stderr, "[hoist]     disqualified by expr kind %d\n", (int)e.kind);
        ok = false;
    }
  }

  // True when the iterable may appear in a hoistable `for`; the sub-expressions
  // are scanned for uses of the binding, the container itself is not a use.
  static bool dictHoistIterable(const Expr* e, const std::string& name, bool& ok) {
    if (!e) { ok = false; return false; }
    if (e->kind == ExprKind::Range) {
      const RangeExpr& r = static_cast<const RangeExpr&>(*e);
      if (r.start) dictHoistExpr(*r.start, name, false, ok);
      if (r.end) dictHoistExpr(*r.end, name, false, ok);
      if (r.step) dictHoistExpr(*r.step, name, false, ok);
      return true;
    }
    if (e->kind == ExprKind::ArrayLit) {
      for (const ExprPtr& el : static_cast<const ArrayLitExpr&>(*e).elements)
        if (el) dictHoistExpr(*el, name, false, ok);
      return true;
    }
    if (e->kind == ExprKind::Call) {
      const CallExpr& c = static_cast<const CallExpr&>(*e);
      if (!(c.calleeIsBuiltin && c.calleeBuiltin == "range")) { ok = false; return false; }
      for (const CallArg& a : c.args)
        if (a.value) dictHoistExpr(*a.value, name, false, ok);
      return true;
    }
    ok = false;
    return false;
  }

  static void dictHoistStmt(const Stmt& st, const std::string& name, bool& ok) {
    if (!ok) return;
    switch (st.kind) {
      case StmtKind::Assign: {
        const AssignStmt& a = static_cast<const AssignStmt&>(st);
        if (a.target) {
          if (a.target->kind == ExprKind::Ident) {
            // Rebinding the binding itself: the hoisted header would be the
            // old map's.
            if (static_cast<const IdentExpr&>(*a.target).name == name) { ok = false; return; }
            dictHoistExpr(*a.target, name, false, ok);
          } else if (a.target->kind == ExprKind::Index) {
            const IndexExpr& tix = static_cast<const IndexExpr&>(*a.target);
            if (tix.object && tix.object->kind == ExprKind::Ident &&
                static_cast<const IdentExpr&>(*tix.object).name == name) {
              ok = false;  // m[k] = v can insert, grow and rehash
              return;
            }
            dictHoistExpr(*tix.object, name, false, ok);
            dictHoistExpr(*tix.index, name, false, ok);
          } else {
            dictHoistExpr(*a.target, name, false, ok);
          }
        }
        if (ok && a.value) dictHoistExpr(*a.value, name, false, ok);
        return;
      }
      case StmtKind::Expr: {
        const ExprStmt& es = static_cast<const ExprStmt&>(st);
        if (es.expr) dictHoistExpr(*es.expr, name, false, ok);
        return;
      }
      case StmtKind::Return: {
        const ReturnStmt& rs = static_cast<const ReturnStmt&>(st);
        if (rs.value) dictHoistExpr(*rs.value, name, false, ok);
        return;
      }
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(st);
        for (const auto& br : is.branches) {
          if (br.cond) dictHoistExpr(*br.cond, name, false, ok);
          if (!ok) return;
          for (const StmtPtr& inner : br.body)
            if (inner) dictHoistStmt(*inner, name, ok);
          if (!ok) return;
        }
        for (const StmtPtr& inner : is.elseBody)
          if (inner) dictHoistStmt(*inner, name, ok);
        return;
      }
      case StmtKind::While: {
        const WhileStmt& ws = static_cast<const WhileStmt&>(st);
        if (ws.cond) dictHoistExpr(*ws.cond, name, false, ok);
        for (const StmtPtr& inner : ws.body)
          if (inner) dictHoistStmt(*inner, name, ok);
        return;
      }
      case StmtKind::DoWhile: {
        const DoWhileStmt& dw = static_cast<const DoWhileStmt&>(st);
        for (const StmtPtr& inner : dw.body)
          if (inner) dictHoistStmt(*inner, name, ok);
        if (ok && dw.cond) dictHoistExpr(*dw.cond, name, false, ok);
        return;
      }
      case StmtKind::For: {
        // `for` is allowed only over an iterable whose iteration cannot run a
        // line of A code: a `a..b` range, a list literal, or the `range`
        // builtin. Anything else (a user iterable's __next__, a variable, a
        // call) keeps the per-get call. The loop variable must not be the map
        // itself, and the bounds/index expressions must not touch it.
        const ForStmt& fs = static_cast<const ForStmt&>(st);
        if (fs.var == name) { ok = false; return; }
        if (!dictHoistIterable(fs.iterable.get(), name, ok)) return;
        for (const StmtPtr& inner : fs.body)
          if (inner) dictHoistStmt(*inner, name, ok);
        return;
      }
      case StmtKind::Break:
      case StmtKind::Continue:
      case StmtKind::Import:
      case StmtKind::FromImport:
      case StmtKind::TypeAlias:
        return;
      default:
        // `for` (user iterator), `defer`, a nested `fn`, `try`, lambdas: all
        // disqualify.
        if (hoistDebug())
          fprintf(stderr, "[hoist]     disqualified by stmt kind %d\n", (int)st.kind);
        ok = false;
    }
  }

  // Bindings read as `m[...]` somewhere in `body` whose Sema type is a Map.
  void collectDictReadNames(const Expr& e, std::set<std::string>& out) {
    switch (e.kind) {
      case ExprKind::Index: {
        const IndexExpr& ix = static_cast<const IndexExpr&>(e);
        if (ix.object && ix.object->kind == ExprKind::Ident && ix.object->inferredType) {
          TypePtr t = resolveType(ix.object->inferredType);
          if (t && t->kind == TypeKind::Map)
            out.insert(static_cast<const IdentExpr&>(*ix.object).name);
        }
        collectDictReadNames(*ix.object, out);
        collectDictReadNames(*ix.index, out);
        return;
      }
      case ExprKind::Unary:
        collectDictReadNames(*static_cast<const UnaryExpr&>(e).operand, out);
        return;
      case ExprKind::Binary: {
        const BinaryExpr& b = static_cast<const BinaryExpr&>(e);
        collectDictReadNames(*b.lhs, out);
        collectDictReadNames(*b.rhs, out);
        return;
      }
      default: return;
    }
  }
  void collectDictReadNames(const Stmt& st, std::set<std::string>& out) {
    switch (st.kind) {
      case StmtKind::Assign: {
        const AssignStmt& a = static_cast<const AssignStmt&>(st);
        if (a.target) collectDictReadNames(*a.target, out);
        if (a.value) collectDictReadNames(*a.value, out);
        return;
      }
      case StmtKind::Expr: {
        const ExprStmt& es = static_cast<const ExprStmt&>(st);
        if (es.expr) collectDictReadNames(*es.expr, out);
        return;
      }
      case StmtKind::Return: {
        const ReturnStmt& rs = static_cast<const ReturnStmt&>(st);
        if (rs.value) collectDictReadNames(*rs.value, out);
        return;
      }
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(st);
        for (const auto& br : is.branches) {
          if (br.cond) collectDictReadNames(*br.cond, out);
          for (const StmtPtr& inner : br.body)
            if (inner) collectDictReadNames(*inner, out);
        }
        for (const StmtPtr& inner : is.elseBody)
          if (inner) collectDictReadNames(*inner, out);
        return;
      }
      case StmtKind::While: {
        const WhileStmt& ws = static_cast<const WhileStmt&>(st);
        if (ws.cond) collectDictReadNames(*ws.cond, out);
        for (const StmtPtr& inner : ws.body)
          if (inner) collectDictReadNames(*inner, out);
        return;
      }
      case StmtKind::DoWhile: {
        const DoWhileStmt& dw = static_cast<const DoWhileStmt&>(st);
        for (const StmtPtr& inner : dw.body)
          if (inner) collectDictReadNames(*inner, out);
        if (dw.cond) collectDictReadNames(*dw.cond, out);
        return;
      }
      default: return;
    }
  }

  // Every loop emitter opens a hoist scope before its own preheader and closes
  // it after the loop, so a `for` gets the same licence a `while` does.
  void pushLoopDictHoists(const std::vector<StmtPtr>& body) {
    dictHoistScopes_.emplace_back();
    std::set<std::string> names;
    for (const StmtPtr& inner : body)
      if (inner) collectDictReadNames(*inner, names);
    if (hoistDebug())
      fprintf(stderr, "[hoist] loop at %s: %zu candidate name(s)\n",
              curFnDecl_ ? curFnDecl_->name.c_str() : "?", names.size());
    for (const std::string& nm : names) {
      bool clean = true;
      for (const StmtPtr& inner : body)
        if (inner) dictHoistStmt(*inner, nm, clean);
      if (hoistDebug())
        fprintf(stderr, "[hoist]   %s clean=%d\n", nm.c_str(), (int)clean);
      if (!clean) continue;
      if (lookupDictHoist(nm)) continue;  // an outer loop already hoisted it
      MlBinding* b = lookup(nm);
      if (hoistDebug())
        fprintf(stderr, "[hoist]   %s binding=%p type=%s\n", nm.c_str(),
                (void*)b, b ? b->type.c_str() : "-");
      if (!b || b->type != "aval") continue;
      dictHoistScopes_.back()[nm] = emitDictHoist(load(b->slot));
    }
  }
  void popLoopDictHoists() { dictHoistScopes_.pop_back(); }

  // Pre-header: hoist the receiver guard and the three header loads. The values
  // land in allocas that mem2reg promotes, so the loop body reads registers
  // (block arguments are avoided here on purpose: this dialect's parser accepts
  // a single successor operand, not a list).
  DictHoist emitDictHoist(const std::string& objAval) {
    std::string fSlot = allocaI64(), sSlot = allocaI64(), lSlot = allocaI64(),
                pSlot = allocaI64();
    std::string zero = i64c(0), one = i64c(1);
    // default: not a dict, so every read takes the slow path
    store(fSlot, zero); store(sSlot, zero); store(lSlot, zero); store(pSlot, zero);
    std::string lip = nl(), lok = nl(), lskip = nl();
    std::string ip = isPtrAval(objAval);
    fn_ << "  llvm.cond_br " << ip << ", ^" << lip << ", ^" << lskip << "\n";
    fn_ << "^" << lip << ":\n";
    std::string op = avalPayload(objAval);
    // AObj header: type@0 i32. ADict: pairs@16, slots@24, scap@32 (pinned by
    // the _Static_asserts in core_dict.c).
    std::string tyv = ld(objField(op, 0), "i32");
    std::string tc = nv();
    fn_ << "  " << tc << " = llvm.mlir.constant(4 : i32) : i32\n";
    std::string isdict = icmp("eq", tyv, tc, "i32");
    std::string lk1 = nl();
    fn_ << "  llvm.cond_br " << isdict << ", ^" << lk1 << ", ^" << lskip << "\n";
    fn_ << "^" << lk1 << ":\n";
    std::string scap = ld(objField(op, 32), "i64");
    // A map below DICT_HASH_MIN pairs keeps no slot table (scap == 0) and
    // answers reads with dict_find's linear scan. The probe models only the
    // hashed layout, so a scop of 0 stays on the per-get call.
    std::string hashed = icmp("ne", scap, zero, "i64");
    fn_ << "  llvm.cond_br " << hashed << ", ^" << lok << ", ^" << lskip << "\n";
    fn_ << "^" << lok << ":\n";
    std::string slotsP = ld(objField(op, 24), "!llvm.ptr");
    std::string pairsP = ld(objField(op, 16), "!llvm.ptr");
    std::string slotsI = nv(), pairsI = nv();
    fn_ << "  " << slotsI << " = llvm.ptrtoint " << slotsP << " : !llvm.ptr to i64\n";
    fn_ << "  " << pairsI << " = llvm.ptrtoint " << pairsP << " : !llvm.ptr to i64\n";
    store(fSlot, one); store(sSlot, scap); store(lSlot, slotsI); store(pSlot, pairsI);
    fn_ << "  llvm.br ^" << lskip << "\n";
    fn_ << "^" << lskip << ":\n";
    DictHoist h;
    h.ok = fSlot; h.scap = sSlot; h.slots = lSlot; h.pairs = pSlot;
    return h;
  }

  // In-loop probe over hoisted base pointers. Emits its own blocks and returns
  // the raw value already in `vk`. Three ways out, all of them producing `vk`:
  // the probe hit, the runtime's own miss entry (so the panic text and the
  // value contract stay the runtime's), and the untouched a_getitem path for a
  // receiver the pre-header found not to be a dict.
  std::string emitHoistedProbe(const DictHoist& h, const std::string& d,
                               const std::string& k, const std::string& vk) {
    const bool isF = vk == "f64";
    const bool isAval = vk == "aval";
    const char* cty = isF ? "f64" : "i64";
    std::string lhas = nl(), lslow = nl(), lp = nl(), ltag = nl(), lcand = nl(),
                lhit = nl(), lnext = nl(), lmiss = nl(), ldone = nl();
    std::string c1 = i64c(1), c4 = i64c(4), c8 = i64c(8), c32 = i64c(32),
                c32m = i64c(0xFFFFFFFFULL), cz = i64c(0);
    std::string hokV = load(h.ok), hscapV = load(h.scap), hslotsV = load(h.slots),
                hpairsV = load(h.pairs);
    std::string hasdict = nv();
    fn_ << "  " << hasdict << " = llvm.icmp \"ne\" " << hokV << ", " << cz
        << " : i64\n";
    fn_ << "  llvm.cond_br " << hasdict << ", ^" << lhas << ", ^" << lslow << "\n";
    fn_ << "^" << lhas << ":\n";
    std::string hv = callI64("a_dict_hash", {k});
    std::string mask = nv();
    fn_ << "  " << mask << " = llvm.sub " << hscapV << ", " << c1 << " : i64\n";
    std::string s0 = nv();
    fn_ << "  " << s0 << " = llvm.and " << hv << ", " << mask << " : i64\n";
    fn_ << "  llvm.br ^" << lp << "(" << s0 << " : i64)\n";
    std::string sv = nv();
    fn_ << "^" << lp << "(" << sv << ": i64):\n";
    // slots[] is an i64 element array: base + s*8
    std::string slotsP = nv();
    fn_ << "  " << slotsP << " = llvm.inttoptr " << hslotsV << " : i64 to !llvm.ptr\n";
    std::string spp = nv();
    fn_ << "  " << spp << " = llvm.getelementptr " << slotsP << "[" << sv
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i64\n";
    std::string w = ld(spp, "i64");
    std::string empty = icmp("eq", w, cz, "i64");
    fn_ << "  llvm.cond_br " << empty << ", ^" << lmiss << ", ^" << ltag << "\n";
    fn_ << "^" << ltag << ":\n";
    // the slot word packs tag(uint32) << 32 | pair index + 1
    std::string wt = nv(), ht = nv();
    fn_ << "  " << wt << " = llvm.lshr " << w << ", " << c32 << " : i64\n";
    fn_ << "  " << ht << " = llvm.lshr " << hv << ", " << c32 << " : i64\n";
    std::string tagok = icmp("eq", wt, ht, "i64");
    fn_ << "  llvm.cond_br " << tagok << ", ^" << lcand << ", ^" << lnext << "\n";
    fn_ << "^" << lcand << ":\n";
    std::string wid = nv();
    fn_ << "  " << wid << " = llvm.and " << w << ", " << c32m << " : i64\n";
    std::string idx = nv();
    fn_ << "  " << idx << " = llvm.sub " << wid << ", " << c1 << " : i64\n";
    std::string off = nv();
    fn_ << "  " << off << " = llvm.shl " << idx << ", " << c4 << " : i64\n";
    std::string pairsP = nv();
    fn_ << "  " << pairsP << " = llvm.inttoptr " << hpairsV << " : i64 to !llvm.ptr\n";
    std::string kp = nv();
    fn_ << "  " << kp << " = llvm.getelementptr " << pairsP << "[" << off
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    std::string pk = ld(kp, "i64");
    std::string keq = callI64("a_dict_key_eq", {pk, k});
    std::string hit = icmp("ne", keq, cz, "i64");
    fn_ << "  llvm.cond_br " << hit << ", ^" << lhit << ", ^" << lnext << "\n";
    fn_ << "^" << lhit << ":\n";
    // APair is two avals: k@0, v@8
    std::string voff = nv();
    fn_ << "  " << voff << " = llvm.add " << off << ", " << c8 << " : i64\n";
    std::string vp = nv();
    fn_ << "  " << vp << " = llvm.getelementptr " << pairsP << "[" << voff
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    std::string val = ld(vp, "i64");
    std::string conv = isAval ? val
                        : isF  ? callF64("num_to_double", {val})
                               : callI64("a_dict_val_i64", {val});
    fn_ << "  llvm.br ^" << ldone << "(" << conv << " : " << cty << ")\n";
    fn_ << "^" << lnext << ":\n";
    std::string sn = nv(), s2 = nv();
    fn_ << "  " << sn << " = llvm.add " << sv << ", " << c1 << " : i64\n";
    fn_ << "  " << s2 << " = llvm.and " << sn << ", " << mask << " : i64\n";
    fn_ << "  llvm.br ^" << lp << "(" << s2 << " : i64)\n";
    fn_ << "^" << lmiss << ":\n";
    // miss: the runtime entry owns the panic text and the value check
    std::string mv = isAval ? callI64("a_dict_at", {d, k})
                    : isF    ? callF64("a_dict_at_f64", {d, k})
                             : callI64("a_dict_at_i64", {d, k});
    fn_ << "  llvm.br ^" << ldone << "(" << mv << " : " << cty << ")\n";
    fn_ << "^" << lslow << ":\n";
    std::string av = callI64("a_getitem", {d, k});
    std::string slow = isAval ? av
                       : isF  ? callF64("num_to_double", {av})
                              : callI64("a_unboxint_fast", {av});
    fn_ << "  llvm.br ^" << ldone << "(" << slow << " : " << cty << ")\n";
    std::string out = nv();
    fn_ << "^" << ldone << "(" << out << ": " << cty << "):\n";
    return out;
  }

  static bool isNDArrayName(const std::string& n) {
    static const std::string tail = "NDArray";
    return n.size() >= tail.size() &&
           n.compare(n.size() - tail.size(), tail.size(), tail) == 0;
  }

  // `x[i]` on a receiver Sema typed NDArray: a_nd_at answers the rank-1
  // in-range case in C and returns A_NONE for everything else, which takes
  // the slow block through a_getitem so N-D sub-array results, out-of-range
  // errors and any other class keep their exact behaviour. The value stays an
  // aval, so no caller assumes a scalar the runtime might not produce.
  std::string emitNDArrayReadAval(const std::string& obj, const std::string& idx,
                                  const std::string& idxAval) {
    std::string none = c64((std::int64_t)kAvalTag | 0x2);   // A_NONE
    std::string r = callI64("a_nd_at", {obj, idx});
    std::string lslow = nl(), ldone = nl();
    std::string hit = icmp("ne", r, none, "i64");
    fn_ << "  llvm.cond_br " << hit << ", ^" << ldone << "(" << r << " : i64), ^"
        << lslow << "\n";
    fn_ << "^" << lslow << ":\n";
    std::string av = callI64("a_getitem", {obj, idxAval});
    fn_ << "  llvm.br ^" << ldone << "(" << av << " : i64)\n";
    std::string out = nv();
    fn_ << "^" << ldone << "(" << out << ": i64):\n";
    return out;
  }

  // `m[k]` on a map Sema proved to hold Int or Float values: the asm-visible
  // fast block calls the unboxed read, the slow block keeps a_getitem and
  // converts with the total unbox helpers (a_unboxint_fast / num_to_double),
  // so a receiver that turns out not to be a dict still produces the same
  // value and the same panic. Returns the raw scalar SSA name.
  std::string emitDictUnboxedRead(const std::string& obj, const std::string& key,
                                  const std::string& vk) {
    std::string lguard = nl(), lfast = nl(), lslow = nl(), ldone = nl();
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << lguard << ", ^" << lslow << "\n";
    fn_ << "^" << lguard << ":\n";
    std::string op = avalPayload(obj);
    std::string tyv = ld(objField(op, 0), "i32");
    std::string tc = nv();
    fn_ << "  " << tc << " = llvm.mlir.constant(4 : i32) : i32\n";
    std::string ok = icmp("eq", tyv, tc, "i32");
    fn_ << "  llvm.cond_br " << ok << ", ^" << lfast << ", ^" << lslow << "\n";
    fn_ << "^" << lfast << ":\n";
    std::string fast = vk == "f64" ? callF64("a_dict_at_f64", {obj, key})
                                   : callI64("a_dict_at_i64", {obj, key});
    fn_ << "  llvm.br ^" << ldone << "(" << fast << " : " << vk << ")\n";
    fn_ << "^" << lslow << ":\n";
    std::string av = callI64("a_getitem", {obj, key});
    std::string slow = vk == "f64" ? callF64("num_to_double", {av})
                                   : callI64("a_unboxint_fast", {av});
    fn_ << "  llvm.br ^" << ldone << "(" << slow << " : " << vk << ")\n";
    std::string rres = nv();
    fn_ << "^" << ldone << "(" << rres << ": " << vk << "):\n";
    return rres;
  }

  std::string emitIndexLoad(const std::string& obj, const Expr& idxE,
                            bool dictRecv = false,
                            const DictHoist* hoist = nullptr) {
    if (typed_ && dictRecv) {
      TypedVal it = evalExprT(idxE);
      if (hoist) return emitHoistedProbe(*hoist, obj, boxToAval(it), "aval");
      return emitDictAccess(obj, boxToAval(it), "");
    }
    if (typed_) {
      TypedVal it = evalExprT(idxE);
      if (it.kind == "i64") return emitIndexGetI64(obj, it);
      return emitIndexGet(obj, boxToAval(it));
    }
    return emitIndexGet(obj, evalExpr(idxE));
  }
  // `objE` is the indexed receiver expression: its Sema type decides
  // whether a numeric store may truncate into binary32 (`[f32]`), which
  // is a storage question the runtime flag re-checks per store.
  void emitIndexStore(const std::string& obj, const Expr& idxE,
                      const TypedVal& vt, bool dictRecv = false,
                      const Expr* objE = nullptr) {
    if (typed_ && dictRecv) {
      TypedVal it = evalExprT(idxE);
      emitDictAccess(obj, boxToAval(it), boxToAval(vt));
      return;
    }
    if (typed_) {
      TypedVal it = evalExprT(idxE);
      if (it.kind == "i64") {
        emitIndexSetI64(obj, it, vt, objE && arrayElemIsF32(objE->inferredType));
        return;
      }
      emitIndexSet(obj, boxToAval(it), boxToAval(vt));
      return;
    }
    emitIndexSet(obj, evalExpr(idxE), boxToAval(vt));
  }

  // Stack-overflow guard. Linux fast path is fully inline: SP (approximated
  // by an alloca address — the frame bottom is the lowest usable SP, so the
  // check fires conservatively early) compared against g_stack_lo + 128KiB
  // margin. Uninitialized, in-fiber, no-bounds, and actual-overflow cases
  // call a_frame_guard, which owns init/probe/fiber logic and raises.
  void emitFrameGuard() {
#if defined(__linux__) && !defined(_WIN32)
    emitFrameTLSDecls();
    std::string one = nv(), sptr = nv(), sp = nv();
    fn_ << "  " << one << " = llvm.mlir.constant(1 : i64) : i64\n";
    fn_ << "  " << sptr << " = llvm.alloca " << one
        << " x i8 : (i64) -> !llvm.ptr\n";
    fn_ << "  " << sp << " = llvm.ptrtoint " << sptr
        << " : !llvm.ptr to i64\n";
    std::string fib = tlsLoad("a_fib_current", "!llvm.ptr");
    std::string z64 = nv(), fibi = nv(), isfib = nv();
    fn_ << "  " << z64 << " = llvm.mlir.constant(0 : i64) : i64\n";
    fn_ << "  " << fibi << " = llvm.ptrtoint " << fib
        << " : !llvm.ptr to i64\n";
    fn_ << "  " << isfib << " = llvm.icmp \"ne\" " << fibi << ", " << z64
        << " : i64\n";
    std::string gi = tlsLoad("g_stack_guard_init", "i32");
    std::string zi = nv(), uninit = nv();
    fn_ << "  " << zi << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << uninit << " = llvm.icmp \"eq\" " << gi << ", " << zi
        << " : i32\n";
    std::string s1 = nv();
    fn_ << "  " << s1 << " = llvm.or " << isfib << ", " << uninit << " : i1\n";
    std::string hb = tlsLoad("g_stack_have_bounds", "i32");
    std::string nob = nv();
    fn_ << "  " << nob << " = llvm.icmp \"eq\" " << hb << ", " << zi
        << " : i32\n";
    std::string slow = nv();
    fn_ << "  " << slow << " = llvm.or " << s1 << ", " << nob << " : i1\n";
    std::string lslow = nl(), lfast = nl();
    fn_ << "  llvm.cond_br " << slow << ", ^" << lslow << ", ^" << lfast
        << "\n";
    fn_ << "^" << lslow << ":\n";
    fn_ << "  a.runtime.call \"a_frame_guard\"() {signature = \"() -> ()\"}"
           " : () -> ()\n";
    fn_ << "  llvm.br ^" << lfast << "\n";
    fn_ << "^" << lfast << ":\n";
    std::string lo = tlsLoad("g_stack_lo", "!llvm.ptr");
    std::string loi = nv(), marg = nv(), lim = nv(), ovf = nv();
    fn_ << "  " << loi << " = llvm.ptrtoint " << lo
        << " : !llvm.ptr to i64\n";
    fn_ << "  " << marg << " = llvm.mlir.constant(131072 : i64) : i64\n";
    fn_ << "  " << lim << " = llvm.add " << loi << ", " << marg << " : i64\n";
    fn_ << "  " << ovf << " = llvm.icmp \"ult\" " << sp << ", " << lim
        << " : i64\n";
    std::string lovf = nl(), lok = nl();
    fn_ << "  llvm.cond_br " << ovf << ", ^" << lovf << ", ^" << lok << "\n";
    fn_ << "^" << lovf << ":\n";
    fn_ << "  a.runtime.call \"a_frame_guard\"() {signature = \"() -> ()\"}"
           " : () -> ()\n";
    fn_ << "  llvm.br ^" << lok << "\n";
    fn_ << "^" << lok << ":\n";
#else
    fn_ << "  a.runtime.call \"a_frame_guard\"() {signature = \"() -> ()\"}"
           " : () -> ()\n";
#endif
  }
  // call-frame tracking for panic tracebacks + stack-overflow detection
  // (mirrors LlvmEmitter::emitFramePush/emitFramePop).
  void emitFramePush() {
    if (curFnFrameFree_) return;
    if (curFnGuardOnly_) {
      emitFrameGuard();
      return;
    }
    std::string np = cstrPtr(curFnName_);
    std::string fp = cstrPtr(curFnFile_);
    std::string lp = nv();
    fn_ << "  " << lp << " = llvm.mlir.constant(" << curFnLine_
        << " : i32) : i32\n";
#if !defined(_WIN32)
    emitFrameTLSDecls();
    emitFrameGuard();
    // Mirrors a_frame_push(): grow on capacity miss, then record
    // {name,file,line,has_region=0} and bump nframes + region depth.
    std::string nf = tlsLoad("g_nframes", "i64");
    std::string cf = tlsLoad("g_capframes", "i64");
    std::string full = nv();
    fn_ << "  " << full << " = llvm.icmp \"eq\" " << nf << ", " << cf
        << " : i64\n";
    std::string lgrow = nl(), lstore = nl();
    fn_ << "  llvm.cond_br " << full << ", ^" << lgrow << ", ^" << lstore
        << "\n";
    fn_ << "^" << lgrow << ":\n";
    fn_ << "  a.runtime.call \"a_frame_grow\"() {signature = \"() -> ()\"}"
           " : () -> ()\n";
    fn_ << "  llvm.br ^" << lstore << "\n";
    fn_ << "^" << lstore << ":\n";
    std::string gf = tlsLoad("g_frames", "!llvm.ptr");
    std::string c24 = nv(), off = nv(), f = nv();
    fn_ << "  " << c24 << " = llvm.mlir.constant(24 : i64) : i64\n";
    fn_ << "  " << off << " = llvm.mul " << nf << ", " << c24 << " : i64\n";
    fn_ << "  " << f << " = llvm.getelementptr " << gf << "[" << off
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    std::string fn0 = frameField(f, 0), fn8 = frameField(f, 8);
    std::string fn16 = frameField(f, 16), fn20 = frameField(f, 20);
    fn_ << "  llvm.store " << np << ", " << fn0
        << " : !llvm.ptr, !llvm.ptr\n";
    fn_ << "  llvm.store " << fp << ", " << fn8
        << " : !llvm.ptr, !llvm.ptr\n";
    fn_ << "  llvm.store " << lp << ", " << fn16
        << " : i32, !llvm.ptr\n";
    std::string hz = nv();
    fn_ << "  " << hz << " = llvm.mlir.zero : i32\n";
    fn_ << "  llvm.store " << hz << ", " << fn20
        << " : i32, !llvm.ptr\n";
    std::string one = nv(), nm1 = nv();
    fn_ << "  " << one << " = llvm.mlir.constant(1 : i64) : i64\n";
    fn_ << "  " << nm1 << " = llvm.add " << nf << ", " << one << " : i64\n";
    tlsStore("g_nframes", "i64", nm1);
    std::string d = tlsLoad("a_region_frame_depth", "i32");
    std::string done = nv(), d1 = nv();
    fn_ << "  " << done << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << d1 << " = llvm.add " << d << ", " << done << " : i32\n";
    tlsStore("a_region_frame_depth", "i32", d1);
#else
    fn_ << "  a.runtime.call \"a_frame_push\"(" << np << ", " << fp << ", "
        << lp << ") {signature = \"(!llvm.ptr, !llvm.ptr, i32) -> ()\"}"
        << " : (!llvm.ptr, !llvm.ptr, i32) -> ()\n";
#endif
  }
  void emitFramePop() {
    if (suppressFramePop_ || curFnFrameFree_ || curFnGuardOnly_) return;
#if !defined(_WIN32)
    emitFrameTLSDecls();
    // Mirrors a_frame_pop(): no-op at depth 0; otherwise pop the top
    // record, decrement the saturating region depth, and leave the region
    // only when the popped frame owned one.
    std::string nf = tlsLoad("g_nframes", "i64");
    std::string z64 = nv();
    fn_ << "  " << z64 << " = llvm.mlir.constant(0 : i64) : i64\n";
    std::string nz = nv();
    fn_ << "  " << nz << " = llvm.icmp \"ne\" " << nf << ", " << z64
        << " : i64\n";
    std::string lpop = nl(), ldone = nl();
    fn_ << "  llvm.cond_br " << nz << ", ^" << lpop << ", ^" << ldone << "\n";
    fn_ << "^" << lpop << ":\n";
    std::string c1 = nv(), nm1 = nv();
    fn_ << "  " << c1 << " = llvm.mlir.constant(1 : i64) : i64\n";
    fn_ << "  " << nm1 << " = llvm.sub " << nf << ", " << c1 << " : i64\n";
    std::string gf = tlsLoad("g_frames", "!llvm.ptr");
    std::string c24 = nv(), off = nv(), f = nv();
    fn_ << "  " << c24 << " = llvm.mlir.constant(24 : i64) : i64\n";
    fn_ << "  " << off << " = llvm.mul " << nm1 << ", " << c24 << " : i64\n";
    fn_ << "  " << f << " = llvm.getelementptr " << gf << "[" << off
        << "] : (!llvm.ptr, i64) -> !llvm.ptr, i8\n";
    std::string hrp = frameField(f, 20);
    std::string hr = tlsLoadAt(hrp, "i32");
    tlsStore("g_nframes", "i64", nm1);
    std::string d = tlsLoad("a_region_frame_depth", "i32");
    std::string z32 = nv(), dz = nv(), dm1 = nv(), done = nv(), dm = nv();
    fn_ << "  " << z32 << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << dz << " = llvm.icmp \"ne\" " << d << ", " << z32 << " : i32\n";
    fn_ << "  " << done << " = llvm.mlir.constant(1 : i32) : i32\n";
    fn_ << "  " << dm1 << " = llvm.sub " << d << ", " << done << " : i32\n";
    fn_ << "  " << dm << " = llvm.select " << dz << ", " << dm1 << ", " << d
        << " : i1, i32\n";
    tlsStore("a_region_frame_depth", "i32", dm);
    std::string zhr = nv(), hrnz = nv();
    fn_ << "  " << zhr << " = llvm.mlir.zero : i32\n";
    fn_ << "  " << hrnz << " = llvm.icmp \"ne\" " << hr << ", " << zhr
        << " : i32\n";
    std::string lleave = nl();
    fn_ << "  llvm.cond_br " << hrnz << ", ^" << lleave << ", ^" << ldone
        << "\n";
    fn_ << "^" << lleave << ":\n";
    fn_ << "  a.runtime.call \"a_region_leave\"() {signature = \"() -> ()\"}"
           " : () -> ()\n";
    fn_ << "  llvm.br ^" << ldone << "\n";
    fn_ << "^" << ldone << ":\n";
#else
    fn_ << "  a.runtime.call \"a_frame_pop\"() {signature = \"() -> ()\"}"
        << " : () -> ()\n";
#endif
  }
  void emitReturn(const std::string& v) {
    emitFramePop();
    fn_ << "  llvm.return " << v << " : i64\n";
  }

  void endFunction() {
    if (!terminated_) {
      emitPendingDefers();
      emitAllDrops();
      std::string k = c64(kAvalTag | 0x2);
      emitReturn(k);
    }
    fn_ << "}\n\n";
    flushFunction();
  }

  // ---- typed-call ABI ---------------------------------------------------------
  // Fns whose params and return are all Sema-proven scalars get a second
  // entry point `__a_tc_<cname>` with a raw-scalar signature; direct calls
  // with matching arity emit `llvm.call` straight to it, skipping the argv
  // pack/unpack and per-arg box/unbox round-trips. The original `<cname>`
  // symbol remains as a thin boxed-ABI thunk so fn values, indirect calls,
  // and non-typed call sites keep working unchanged.


  // Mojo-style `@inline(.always)/.never` -> LLVM func attribute via MLIR
  // `passthrough`. `always_inline` -> alwaysinline, `noinline` -> noinline,
  // `inline` -> inlinehint.
  static std::string inlinePassthrough(FnDecl::InlineHint h) {
    switch (h) {
      case FnDecl::InlineHint::Always: return "passthrough = [\"alwaysinline\"]";
      case FnDecl::InlineHint::Never:  return "passthrough = [\"noinline\"]";
      case FnDecl::InlineHint::Hint:   return "passthrough = [\"inlinehint\"]";
      default: return "";
    }
  }
  static const char* kindLLVMType(const std::string& k) {
    return k == "f64" ? "f64" : k == "i1" ? "i1" : "i64";
  }

  // Recursive bare-`return` scan: a typed core returns a raw scalar and
  // cannot produce the A_NONE aval a bare `return` yields, so such fns
  // must keep the boxed ABI. Nested FnDecls have their own returns.
  bool stmtsHaveBareReturn(const std::vector<StmtPtr>& stmts) {
    for (const StmtPtr& s : stmts)
      if (s && stmtHasBareReturn(*s)) return true;
    return false;
  }
  bool stmtHasBareReturn(const Stmt& s) {
    switch (s.kind) {
      case StmtKind::Return:
        return !static_cast<const ReturnStmt&>(s).value;
      case StmtKind::FnDecl:
        return false;
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(s);
        for (const auto& br : is.branches)
          if (stmtsHaveBareReturn(br.body)) return true;
        return stmtsHaveBareReturn(is.elseBody);
      }
      case StmtKind::While:
        return stmtsHaveBareReturn(static_cast<const WhileStmt&>(s).body);
      case StmtKind::DoWhile:
        return stmtsHaveBareReturn(static_cast<const DoWhileStmt&>(s).body);
      case StmtKind::For:
        return stmtsHaveBareReturn(static_cast<const ForStmt&>(s).body);
      case StmtKind::Loop:
        return stmtsHaveBareReturn(static_cast<const LoopStmt&>(s).body);
      case StmtKind::Defer: {
        const DeferStmt& ds = static_cast<const DeferStmt&>(s);
        return ds.body && stmtHasBareReturn(*ds.body);
      }
      default:
        return false;
    }
  }

  bool typedCoreEligible(const FnDecl* fn) {
    if (!typed_ || !fn || fn->isEntry) return false;
    if (!fn->typeParams.empty() || !fn->comptimeParams.empty() ||
        !fn->whereClause.empty())
      return false;
    auto pit = sema_.fnParamTypes.find(fn);
    auto rit = sema_.fnReturnTypes.find(fn);
    if (pit == sema_.fnParamTypes.end() || rit == sema_.fnReturnTypes.end())
      return false;
    if (pit->second.size() != fn->params.size()) return false;
    if (scalarKindOfT(rit->second).empty()) return false;
    if (stmtsHaveBareReturn(fn->body)) return false;
    // Params must be explicitly annotated: unannotated params accept any
    // runtime type (Sema's inferred scalar kind is not a guarantee — e.g.
    // `fn id(x): return x` called with a string). This mirrors the boxed
    // prologue's pr.type requirement. canTypeBind additionally requires
    // every reassign in the body to keep the same scalar kind.
    // The mask scan runs on a saved/restored assignKindMask_ because this
    // check can fire mid-emission of an unrelated function (tryTypedCall).
    auto savedMask = std::move(assignKindMask_);
    assignKindMask_.clear();
    scanAssignKinds(fn->body);
    bool ok = true;
    for (size_t i = 0; i < fn->params.size() && ok; ++i) {
      const ParamDecl& pr = fn->params[i];
      std::string pk = scalarKindOfT(pit->second[i]);
      if (!pr.type || pr.defaultValue || pr.variadic || pk.empty() ||
          !canTypeBind(pr.name, pk))
        ok = false;
    }
    assignKindMask_ = std::move(savedMask);
    return ok;
  }
  int typedCoreStatus(const FnDecl* fn) {
    auto it = typedCoreCache_.find(fn);
    if (it != typedCoreCache_.end()) return it->second;
    int v = typedCoreEligible(fn) ? 1 : -1;
    typedCoreCache_[fn] = v;
    return v;
  }
  static std::string typedCoreSym(const std::string& cname) {
    return "__a_tc_" + cname;
  }

  // Resolve a syntactically direct call to its FnDecl (mirrors tryTypedCall).
  // Indirect calls (function values, lambdas, builtins) never qualify.
  const FnDecl* resolveCallFn(const CallExpr& c) const {
    if (c.typeArgs.size() || c.calleeIsBuiltin ||
        c.builtinId != BuiltinId::None)
      return nullptr;
    if (c.calleeFunction) return c.calleeFunction;
    if (!c.callee || c.callee->kind != ExprKind::Ident) return nullptr;
    const std::string& name = static_cast<const IdentExpr&>(*c.callee).name;
    if (name == "cast") return nullptr;
    // A local/param binding shadows any same-named function declaration.
    if (hasLocal(name)) return nullptr;
    auto fn = fnCnames_.find(name);
    if (fn == fnCnames_.end()) return nullptr;
    auto fit = fnByCname_.find(fn->second);
    return fit == fnByCname_.end() ? nullptr : fit->second;
  }

  // Conservative "no side effects that need a frame" scan. Only expressions
  // built from literals, locals, non-trapping scalar operators, and calls to
  // other frame-free user functions qualify; anything that can call out to
  // the runtime, allocate, or trap keeps its frame hooks. Calls to unknown /
  // indirect targets conservatively keep frames too.
  bool exprFrameFree(const Expr& e) {
    switch (e.kind) {
      case ExprKind::IntLit:
      case ExprKind::FloatLit:
      case ExprKind::BoolLit:
      case ExprKind::CharLit:
      case ExprKind::Ident:
        return true;
      case ExprKind::StringLit:
        return false;  // interpolation may call repr/format helpers
      case ExprKind::Unary: {
        const auto& u = static_cast<const UnaryExpr&>(e);
        return exprFrameFree(*u.operand);
      }
      case ExprKind::Binary: {
        const auto& b = static_cast<const BinaryExpr&>(e);
        // Div/Mod/Pow/FloorDiv route through *_slow and can panic; string
        // '+' can allocate. Only the plain arithmetic/bitwise/comparison
        // ops stay allocation- and trap-free in the typed path.
        switch (b.binop) {
          case BinOp::Div: case BinOp::FloorDiv: case BinOp::Mod:
          case BinOp::Pow: case BinOp::Coalesce:
            return false;
          default:
            break;
        }
        return exprFrameFree(*b.lhs) && exprFrameFree(*b.rhs);
      }
      case ExprKind::Ternary: {
        const auto& t = static_cast<const TernaryExpr&>(e);
        return exprFrameFree(*t.cond) && exprFrameFree(*t.thenValue) &&
               exprFrameFree(*t.elseValue);
      }
      case ExprKind::Call: {
        const auto& c = static_cast<const CallExpr&>(e);
        const FnDecl* callee = resolveCallFn(c);
        if (!callee || !fnFrameFree(callee)) return false;
        for (const CallArg& a : c.args)
          if (!a.value || !exprFrameFree(*a.value)) return false;
        return true;
      }
      default:
        // Index, Slice, Field, Range, ArrayLit, Tuple, MapLit, SetLit,
        // Lambda, Comprehension, Match, Try, SafeNav can call/allocate/trap.
        return false;
    }
  }
  bool stmtsFrameFree(const std::vector<StmtPtr>& stmts) {
    for (const StmtPtr& sp : stmts) {
      if (!sp) continue;
      const Stmt& s = *sp;
      switch (s.kind) {
        case StmtKind::Let: {
          const auto& l = static_cast<const LetStmt&>(s);
          if (l.init && !exprFrameFree(*l.init)) return false;
          break;
        }
        case StmtKind::Assign: {
          const auto& a = static_cast<const AssignStmt&>(s);
          if (a.value && !exprFrameFree(*a.value)) return false;
          break;
        }
        case StmtKind::Expr: {
          const auto& x = static_cast<const ExprStmt&>(s);
          if (x.expr && !exprFrameFree(*x.expr)) return false;
          break;
        }
        case StmtKind::Return: {
          const auto& r = static_cast<const ReturnStmt&>(s);
          if (r.value && !exprFrameFree(*r.value)) return false;
          break;
        }
        case StmtKind::If: {
          const auto& i = static_cast<const IfStmt&>(s);
          for (const auto& br : i.branches) {
            if (br.cond && !exprFrameFree(*br.cond)) return false;
            if (!stmtsFrameFree(br.body)) return false;
          }
          if (!stmtsFrameFree(i.elseBody)) return false;
          break;
        }
        case StmtKind::While: {
          const auto& w = static_cast<const WhileStmt&>(s);
          if (w.cond && !exprFrameFree(*w.cond)) return false;
          if (!stmtsFrameFree(w.body)) return false;
          break;
        }
        case StmtKind::DoWhile: {
          const auto& w = static_cast<const DoWhileStmt&>(s);
          if (w.cond && !exprFrameFree(*w.cond)) return false;
          if (!stmtsFrameFree(w.body)) return false;
          break;
        }
        case StmtKind::For: {
          // for-loops over a scalar range emit a_range_bound (no allocation,
          // no trap) plus the body. Any other iterable may call/allocate.
          const auto& f = static_cast<const ForStmt&>(s);
          if (f.iterable) {
            if (f.iterable->kind == ExprKind::Range) {
              const auto& rg = static_cast<const RangeExpr&>(*f.iterable);
              if ((rg.start && !exprFrameFree(*rg.start)) ||
                  (rg.end && !exprFrameFree(*rg.end)) ||
                  (rg.step && !exprFrameFree(*rg.step)))
                return false;
            } else if (!exprFrameFree(*f.iterable)) {
              return false;
            }
          }
          if (!stmtsFrameFree(f.body)) return false;
          break;
        }
        case StmtKind::Loop: {
          const auto& l = static_cast<const LoopStmt&>(s);
          if (!stmtsFrameFree(l.body)) return false;
          break;
        }
        case StmtKind::Break:
        case StmtKind::Continue:
          break;
        default:
          // Defer, nested fn/struct decls, imports, Destructure: keep frames.
          return false;
      }
    }
    return true;
  }
  // Memoized fixpoint over the direct-call graph. A revisited function means
  // a call cycle: recursive calls still need a_frame_push for stack-depth
  // checking, so cycles conservatively keep frames (returning true here let
  // self/mutually-recursive typed cores skip the push and hang forever on
  // unbounded recursion instead of reporting stack overflow).
  bool fnFrameFree(const FnDecl* fn) {
    if (!fn) return false;
    auto it = frameFreeMemo_.find(fn);
    if (it != frameFreeMemo_.end()) return it->second;
    if (frameFreeVisiting_.count(fn)) {
      frameCyclic_.insert(fn);
      return true;
    }
    frameFreeVisiting_.insert(fn);
    bool ok = stmtsFrameFree(fn->body);
    frameFreeVisiting_.erase(fn);
    frameFreeMemo_[fn] = ok;
    return ok;
  }

  // beginFunction variant for the typed core: params arrive as unboxed
  // scalar SSA args (bound directly into typed slots), returns are raw.
  void beginFunctionTyped(const std::string& sym, const FnDecl* fn,
                          const std::vector<std::string>& pkinds,
                          const std::string& retkind) {
    curModuleId_ = fn->moduleId;
    curFnDecl_ = fn;
    curFnName_ = (!fn->name.empty()) ? fn->name : sym;
    curFnFile_ = (fn->moduleId >= 0 && fn->moduleId < (int)graph_.modules.size())
                     ? graph_.at(fn->moduleId).path
                     : "";
    curFnLine_ = fn->span.line > 0 ? fn->span.line : 0;
    fn_.str("");
    fnAllocs_.str("");
    constCache_.clear();
    vCounter_ = 0;
    labelCounter_ = 0;
    scopes_.clear();
    breakLabels_.clear();
    contLabels_.clear();
    pendingDefers_.clear();
    terminated_ = false;
    assignScanPending_ = true;
    assignKindMask_.clear();
    inTypedCore_ = true;
    const bool bodyFree = typed_ && fnFrameFree(fn);
    curFnGuardOnly_ = bodyFree && frameCyclic_.count(fn) != 0;
    curFnFrameFree_ = bodyFree && !curFnGuardOnly_;
    typedCoreRetKind_ = retkind;
    pushScope();
    fn_ << "llvm.func @" << sym << "(";
    for (size_t i = 0; i < fn->params.size(); ++i) {
      if (i) fn_ << ", ";
      fn_ << "%p" << i << ": " << kindLLVMType(pkinds[i]);
    }
    fn_ << ") -> " << kindLLVMType(retkind);
    if (const std::string ia =
            inlinePassthrough(fn ? fn->inlineHint : FnDecl::InlineHint::Default);
        !ia.empty())
      fn_ << " attributes {" << ia << "}";
    fn_ << " {\n";
    if (fn) scanAssignKinds(fn->body);
    assignScanPending_ = false;
    for (size_t i = 0; i < fn->params.size(); ++i) {
      const ParamDecl& pr = fn->params[i];
      const std::string& pk = pkinds[i];
      MlBinding b;
      b.type = pk;
      b.slot = (pk == "f64") ? allocaF64() : allocaI64();
      storeTypedVal(b, TypedVal{"%p" + std::to_string(i), pk});
      scopes_.back()[pr.name] = b;
    }
    emitFramePush();
  }

  // Return inside a typed core: coerce the expr's TypedVal to the declared
  // scalar return kind (aval/other-kind values round-trip through the boxed
  // representation so the callee-side unbox sees the same value the boxed
  // ABI would have carried).
  void emitReturnTyped(const TypedVal& tv) {
    emitFramePop();
    const std::string& rk = typedCoreRetKind_;
    std::string val;
    if (tv.isConst && tv.kind == rk) {
      val = tvalSSA(tv);
    } else if (tv.kind == rk && !tv.name.empty()) {
      val = tvalSSA(tv);
    } else if (tv.kind == "aval" && !tv.name.empty()) {
      val = tvalSSA(unboxFromAval(tv.name, rk));
    } else {
      // unreachable in practice (eligibility rejects bare returns); emit a
      // zero rather than malformed IR if it ever slips through.
      TypedVal z{"", rk, true, 0, 0.0};
      val = tvalSSA(z);
    }
    fn_ << "  llvm.return " << val << " : " << kindLLVMType(rk) << "\n";
  }

  void endFunctionTyped() {
    if (!terminated_) {
      emitPendingDefers();
      emitAllDrops();
      TypedVal z{"", typedCoreRetKind_, true, 0, 0.0};
      emitReturnTyped(z);
    }
    fn_ << "}\n\n";
    flushFunction();
    inTypedCore_ = false;
    curFnFrameFree_ = false;
    curFnGuardOnly_ = false;
  }

  // Boxed-ABI thunk for a typed core: unboxes each argv param, calls the
  // core, boxes the scalar result. No frame of its own — the core owns the
  // call frame, so traceback depth matches the old single-function shape.
  void emitTypedThunk(const std::string& cname, const FnDecl* fn,
                      const std::vector<std::string>& pkinds,
                      const std::string& retkind,
                      const std::string& core) {
    fn_.str("");
    fnAllocs_.str("");
    constCache_.clear();
    vCounter_ = 0;
    labelCounter_ = 0;
    { const std::string ia = inlinePassthrough(fn ? fn->inlineHint : FnDecl::InlineHint::Default);
      fn_ << "llvm.func @" << cname << "(%argv: !llvm.ptr) -> i64" << (ia.empty() ? "" : (" attributes {" + ia + "}")) << " {\n"; }
    std::vector<std::string> argssa;
    for (size_t i = 0; i < fn->params.size(); ++i) {
      std::string av = load(gepIdx("%argv", c64((std::int64_t)i + 1)));
      TypedVal tv = unboxFromAval(av, pkinds[i]);
      argssa.push_back(tvalSSA(tv));
    }
    std::string csig;
    for (size_t i = 0; i < pkinds.size(); ++i) {
      if (i) csig += ", ";
      csig += kindLLVMType(pkinds[i]);
    }
    std::string r = nv();
    flushShadows();  // typed core is user code: reads globals directly
    fn_ << "  " << r << " = llvm.call @" << core << "(";
    for (size_t i = 0; i < argssa.size(); ++i) {
      if (i) fn_ << ", ";
      fn_ << argssa[i];
    }
    fn_ << ") : (" << csig << ") -> " << kindLLVMType(retkind) << "\n";
    std::string boxed = boxToAval(TypedVal{r, retkind});
    fn_ << "  llvm.return " << boxed << " : i64\n";
    fn_ << "}\n\n";
    body_ << fn_.str();
  }

  void emitTypedCoreAndThunk(const FnDecl* fn) {
    const std::string& cname = fnDeclCnames_[fn];
    auto pit = sema_.fnParamTypes.find(fn);
    std::vector<std::string> pkinds;
    for (size_t i = 0; i < fn->params.size(); ++i)
      pkinds.push_back(scalarKindOfT(pit->second[i]));
    const std::string retkind = scalarKindOfT(sema_.fnReturnTypes.at(fn));
    const std::string core = typedCoreSym(cname);
    beginFunctionTyped(core, fn, pkinds, retkind);
    bool sv = inFnBody_; inFnBody_ = true;
    bool suv = inUserFn_; inUserFn_ = true;
    emitStatements(fn->body);
    inUserFn_ = suv; inFnBody_ = sv;
    endFunctionTyped();
    if (failed_) return;
    emitTypedThunk(cname, fn, pkinds, retkind, core);
  }

  // splice hoisted allocas into the entry block (right after the func
  // header) — allocas emitted mid-loop would allocate fresh stack every
  // iteration since their address escapes into runtime calls.
  void flushFunction() {
    std::string body = fn_.str();
    std::string allocs = fnAllocs_.str();
    if (!allocs.empty()) {
      auto nl = body.find('\n');
      if (nl != std::string::npos)
        body.insert(nl + 1, allocs);
      else
        body += allocs;
    }
    body_ << body;
  }

  // C scalar spelling for an `extern fn` parameter/return type expression:
  // "i64", "f64", "i1", "void", or "" when the type is outside the flat scalar
  // ABI that step 1 lowers (sema rejects those first).
  static std::string cScalarOf(const TypeExprPtr& te) {
    const auto* nt = dynamic_cast<const NamedTypeExpr*>(te.get());
    if (!nt) return "";
    const std::string& n = nt->name;
    if (n == "int" || n == "i64" || n == "i32" || n == "i16" || n == "i8" ||
        n == "u8" || n == "u16" || n == "u32")
      return "i64";
    if (n == "float" || n == "f64" || n == "f32") return "f64";
    if (n == "bool") return "i1";
    if (n == "void") return "void";
    return "";
  }

  // `extern fn` declarations: one llvm.func declaration each, no body. Emitted
  // next to the runtime decls so per-module units carry them too.
  void emitExternDecls() {
    bool anyF64 = false;
    for (const auto& kv : fnDecls_) {
      const FnDecl* fn = kv.first;
      if (!fn->isExtern) continue;
      std::string types;
      bool ok = true;
      for (std::size_t i = 0; i < fn->params.size(); ++i) {
        std::string t = cScalarOf(fn->params[i].type);
        if (t.empty() || t == "void") { ok = false; break; }
        if (t == "f64") anyF64 = true;
        if (i) types += ", ";
        types += t;
      }
      std::string ret = fn->returnType ? cScalarOf(fn->returnType) : "void";
      if (ret.empty()) ok = false;
      if (ret == "f64") anyF64 = true;
      if (!ok) {
        fail("extern fn '" + fn->name + "' has a signature the C ABI lowering "
             "does not support");
        return;
      }
      pre_ << "  llvm.func @" << fnDeclCnames_[fn] << "(" << types << ")";
      if (ret != "void") pre_ << " -> " << ret;
      pre_ << "\n";
    }
    // aval -> f64 decode, declared by emitDecls only in typed mode.
    if (anyF64 && !typed_) pre_ << "  llvm.func @num_to_double(%a0: i64) -> f64\n";
  }

  // Flat C call: unbox each A value to the declared scalar, call the symbol,
  // box the result back into an aval. No pointers yet, so nothing can escape
  // the call and no GC/region interaction is possible.
  std::string callExtern(const FnDecl* fn, const std::vector<std::string>& args) {
    std::vector<std::string> cargs;
    std::string types;
    for (std::size_t i = 0; i < args.size(); ++i) {
      std::string t = cScalarOf(fn->params[i].type);
      std::string v = nv();
      if (t == "i64") {
        fn_ << "  " << v << " = llvm.call @a_unboxint_fast(" << args[i]
            << ") : (i64) -> i64\n";
      } else if (t == "f64") {
        fn_ << "  " << v << " = llvm.call @num_to_double(" << args[i]
            << ") : (i64) -> f64\n";
      } else if (t == "i1") {
        std::string raw = nv();
        fn_ << "  " << raw << " = llvm.call @a_truthy_raw_fast(" << args[i]
            << ") : (i64) -> i64\n";
        fn_ << "  " << v << " = llvm.trunc " << raw << " : i64 to i1\n";
      } else {
        fail("extern fn '" + fn->name + "': unsupported parameter type");
        return c64(kAvalTag | 0x2);
      }
      if (i) types += ", ";
      types += t;
      cargs.push_back(v);
    }
    std::string ret = fn->returnType ? cScalarOf(fn->returnType) : "void";
    std::string argList;
    for (std::size_t i = 0; i < cargs.size(); ++i) {
      if (i) argList += ", ";
      argList += cargs[i];
    }
    if (ret == "void") {
      // A call with no results cannot be named.
      fn_ << "  llvm.call @" << fnDeclCnames_[fn] << "(" << argList
          << ") : (" << types << ") -> ()\n";
      return c64(kAvalTag | 0x2);  // A_NONE
    }
    std::string call = nv();
    fn_ << "  " << call << " = llvm.call @" << fnDeclCnames_[fn] << "("
        << argList << ") : (" << types << ") -> " << ret << "\n";
    if (ret == "i64") return callI64("a_boxint_fast", {call});
    if (ret == "f64") {
      std::string boxed = nv();
      fn_ << "  " << boxed << " = llvm.bitcast " << call << " : f64 to i64\n";
      return boxed;
    }
    // bool: select A_TRUE/A_FALSE, the tagged boolean avals. The constants are
    // materialised into their own SSA names first: c64() appends a line.
    std::string boxed = nv();
    const std::string tv = c64(kAvalTag | 0x6);
    const std::string fv = c64(kAvalTag | 0x4);
    fn_ << "  " << boxed << " = llvm.select " << call << ", " << tv << ", "
        << fv << " : i1, i64\n";
    return boxed;
  }

  void emitFunctions() {
    if (getenv("A_DEBUG_MOD")) {
      for (auto& kv : moduleFns_)
        if (kv.first.second.find("prod") != std::string::npos)
          fprintf(stderr, "[modfns] mod=%d fn=%s\n", kv.first.first, kv.first.second.c_str());
    }
    for (auto& kv : fnDecls_) {
      if (emitOnlyModule_ >= 0 && kv.second != emitOnlyModule_) continue;
      const FnDecl* fn = kv.first;
      if (fn->isExtern) continue;  // declaration only (emitExternDecls)
      if (typedCoreStatus(fn) == 1) {
        emitTypedCoreAndThunk(fn);
        if (failed_) return;
        continue;
      }
      beginFunction(fnDeclCnames_[fn], fn);
      bool sv = inFnBody_; inFnBody_ = true;
      bool suv = inUserFn_; inUserFn_ = true;
      emitStatements(fn->body);
      inUserFn_ = suv; inFnBody_ = sv;
      endFunction();
      if (failed_) return;
    }
    for (auto& mf : methodFns_) {
      // Ownership: struct methods carry moduleId from Sema; impl methods keep
      // -1 and are attributed via implMethodModule_ (the module holding the
      // `impl` block). Unattributed methods fall back to the requested module
      // so they are never silently dropped in split mode.
      int owner = mf.first->moduleId;
      if (owner < 0) {
        auto im = implMethodModule_.find(mf.first);
        owner = im != implMethodModule_.end() ? im->second : emitOnlyModule_;
      }
      if (emitOnlyModule_ >= 0 && owner != emitOnlyModule_) continue;
      beginFunction(mf.second, mf.first);
      bool sv = inFnBody_; inFnBody_ = true;
      bool suv = inUserFn_; inUserFn_ = true;
      emitStatements(mf.first->body);
      inUserFn_ = suv; inFnBody_ = sv;
      endFunction();
      if (failed_) return;
    }
  }

  /* Classes with a base class inherit its fields (base first, C-style
     layout) and its methods (own declarations win). Sema already merges
     both for type checking, so the runtime object must match: without this
     `class Dog(Animal)` constructs with no Animal fields and dispatch on an
     inherited method fails with "'Dog' object has no method ...".
     Runs after every struct is collected (a base may be declared later in
     the file) and is idempotent. */
  void resolveInheritance() {
    for (std::size_t i = 0; i < structs_.size(); ++i) {
      std::vector<std::string> fields;
      std::vector<std::pair<std::string, std::string>> methods;
      if (!structs_[i].baseName.empty()) {
        std::vector<std::string> chain;
        std::string cur = structs_[i].baseName;
        for (int depth = 0; depth < 32 && !cur.empty(); ++depth) {
          auto it = structByName_.find(cur);
          if (it == structByName_.end() || it->second >= structs_.size() ||
              it->second == i)
            break;
          chain.push_back(cur);
          cur = structs_[it->second].baseName;
        }
        // nearest base last so the most-derived ancestor wins over its own
        for (std::size_t k = chain.size(); k > 0; --k) {
          auto it = structByName_.find(chain[k - 1]);
          if (it == structByName_.end()) continue;
          const MlStruct& b = structs_[it->second];
          for (const auto& f : b.fieldNames) {
            bool dup = false;
            for (const auto& g : fields) if (g == f) { dup = true; break; }
            if (!dup) fields.push_back(f);
          }
          for (const auto& m : b.methods) {
            bool dup = false;
            for (const auto& g : methods) if (g.first == m.first) { dup = true; break; }
            if (!dup) methods.push_back(m);
          }
        }
      }
      // own fields/methods first: the class method table keeps the first
      // entry for a name, so declaring them ahead of the inherited ones is
      // what makes an override win.
      std::vector<std::string> mergedFields;
      std::vector<std::pair<std::string, std::string>> mergedMethods;
      for (const auto& f : structs_[i].fieldNames) mergedFields.push_back(f);
      for (const auto& m : structs_[i].methods) mergedMethods.push_back(m);
      for (const auto& f : fields) {
        bool dup = false;
        for (const auto& g : mergedFields) if (g == f) { dup = true; break; }
        if (!dup) mergedFields.push_back(f);
      }
      for (const auto& m : methods) {
        bool dup = false;
        for (const auto& g : mergedMethods) if (g.first == m.first) { dup = true; break; }
        if (!dup) mergedMethods.push_back(m);
      }
      structs_[i].fieldNames.swap(mergedFields);
      structs_[i].methods.swap(mergedMethods);
    }
  }

  void resolveImpls() {
    for (const ImplDecl* im : pendingImpls_) {
      int implMod = implModule_.count(im) ? implModule_[im] : -1;
      if (!im->traitName.empty() && im->traitName != im->targetName) continue;
      for (auto& ms : structs_) {
        bool match = ms.displayName == im->targetName ||
            (im->targetName.size() >= ms.displayName.size() &&
             im->targetName.compare(im->targetName.size() - ms.displayName.size(),
                                    ms.displayName.size(), ms.displayName) == 0);
        if (!match) continue;
        for (const auto& m : im->methods) {
          std::string mc = "__a_m" + std::to_string(methodFns_.size());
          ms.methods.push_back({m->name, mc});
          methodFns_.push_back({m.get(), mc});
          methodDecls_[mc] = m.get();
          if (implMod >= 0) implMethodModule_[m.get()] = implMod;
        }
        break;
      }
    }
  }

  // struct ctor: name/methods/fns dict -> a_struct_new -> fields from argv.
  // Mirrors LlvmEmitter::emitStructCtorBody (methods dict empty in v1).
  void emitStructCtors() {
    for (const MlStruct& ms : structs_) {
      if (emitOnlyModule_ >= 0 && ms.moduleId != emitOnlyModule_) continue;
      FnDecl dummy;
      beginFunction(ms.ctorCname, &dummy);
      std::string nameV = stringLiteralAval(ms.displayName);
      std::string methL = callI64T("a_list_new", {{"i64", c64(0)}, {"!llvm.ptr", nullPtr()}});
      std::string fnsD = callI64("a_dict_new", {});
      for (const auto& m : ms.methods) {
        // method name str -> fnon(fnptr, env=None, name)
        std::string mn = stringLiteralAval(m.first);
        callI64("a_list_append", {methL, mn});
        std::string fnptr = nv();
        { std::string r = nv();
          fn_ << "  " << r << " = llvm.mlir.addressof @" << m.second << " : !llvm.ptr\n";
          fnptr = nv();
          fn_ << "  " << fnptr << " = llvm.ptrtoint " << r << " : !llvm.ptr to i64\n"; }
        std::string envN = c64(kAvalTag | 0x2);
        std::string nmC = cstrPtr(m.first);
        std::string fv = callI64T("a_fnon_new",
            {{"i64", fnptr}, {"i64", envN}, {"!llvm.ptr", nmC}});
        callI64("a_dict_set", {fnsD, mn, fv});
      }
      std::string obj = callI64("a_struct_new", {nameV, methL, fnsD});
      for (size_t i = 0; i < ms.fieldNames.size(); ++i) {
        std::string fv = load(gepIdx("%argv", c64((std::int64_t)i + 1)));
        std::string ks = stringLiteralAval(ms.fieldNames[i]);
        callI64("a_dict_set", {obj, ks, fv});
      }
      fn_ << "  a.runtime.call \"a_promote\"(" << obj
           << ") {signature = \"(i64) -> ()\"} : (i64) -> ()\n";
      emitReturn(obj);
      fn_ << "}\n\n";
      flushFunction();
      if (failed_) return;
    }
  }

  void emitMainBody() {
    // __a_main_body: global inits + top-level stmts + entry body, in module
    // order. Uses a dummy FnDecl (main_body takes only the argv pointer).
    FnDecl dummy;
    beginFunction("__a_main_body", &dummy);
    // __a_main_body spans every module's top-level stmts plus the entry
    // body; the dummy FnDecl's empty body means beginFunction's assign-kind
    // scan saw nothing, and a nested emitStatements would otherwise consume
    // the pending scan on a partial body. Scan everything up front.
    assignScanPending_ = false;
    for (const auto& ts : topStmts_) scanStmtAssigns(*ts.stmt);
    if (entry_) scanAssignKinds(entry_->body);
    // global init stores + top-level stmts interleaved per module order:
    // emit inits first (globals must exist before use), then top stmts.
    for (const auto& gi : globalInits_) {
      int savedMod = curModuleId_;
      curModuleId_ = gi.moduleId;
      if (gi.stmt->init) {
        std::string v = evalExpr(*gi.stmt->init);
        // A top-level `let xs: [f32] = [...]` is a module global: it takes
        // the same binary32 storage a function-local one gets.
        if (isFreshArrayCtor(gi.stmt->init.get()))
          v = f32ConvertFresh(gi.stmt->init.get(), v,
                              isF32ArrayAnnotation(gi.stmt->type.get()));
        std::string g = globalSymFor(gi.stmt->name);
        if (g.empty()) g = globals_[gi.stmt->name];
        std::string r = nv();
        fn_ << "  " << r << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
        store(r, v);
      }
      curModuleId_ = savedMod;
      if (failed_) return;
    }
    // Each module's top-level statements get their own scope so typed
    // global shadows (and destructure locals) cannot leak across modules:
    // module N's `x` must resolve to N's global, never M's shadow slot.
    int topScopeMod = -1;
    bool topScopeOpen = false;
    for (const auto& ts : topStmts_) {
      if (ts.moduleId != topScopeMod) {
        if (topScopeOpen) popModuleScope();
        pushScope();
        topScopeOpen = true;
        topScopeMod = ts.moduleId;
      }
      int savedMod = curModuleId_;
      curModuleId_ = ts.moduleId;
      emitStmt(*ts.stmt);
      curModuleId_ = savedMod;
      if (failed_) { if (topScopeOpen) popModuleScope(); return; }
    }
    if (topScopeOpen) popModuleScope();
    // test mode runs module inits only; entry body is skipped (mirrors
    // LlvmEmitter, where emitMainBody is not emitted under a_test_main).
    if (entry_ && !testMode_) {
      bool svf = inFnBody_; inFnBody_ = true;
      bool sve = inEntryBody_; inEntryBody_ = true;
      int svm = curModuleId_; curModuleId_ = entry_->moduleId;
      const FnDecl* scdf = curFnDecl_; curFnDecl_ = entry_;
      emitStatements(entry_->body);
      curFnDecl_ = scdf;
      curModuleId_ = svm; inFnBody_ = svf; inEntryBody_ = sve;
    }
    endFunction();
  }

  void emitMain() {
    if (testMode_) { emitTestMain(); return; }
    // Three-parameter C main: argv needs the vector, not just argv[0], so the
    // runtime can answer `std:os.args()`; envp stays unused.
    body_ << "llvm.func @main(%argc: i32, %argv: !llvm.ptr, %envp: !llvm.ptr) -> i32 {\n";
    // a_runtime_init()
    body_ << "  a.runtime.call \"a_runtime_init\"() {signature = \"() -> ()\"}"
          << " : () -> ()\n";
    // a_runtime_set_args(argc, argv): the process argument list, for os args().
    body_ << "  a.runtime.call \"a_runtime_set_args\"(%argc, %argv)"
          << " {signature = \"(i32, !llvm.ptr) -> ()\"} : (i32, !llvm.ptr) -> ()\n";
    if (!rootSyms_.empty()) {
      // register GC root callback marking all module globals
      body_ << "  %gr0 = llvm.mlir.addressof @__a_gc_root_mark : !llvm.ptr\n";
      body_ << "  a.runtime.call \"a_gc_add_root_cb\"(%gr0)"
            << " {signature = \"(!llvm.ptr) -> ()\"} : (!llvm.ptr) -> ()\n";
    }
    // %fnp = ptrtoint addressof __a_main_body
    body_ << "  %fnp0 = llvm.mlir.addressof @__a_main_body : !llvm.ptr\n";
    body_ << "  %fnp1 = llvm.ptrtoint %fnp0 : !llvm.ptr to i64\n";
    body_ << "  %cnone = llvm.mlir.constant(-281474976710654 : i64) : i64\n";
    body_ << "  %czero = llvm.mlir.constant(0 : i64) : i64\n";
    body_ << "  %nullp = llvm.mlir.zero : !llvm.ptr\n";
    body_ << "  %r = a.runtime.call \"a_fib_main\"(%fnp1, %cnone, %czero, %nullp)"
             " {signature = \"(i64, i64, i64, !llvm.ptr) -> i64\"}"
             " : (i64, i64, i64, !llvm.ptr) -> i64\n";
    body_ << "  %c0 = llvm.mlir.constant(0 : i32) : i32\n";
    body_ << "  llvm.return %c0 : i32\n";
    body_ << "}\n\n";
  }

  // Append only the a_*_fast fastpath defs this module references. Calls
  // reach them as a.runtime.call "sym" / llvm.call @sym, so a substring
  // scan of the emitted text finds every needed def; fragments are
  // independent (each only calls *_slow/floor/fmod/a_pow, all declared).
  void emitUsedFastPaths() {
    const std::string body = body_.str();
    const auto& frags = fastPathFrags();
    // One pass: every frag name ends in "_fast", so any occurrence of a frag
    // name ends at a "_fast" hit — check which frag name (if any) ends
    // there. Equivalent to body.find(f.name) per frag.
    std::vector<char> used(frags.size(), 0);
    for (std::size_t p = body.find("_fast"); p != std::string::npos;
         p = body.find("_fast", p + 1)) {
      const std::size_t end = p + 5;  // one past "_fast"
      for (std::size_t i = 0; i < frags.size(); ++i) {
        const std::string& name = frags[i].name;
        if (!used[i] && name.size() <= end &&
            body.compare(end - name.size(), name.size(), name) == 0)
          used[i] = 1;
      }
    }
    // Fallback for frag names not ending in "_fast" (none today; keeps the
    // scan correct if the generated set ever changes).
    for (std::size_t i = 0; i < frags.size(); ++i)
      if (!used[i] &&
          (frags[i].name.size() < 5 ||
           frags[i].name.compare(frags[i].name.size() - 5, 5, "_fast") != 0) &&
          body.find(frags[i].name) != std::string::npos)
        used[i] = 1;
    for (std::size_t i = 0; i < frags.size(); ++i)
      if (used[i]) body_ << frags[i].text;
  }

  // Test-mode main: run module inits (via __a_main_body on a fiber, same as
  // normal mode), then hand the entry module's `test_*` fns to the runtime
  // harness a_test_main, which forks a child per test. Mirrors
  // LlvmEmitter::emitTestMain.
  void emitTestMain() {
    body_ << "llvm.func @main(%argc: i32, %argv: !llvm.ptr, %envp: !llvm.ptr) -> i32 {\n";
    body_ << "  a.runtime.call \"a_runtime_init\"() {signature = \"() -> ()\"}"
          << " : () -> ()\n";
    body_ << "  %fnp0 = llvm.mlir.addressof @__a_main_body : !llvm.ptr\n";
    body_ << "  %fnp1 = llvm.ptrtoint %fnp0 : !llvm.ptr to i64\n";
    body_ << "  %cnone = llvm.mlir.constant(-281474976710654 : i64) : i64\n";
    body_ << "  %czero = llvm.mlir.constant(0 : i64) : i64\n";
    body_ << "  %nullp = llvm.mlir.zero : !llvm.ptr\n";
    body_ << "  %rinit = a.runtime.call \"a_fib_main\"(%fnp1, %cnone, %czero, %nullp)"
             " {signature = \"(i64, i64, i64, !llvm.ptr) -> i64\"}"
             " : (i64, i64, i64, !llvm.ptr) -> i64\n";
    std::vector<std::pair<std::string, std::string>> tests;  // (name, cname)
    for (auto& kv : fnDecls_) {
      const FnDecl* fn = kv.first;
      if (fn->moduleId != graph_.entry) continue;
      if (fn->name.rfind("test_", 0) != 0) continue;
      if (!testFilter_.empty() &&
          fn->name.find(testFilter_) == std::string::npos)
        continue;
      auto cit = fnDeclCnames_.find(fn);
      if (cit != fnDeclCnames_.end())
        tests.push_back({fn->name, cit->second});
    }
    std::sort(tests.begin(), tests.end());
    if (tests.empty()) {
      body_ << "  %c0 = llvm.mlir.constant(0 : i32) : i32\n";
      body_ << "  llvm.return %c0 : i32\n}\n\n";
      return;
    }
    int n = (int)tests.size();
    // names/fns as stack arrays of !llvm.ptr (char* / fn-ptr elements).
    body_ << "  %tone = llvm.mlir.constant(1 : i64) : i64\n";
    body_ << "  %names = llvm.alloca %tone x !llvm.array<" << n
          << " x !llvm.ptr> : (i64) -> !llvm.ptr\n";
    body_ << "  %fns = llvm.alloca %tone x !llvm.array<" << n
          << " x !llvm.ptr> : (i64) -> !llvm.ptr\n";
    for (int i = 0; i < n; ++i) {
      std::string idx = "%ti" + std::to_string(i);
      body_ << "  " << idx << " = llvm.mlir.constant(" << i << " : i64) : i64\n";
      std::string g = cstrGlobalSym(tests[i].first);
      body_ << "  %tn" << i << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
      body_ << "  %tnp" << i << " = llvm.getelementptr %names[" << idx
            << "] : (!llvm.ptr, i64) -> !llvm.ptr, i64\n";
      body_ << "  llvm.store %tn" << i << ", %tnp" << i
            << " : !llvm.ptr, !llvm.ptr\n";
      body_ << "  %tf" << i << " = llvm.mlir.addressof @" << tests[i].second
            << " : !llvm.ptr\n";
      body_ << "  %tfp" << i << " = llvm.getelementptr %fns[" << idx
            << "] : (!llvm.ptr, i64) -> !llvm.ptr, i64\n";
      body_ << "  llvm.store %tf" << i << ", %tfp" << i
            << " : !llvm.ptr, !llvm.ptr\n";
    }
    body_ << "  %tn = llvm.mlir.constant(" << n << " : i64) : i64\n";
    body_ << "  %rc = a.runtime.call \"a_test_main\"(%tn, %names, %fns)"
             " {signature = \"(i64, !llvm.ptr, !llvm.ptr) -> i32\"}"
             " : (i64, !llvm.ptr, !llvm.ptr) -> i32\n";
    body_ << "  llvm.return %rc : i32\n}\n\n";
  }

  // ---- statements ------------------------------------------------------------------
  void emitStatements(const std::vector<StmtPtr>& stmts) {
    // First call after beginFunction sees the whole body: record every
    // AssignStmt value kind per name so bindLocalT can prove a typed slot
    // is never overwritten by an incompatible (rebound) value.
    if (assignScanPending_) {
      assignScanPending_ = false;
      scanAssignKinds(stmts);
    }
    for (const StmtPtr& s : stmts) {
      if (terminated_) return;
      emitStmt(*s);
      if (failed_) return;
    }
  }

  void emitStmt(const Stmt& s) {
    switch (s.kind) {
      case StmtKind::Let: {
        const LetStmt& ls = static_cast<const LetStmt&>(s);
        if (redeclLets_.count(&s)) {
          TypedVal tv = ls.init ? evalExprT(*ls.init)
                                : TypedVal{c64(kAvalTag | 0x2), "aval"};
          if (ls.init && isF32ArrayAnnotation(ls.type.get()) &&
              isFreshArrayCtor(ls.init.get()))
            tv = TypedVal{f32ConvertFresh(ls.init.get(), boxToAval(tv), true),
                          "aval"};
          storeBindingT(ls.name, tv);
          break;
        }
        if (ls.init) {
          TypedVal tv = evalExprT(*ls.init);
          // `let xs: [f32] = [...]` stores binary32 elements from birth,
          // so the annotation is true of the value and not just of the name.
          if (isF32ArrayAnnotation(ls.type.get()) && isFreshArrayCtor(ls.init.get()))
            tv = TypedVal{f32ConvertFresh(ls.init.get(), boxToAval(tv), true),
                          "aval"};
          bindLocalT(ls.name, tv);
        } else {
          bindLocal(ls.name, c64(kAvalTag | 0x2));
        }
        break;
      }
      case StmtKind::Assign: {
        const AssignStmt& as = static_cast<const AssignStmt&>(s);
        emitAssign(as);
        break;
      }
      case StmtKind::Expr: {
        const ExprStmt& es = static_cast<const ExprStmt&>(s);
        (void)evalExpr(*es.expr);
        break;
      }
      case StmtKind::Return: {
        const ReturnStmt& rs = static_cast<const ReturnStmt&>(s);
        if (inTypedCore_) {
          TypedVal tv = rs.value ? evalExprT(*rs.value) : TypedVal{"", "aval"};
          emitPendingDefers();
          emitAllDrops();
          emitReturnTyped(tv);
        } else {
          std::string v = rs.value ? evalExpr(*rs.value) : c64(kAvalTag | 0x2);
          emitPendingDefers();
          emitAllDrops();
          emitReturn(v);
        }
        terminated_ = true;
        break;
      }
      case StmtKind::If: emitIf(static_cast<const IfStmt&>(s)); break;
      case StmtKind::While: emitWhile(static_cast<const WhileStmt&>(s)); break;
      case StmtKind::DoWhile: emitDoWhile(static_cast<const DoWhileStmt&>(s)); break;
      case StmtKind::For: emitFor(static_cast<const ForStmt&>(s)); break;
      case StmtKind::Loop: emitLoop(static_cast<const LoopStmt&>(s)); break;
      case StmtKind::Break: {
        if (breakLabels_.empty()) { fail("break outside loop"); return; }
        fn_ << "  llvm.br ^" << breakLabels_.back() << "\n";
        terminated_ = true;
        break;
      }
      case StmtKind::Destructure: {
        const DestructureStmt& d = static_cast<const DestructureStmt&>(s);
        std::string v = evalExpr(*d.value);
        for (size_t i = 0; i < d.names.size(); ++i) {
          if (d.names[i] == "_") continue;
          std::string elem = emitIndexGet(v, avalInt((std::int64_t)i));
          // Rebinding an existing name must ASSIGN it: bindLocal() would
          // create a fresh slot in the innermost scope, so `(a, b) = f(x)`
          // inside a loop body silently left the outer a/b untouched.
          if (lookup(d.names[i])) storeBinding(d.names[i], elem);
          else bindLocal(d.names[i], elem);
        }
        break;
      }
      case StmtKind::Defer: {
        const DeferStmt& ds = static_cast<const DeferStmt&>(s);
        pendingDefers_.push_back(ds.body.get());
        break;
      }
      case StmtKind::Continue: {
        if (contLabels_.empty()) { fail("continue outside loop"); return; }
        fn_ << "  llvm.br ^" << contLabels_.back() << "\n";
        terminated_ = true;
        break;
      }
      case StmtKind::Import:
      case StmtKind::FromImport:
        break;  // bindings resolve at use sites; unsupported uses error there
      case StmtKind::FnDecl:
        fail("nested function declarations are not supported by the mlir backend yet");
        break;
      default:
        fail("statement kind not supported by the mlir backend yet");
        break;
    }
  }

  // struct `drop` method cname for an expr's inferred struct type, "" none.
  std::string dropFnForExpr(const Expr* e) {
    if (!e || !e->inferredType) return "";
    TypePtr t = resolveType(e->inferredType);
    if (!t || t->kind != TypeKind::Struct) return "";
    std::string sn = shortName(t->structName);
    auto it = structByName_.find(sn);
    if (it == structByName_.end()) it = structByName_.find(t->structName);
    if (it == structByName_.end()) return "";
    for (const auto& m : structs_[it->second].methods)
      if (m.first == "drop") return m.second;
    return "";
  }
  // record a drop for a freshly-bound droppable value
  void recordDrop(const std::string& slot, const std::string& fn) {
    if (fn.empty() || dropStack_.empty()) return;
    dropStack_.back().push_back({slot, fn});
  }

  void emitAssign(const AssignStmt& as) {
    const Expr& t = *as.target;
    if (as.binop != BinOp::Invalid) {
      // compound assign: target = target <op> value
      // typed fast path: unboxed scalar binding op unboxed scalar value
      if (t.kind == ExprKind::Ident && typed_) {
        const std::string& an = static_cast<const IdentExpr&>(t).name;
        if (MlBinding* tb = lookup(an); tb && tb->type != "aval") {
          bool isG = false;
          TypedVal curT = bindingValueT(an, isG);
          TypedVal rhsT = evalExprT(*as.value);
          if (curT.kind != "aval" && curT.kind == rhsT.kind) {
            TypedVal res = typedBinOp(as.binop, curT, rhsT, curT.kind);
            if (!res.kind.empty()) {
              MlBinding* old = lookup(an);
              if (old && !old->dropFn.empty()) emitDropAt(old->slot, old->dropFn);
              storeBindingT(an, res);
              std::string df = dropFnForExpr(as.value.get());
              if (df.empty() && old) old->dropFn = "";
              if (!df.empty() && old) { old->dropFn = df; recordDrop(old->slot, df); }
              return;
            }
          }
        }
      }
      std::string cur;
      if (t.kind == ExprKind::Ident) {
        bool isG = false;
        cur = bindingValue(static_cast<const IdentExpr&>(t).name, isG);
        if (cur.empty()) {
          // unbound compound-assign target: read as zero-init global then write back
          cur = c64(kAvalTag | 0x2);
        }
      } else {
        cur = evalExpr(t);
      }
      std::string rhs = evalExpr(*as.value);
      std::string v = emitBinOp(as.binop, cur, rhs, as.opSpan);
      if (t.kind == ExprKind::Ident) {
        const std::string& an = static_cast<const IdentExpr&>(t).name;
        if (!lookup(an) && globalSymFor(an).empty()) {
          failAt("cannot assign to unbound name '" + an + "'", &as);
          return;
        }
        MlBinding* old = lookup(an);
        if (old && !old->dropFn.empty()) emitDropAt(old->slot, old->dropFn);
        storeBinding(an, v);
        // new value may itself be droppable
        std::string df = dropFnForExpr(as.value.get());
        if (df.empty() && old) old->dropFn = "";
        if (!df.empty() && old) { old->dropFn = df; recordDrop(old->slot, df); }
      } else if (t.kind == ExprKind::Index) {
        const IndexExpr& ix = static_cast<const IndexExpr&>(t);
        std::string obj = evalExpr(*ix.object);
        emitIndexStore(obj, *ix.index, TypedVal{v, "aval"}, false, ix.object.get());
      } else if (t.kind == ExprKind::Field) {
        const FieldExpr& fx = static_cast<const FieldExpr&>(t);
        std::string obj = evalExpr(*fx.object);
        callI64T("a_setattr", {{"i64", obj}, {"!llvm.ptr", cstrPtr(fx.field)}, {"i64", v}});
      } else {
        fail("compound assignment target not supported");
      }
      return;
    }
    // plain "="
    TypedVal tv = evalExprT(*as.value);
    // `xs = [...]` where xs is `[f32]`: the fresh literal takes binary32
    // element storage (a shared array is never converted in place).
    if (isFreshArrayCtor(as.value.get()) && arrayElemIsF32(t.inferredType))
      tv = TypedVal{f32ConvertFresh(as.value.get(), boxToAval(tv), true), "aval"};
    if (t.kind == ExprKind::Ident) {
      const std::string& an = static_cast<const IdentExpr&>(t).name;
      // bare `x = ...` inside a user fn or the entry body binds a local
      // (entry-body names are invisible to other functions — verified by
      // Sema — so a stack slot is semantics-preserving and lets typed
      // scalars stay unboxed; conservative-stack-scan GC covers the slots)
      bool firstBind = (inUserFn_ || inEntryBody_) && !lookup(an) &&
                       globalSymFor(an).empty();
      if (firstBind) bindLocalT(an, tv);
      // top-level scalar global with no function writers: cache it in a
      // typed slot (write-through keeps the global authoritative).
      bool shadowBind = false;
      if (!firstBind && !lookup(an) && !inUserFn_ && !inEntryBody_)
        shadowBind = tryShadowBind(an, tv);
      MlBinding* old = lookup(an);
      bool hadDrop = old && !old->dropFn.empty();
      if (hadDrop) emitDropAt(old->slot, old->dropFn);
      // firstBind/shadowBind already stored the value; storing again would
      // re-emit the box sequence for typed values. When typed_ is off keep
      // the original double-store so output stays byte-identical.
      if ((!firstBind && !shadowBind) || !typed_) storeBindingT(an, tv);
      std::string df = dropFnForExpr(as.value.get());
      if (MlBinding* nb = lookup(an)) {
        nb->dropFn = df;
        if (df.empty()) { if (hadDrop) removeDrop(nb->slot); }
        else if (!hadDrop) recordDrop(nb->slot, df);
        // hadDrop && df: existing record already tracks the slot — no re-add
      } else {
        // global binding: record "g:<sym>" drop
        std::string gsym = globalSymFor(an);
        if (!gsym.empty() && !df.empty())
          recordDrop("g:" + gsym, df);
      }
    } else if (t.kind == ExprKind::Index) {
      const IndexExpr& ix = static_cast<const IndexExpr&>(t);
      emitIndexStore(evalExpr(*ix.object), *ix.index, tv,
                     dictTyped(ix.object.get()), ix.object.get());
    } else if (t.kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(t);
      // module-global store: mod.name = v (mod is an A-module alias)
      if (fx.object->kind == ExprKind::Ident) {
        const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
        // A local/param named like the module alias shadows it: stdlib code
        // does this deliberately (`fn join(path, ...)` calling `path.endswith`).
        const bool shadowed = lookup(oid.name) != nullptr;
        auto ma = aModuleAliases_.find(oid.name);
        if (!shadowed && ma != aModuleAliases_.end()) {
          std::string gsym = moduleGlobalSym(ma->second, fx.field);
          if (!gsym.empty()) {
            std::string av = boxToAval(tv);
            std::string r = nv();
            fn_ << "  " << r << " = llvm.mlir.addressof @" << gsym << " : !llvm.ptr\n";
            store(r, av);
            resyncShadowGlobal(gsym, av);
            return;
          }
        }
      }
      std::string obj = evalExpr(*fx.object);
      std::string namev = cstrPtr(fx.field);
      callI64T("a_setattr", {{"i64", obj}, {"!llvm.ptr", namev}, {"i64", boxToAval(tv)}});
    } else {
      fail("assignment target not supported");
    }
  }

  // ---- control flow -----------------------------------------------------------------
  void emitIf(const IfStmt& is) {
    // linear chain: each branch gets body^N / next^N blocks; else runs in
    // the final next block; everything merges at ^end.
    std::string lend = nl();
    for (size_t i = 0; i < is.branches.size(); ++i) {
      const auto& br = is.branches[i];
      bool last = (i + 1 == is.branches.size());
      std::string lbody = nl(), lnext = nl();
      TypedVal ctv = evalExprT(*br.cond);
      std::string b = truthyT(ctv);
      fn_ << "  llvm.cond_br " << b << ", ^" << lbody << ", ^" << lnext << "\n";
      fn_ << "^" << lbody << ":\n";
      terminated_ = false;
      pushScope();
      emitStatements(br.body);
      popScope();
      if (!terminated_) fn_ << "  llvm.br ^" << lend << "\n";
      fn_ << "^" << lnext << ":\n";
      terminated_ = false;
      if (last) {
        pushScope();
        emitStatements(is.elseBody);
        popScope();
        if (!terminated_) fn_ << "  llvm.br ^" << lend << "\n";
      }
    }
    if (is.branches.empty()) {
      pushScope();
      emitStatements(is.elseBody);
      popScope();
      if (!terminated_) fn_ << "  llvm.br ^" << lend << "\n";
    }
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
  }

  void emitWhile(const WhileStmt& ws) {
    std::string lcond = nl(), lbody = nl(), lafter = nl();
    breakLabels_.push_back(lafter);
    contLabels_.push_back(lcond);
    // Hoisted map reads: licence-checked candidates get their receiver guard
    // and three header loads pulled into a pre-header that dominates the body.
    // Anything the scan cannot prove clean keeps the per-get call.
    pushLoopDictHoists(ws.body);
    fn_ << "  llvm.br ^" << lcond << "\n";
    fn_ << "^" << lcond << ":\n";
    terminated_ = false;
    TypedVal wtv = evalExprT(*ws.cond);
    std::string b = truthyT(wtv);
    fn_ << "  llvm.cond_br " << b << ", ^" << lbody << ", ^" << lafter << "\n";
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    pushScope();
    ++loopNestDepth_;
    emitStatements(ws.body);
    --loopNestDepth_;
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lcond << "\n";
    fn_ << "^" << lafter << ":\n";
    terminated_ = false;
    popLoopDictHoists();
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  void emitDoWhile(const DoWhileStmt& dw) {
    std::string lbody = nl(), lcond = nl(), lafter = nl();
    breakLabels_.push_back(lafter);
    contLabels_.push_back(lcond);
    fn_ << "  llvm.br ^" << lbody << "\n";
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    pushScope();
    ++loopNestDepth_;
    emitStatements(dw.body);
    --loopNestDepth_;
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lcond << "\n";
    fn_ << "^" << lcond << ":\n";
    terminated_ = false;
    TypedVal dtv = evalExprT(*dw.cond);
    std::string b = truthyT(dtv);
    fn_ << "  llvm.cond_br " << b << ", ^" << lbody << ", ^" << lafter << "\n";
    fn_ << "^" << lafter << ":\n";
    terminated_ = false;
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  // `for i in a..b[..s]:` counted loop (port of LlvmEmitter's
  // emitCountedLoop): bounds evaluated once via a_range_bound (same
  // expect_int64 checks/panics as a_range_new), step 0 panics up front,
  // cur advances with overflow saturation to hi. The loop variable binds
  // as a typed i64 local when the assign-kind scan proves it is never
  // rebound to a non-i64 scalar, so body arithmetic stays unboxed.
  // `unitStep`: step is the constant 1 or -1. Then `cur` is bounded by
  // hi/lo respectively, so `cur + step` can never overflow — the
  // saturation selects in the generic advance are dead code and the
  // increment collapses to a plain add.
  void emitCountedLoop(const ForStmt& s, const std::string& lo,
                       const std::string& hi, const std::string& st,
                       bool unitStep = false) {
    // step == 0 -> panic before the first iteration (a_range_new parity)
    std::string zc = nl(), zo = nl();
    {
      std::string z = nv();
      std::string zero = c64(0);  // emits its own line; hoist before use
      fn_ << "  " << z << " = llvm.icmp \"eq\" " << st << ", " << zero
          << " : i64\n";
      fn_ << "  llvm.cond_br " << z << ", ^" << zc << ", ^" << zo << "\n";
    }
    fn_ << "^" << zc << ":\n";
    callI64T("a_panic_msg",
             {{"!llvm.ptr",
               cstrPtr("range() step must be positive, found 0.")}});
    fn_ << "  llvm.unreachable\n";
    fn_ << "^" << zo << ":\n";

    pushLoopDictHoists(s.body);
    std::string cur = allocaI64();
    store(cur, lo);
    // The assign-kind scan is per-function and may not have covered this
    // body (top-level stmts bypass it), so scan here: `var` gets a typed
    // i64 slot only when no AssignStmt in the body rebinds it to another
    // scalar kind.
    if (typed_) scanAssignKinds(s.body);
    const bool typedVar = typed_ && canTypeBind(s.var, "i64");
    std::string vslot = allocaI64();
    if (!typedVar) pin(vslot);  // aval fallback may hold heap values
    std::string sp = nv();
    {
      std::string zero = c64(0);
      fn_ << "  " << sp << " = llvm.icmp \"sgt\" " << st << ", " << zero
          << " : i64\n";
    }
    std::string lhead = nl(), lbody = nl(), lincr = nl(), lend = nl();
    breakLabels_.push_back(lend);
    contLabels_.push_back(lincr);  // continue advances cur, like a_iter_next
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lhead << ":\n";
    terminated_ = false;
    std::string c = load(cur);
    std::string lt = nv(), gt = nv(), more = nv();
    fn_ << "  " << lt << " = llvm.icmp \"slt\" " << c << ", " << hi
        << " : i64\n";
    fn_ << "  " << gt << " = llvm.icmp \"sgt\" " << c << ", " << hi
        << " : i64\n";
    fn_ << "  " << more << " = llvm.select " << sp << ", " << lt << ", "
        << gt << " : i1, i1\n";
    fn_ << "  llvm.cond_br " << more << ", ^" << lbody << ", ^" << lend
        << "\n";
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    pushScope();
    {
      MlBinding mb;
      mb.slot = vslot;
      if (typedVar) {
        mb.type = "i64";
        storeTy(vslot, c, "i64");
      } else {
        store(vslot, boxToAval({c, "i64"}));
      }
      scopes_.back()[s.var] = mb;
    }
    ++loopNestDepth_;
    emitStatements(s.body);
    --loopNestDepth_;
    popScope();
    popLoopDictHoists();
    if (!terminated_) fn_ << "  llvm.br ^" << lincr << "\n";
    fn_ << "^" << lincr << ":\n";
    std::string nxt = nv();
    if (unitStep) {
      // |step| == 1: cur is strictly inside (lo, hi] / [lo, hi), so
      // cur + step cannot overflow — plain add, no saturation selects.
      fn_ << "  " << nxt << " = llvm.add " << c << ", " << st << " : i64\n";
    } else {
      // Advance with the same saturation as ITAG_RANGE: on overflow cur is
      // set to hi so the next check terminates.
      std::string limP = nv(), ovP = nv(), sum = nv(), nP = nv();
      std::string imax = c64(INT64_MAX);
      fn_ << "  " << limP << " = llvm.sub " << imax << ", " << st << " : i64\n";
      fn_ << "  " << ovP << " = llvm.icmp \"sgt\" " << c << ", " << limP
          << " : i64\n";
      fn_ << "  " << sum << " = llvm.add " << c << ", " << st << " : i64\n";
      fn_ << "  " << nP << " = llvm.select " << ovP << ", " << hi << ", "
          << sum << " : i1, i64\n";
      std::string limN = nv(), ovN = nv(), nN = nv();
      // INT64_MIN as -INT64_MAX-1: the bare -9223372036854775808 literal does
      // not round-trip through MLIR's integer-attr parser.
      std::string iMin = nv();
      std::string nmax = c64(-INT64_MAX), one = c64(1);
      fn_ << "  " << iMin << " = llvm.sub " << nmax << ", " << one << " : i64\n";
      fn_ << "  " << limN << " = llvm.sub " << iMin << ", " << st << " : i64\n";
      fn_ << "  " << ovN << " = llvm.icmp \"slt\" " << c << ", " << limN
          << " : i64\n";
      fn_ << "  " << nN << " = llvm.select " << ovN << ", " << hi << ", "
          << sum << " : i1, i64\n";
      fn_ << "  " << nxt << " = llvm.select " << sp << ", " << nP << ", "
          << nN << " : i1, i64\n";
    }
    store(cur, nxt);
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  // True when `e` is an integer literal ±1 — used to prove the counted
  // loop's advance cannot overflow (cur is bounded by hi/lo).
  static bool isUnitStepLit(const Expr* e) {
    if (!e || e->kind != ExprKind::IntLit) return false;
    const auto* il = static_cast<const IntLitExpr*>(e);
    return il->value == 1 || il->value == -1;
  }

  void emitForRange(const ForStmt& s) {
    const auto& r = *static_cast<const RangeExpr*>(s.iterable.get());
    // a_range_bound returns the raw i64 bound (expect_int64 checks, same
    // panics as a_range_new) — not an aval word.
    std::string lo = callI64("a_range_bound", {evalExpr(*r.start), c64(0)});
    std::string hi = callI64("a_range_bound", {evalExpr(*r.end), c64(0)});
    const bool unit = !r.step || isUnitStepLit(r.step.get());
    std::string st = r.step
                         ? callI64("a_range_bound", {evalExpr(*r.step), c64(1)})
                         : c64(1);
    emitCountedLoop(s, lo, hi, st, unit);
  }

  // True when `range(...)` resolved to the builtin (Sema-set flags, so a
  // user shadow is already excluded) with 1..3 positional args — the same
  // shape bi_range accepts. lo/hi/st get the raw i64 bounds in bi_range's
  // argument order.
  bool rangeCallBounds(const CallExpr& c, std::string& lo, std::string& hi,
                       std::string& st, bool& unit) {
    if (!c.calleeIsBuiltin || c.calleeBuiltin != "range") return false;
    const std::size_t na = c.args.size();
    if (na < 1 || na > 3) return false;
    for (const CallArg& a : c.args)
      if (!a.name.empty()) return false;
    // Evaluation order matches bi_range: lo, hi, step (left to right).
    lo = na >= 2 ? callI64("a_range_bound", {evalExpr(*c.args[0].value), c64(0)})
                 : c64(0);
    hi = callI64("a_range_bound",
                 {evalExpr(*c.args[na >= 2 ? 1 : 0].value), c64(0)});
    unit = na < 3 || isUnitStepLit(c.args[2].value.get());
    st = na == 3
             ? callI64("a_range_bound", {evalExpr(*c.args[2].value), c64(1)})
             : c64(1);
    return true;
  }

  // `for x in m.values()` / `m.keys()` over a map: walk the dict's pairs in
  // place instead of copying them into a fresh list first. Only a `for` whose
  // iterable IS the call fuses; every other consumer (including
  // `xs = m.values()`) keeps the list-returning method exactly as it is, and
  // `items()` keeps building pairs because each of its elements is a tuple.
  //
  // The walk is guarded by ADict::ver: the pre-header captures the counter
  // and every element is read only after the counter is re-checked, so an
  // insert, value update, removal, clear or capacity change inside the body
  // (directly, through an alias, or from a callee) panics on the next element
  // instead of reading a relocated or re-pointed pair. Element order is
  // `pairs` order, i.e. insertion order, exactly what the copied list held.
  //
  // A receiver that is not a dict at runtime keeps today's semantics: the
  // method runs once, its list is walked by the same index loop (stride 8,
  // offset 0) against a never-written counter local, so both configurations
  // share one emitted body.
  bool lazyDictIterable(const CallExpr& c, const Expr** recv,
                        std::string& method) const {
    if (!c.args.empty() || c.calleeIsBuiltin) return false;
    if (!c.callee || c.callee->kind != ExprKind::Field) return false;
    const FieldExpr& f = static_cast<const FieldExpr&>(*c.callee);
    if (f.field != "values" && f.field != "keys") return false;
    if (!f.object) return false;
    // A receiver Sema typed as a class instance has its OWN values()/keys()
    // method, dispatched statically: leave that path alone entirely.
    if (f.object->inferredType) {
      TypePtr ot = resolveType(f.object->inferredType);
      if (ot && ot->kind == TypeKind::Struct) return false;
    }
    *recv = f.object.get();
    method = f.field;
    return true;
  }

  void emitLazyDictLoop(const ForStmt& fs, const Expr& recv,
                        const std::string& method) {
    pushLoopDictHoists(fs.body);
    const std::string bind =
        recv.kind == ExprKind::Ident
            ? static_cast<const IdentExpr&>(recv).name
            : std::string();
    std::string obj = evalExpr(recv);
    const std::string zero = i64c(0);
    // Per-loop configuration in allocas (mem2reg promotes them): the dict
    // branch fills the real header words, the fallback fills the list ones.
    std::string baseSlot = allocaI64(), cntSlot = allocaI64(),
                capSlot = allocaI64(), vaddrSlot = allocaI64(),
                strideSlot = allocaI64(), offSlot = allocaI64(),
                dictSlot = allocaI64(), dummyVer = allocaI64(),
                ptrSlot = allocaI64(), endSlot = allocaI64(),
                itemSlot = allocaI64();
    store(dictSlot, zero);
    store(baseSlot, zero);
    store(cntSlot, zero);
    store(capSlot, zero);
    store(vaddrSlot, zero);
    store(ptrSlot, zero);
    store(endSlot, zero);
    store(dummyVer, zero);
    // ADict: pairs@16, slots@24, scap@32, ver@40, h.len@4 (pinned by the
    // _Static_asserts in core_dict.c); APair is k@0, v@8.
    store(strideSlot, i64c(16));
    store(offSlot, method == "values" ? i64c(8) : zero);
    pin(itemSlot);

    std::string lip = nl(), ldict = nl(), lfb = nl(), lfb2 = nl(), lwalk = nl(),
                lhead = nl(), lchk = nl(), lbody = nl(), lincr = nl(),
                lend = nl(), lpanic = nl();
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << lip << ", ^" << lfb << "\n";
    fn_ << "^" << lip << ":\n";
    std::string op = avalPayload(obj);
    std::string tyv = ld(objField(op, 0), "i32");
    std::string c4i = nv();
    fn_ << "  " << c4i << " = llvm.mlir.constant(4 : i32) : i32\n";
    std::string isdict = icmp("eq", tyv, c4i, "i32");
    fn_ << "  llvm.cond_br " << isdict << ", ^" << ldict << ", ^" << lfb << "\n";
    fn_ << "^" << ldict << ":\n";
    {
      std::string pairsP = ld(objField(op, 16), "!llvm.ptr");
      std::string pairsI = nv();
      fn_ << "  " << pairsI << " = llvm.ptrtoint " << pairsP
          << " : !llvm.ptr to i64\n";
      std::string len32 = ld(objField(op, 4), "i32");
      std::string len64 = nv();
      fn_ << "  " << len64 << " = llvm.zext " << len32 << " : i32 to i64\n";
      std::string vfp = objField(op, 40);
      std::string verV = ld(vfp, "i64");
      std::string verA = nv();
      fn_ << "  " << verA << " = llvm.ptrtoint " << vfp
          << " : !llvm.ptr to i64\n";
      std::string one = i64c(1);
      store(baseSlot, pairsI);
      store(cntSlot, len64);
      store(capSlot, verV);
      store(vaddrSlot, verA);
      store(dictSlot, one);
    }
    fn_ << "  llvm.br ^" << lfb << "\n";
    fn_ << "^" << lfb << ":\n";
    {
      std::string isd = load(dictSlot);
      std::string notd = icmp("eq", isd, zero, "i64");
      fn_ << "  llvm.cond_br " << notd << ", ^" << lfb2 << ", ^" << lwalk
          << "\n";
    }
    fn_ << "^" << lfb2 << ":\n";
    {
      // a_iter_list runs the method and guarantees a list to walk: a
      // receiver that turns out not to be a dict still iterates the same
      // elements it does today, and one whose values()/keys() is not a list
      // panics in the runtime instead of being walked as one.
      std::string nm = cstrPtr(method);
      std::string list =
          callI64T("a_iter_list", {{"i64", obj},
                                  {"!llvm.ptr", nm},
                                  {"i64", c64((std::int64_t)method.size())}});
      std::string lop = avalPayload(list);
      std::string itemsP = ld(objField(lop, 16), "!llvm.ptr");
      std::string itemsI = nv();
      fn_ << "  " << itemsI << " = llvm.ptrtoint " << itemsP
          << " : !llvm.ptr to i64\n";
      std::string len32 = ld(objField(lop, 4), "i32");
      std::string len64 = nv();
      fn_ << "  " << len64 << " = llvm.zext " << len32 << " : i32 to i64\n";
      std::string dummyA = nv();
      fn_ << "  " << dummyA << " = llvm.ptrtoint " << dummyVer
          << " : !llvm.ptr to i64\n";
      store(baseSlot, itemsI);
      store(cntSlot, len64);
      store(capSlot, zero);
      store(vaddrSlot, dummyA);
      store(strideSlot, i64c(8));
      store(offSlot, zero);
    }
    fn_ << "  llvm.br ^" << lwalk << "\n";

    // Walk pre-header: p = base + off, end = p + count*stride.
    fn_ << "^" << lwalk << ":\n";
    {
      std::string bv = load(baseSlot), strideV = load(strideSlot),
                  cntV = load(cntSlot), offV = load(offSlot);
      std::string p0 = nv();
      fn_ << "  " << p0 << " = llvm.add " << bv << ", " << offV << " : i64\n";
      store(ptrSlot, p0);
      std::string span = nv();
      fn_ << "  " << span << " = llvm.mul " << cntV << ", " << strideV
          << " : i64\n";
      std::string e0 = nv();
      fn_ << "  " << e0 << " = llvm.add " << p0 << ", " << span << " : i64\n";
      store(endSlot, e0);
    }
    fn_ << "  llvm.br ^" << lhead << "\n";

    breakLabels_.push_back(lend);
    /* `continue` must advance the index: unlike a_iter_next, this loop's
       advance lives in its own block (the mutation guard sits between the
       head and the body, and re-entering the head without stepping would
       never terminate). */
    contLabels_.push_back(lincr);
    fn_ << "^" << lhead << ":\n";
    terminated_ = false;
    {
      std::string p = load(ptrSlot), e = load(endSlot);
      std::string more = icmp("slt", p, e, "i64");
      fn_ << "  llvm.cond_br " << more << ", ^" << lchk << ", ^" << lend
          << "\n";
    }
    // Mutation guard: the map's counter must still be the one captured in the
    // pre-header. Checked before the element load, so a stale `pairs` pointer
    // is never dereferenced.
    fn_ << "^" << lchk << ":\n";
    {
      std::string vav = load(vaddrSlot);
      std::string va = nv();
      fn_ << "  " << va << " = llvm.inttoptr " << vav
          << " : i64 to !llvm.ptr\n";
      std::string nowv = ld(va, "i64");
      std::string capv = load(capSlot);
      std::string bad = icmp("ne", nowv, capv, "i64");
      fn_ << "  llvm.cond_br " << bad << ", ^" << lpanic << ", ^" << lbody
          << "\n";
    }
    fn_ << "^" << lpanic << ":\n";
    {
      std::string nmS = cstrPtr(bind);
      std::string mthS = cstrPtr(method);
      callI64T("a_dict_iter_modified",
               {{"!llvm.ptr", nmS},
                {"i64", c64((std::int64_t)bind.size())},
                {"!llvm.ptr", mthS},
                {"i64", c64((std::int64_t)method.size())}});
      fn_ << "  llvm.unreachable\n";
    }
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    {
      std::string pv = load(ptrSlot);
      std::string ap = nv();
      fn_ << "  " << ap << " = llvm.inttoptr " << pv
          << " : i64 to !llvm.ptr\n";
      store(itemSlot, ld(ap, "i64"));
    }
    pushScope();
    {
      MlBinding mb;
      mb.slot = itemSlot;
      scopes_.back()[fs.var] = mb;
    }
    ++loopNestDepth_;
    emitStatements(fs.body);
    --loopNestDepth_;
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lincr << "\n";
    fn_ << "^" << lincr << ":\n";
    terminated_ = false;
    {
      std::string pv = load(ptrSlot), strideV = load(strideSlot);
      std::string nx = nv();
      fn_ << "  " << nx << " = llvm.add " << pv << ", " << strideV
          << " : i64\n";
      store(ptrSlot, nx);
    }
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
    popLoopDictHoists();
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  void emitFor(const ForStmt& fs) {
    if (parforEligible(fs)) { emitForParfor(fs); return; }
    emitForSerial(fs);
  }

  void emitForSerial(const ForStmt& fs) {
    if (fs.iterable && fs.iterable->kind == ExprKind::Range) {
      emitForRange(fs);
      return;
    }
    if (fs.iterable && fs.iterable->kind == ExprKind::Call) {
      const auto& c = *static_cast<const CallExpr*>(fs.iterable.get());
      std::string lo, hi, st;
      bool unit = false;
      if (rangeCallBounds(c, lo, hi, st, unit)) {
        emitCountedLoop(fs, lo, hi, st, unit);
        return;
      }
      const Expr* iterRecv = nullptr;
      std::string iterMethod;
      if (lazyDictIterable(c, &iterRecv, iterMethod)) {
        emitLazyDictLoop(fs, *iterRecv, iterMethod);
        return;
      }
    }
    pushLoopDictHoists(fs.body);
    std::string coll = evalExpr(*fs.iterable);
    std::string it = callI64("a_iter_new", {coll});
    std::string itemSlot = allocaI64();
    pin(itemSlot);  // item aval lives across a_iter_next calls -> GC-visible
    std::string lhead = nl(), lbody = nl(), lend = nl();
    breakLabels_.push_back(lend);
    contLabels_.push_back(lhead);
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lhead << ":\n";
    terminated_ = false;
    std::string nx = callI64T("a_iter_next",
                              {{"i64", it}, {"!llvm.ptr", gepIdx(itemSlot, c64(0))}});
    std::string b = nv();
    { std::string z = c64(0);
      fn_ << "  " << b << " = llvm.icmp \"ne\" " << nx << ", " << z << " : i64\n"; }
    fn_ << "  llvm.cond_br " << b << ", ^" << lbody << ", ^" << lend << "\n";
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    pushScope();
    {
      MlBinding mb;
      mb.slot = itemSlot;
      scopes_.back()[fs.var] = mb;
    }
    ++loopNestDepth_;
    emitStatements(fs.body);
    --loopNestDepth_;
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
    popLoopDictHoists();
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  void emitLoop(const LoopStmt& ls) {
    std::string lhead = nl(), lend = nl();
    breakLabels_.push_back(lend);
    contLabels_.push_back(lhead);
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lhead << ":\n";
    terminated_ = false;
    pushScope();
    ++loopNestDepth_;
    emitStatements(ls.body);
    --loopNestDepth_;
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
    breakLabels_.pop_back();
    contLabels_.pop_back();
  }

  // ---- expressions ------------------------------------------------------------------
  // string literal -> aval (a_str_new on a byte global; f-string parts concat)
  std::string stringLiteralAval(const std::string& text) {
    // emit byte global with insertvalue initializer
    std::string bytes = text;
    bytes.push_back('\0');
    std::string g = privPrefix() + "str" + std::to_string(strCounter_++);
    pre_ << "  llvm.mlir.global private constant @" << g << "() : !llvm.array<"
         << bytes.size() << " x i8> {\n";
    // initializer region: build array via insertvalue chain
    pre_ << "    %u = llvm.mlir.undef : !llvm.array<" << bytes.size() << " x i8>\n";
    std::string cur = "%u";
    for (size_t i = 0; i < bytes.size(); ++i) {
      std::string cv = "%cb" + std::to_string(i);
      pre_ << "    " << cv << " = llvm.mlir.constant(" << (int)(unsigned char)bytes[i]
           << " : i8) : i8\n";
      std::string nx = "%r" + std::to_string(i);
      pre_ << "    " << nx << " = llvm.insertvalue " << cv << ", " << cur << "["
           << i << "] : !llvm.array<" << bytes.size() << " x i8>\n";
      cur = nx;
    }
    pre_ << "    llvm.return " << cur << " : !llvm.array<" << bytes.size() << " x i8>\n";
    pre_ << "  }\n";
    // in function: addressof + a_str_new(ptr, len)
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
    return callI64T("a_str_new", {{"!llvm.ptr", r},
                                  {"i64", c64((std::int64_t)text.size())}});
  }

  // aval-producing expression evaluator (phase-1 representation). All
  // recursive uses go through the evalExpr wrapper, which routes typed
  // subexpressions through evalExprT and re-boxes them at this boundary.
  std::string evalExprImpl(const Expr& e) {
    if (failed_) return "";
    switch (e.kind) {
      case ExprKind::IntLit:
        return avalInt(static_cast<const IntLitExpr&>(e).value);
      case ExprKind::FloatLit:
        return avalDbl(static_cast<const FloatLitExpr&>(e).value);
      case ExprKind::BoolLit:
        return avalBool(static_cast<const BoolLitExpr&>(e).value);
      case ExprKind::CharLit: {
        // encode codepoint as UTF-8
        char32_t cp = static_cast<const CharLitExpr&>(e).value;
        std::string u8;
        if (cp < 0x80) u8 += (char)cp;
        else if (cp < 0x800) {
          u8 += (char)(0xC0 | (cp >> 6));
          u8 += (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
          u8 += (char)(0xE0 | (cp >> 12));
          u8 += (char)(0x80 | ((cp >> 6) & 0x3F));
          u8 += (char)(0x80 | (cp & 0x3F));
        } else {
          u8 += (char)(0xF0 | (cp >> 18));
          u8 += (char)(0x80 | ((cp >> 12) & 0x3F));
          u8 += (char)(0x80 | ((cp >> 6) & 0x3F));
          u8 += (char)(0x80 | (cp & 0x3F));
        }
        // reuse stringLiteralAval machinery via a_char_new
        std::string g = privPrefix() + "chr" + std::to_string(strCounter_++);
        std::string bytes = u8;
        bytes.push_back('\0');
        pre_ << "  llvm.mlir.global private constant @" << g << "() : !llvm.array<"
             << bytes.size() << " x i8> {\n";
        pre_ << "    %u = llvm.mlir.undef : !llvm.array<" << bytes.size() << " x i8>\n";
        std::string cur = "%u";
        for (size_t i = 0; i < bytes.size(); ++i) {
          std::string cv = "%cb" + std::to_string(i);
          pre_ << "    " << cv << " = llvm.mlir.constant(" << (int)(unsigned char)bytes[i]
               << " : i8) : i8\n";
          std::string nx = "%r" + std::to_string(i);
          pre_ << "    " << nx << " = llvm.insertvalue " << cv << ", " << cur << "["
               << i << "] : !llvm.array<" << bytes.size() << " x i8>\n";
          cur = nx;
        }
        pre_ << "    llvm.return " << cur << " : !llvm.array<" << bytes.size() << " x i8>\n";
        pre_ << "  }\n";
        std::string r = nv();
        fn_ << "  " << r << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
        return callI64T("a_char_new", {{"!llvm.ptr", r},
                                       {"i64", c64((std::int64_t)u8.size())}});
      }
      case ExprKind::StringLit: return evalStringLit(static_cast<const StringLitExpr&>(e));
      case ExprKind::Ident: {
        const IdentExpr& id = static_cast<const IdentExpr&>(e);
        if (id.name == "None") return c64(kAvalTag | 0x2);
        if (id.name == "True") return c64(kAvalTag | 0x6);
        if (id.name == "False") return c64(kAvalTag | 0x4);
        // builtin constants (mirrors LlvmEmitter::evalIdent kConsts)
        const auto& kDConsts = mlirutil::kBuiltinDConsts;
        const auto& kIConsts = mlirutil::kBuiltinIConsts;
        if (id.name == "I64_MIN" || id.name == "I64_MAX")
          return callI64("a_i64n", {c64(id.name == "I64_MIN" ? INT64_MIN : INT64_MAX)});
        if (id.name == "stdout") return c64(kAvalTag | 0x8);
        if (id.name == "stderr") return c64(kAvalTag | 0xA);
        auto dc = kDConsts.find(id.name);
        if (dc != kDConsts.end()) return avalDbl(dc->second);
        auto ic = kIConsts.find(id.name);
        if (ic != kIConsts.end()) return avalInt(ic->second);
        // locals/globals shadow same-named functions in other modules
        // (fnCnames_ is keyed by bare name across the whole module graph)
        bool isG = false;
        std::string bv = bindingValue(id.name, isG);
        if (!bv.empty()) return bv;
        // named function used as a value -> fnon(ptrtoint(@fn), env=None, name)
        auto fc = fnCnames_.find(id.name);
        if (fc != fnCnames_.end()) {
          std::string r = nv();
          fn_ << "  " << r << " = llvm.mlir.addressof @" << fc->second << " : !llvm.ptr\n";
          std::string fp = nv();
          fn_ << "  " << fp << " = llvm.ptrtoint " << r << " : !llvm.ptr to i64\n";
          std::string envN = c64(kAvalTag | 0x2);
          std::string nm = cstrPtr(id.name);
          return callI64T("a_fnon_new", {{"i64", fp}, {"i64", envN}, {"!llvm.ptr", nm}});
        }
        // from-imported native constants
        auto ca = constAliases_.find(id.name);
        if (ca != constAliases_.end()) {
          if (ca->second == "PI") return avalDbl(3.14159265358979323846);
          if (ca->second == "E") return avalDbl(2.71828182845904523536);
          failAt("unknown native constant '" + ca->second + "'", &e);
          return "";
        }
        // python module name as a value -> py_import_module(module)
        auto pa = pythonAliases_.find(id.name);
        if (pa != pythonAliases_.end()) {
          int iid = builtinRuntimeId("py_import_module");
          if (iid >= 0)
            return callBuiltin(iid, {stringLiteralAval(pa->second)});
        }
        if (bv.empty()) {
          failAt("unbound name '" + id.name + "'", &e);
          return "";
        }
        return bv;
      }
      case ExprKind::Unary: return evalUnary(static_cast<const UnaryExpr&>(e));
      case ExprKind::Binary: return evalBinary(static_cast<const BinaryExpr&>(e));
      case ExprKind::Call: return evalCall(static_cast<const CallExpr&>(e));
      case ExprKind::Index: {
        const IndexExpr& ix = static_cast<const IndexExpr&>(e);
        return emitIndexLoad(evalExpr(*ix.object), *ix.index,
                             dictTyped(ix.object.get()),
                             ix.object->kind == ExprKind::Ident
                                 ? lookupDictHoist(static_cast<const IdentExpr&>(*ix.object).name)
                                 : nullptr);
      }
      case ExprKind::Field: {
        const FieldExpr& fx = static_cast<const FieldExpr&>(e);
        // native module constant: math.PI, math.E, ...
        if (fx.object->kind == ExprKind::Ident) {
          const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
          auto na = nativeAliases_.find(oid.name);
          if (na != nativeAliases_.end()) {
            const NativeModuleSpec* spec = nativeModuleSpec(na->second);
            if (spec) {
              auto cn = spec->constants.find(fx.field);
              if (cn != spec->constants.end()) {
                const std::string& cv = cn->second;
                if (cv == "PI") return avalDbl(3.14159265358979323846);
                if (cv == "E") return avalDbl(2.71828182845904523536);
                failAt("unknown native constant '" + na->second + "." + fx.field + "'", &e);
                return "";
              }
            }
          }
        }
        // A-module member value: os.name, os.path, ...
        if (fx.object->kind == ExprKind::Ident) {
          const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
          auto ma = aModuleAliases_.find(oid.name);
          if (ma != aModuleAliases_.end())
            return moduleMemberValue(ma->second, fx.field, &e);
        }
        // enum variant value: Enum.Variant (no payload)
        {
          std::vector<std::string> parts = flattenField(&e);
          if (const MlVariant* mv = findVariant(parts)) {
            // variant name is last part
            return variantValue(*mv, parts.back(), nullptr);
          }
        }
        std::string obj = evalExpr(*fx.object);
        std::string namev = cstrPtr(fx.field);
        return callI64T("a_getattr", {{"i64", obj}, {"!llvm.ptr", namev}});
      }
      case ExprKind::ArrayLit: {
        const ArrayLitExpr& al = static_cast<const ArrayLitExpr&>(e);
        std::string list = callI64T("a_list_new", {{"i64", c64(0)}, {"!llvm.ptr", nullPtr()}});
        for (const ExprPtr& el : al.elements) {
          std::string ev = evalExpr(*el);
          callI64("a_list_append", {list, ev});  // in-place; returns A_NONE
        }
        // Proven scalar element kind: densify storage once (boolb bytes /
        // packed i64 / F64 raw words). arr_try_scalar re-verifies at
        // runtime, so a wrong guess can only cost the scan. An `[f32]`
        // literal goes straight to binary32 element storage instead.
        if (arrayElemIsF32(al.inferredType))
          callI64("a_list_to_f32", {list});
        else if (!arrayElemKindOf(al.inferredType).empty())
          callI64("arr_try_scalar", {list});
        return list;
      }
      case ExprKind::Tuple: {
        const TupleExpr& te = static_cast<const TupleExpr&>(e);
        std::vector<std::string> items;
        for (const ExprPtr& el : te.elements) items.push_back(evalExpr(*el));
        std::string av = argvPack(items);
        return callI64T("a_tuple_new",
                        {{"i64", c64((std::int64_t)items.size())}, {"!llvm.ptr", av}});
      }
      case ExprKind::MapLit: {
        const MapLitExpr& me = static_cast<const MapLitExpr&>(e);
        std::string d = callI64("a_dict_new", {});
        for (const auto& pr : me.entries) {
          callI64("a_dict_set", {d, evalExpr(*pr.first), evalExpr(*pr.second)});
        }
        return d;
      }
      case ExprKind::SetLit: {
        const SetLitExpr& se = static_cast<const SetLitExpr&>(e);
        std::string st = callI64("a_set_new", {});
        for (const ExprPtr& el : se.elements)
          callI64("a_set_add", {st, evalExpr(*el)});
        return st;
      }
      case ExprKind::Range: {
        const RangeExpr& re = static_cast<const RangeExpr&>(e);
        std::string a = re.start ? evalExpr(*re.start) : avalInt(0);
        std::string b = evalExpr(*re.end);
        std::string st = re.step ? evalExpr(*re.step) : avalInt(1);
        return callI64("a_range_new", {a, b, st});
      }
      case ExprKind::SliceSpec: {
        // multi-index slice component -> 3-list [start,end,step], A_NONE open
        const SliceSpecExpr& sx = static_cast<const SliceSpecExpr&>(e);
        std::string kn = c64(kAvalTag | 0x2);
        std::string lo = sx.start ? evalExpr(*sx.start) : kn;
        std::string hi = sx.end ? evalExpr(*sx.end) : kn;
        std::string st = sx.step ? evalExpr(*sx.step) : kn;
        std::string av = allocaArr(3);
        store(gepIdx(av, c64(0)), lo);
        store(gepIdx(av, c64(1)), hi);
        store(gepIdx(av, c64(2)), st);
        return callI64T("a_list_new", {{"i64", c64(3)}, {"!llvm.ptr", av}});
      }
      case ExprKind::Slice: {
        const SliceExpr& sl = static_cast<const SliceExpr&>(e);
        std::string kn = c64(kAvalTag | 0x2);
        std::string lo = sl.start ? evalExpr(*sl.start) : kn;
        std::string hi = sl.end ? evalExpr(*sl.end) : kn;
        std::string st = sl.step ? evalExpr(*sl.step) : kn;
        return callI64("a_slice", {evalExpr(*sl.object), lo, hi, st});
      }
      case ExprKind::Try: return evalTry(static_cast<const TryExpr&>(e));
      case ExprKind::Comprehension:
        return evalComprehension(static_cast<const ComprehensionExpr&>(e));
      case ExprKind::Lambda:
        return evalLambda(static_cast<const LambdaExpr&>(e));
      case ExprKind::SafeNav:
        return evalSafeNav(static_cast<const SafeNavExpr&>(e));
      case ExprKind::Match:
        return evalMatch(static_cast<const MatchExpr&>(e));
      case ExprKind::Ternary: {
        const TernaryExpr& te = static_cast<const TernaryExpr&>(e);
        return ifExprResult(*te.cond, *te.thenValue, *te.elseValue);
      }
      default:
        failAt("expression kind " + std::to_string((int)e.kind) + " not supported", &e);
        return "";
    }
  }

  // ---- typed expression evaluation --------------------------------------------
  // evalExprT returns the expression's value either as a raw i64 aval word
  // (kind "aval") or as an unboxed i64/f64/i1 scalar. evalExpr is the
  // compatibility wrapper every pre-existing call site uses: it boxes any
  // typed result back to an aval word, so all legacy consumers (runtime
  // calls, argv packing, returns, stores into aval slots) keep working.
  std::string evalExpr(const Expr& e) {
    // shadowed-global ident: read the cached aval word directly.
    if (typed_ && e.kind == ExprKind::Ident) {
      if (MlBinding* b = lookup(static_cast<const IdentExpr&>(e).name);
          b && !b->avalSlot.empty())
        return load(b->avalSlot);
    }
    TypedVal tv = evalExprT(e);
    return boxToAval(tv);
  }

  TypedVal evalExprT(const Expr& e) {
    if (failed_) return {"", "aval"};
    if (!typed_) return {evalExprImpl(e), "aval"};
    switch (e.kind) {
      case ExprKind::IntLit:
        return {"", "i64", true,
                static_cast<const IntLitExpr&>(e).value, 0.0};
      case ExprKind::FloatLit:
        return {"", "f64", true, 0,
                static_cast<const FloatLitExpr&>(e).value};
      case ExprKind::BoolLit:
        return {"", "i1", true,
                static_cast<const BoolLitExpr&>(e).value ? 1 : 0, 0.0};
      case ExprKind::Ident: {
        const IdentExpr& id = static_cast<const IdentExpr&>(e);
        if (MlBinding* b = lookup(id.name)) {
          if (b->type != "aval") return loadTypedVal(*b);
        }
        return {evalExprImpl(e), "aval"};
      }
      case ExprKind::Unary:
        return evalUnaryT(static_cast<const UnaryExpr&>(e));
      case ExprKind::Binary:
        return evalBinaryT(static_cast<const BinaryExpr&>(e));
      case ExprKind::Call: {
        const CallExpr& c = static_cast<const CallExpr&>(e);
        TypedVal cf = tryScalarFloat(c);
        if (!cf.kind.empty()) return cf;
        TypedVal tv = tryTypedCall(c);
        if (!tv.kind.empty()) return tv;
        return {evalExprImpl(e), "aval"};
      }
      case ExprKind::Index: {
        const IndexExpr& ix = static_cast<const IndexExpr&>(e);
        TypedVal tv = tryTypedIndexLoad(ix);
        if (!tv.kind.empty()) return tv;
        return {evalExprImpl(e), "aval"};
      }
      default:
        return {evalExprImpl(e), "aval"};
    }
  }

  // Sema-proven element kind of `x[i]`'s object: "i1"/"i64"/"f64" for
  // scalar-element arrays, "" otherwise (untyped/dynamic/other kinds
  // keep the aval path).
  std::string indexElemKind(const Expr* obj) {
    if (!obj || !obj->inferredType) return "";
    TypePtr t = resolveType(obj->inferredType);
    if (!t || t->kind != TypeKind::Array || !t->elem) return "";
    return elemScalarKindOf(t->elem);
  }

  // `x[i]` with a proven element kind and an i64 index: emits the raw
  // element load (flag-guarded) returning a scalar TypedVal. Falls back
  // to the aval index path when the object type or index kind doesn't
  // qualify — evaluation order (object then index) is preserved either
  // way, and nothing is emitted before the checks pass.
  TypedVal tryTypedIndexLoad(const IndexExpr& ix) {
    // NDArray receiver: `x[i]` on a rank-1 array is an f64 element, but the
    // generic path reaches it through a_getitem -> a_method -> an A function,
    // microseconds per element. Emit the C read, guarded so that every shape
    // it cannot answer exactly (rank != 1, out of range, another class) falls
    // back to that same generic call and its error text.
    {
      TypePtr ot = ix.object->inferredType
                       ? resolveType(ix.object->inferredType)
                       : nullptr;
      if (ot && ot->kind == TypeKind::Struct && isNDArrayName(ot->structName)) {
        std::string objc = evalExpr(*ix.object);
        if (!objc.empty() && !failed_) {
          TypedVal itc = evalExprT(*ix.index);
          if (!failed_ && itc.kind == "i64") {
            std::string idxRaw = itc.isConst ? c64(itc.iConst) : itc.name;
            std::string v = emitNDArrayReadAval(objc, idxRaw, boxToAval(itc));
            if (!failed_) return {v, "aval"};
          }
        }
      }
    }
    // Map receiver whose VALUE type Sema proved scalar: read the value
    // unboxed so the surrounding arithmetic stays on the raw scalar path.
    // Without this, `acc + m[k]` boxes the key, calls a_dict_at, then boxes
    // acc, adds through a_add_fast and unboxes again — the value round trip
    // was ~35% of a map statement (measured).
    {
      TypePtr ot = ix.object->inferredType
                       ? resolveType(ix.object->inferredType)
                       : nullptr;
      if (ot && ot->kind == TypeKind::Map && ot->params.size() == 1 &&
          ot->params[0]) {
        const std::string vk = elemScalarKindOf(ot->params[0]);
        // The unboxed read is licensed only when the map cannot have been
        // filled through an `any`-typed alias: a map passed to a call, or
        // reachable from another binding, may hold a value of any kind, and
        // the fast path returns a raw scalar. Everything else keeps the
        // generic a_getitem contract.
        const bool escaped =
            ix.object->kind != ExprKind::Ident || !curFnDecl_ ||
            !noEscapeLocal_[curFnDecl_].count(
                static_cast<const IdentExpr&>(*ix.object).name);
        if ((vk == "i64" || vk == "f64") && !escaped) {
          std::string objc = evalExpr(*ix.object);
          if (!objc.empty() && !failed_) {
            TypedVal itc = evalExprT(*ix.index);
            if (!failed_) {
              // A loop that proved it cannot reach this map any other way has
              // its base pointers hoisted; the probe runs on those and every
              // other shape keeps the per-get runtime call.
              const DictHoist* hoist =
                  ix.object->kind == ExprKind::Ident
                      ? lookupDictHoist(static_cast<const IdentExpr&>(*ix.object).name)
                      : nullptr;
              std::string raw = hoist
                                    ? emitHoistedProbe(*hoist, objc, boxToAval(itc), vk)
                                    : emitDictUnboxedRead(objc, boxToAval(itc), vk);
              if (!failed_) return {raw, vk};
            }
          }
        }
      }
    }
    // Two tiers: a name the whole-program/per-body scan proved element-clean
    // takes the flag-guarded raw load (and, when the array is fresh, the
    // header-invariant one). Any *other* object expression — a row alias like
    // `ai` bound from `a[i]`, or a two-level `b[k][j]` row — may still be
    // read through the same guarded path when its element kind is f64 or i1,
    // because that guard re-checks the runtime kind, length and storage flags
    // per access and its slow side unboxes with a total conversion
    // (num_to_double never panics on numbers). Integer elements keep the aval
    // path unless proven: their slow side unboxes with a_unboxint_fast, which
    // must not see the double a mis-typed Sema claim would leave behind.
    std::string ek = indexElemKind(ix.object.get());
    if (ek.empty()) {
      // Elements are not scalars (rows of a list-of-lists, strings, structs):
      // the element aval can still be loaded inline when the storage is a
      // plain aval array, which is what a two-level `b[k][j]` and every row
      // alias pays for on each access.
      TypePtr ot = ix.object->inferredType ? resolveType(ix.object->inferredType)
                                           : nullptr;
      if (!ot || ot->kind != TypeKind::Array) return {"", ""};
      std::string obja = evalExpr(*ix.object);
      if (obja.empty() || failed_) return {"", "aval"};
      TypedVal ita = evalExprT(*ix.index);
      if (failed_) return {"", "aval"};
      if (ita.kind != "i64") return {emitIndexGet(obja, boxToAval(ita)), "aval"};
      return {emitIndexGetAval(obja, ita), "aval"};
    }
    const bool provenKind = ek == "f64" || ek == "i1" || ek == "f32";
    if (ix.object->kind != ExprKind::Ident) {
      if (!provenKind) return {"", ""};
      std::string objc = evalExpr(*ix.object);
      if (objc.empty() || failed_) return {"", "aval"};
      TypedVal itc = evalExprT(*ix.index);
      if (failed_) return {"", "aval"};
      if (itc.kind != "i64") return {emitIndexGet(objc, boxToAval(itc)), "aval"};
      return emitIndexGetElem(objc, itc, ek);
    }
    const std::string& nm = static_cast<const IdentExpr&>(*ix.object).name;
    if (std::getenv("A_DEBUG_ELEM"))
      fprintf(stderr, "[elem] %s ek=%s lookup=%d curFn=%p\n", nm.c_str(),
              ek.c_str(), lookup(nm) ? 1 : 0, (void*)curFnDecl_);
    bool inv = false;
    if (lookup(nm)) {
      // Local binding: the per-body proof for the fn being emitted must
      // cover this name with the same element kind. Synthetic emission
      // contexts (lambdas/parfors/thunks) run under throwaway FnDecls
      // that never match, so they always take the aval path.
      const std::pair<const std::unordered_map<std::string, std::string>*, bool>
          proof = [&]() -> std::pair<const std::unordered_map<std::string, std::string>*, bool> {
        if (!curFnDecl_) return {nullptr, false};
        auto fit = cleanLocalElem_.find(curFnDecl_);
        if (fit == cleanLocalElem_.end()) {
          if (std::getenv("A_DEBUG_ELEM"))
            fprintf(stderr, "[elem] %s: no cleanLocalElem_ for curFn\n", nm.c_str());
          return {nullptr, false};
        }
        auto li = fit->second.find(nm);
        if (li == fit->second.end() || li->second != ek) {
          if (std::getenv("A_DEBUG_ELEM"))
            fprintf(stderr, "[elem] %s: not in local proof (ek=%s want=%s)\n",
                    nm.c_str(), li == fit->second.end() ? "none" : li->second.c_str(),
                    ek.c_str());
          return {nullptr, false};
        }
        return {&fit->second, true};
      }();
      if (!proof.second && !provenKind) return {"", ""};
      auto fi = invHdrLocal_.find(curFnDecl_);
      inv = proof.second && fi != invHdrLocal_.end() && fi->second.count(nm);
    } else {
      if (globalSymFor(nm).empty()) return {"", ""};
      auto ci = cleanElemNames_.find(nm);
      if (ci == cleanElemNames_.end() || ci->second != ek) {
        if (!provenKind) return {"", ""};
      } else {
        inv = invHdrNames_.count(nm) != 0;
      }
    }
    std::string obj = evalExpr(*ix.object);
    if (failed_) return {"", "aval"};
    TypedVal it = evalExprT(*ix.index);
    if (failed_) return {"", "aval"};
    if (it.kind != "i64") {
      // same aval-index path emitIndexLoad would take for this index
      return {emitIndexGet(obj, boxToAval(it)), "aval"};
    }
    // `inv` means fresh+clean: the AArr header cannot change during this
    // function, so header loads get !invariant.load and LLVM hoists them
    // out of loops. Clean-but-aliased names keep the per-access checks.
    return emitIndexGetElem(obj, it, ek, inv);
  }

  // `float(x)` / `f64(x)` over an unboxed scalar lowers to a plain sitofp
  // (identity for an f64 argument) instead of boxing the operand and
  // dispatching a_bi_call: index-fill loops call it once per element.
  // Every bail-out precedes evaluation, so a rejected call emits nothing.
  TypedVal tryScalarFloat(const CallExpr& c) {
    const bool isFloatBuiltin =
        c.builtinId == BuiltinId::F64 ||
        (c.calleeIsBuiltin && (c.calleeBuiltin == "float" || c.calleeBuiltin == "f64"));
    if (!isFloatBuiltin || !c.typeArgs.empty() || c.args.size() != 1 ||
        !c.args[0].name.empty() || !c.args[0].value)
      return {"", ""};
    switch (c.args[0].value->kind) {
      // scalar producers evalExprT types natively; anything else (string
      // parsing, method calls, ...) keeps the generic builtin call.
      case ExprKind::IntLit:
      case ExprKind::FloatLit:
      case ExprKind::Ident:
      case ExprKind::Unary:
      case ExprKind::Binary:
      case ExprKind::Index:
      case ExprKind::Call:
        break;
      default:
        return {"", ""};
    }
    TypedVal at = evalExprT(*c.args[0].value);
    if (failed_) return {"", "aval"};
    if (at.kind == "f64") return at;
    if (at.kind == "i64") {
      if (at.isConst) return {"", "f64", true, 0, (double)at.iConst};
      std::string r = nv();
      fn_ << "  " << r << " = llvm.sitofp " << at.name << " : i64 to f64\n";
      return {r, "f64"};
    }
    // A boxed but Sema-typed Int operand (loop variables, frame slots)
    // unboxes with a_inline_int's sibling a_unboxint_fast — re-emitted as a
    // definition below, so the tag check inlines — exactly what a_float
    // does internally, minus the builtin dispatch.
    if (at.kind == "aval" &&
        elemScalarKindOf(c.args[0].value->inferredType) == "i64") {
      std::string iv = callI64("a_unboxint_fast", {at.name});
      std::string r = nv();
      fn_ << "  " << r << " = llvm.sitofp " << iv << " : i64 to f64\n";
      return {r, "f64"};
    }
    // bool/aval operand: keep the runtime builtin on the value already
    // evaluated rather than re-emitting its expression.
    int bid = builtinIdForBuiltin(c.builtinId != BuiltinId::None ? c.builtinId
                                                               : BuiltinId::F64);
    if (bid < 0) return {"", ""};
    return {callBuiltin(bid, {boxToAval(at)}), "aval"};
  }

  // Attempt a typed-ABI direct call to a `__a_tc_<cname>` core. Every
  // bail-out check that doesn't need arg values runs BEFORE any arg is
  // evaluated, so a rejected call leaves no partially-emitted IR for the
  // boxed fallback to duplicate. Returns kind=="" on bail.
  TypedVal tryTypedCall(const CallExpr& c) {
    if (c.typeArgs.size() || c.calleeIsBuiltin ||
        c.builtinId != BuiltinId::None)
      return {"", ""};
    const FnDecl* fd = nullptr;
    if (c.calleeFunction) {
      fd = c.calleeFunction;
    } else if (c.callee->kind == ExprKind::Ident) {
      const IdentExpr& cid = static_cast<const IdentExpr&>(*c.callee);
      // `cast` is a parser-desugared pseudo-call handled specially by
      // evalCall; never route it through the typed ABI.
      if (cid.name == "cast") return {"", ""};
      // A local/param binding shadows any same-named function declaration.
      // Without this, `fn g(f: fn(f64) -> f64, v: f64) -> f64: return f(v)`
      // silently called the module-level `f` through the typed ABI whenever
      // its signature happened to match (wrong results, no diagnostic).
      if (lookup(cid.name)) return {"", ""};
      auto fn = fnCnames_.find(cid.name);
      if (fn == fnCnames_.end()) return {"", ""};
      auto fit = fnByCname_.find(fn->second);
      if (fit == fnByCname_.end()) return {"", ""};
      fd = fit->second;
    } else {
      return {"", ""};
    }
    if (typedCoreStatus(fd) != 1) return {"", ""};
    auto cit = fnDeclCnames_.find(fd);
    if (cit == fnDeclCnames_.end()) return {"", ""};
    if (c.args.size() != fd->params.size()) return {"", ""};
    for (const CallArg& a : c.args)
      if (!a.name.empty() || !a.value) return {"", ""};
    auto pit = sema_.fnParamTypes.find(fd);
    auto rit = sema_.fnReturnTypes.find(fd);
    if (pit == sema_.fnParamTypes.end() || rit == sema_.fnReturnTypes.end())
      return {"", ""};
    const std::string retkind = scalarKindOfT(rit->second);
    if (retkind.empty()) return {"", ""};
    std::vector<std::string> argssa;
    argssa.reserve(c.args.size());
    for (size_t i = 0; i < c.args.size(); ++i) {
      const std::string want = scalarKindOfT(pit->second[i]);
      TypedVal tv = evalExprT(*c.args[i].value);
      if (failed_) return {"", "aval"};
      if (tv.kind == want) {
        argssa.push_back(tvalSSA(tv));
      } else if (tv.kind == "aval" && !tv.name.empty()) {
        argssa.push_back(tvalSSA(unboxFromAval(tv.name, want)));
      } else if (!tv.name.empty() || tv.isConst) {
        // Different scalar kind: round-trip through aval so the core sees
        // exactly what the boxed ABI would have delivered (and the same
        // unbox panic on true type mismatches).
        argssa.push_back(tvalSSA(unboxFromAval(boxToAval(tv), want)));
      } else {
        return {"", "aval"};
      }
    }
    const std::string core = typedCoreSym(cit->second);
    std::string csig;
    for (size_t i = 0; i < c.args.size(); ++i) {
      if (i) csig += ", ";
      csig += kindLLVMType(scalarKindOfT(pit->second[i]));
    }
    std::string r = nv();
    flushShadows();  // typed core is user code: reads globals directly
    fn_ << "  " << r << " = llvm.call @" << core << "(";
    for (size_t i = 0; i < argssa.size(); ++i) {
      if (i) fn_ << ", ";
      fn_ << argssa[i];
    }
    fn_ << ") : (" << csig << ") -> " << kindLLVMType(retkind) << "\n";
    return {r, retkind};
  }

  TypedVal evalUnaryT(const UnaryExpr& u) {
    // postfix ++/--, prefix ++/--, and `!` (Option unwrap) stay on the aval
    // path; `not`/`-`/`~` on proven scalars get native ops.
    if (u.postfix || u.op == "++" || u.op == "--" || u.op == "!")
      return {evalExprImpl(u), "aval"};
    TypedVal tv = evalExprT(*u.operand);
    if (u.op == "not" && tv.kind == "i1") {
      if (tv.isConst) return {"", "i1", true, tv.iConst ? 0 : 1, 0.0};
      std::string f = ci1(false);
      return {icmp("eq", tvalSSA(tv), f, "i1"), "i1"};
    }
    if (u.op == "-" && tv.kind == "i64") {
      if (tv.isConst) {
        // -INT64_MIN promotes to double at runtime; keep the aval path.
        if (tv.iConst == INT64_MIN) return {evalExprImpl(u), "aval"};
        return {"", "i64", true, -tv.iConst, 0.0};
      }
      // Non-constant i64 negation can hit INT64_MIN, which the runtime
      // promotes to f64 — guard it and fall back to the aval path there.
      {
        std::string x = tvalSSA(tv);
        std::string ls = nl(), lf = nl(), lm = nl(), pv = nv();
        std::string bad = icmp("eq", x, c64(INT64_MIN), "i64");
        fn_ << "  llvm.cond_br " << bad << ", ^" << ls << ", ^" << lf << "\n";
        fn_ << "^" << lf << ":\n";
        std::string res = llvm2("sub", c64(0), x, "i64");
        fn_ << "  llvm.br ^" << lm << "(" << res << " : i64)\n";
        fn_ << "^" << ls << ":\n";
        // Same fallback as the untyped path: boxed negate, then a_int_full
        // (panics on the f64 result INT64_MIN produces).
        std::string av = callI64("a_neg_fast", {boxToAval(tv)});
        std::string ri = callI64("a_int_full", {av});
        fn_ << "  llvm.br ^" << lm << "(" << ri << " : i64)\n";
        fn_ << "^" << lm << "(" << pv << " : i64):\n";
        return {pv, "i64"};
      }
    }
    if (u.op == "-" && tv.kind == "f64") {
      if (tv.isConst) return {"", "f64", true, 0, -tv.fConst};
      return {llvm1("fneg", tvalSSA(tv), "f64"), "f64"};
    }
    if (u.op == "~" && tv.kind == "i64") {
      if (tv.isConst) return {"", "i64", true, ~tv.iConst, 0.0};
      return {llvm2("xor", tvalSSA(tv), c64(-1), "i64"), "i64"};
    }
    return {evalExprImpl(u), "aval"};
  }

  TypedVal evalBinaryT(const BinaryExpr& b) {
    // Short-circuit logic, `??`, container membership/range, and the ops
    // with non-trivial runtime semantics (/, //, %, **) stay on the aval
    // path; everything else tries typed scalar ops on same-kind operands.
    if (b.op == "and" || b.op == "&&" || b.binop == BinOp::And ||
        b.op == "or" || b.op == "||" || b.binop == BinOp::Or ||
        b.binop == BinOp::Coalesce || b.binop == BinOp::In ||
        b.binop == BinOp::NotIn || b.binop == BinOp::Range ||
        b.binop == BinOp::Div || b.binop == BinOp::Pow)
      return {evalBinary(b), "aval"};
    TypedVal lt = evalExprT(*b.lhs);
    TypedVal rt = evalExprT(*b.rhs);
    if (lt.kind != "aval" && lt.kind == rt.kind) {
      TypedVal r = typedBinOp(b.binop, lt, rt, lt.kind, b.opSpan);
      if (!r.kind.empty()) return r;
    }
    // mixed/aval operands: box and use the runtime slow op (identical to
    // the untyped path).
    std::string r = emitBinOp(b.binop, boxToAval(lt), boxToAval(rt), b.opSpan);
    // `[scalar] * n` list repeats: densify the fresh list's storage when
    // Sema proved the element kind (runtime re-verifies homogeneity).
    // evalBinary's copy of this post-pass is bypassed on this path, so it
    // must live here too — without it repeat results never get packed.
    if (b.binop == BinOp::Mul && arrayElemIsF32(b.inferredType)) {
      r = callI64("a_list_to_f32", {r});
    } else if (b.binop == BinOp::Mul && !arrayElemKindOf(b.inferredType).empty()) {
      r = callI64("arr_try_scalar", {r});
    }
    return {r, "aval"};
  }

  // `expr?`: a_try_result normalizes; a_is_propagate detects Err/None that
  // must early-return from the enclosing function (after defers), mirroring
  // LlvmEmitter::evalTry.
  std::string evalTry(const TryExpr& te) {
    std::string t = callI64("a_try_result", {evalExpr(*te.operand)});
    std::string isP = callI32T("a_is_propagate", {{"i64", t}});
    // a_is_propagate returns i32; compare against an i32 zero constant
    std::string z32 = nv();
    fn_ << "  " << z32 << " = llvm.mlir.constant(0 : i32) : i32\n";
    std::string r = nv();
    fn_ << "  " << r << " = llvm.icmp \"ne\" " << isP << ", " << z32 << " : i32\n";
    std::string lprop = nl(), lok = nl();
    fn_ << "  llvm.cond_br " << r << ", ^" << lprop << ", ^" << lok << "\n";
    fn_ << "^" << lprop << ":\n";
    terminated_ = false;
    emitPendingDefers();
    fn_ << "  a.runtime.call \"a_promote\"(" << t
         << ") {signature = \"(i64) -> ()\"} : (i64) -> ()\n";
    emitReturn(t);
    fn_ << "^" << lok << ":\n";
    terminated_ = false;
    return t;
  }

  // Emits pattern test; returns i1 SSA name. Binds capture names on success
  // is NOT done here (done in arm body scope). Returns "" on unsupported.
  std::string patternCond(const Pattern& pat, const std::string& subj) {
    switch (pat.kind) {
      case Pattern::Kind::Wildcard: {
        std::string one = nv();
        fn_ << "  " << one << " = llvm.mlir.constant(true) : i1\n";
        return one;
      }
      case Pattern::Kind::Binding: {
        std::string one = nv();
        fn_ << "  " << one << " = llvm.mlir.constant(true) : i1\n";
        bindLocal(pat.name, subj);
        return one;
      }
      case Pattern::Kind::Literal: {
        if (!pat.value) return "";
        std::string lv = evalExpr(*pat.value);
        std::string eq = callI64("a_eq_fast", {subj, lv});
        // a_eq_slow returns aval bool (A_TRUE/A_FALSE) — compare to A_TRUE
        std::string at = c64(kAvalTag | 0x6);
        std::string r = nv();
        fn_ << "  " << r << " = llvm.icmp \"eq\" " << eq << ", " << at << " : i64\n";
        return r;
      }
      case Pattern::Kind::Range: {
        if (!pat.rangeStart || !pat.rangeEnd) return "";
        std::string lo = evalExpr(*pat.rangeStart);
        std::string hi = evalExpr(*pat.rangeEnd);
        std::string ge = callI64("a_ge_fast", {subj, lo});
        std::string le = callI64("a_le_fast", {subj, hi});
        std::string at = c64(kAvalTag | 0x6);
        std::string g = nv(), l = nv(), r = nv();
        fn_ << "  " << g << " = llvm.icmp \"eq\" " << ge << ", " << at << " : i64\n";
        fn_ << "  " << l << " = llvm.icmp \"eq\" " << le << ", " << at << " : i64\n";
        fn_ << "  " << r << " = llvm.mlir.constant(true) : i1\n";
        // and
        std::string rr = nv();
        fn_ << "  " << rr << " = llvm.and " << g << ", " << l << " : i1\n";
        (void)r;
        return rr;
      }
      case Pattern::Kind::Variant: {
        // resolve ctor chain -> variant info
        std::vector<std::string> parts = flattenField(pat.ctor.get());
        const MlVariant* mv = findVariant(parts);
        if (!mv) {
          // unresolvable: whole-value equality against ctor expr
          if (!pat.ctor) return "";
          std::string cv = evalExpr(*pat.ctor);
          std::string eq = callI64("a_eq_fast", {subj, cv});
          std::string at = c64(kAvalTag | 0x6);
          std::string r = nv();
          fn_ << "  " << r << " = llvm.icmp \"eq\" " << eq << ", " << at << " : i64\n";
          return r;
        }
        if (!mv->algebraic) {
          // simple variant: compare whole values
          std::vector<std::string> dummy;
          std::string cv = variantValue(*mv, parts.back(), nullptr);
          std::string eq = callI64("a_eq_fast", {subj, cv});
          std::string at = c64(kAvalTag | 0x6);
          std::string r = nv();
          fn_ << "  " << r << " = llvm.icmp \"eq\" " << eq << ", " << at << " : i64\n";
          return r;
        }
        // algebraic: subj.__tag == tag AND payload subpatterns
        std::vector<std::string> conds;
        {
          std::string tagV = callI64("a_dict_get",
              {subj, stringLiteralAval("__tag"), c64(kAvalTag | 0x2)});
          std::string eq = callI64("a_eq_fast", {tagV, avalInt(mv->tag)});
          std::string at = c64(kAvalTag | 0x6);
          std::string r = nv();
          fn_ << "  " << r << " = llvm.icmp \"eq\" " << eq << ", " << at << " : i64\n";
          conds.push_back(r);
        }
        for (size_t i = 0; i < pat.subpatterns.size() && i < pat.variantFields.size(); ++i) {
          std::string fv = callI64("a_dict_get",
              {subj, stringLiteralAval(pat.variantFields[i]), c64(kAvalTag | 0x2)});
          std::string sc = patternCond(pat.subpatterns[i], fv);
          if (sc.empty()) return "";
          conds.push_back(sc);
        }
        // AND all conds
        std::string acc = conds[0];
        for (size_t i = 1; i < conds.size(); ++i) {
          std::string r = nv();
          fn_ << "  " << r << " = llvm.and " << acc << ", " << conds[i] << " : i1\n";
          acc = r;
        }
        return acc;
      }
      case Pattern::Kind::Tuple: {
        std::vector<std::string> conds;
        for (size_t i = 0; i < pat.subpatterns.size(); ++i) {
          std::string el = callI64("a_getitem", {subj, avalInt((std::int64_t)i)});
          std::string sc = patternCond(pat.subpatterns[i], el);
          if (sc.empty()) return "";
          conds.push_back(sc);
        }
        if (conds.empty()) {
          std::string one = nv();
          fn_ << "  " << one << " = llvm.mlir.constant(true) : i1\n";
          return one;
        }
        std::string acc = conds[0];
        for (size_t i = 1; i < conds.size(); ++i) {
          std::string r = nv();
          fn_ << "  " << r << " = llvm.and " << acc << ", " << conds[i] << " : i1\n";
          acc = r;
        }
        return acc;
      }
      default:
        fail("match pattern kind not supported by the mlir backend yet");
        return "";
    }
  }

  std::string evalMatch(const MatchExpr& m) {
    std::string slot = allocaI64();
    std::string subj = evalExpr(*m.subject);
    std::string lmerge = nl();
    for (size_t ai = 0; ai < m.arms.size(); ++ai) {
      const MatchArm& arm = m.arms[ai];
      std::string lbody = nl(), lnext = nl();
      // test in current block
      std::string cond = patternCond(arm.pattern, subj);
      if (cond.empty()) return "";
      fn_ << "  llvm.cond_br " << cond << ", ^" << lbody << ", ^" << lnext << "\n";
      // body block
      fn_ << "^" << lbody << ":\n";
      terminated_ = false;
      pushScope();
      if (arm.guard) {
        TypedVal gtv = evalExprT(*arm.guard);
        std::string gb = truthyT(gtv);
        std::string ldo = nl(), lskip = nl();
        fn_ << "  llvm.cond_br " << gb << ", ^" << ldo << ", ^" << lskip << "\n";
        fn_ << "^" << ldo << ":\n";
        terminated_ = false;
        {
          std::string rv = evalExpr(*arm.result);
          store(slot, rv);
        }
        if (!terminated_) fn_ << "  llvm.br ^" << lmerge << "\n";
        fn_ << "^" << lskip << ":\n";
        terminated_ = false;
        fn_ << "  llvm.br ^" << lnext << "\n";
      } else {
        {
          std::string rv = evalExpr(*arm.result);
          store(slot, rv);
        }
        if (!terminated_) fn_ << "  llvm.br ^" << lmerge << "\n";
      }
      popScope();
      // next-arm test continues here
      fn_ << "^" << lnext << ":\n";
      terminated_ = false;
    }
    // no arm matched -> None (approximation)
    { std::string kn = c64(kAvalTag | 0x2); store(slot, kn); }
    if (!terminated_) fn_ << "  llvm.br ^" << lmerge << "\n";
    fn_ << "^" << lmerge << ":\n";
    terminated_ = false;
    return load(slot);
  }

  // Build algebraic variant dict {__tag,__name[,payload fields]} or
  // integer value for simple enums. Returns "" if not a variant ref.
  std::string variantValue(const MlVariant& mv, const std::string& vname,
                           const std::vector<std::string>* payload) {
    if (!mv.algebraic) return avalInt(mv.value);
    std::string d = callI64("a_dict_new", {});
    callI64("a_dict_set", {d, stringLiteralAval("__tag"), avalInt(mv.tag)});
    callI64("a_dict_set", {d, stringLiteralAval("__name"), stringLiteralAval(vname)});
    if (payload) {
      size_t n = std::min(payload->size(), mv.payloadFields.size());
      for (size_t i = 0; i < n; ++i)
        callI64("a_dict_set", {d, stringLiteralAval(mv.payloadFields[i]), (*payload)[i]});
    }
    return d;
  }
  // Resolve "Enum.Variant" (2-part) or "mod.Enum.Variant" field chains.
  const MlVariant* findVariant(const std::vector<std::string>& parts) {
    if (parts.size() == 2) {
      auto it = enumVariants_.find(parts[0] + "." + parts[1]);
      return it == enumVariants_.end() ? nullptr : &it->second;
    }
    if (parts.size() >= 3) {
      // last two parts are Enum.Variant
      std::string key = parts[parts.size() - 2] + "." + parts.back();
      auto it = enumVariants_.find(key);
      return it == enumVariants_.end() ? nullptr : &it->second;
    }
    return nullptr;
  }
  std::vector<std::string> flattenField(const Expr* e) {
    std::vector<std::string> parts;
    while (e && e->kind == ExprKind::Field) {
      const FieldExpr& f = *static_cast<const FieldExpr*>(e);
      parts.push_back(f.field);
      e = f.object.get();
    }
    if (e && e->kind == ExprKind::Ident)
      parts.push_back(static_cast<const IdentExpr*>(e)->name);
    std::reverse(parts.begin(), parts.end());
    return parts;
  }

  // obj?.field: None -> None; else unwrap Some, getattr, re-wrap Some
  // unless field is itself optional. Mirrors LlvmEmitter::evalSafeNav.
  std::string evalSafeNav(const SafeNavExpr& x) {
    std::string slot = allocaI64();
    std::string kn = c64(kAvalTag | 0x2);
    std::string obj = evalExpr(*x.object);
    std::string isNone = nv();
    fn_ << "  " << isNone << " = llvm.icmp \"eq\" " << obj << ", " << kn << " : i64\n";
    std::string lnone = nl(), lget = nl(), lmerge = nl();
    fn_ << "  llvm.cond_br " << isNone << ", ^" << lnone << ", ^" << lget << "\n";
    fn_ << "^" << lnone << ":\n";
    terminated_ = false;
    store(slot, kn);
    fn_ << "  llvm.br ^" << lmerge << "\n";
    fn_ << "^" << lget << ":\n";
    terminated_ = false;
    pushScope();
    {
      std::string inner = callI64("a_unwrap", {obj});
      std::string fv = callI64T("a_getattr",
          {{"i64", inner}, {"!llvm.ptr", cstrPtr(x.field)}});
      if (x.fieldOptional) {
        store(slot, fv);
        fn_ << "  llvm.br ^" << lmerge << "\n";
      } else {
        // fv==None -> None; is_option(fv) -> fv; else Some(fv)
        std::string fn2 = nv();
        fn_ << "  " << fn2 << " = llvm.icmp \"eq\" " << fv << ", " << kn << " : i64\n";
        std::string lno2 = nl(), lopt = nl(), lwrap = nl();
        fn_ << "  llvm.cond_br " << fn2 << ", ^" << lno2 << ", ^" << lopt << "\n";
        fn_ << "^" << lno2 << ":\n";
        terminated_ = false;
        store(slot, kn);
        fn_ << "  llvm.br ^" << lmerge << "\n";
        fn_ << "^" << lopt << ":\n";
        terminated_ = false;
        std::string isOpt = callI32T("a_is_option", {{"i64", fv}});
        std::string z32 = nv();
        fn_ << "  " << z32 << " = llvm.mlir.constant(0 : i32) : i32\n";
        std::string isPc = nv();
        fn_ << "  " << isPc << " = llvm.icmp \"ne\" " << isOpt << ", " << z32 << " : i32\n";
        std::string lpassthrough = nl(), lmk = nl();
        fn_ << "  llvm.cond_br " << isPc << ", ^" << lpassthrough << ", ^" << lmk << "\n";
        fn_ << "^" << lpassthrough << ":\n";
        terminated_ = false;
        store(slot, fv);
        fn_ << "  llvm.br ^" << lmerge << "\n";
        fn_ << "^" << lmk << ":\n";
        terminated_ = false;
        std::string sv = callI64("a_some_new", {fv});
        store(slot, sv);
        fn_ << "  llvm.br ^" << lmerge << "\n";
      }
    }
    popScope();
    fn_ << "^" << lmerge << ":\n";
    terminated_ = false;
    return load(slot);
  }

  // fn(args) => body: snapshot-capture visible locals into a closure env,
  // return a fnon value. Mirrors LlvmEmitter::evalLambda/emitLambdaFn.
  std::string evalLambda(const LambdaExpr& x) {
    std::set<std::string> caps;  // captured names, sorted
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
      for (auto& kv : *it)
        // global shadows are not locals: the lambda must keep reading the
        // live global (globals were never captured before shadows existed).
        if (!caps.count(kv.first) && kv.second.shadowSym.empty())
          caps.insert(kv.first);
    PendingLambda pl;
    pl.expr = &x;
    pl.cname = privPrefix() + "lam_" + std::to_string(lamCounter_++);
    pl.captures.assign(caps.begin(), caps.end());
    pl.moduleId = curModuleId_;
    pendingLambdas_.push_back(pl);
    std::string env = callI64("a_closure_env_new", {c64((std::int64_t)pl.captures.size())});
    for (size_t i = 0; i < pl.captures.size(); ++i) {
      // bindingValue re-boxes Sema-typed scalars: their slot holds a raw
      // unboxed i64/f64, which the lambda body would read back as a garbage
      // aval.
      bool isGlobal = false;
      std::string cv = bindingValue(pl.captures[i], isGlobal);
      callI64("a_env_set", {env, c64((std::int64_t)i), cv});
    }
    // fnon(ptrtoint(@lam), env, "<lambda>")
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << pl.cname << " : !llvm.ptr\n";
    std::string fp = nv();
    fn_ << "  " << fp << " = llvm.ptrtoint " << r << " : !llvm.ptr to i64\n";
    std::string nm = cstrPtr("<lambda>");
    return callI64T("a_fnon_new", {{"i64", fp}, {"i64", env}, {"!llvm.ptr", nm}});
  }

  // ---- auto-parfor ----
  // pfDenyName/parforEnabled live in mlir_util.hpp (shared with the boxed
  // llvm-dialect emitter).
  //
  // A `for x in range(...)` is parallelized only when its body can park a
  // worker (sleep/yield, directly or through a user function). Fibers are
  // cooperative coroutines on ONE OS thread: overlapping blocking work is
  // the only thing a parfor can win. Compute-bound bodies gain nothing and
  // measure 6-9% slower in parfor (extra fiber stacks + GC scan per
  // collection), so they keep the exact serial loop, and a loop nested in
  // another loop is never parallelized.
  //
  // The parent hands each worker its own contiguous (start, stop, step)
  // block as plain integers; the index is never materialized as a boxed
  // aval in the parent (the previous chunk-list design built one boxed index
  // per iteration plus a closure env of them, which cost 60-140x the serial
  // loop).

  // name resolves to a binding that would be shared under capture
  bool pfOuterBinding(const std::string& name) {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
      if (it->count(name)) return true;
    return !globalSymFor(name).empty() || fnCnames_.count(name);
  }
  bool pfExprOk(const Expr* e) {
    if (!e) return true;
    switch (e->kind) {
      case ExprKind::IntLit: case ExprKind::FloatLit: case ExprKind::BoolLit:
      case ExprKind::CharLit: case ExprKind::StringLit: case ExprKind::Ident:
        return true;
      case ExprKind::Unary: return pfExprOk(static_cast<const UnaryExpr*>(e)->operand.get());
      case ExprKind::Binary: {
        const auto& b = *static_cast<const BinaryExpr*>(e);
        return pfExprOk(b.lhs.get()) && pfExprOk(b.rhs.get());
      }
      case ExprKind::Call: {
        const auto& c = *static_cast<const CallExpr*>(e);
        if (c.callee->kind == ExprKind::Ident) {
          if (pfDenyName(static_cast<const IdentExpr*>(c.callee.get())->name)) return false;
        } else if (c.callee->kind == ExprKind::Field) {
          const FieldExpr& f = *static_cast<const FieldExpr*>(c.callee.get());
          if (pfDenyName(f.field)) return false;
          if (!pfExprOk(f.object.get())) return false;
        } else if (!pfExprOk(c.callee.get())) return false;
        for (const CallArg& a : c.args) if (!pfExprOk(a.value.get())) return false;
        return true;
      }
      case ExprKind::Index: {
        const auto& x = *static_cast<const IndexExpr*>(e);
        return pfExprOk(x.object.get()) && pfExprOk(x.index.get());
      }
      case ExprKind::Slice: {
        const auto& x = *static_cast<const SliceExpr*>(e);
        return pfExprOk(x.object.get()) && pfExprOk(x.start.get()) &&
               pfExprOk(x.end.get()) && pfExprOk(x.step.get());
      }
      case ExprKind::Field: return pfExprOk(static_cast<const FieldExpr*>(e)->object.get());
      case ExprKind::SafeNav: return pfExprOk(static_cast<const SafeNavExpr*>(e)->object.get());
      case ExprKind::ArrayLit:
        for (const ExprPtr& el : static_cast<const ArrayLitExpr*>(e)->elements)
          if (!pfExprOk(el.get())) return false;
        return true;
      case ExprKind::Tuple:
        for (const ExprPtr& el : static_cast<const TupleExpr*>(e)->elements)
          if (!pfExprOk(el.get())) return false;
        return true;
      case ExprKind::MapLit:
        for (const auto& kv : static_cast<const MapLitExpr*>(e)->entries)
          if (!pfExprOk(kv.first.get()) || !pfExprOk(kv.second.get())) return false;
        return true;
      case ExprKind::SetLit:
        for (const ExprPtr& el : static_cast<const SetLitExpr*>(e)->elements)
          if (!pfExprOk(el.get())) return false;
        return true;
      case ExprKind::Range: {
        const auto& x = *static_cast<const RangeExpr*>(e);
        return pfExprOk(x.start.get()) && pfExprOk(x.end.get()) && pfExprOk(x.step.get());
      }
      case ExprKind::Ternary: {
        const auto& x = *static_cast<const TernaryExpr*>(e);
        return pfExprOk(x.cond.get()) && pfExprOk(x.thenValue.get()) && pfExprOk(x.elseValue.get());
      }
      case ExprKind::Comprehension: {
        const auto& x = *static_cast<const ComprehensionExpr*>(e);
        return pfExprOk(x.iterable.get()) && pfExprOk(x.element.get()) &&
               (!x.condition || pfExprOk(x.condition.get()));
      }
      default: return false;
    }
  }
  bool pfStmtOk(const Stmt* st, const std::string& loopVar) {
    if (!st) return true;
    switch (st->kind) {
      case StmtKind::Let: {
        const auto& l = *static_cast<const LetStmt*>(st);
        return !l.init || pfExprOk(l.init.get());
      }
      case StmtKind::Destructure: {
        const auto& d = *static_cast<const DestructureStmt*>(st);
        return !d.value || pfExprOk(d.value.get());
      }
      case StmtKind::Assign: {
        const auto& a = *static_cast<const AssignStmt*>(st);
        const Expr* t = a.target.get();
        if (t->kind == ExprKind::Ident) {
          if (pfOuterBinding(static_cast<const IdentExpr*>(t)->name)) return false;
        } else if (t->kind == ExprKind::Index) {
          const auto& ix = *static_cast<const IndexExpr*>(t);
          bool disjoint = ix.index->kind == ExprKind::Ident &&
              static_cast<const IdentExpr*>(ix.index.get())->name == loopVar;
          bool localBase = ix.object->kind == ExprKind::Ident &&
              !pfOuterBinding(static_cast<const IdentExpr*>(ix.object.get())->name);
          if (!disjoint && !localBase) return false;
          if (!pfExprOk(ix.object.get()) || !pfExprOk(ix.index.get())) return false;
        } else return false;
        return pfExprOk(a.value.get());
      }
      case StmtKind::Expr:
        return pfExprOk(static_cast<const ExprStmt*>(st)->expr.get());
      case StmtKind::If: {
        const auto& f = *static_cast<const IfStmt*>(st);
        for (const auto& br : f.branches) {
          if (!pfExprOk(br.cond.get())) return false;
          for (const StmtPtr& b : br.body) if (!pfStmtOk(b.get(), loopVar)) return false;
        }
        for (const StmtPtr& b : f.elseBody) if (!pfStmtOk(b.get(), loopVar)) return false;
        return true;
      }
      default: return false;
    }
  }

  // Builtins that park the running fiber (the runtime name and the A-level
  // builtin both appear as call targets here).
  static bool pfBlockingName(const std::string& n) {
    return n == "sleep" || n == "yield";
  }
  // Does `fn` (transitively) park a worker? Memoized per candidate body; a
  // call cycle counts as non-blocking, so the loop conservatively stays
  // serial.
  bool pfFnMayBlock(const FnDecl* fn) {
    if (!fn) return false;
    auto memo = pfBlockMemo_.find(fn);
    if (memo != pfBlockMemo_.end()) return memo->second;
    if (!pfBlockStack_.insert(fn).second) return false;
    bool r = pfBlocksBody(fn->body);
    pfBlockStack_.erase(fn);
    pfBlockMemo_[fn] = r;
    return r;
  }
  // Can anything reachable from `e` park the fiber (sleep/yield, directly or
  // through a user function)? Only such a body can get faster in parallel.
  bool pfBlocksExpr(const Expr* e) {
    if (!e) return false;
    switch (e->kind) {
      case ExprKind::Call: {
        const auto& c = *static_cast<const CallExpr*>(e);
        if (c.callee && c.callee->kind == ExprKind::Ident &&
            pfBlockingName(static_cast<const IdentExpr*>(c.callee.get())->name))
          return true;
        if (pfFnMayBlock(resolveCallFn(c))) return true;
        if (pfBlocksExpr(c.callee.get())) return true;
        for (const CallArg& a : c.args) if (pfBlocksExpr(a.value.get())) return true;
        return false;
      }
      case ExprKind::Unary:
        return pfBlocksExpr(static_cast<const UnaryExpr*>(e)->operand.get());
      case ExprKind::Binary: {
        const auto& b = *static_cast<const BinaryExpr*>(e);
        return pfBlocksExpr(b.lhs.get()) || pfBlocksExpr(b.rhs.get());
      }
      case ExprKind::Index: {
        const auto& x = *static_cast<const IndexExpr*>(e);
        return pfBlocksExpr(x.object.get()) || pfBlocksExpr(x.index.get());
      }
      case ExprKind::Slice: {
        const auto& x = *static_cast<const SliceExpr*>(e);
        return pfBlocksExpr(x.object.get()) || pfBlocksExpr(x.start.get()) ||
               pfBlocksExpr(x.end.get()) || pfBlocksExpr(x.step.get());
      }
      case ExprKind::Field:
        return pfBlocksExpr(static_cast<const FieldExpr*>(e)->object.get());
      case ExprKind::SafeNav:
        return pfBlocksExpr(static_cast<const SafeNavExpr*>(e)->object.get());
      case ExprKind::ArrayLit:
        for (const ExprPtr& el : static_cast<const ArrayLitExpr*>(e)->elements)
          if (pfBlocksExpr(el.get())) return true;
        return false;
      case ExprKind::Tuple:
        for (const ExprPtr& el : static_cast<const TupleExpr*>(e)->elements)
          if (pfBlocksExpr(el.get())) return true;
        return false;
      case ExprKind::MapLit:
        for (const auto& kv : static_cast<const MapLitExpr*>(e)->entries)
          if (pfBlocksExpr(kv.first.get()) || pfBlocksExpr(kv.second.get())) return true;
        return false;
      case ExprKind::SetLit:
        for (const ExprPtr& el : static_cast<const SetLitExpr*>(e)->elements)
          if (pfBlocksExpr(el.get())) return true;
        return false;
      case ExprKind::Range: {
        const auto& x = *static_cast<const RangeExpr*>(e);
        return pfBlocksExpr(x.start.get()) || pfBlocksExpr(x.end.get()) ||
               pfBlocksExpr(x.step.get());
      }
      case ExprKind::Ternary: {
        const auto& x = *static_cast<const TernaryExpr*>(e);
        return pfBlocksExpr(x.cond.get()) || pfBlocksExpr(x.thenValue.get()) ||
               pfBlocksExpr(x.elseValue.get());
      }
      case ExprKind::Comprehension: {
        const auto& x = *static_cast<const ComprehensionExpr*>(e);
        return pfBlocksExpr(x.iterable.get()) || pfBlocksExpr(x.element.get()) ||
               (x.condition && pfBlocksExpr(x.condition.get()));
      }
      default: return false;
    }
  }
  bool pfBlocksStmt(const Stmt* st) {
    if (!st) return false;
    switch (st->kind) {
      case StmtKind::Let:
        return pfBlocksExpr(static_cast<const LetStmt*>(st)->init.get());
      case StmtKind::Destructure:
        return pfBlocksExpr(static_cast<const DestructureStmt*>(st)->value.get());
      case StmtKind::Assign: {
        const auto& a = *static_cast<const AssignStmt*>(st);
        return pfBlocksExpr(a.value.get()) || pfBlocksExpr(a.target.get());
      }
      case StmtKind::Expr:
        return pfBlocksExpr(static_cast<const ExprStmt*>(st)->expr.get());
      case StmtKind::If: {
        const auto& f = *static_cast<const IfStmt*>(st);
        for (const auto& br : f.branches) {
          if (pfBlocksExpr(br.cond.get())) return true;
          for (const StmtPtr& b : br.body) if (pfBlocksStmt(b.get())) return true;
        }
        for (const StmtPtr& b : f.elseBody) if (pfBlocksStmt(b.get())) return true;
        return false;
      }
      default: return false;
    }
  }
  bool pfBlocksBody(const std::vector<StmtPtr>& body) {
    for (const StmtPtr& b : body)
      if (pfBlocksStmt(b.get())) return true;
    return false;
  }

  // Structural test only (no emission): is `it` a plain range loop whose
  // (lo, hi, step) we can take as raw i64 bounds? Mirrors rangeCallBounds +
  // emitForRange; a user shadow named `range` keeps serial semantics.
  static bool pfRangeShape(const Expr* it) {
    if (!it) return false;
    if (it->kind == ExprKind::Range) return true;
    if (it->kind != ExprKind::Call) return false;
    const auto& c = *static_cast<const CallExpr*>(it);
    if (!c.calleeIsBuiltin || c.calleeBuiltin != "range") return false;
    if (c.args.empty() || c.args.size() > 3) return false;
    for (const CallArg& a : c.args) if (!a.name.empty()) return false;
    return true;
  }
  // Emit the raw i64 bounds for a range loop (same evaluation order and
  // panics as emitForRange/bi_range).
  bool pfRangeBounds(const ForStmt& s, std::string& lo, std::string& hi,
                     std::string& st, bool& unit) {
    const Expr* it = s.iterable.get();
    if (it && it->kind == ExprKind::Range) {
      const auto& r = *static_cast<const RangeExpr*>(it);
      lo = callI64("a_range_bound", {evalExpr(*r.start), c64(0)});
      hi = callI64("a_range_bound", {evalExpr(*r.end), c64(0)});
      unit = !r.step || isUnitStepLit(r.step.get());
      st = r.step ? callI64("a_range_bound", {evalExpr(*r.step), c64(1)})
                  : c64(1);
      return true;
    }
    if (!pfRangeShape(it)) return false;
    return rangeCallBounds(*static_cast<const CallExpr*>(it), lo, hi, st, unit);
  }

  bool parforEligible(const ForStmt& s) {
    if (!parforEnabled() || !inFnBody_ || s.body.empty()) return false;
    // Nested loops stay serial: a parfor'd inner loop re-spawns its workers
    // on every outer iteration, which always costs more than the serial
    // loop it replaces.
    if (loopNestDepth_ > 0) return false;
    if (!pfRangeShape(s.iterable.get())) return false;
    for (const StmtPtr& b : s.body) if (!pfStmtOk(b.get(), s.var)) return false;
    // Only a body that can block gets faster in parallel.
    pfBlockMemo_.clear();
    pfBlockStack_.clear();
    return pfBlocksBody(s.body);
  }

  void emitForParfor(const ForStmt& s) {
    std::string lo, hi, st; bool unit = false;
    if (!pfRangeBounds(s, lo, hi, st, unit)) { emitForSerial(s); return; }

    // capture visible locals as avals (same rule as evalLambda)
    std::set<std::string> caps;
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it)
      for (auto& kv : *it)
        if (!caps.count(kv.first) && kv.second.shadowSym.empty())
          caps.insert(kv.first);
    PendingParfor pf;
    pf.stmt = &s;
    pf.cname = privPrefix() + "pf_" + std::to_string(parforCounter_++);
    pf.capNames.assign(caps.begin(), caps.end());
    pf.moduleId = curModuleId_;
    pf.unitStep = unit;
    pendingParfors_.push_back(pf);

    std::string env = callI64("a_closure_env_new", {c64((std::int64_t)pf.capNames.size())});
    for (size_t i = 0; i < pf.capNames.size(); ++i) {
      bool isGlobal = false;
      // bindingValue re-boxes Sema-typed scalars: a raw unboxed i64 in the
      // env would be read back as a garbage aval by the worker.
      std::string cv = bindingValue(pf.capNames[i], isGlobal);
      callI64("a_env_set", {env, c64((std::int64_t)i), cv});
    }
    // fnon(ptrtoint(@pf), env, "<parfor>")
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << pf.cname << " : !llvm.ptr\n";
    std::string fp = nv();
    fn_ << "  " << fp << " = llvm.ptrtoint " << r << " : !llvm.ptr to i64\n";
    std::string nm = cstrPtr("<parfor>");
    std::string fnval = callI64T("a_fnon_new",
        {{"i64", fp}, {"i64", env}, {"!llvm.ptr", nm}});
    std::string fnSlot = allocaI64();
    pin(fnSlot);
    store(fnSlot, fnval);

    // trip = exact iteration count. An empty range (or a zero step, which
    // the serial path must panic on) takes the serial branch; every other
    // trip is worth overlapping because the body parks its worker.
    std::string trip = callI64("a_parfor_trip", {lo, hi, st});
    std::string small = nv();
    {
      std::string one = c64(1);
      fn_ << "  " << small << " = llvm.icmp \"slt\" " << trip << ", " << one
          << " : i64\n";
    }
    std::string lser = nl(), lpar = nl(), ldone = nl();
    fn_ << "  llvm.cond_br " << small << ", ^" << lser << ", ^" << lpar << "\n";

    fn_ << "^" << lser << ":\n";
    terminated_ = false;
    emitCountedLoop(s, lo, hi, st, unit);
    if (!terminated_) fn_ << "  llvm.br ^" << ldone << "\n";

    fn_ << "^" << lpar << ":\n";
    terminated_ = false;
    // One worker per contiguous block: worker w owns the items
    // [w*per, (w+1)*per) of the range, so its walk is the serial loop over
    // a slice of it (no index list, no strided cache pattern). The parent
    // still only hands out (start, stop, step).
    std::string nw = callI64("a_parfor_workers", {trip, c64(1)});
    std::string per = nv(), perR = nv(), perNZ = nv(), perUp = nv();
    {
      std::string one = c64(1), zero = c64(0);
      fn_ << "  " << per << " = llvm.sdiv " << trip << ", " << nw << " : i64\n";
      fn_ << "  " << perR << " = llvm.srem " << trip << ", " << nw << " : i64\n";
      fn_ << "  " << perNZ << " = llvm.icmp \"ne\" " << perR << ", " << zero
          << " : i64\n";
      std::string zx = nv();
      fn_ << "  " << zx << " = llvm.zext " << perNZ << " : i1 to i64\n";
      fn_ << "  " << perUp << " = llvm.add " << per << ", " << zx << " : i64\n";
    }
    std::string hsSlot = allocaI64();
    pin(hsSlot);
    store(hsSlot, callI64T("a_list_new", {{"i64", c64(0)}, {"!llvm.ptr", nullPtr()}}));
    std::string argArr = allocaArr(3);
    std::string wSlot = allocaI64();
    store(wSlot, c64(0));
    std::string lw = nl(), lws = nl(), lwe = nl();
    fn_ << "  llvm.br ^" << lw << "\n";
    fn_ << "^" << lw << ":\n";
    terminated_ = false;
    {
      std::string w = load(wSlot);
      std::string more = nv();
      fn_ << "  " << more << " = llvm.icmp \"slt\" " << w << ", " << nw << " : i64\n";
      fn_ << "  llvm.cond_br " << more << ", ^" << lws << ", ^" << lwe << "\n";
    }
    fn_ << "^" << lws << ":\n";
    terminated_ = false;
    {
      std::string w = load(wSlot);
      std::string off = nv(), startOff = nv(), start = nv(), wend = nv();
      std::string endOff = nv(), end = nv(), pos = nv(), lt = nv(), gt = nv();
      std::string endLo = nv(), endHi = nv(), stop = nv();
      fn_ << "  " << off << " = llvm.mul " << w << ", " << perUp << " : i64\n";
      fn_ << "  " << startOff << " = llvm.mul " << off << ", " << st << " : i64\n";
      fn_ << "  " << start << " = llvm.add " << lo << ", " << startOff << " : i64\n";
      {
        std::string zero = c64(0);
        fn_ << "  " << wend << " = llvm.add " << off << ", " << perUp << " : i64\n";
        fn_ << "  " << endOff << " = llvm.mul " << wend << ", " << st << " : i64\n";
        fn_ << "  " << end << " = llvm.add " << lo << ", " << endOff << " : i64\n";
        fn_ << "  " << pos << " = llvm.icmp \"sgt\" " << st << ", " << zero << " : i64\n";
        fn_ << "  " << lt << " = llvm.icmp \"slt\" " << end << ", " << hi << " : i64\n";
        fn_ << "  " << gt << " = llvm.icmp \"sgt\" " << end << ", " << hi << " : i64\n";
        fn_ << "  " << endLo << " = llvm.select " << lt << ", " << end << ", " << hi
            << " : i1, i64\n";
        fn_ << "  " << endHi << " = llvm.select " << gt << ", " << end << ", " << hi
            << " : i1, i64\n";
        fn_ << "  " << stop << " = llvm.select " << pos << ", " << endLo << ", " << endHi
            << " : i1, i64\n";
      }
      // worker args: start, stop, step. Boxed once per worker (not per
      // element) because the fiber ABI carries avals through GC scans.
      storeIdx(argArr, c64(0), callI64("a_boxint_fast", {start}));
      storeIdx(argArr, c64(1), callI64("a_boxint_fast", {stop}));
      storeIdx(argArr, c64(2), callI64("a_boxint_fast", {st}));
      std::string h = callI64T("a_fib_spawn_handle",
          {{"i64", load(fnSlot)}, {"i64", c64(3)}, {"!llvm.ptr", argArr}});
      callI64("a_list_append", {load(hsSlot), h});
      std::string w1 = nv();
      { std::string one = c64(1);
        fn_ << "  " << w1 << " = llvm.add " << w << ", " << one << " : i64\n"; }
      store(wSlot, w1);
    }
    fn_ << "  llvm.br ^" << lw << "\n";
    fn_ << "^" << lwe << ":\n";
    terminated_ = false;

    // join loop: for h in hs: a_fib_join_handle(h)
    std::string it2 = callI64("a_iter_new", {load(hsSlot)});
    std::string it2Slot = allocaI64(); pin(it2Slot); store(it2Slot, it2);
    std::string h2 = nl(), b2 = nl(), e2 = nl();
    fn_ << "  llvm.br ^" << h2 << "\n";
    fn_ << "^" << h2 << ":\n";
    terminated_ = false;
    {
      std::string itv = load(it2Slot);
      std::string is2 = itemSlotTmp2();
      std::string nx = callI64T("a_iter_next",
          {{"i64", itv}, {"!llvm.ptr", gepIdx(is2, c64(0))}});
      std::string zero = c64(0);
      std::string bb = nv();
      fn_ << "  " << bb << " = llvm.icmp \"ne\" " << nx << ", " << zero << " : i64\n";
      fn_ << "  llvm.cond_br " << bb << ", ^" << b2 << ", ^" << e2 << "\n";
    }
    fn_ << "^" << b2 << ":\n";
    terminated_ = false;
    {
      std::string hv = load(itemSlotTmp2());
      callI64("a_fib_join_handle", {hv});
    }
    if (!terminated_) fn_ << "  llvm.br ^" << h2 << "\n";
    fn_ << "^" << e2 << ":\n";
    terminated_ = false;
    fn_ << "  llvm.br ^" << ldone << "\n";

    fn_ << "^" << ldone << ":\n";
    terminated_ = false;
  }

  std::string itemSlotTmp() {
    if (itemSlot_ == "") itemSlot_ = allocaI64();
    return itemSlot_;
  }
  std::string itemSlotTmp2() {
    if (itemSlot2_ == "") itemSlot2_ = allocaI64();
    return itemSlot2_;
  }
  void storeIdx(const std::string& arr, const std::string& idx, const std::string& v) {
    std::string p = gepIdx(arr, idx);
    store(p, v);
  }
  std::string itemSlot_, itemSlot2_;

  // parfor worker: env = argv[0], argv[1..3] = start, stop, step of its
  // contiguous block. It runs that block as an ordinary counted loop,
  // exactly like the serial path would; nested loops are not re-parallelized
  // (loopNestDepth_ = 1).
  void emitParforFn(const PendingParfor& pf) {
    const ForStmt& x = *pf.stmt;
    FnDecl dummy;
    dummy.moduleId = pf.moduleId;
    beginFunction(pf.cname, &dummy);
    loopNestDepth_ = 1;
    // env = argv[0]
    std::string env = load(gepIdx("%argv", c64(0)));
    // captures -> locals
    for (size_t i = 0; i < pf.capNames.size(); ++i) {
      std::string cv = callI64("a_env_get", {env, c64((std::int64_t)i)});
      bindLocal(pf.capNames[i], cv);
    }
    std::string start = callI64("a_unboxint_fast", {load(gepIdx("%argv", c64(1)))});
    std::string stop = callI64("a_unboxint_fast", {load(gepIdx("%argv", c64(2)))});
    std::string step = callI64("a_unboxint_fast", {load(gepIdx("%argv", c64(3)))});
    inFnBody_ = true; inUserFn_ = true;
    emitCountedLoop(x, start, stop, step, pf.unitStep);
    inFnBody_ = false; inUserFn_ = false;
    emitPendingDefers();
    std::string kn = c64(kAvalTag | 0x2);
    emitReturn(kn);
    fn_ << "}\n\n";
    flushFunction();
  }

  void emitLambdas() {
    while (!failed_ && !pendingLambdas_.empty()) {
      PendingLambda pl = pendingLambdas_.back();
      pendingLambdas_.pop_back();
      if (emitOnlyModule_ >= 0 && pl.moduleId != emitOnlyModule_) continue;
      const LambdaExpr& x = *pl.expr;
      FnDecl dummy;
      dummy.moduleId = pl.moduleId;
      beginFunction(pl.cname, &dummy);
      // env = argv[0]
      std::string env = load(gepIdx("%argv", c64(0)));
      // captures -> locals
      for (size_t i = 0; i < pl.captures.size(); ++i) {
        std::string cv = callI64("a_env_get", {env, c64((std::int64_t)i)});
        bindLocal(pl.captures[i], cv);
      }
      // params -> argv[i+1]
      for (size_t i = 0; i < x.params.size(); ++i) {
        std::string v = load(gepIdx("%argv", c64((std::int64_t)i + 1)));
        bindLocal(x.params[i].name, v);
      }
      std::string rv = evalExpr(*x.body);
      emitReturn(rv);
      fn_ << "}\n\n";
      flushFunction();
    }
    while (!failed_ && !pendingParfors_.empty()) {
      PendingParfor pf = pendingParfors_.back();
      pendingParfors_.pop_back();
      if (emitOnlyModule_ >= 0 && pf.moduleId != emitOnlyModule_) continue;
      emitParforFn(pf);
    }
  }

  // [expr for x in iter if cond] / {expr for ...}: desugar to iterator
  // loop + collection append. Mirrors the for-statement lowering.
  std::string evalComprehension(const ComprehensionExpr& cp) {
    std::string coll = evalExpr(*cp.iterable);
    if (coll.empty()) return "";
    std::string acc;
    if (cp.isSet) acc = callI64("a_set_new", {});
    else acc = callI64T("a_list_new", {{"i64", c64(0)}, {"!llvm.ptr", nullPtr()}});
    std::string it = callI64("a_iter_new", {coll});
    std::string itemSlot = allocaI64();
    pin(itemSlot);
    std::string lhead = nl(), lbody = nl(), lend = nl();
    fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lhead << ":\n";
    terminated_ = false;
    std::string nx = callI64T("a_iter_next",
                              {{"i64", it}, {"!llvm.ptr", gepIdx(itemSlot, c64(0))}});
    std::string b = nv();
    { std::string z = c64(0);
      fn_ << "  " << b << " = llvm.icmp \"ne\" " << nx << ", " << z << " : i64\n"; }
    fn_ << "  llvm.cond_br " << b << ", ^" << lbody << ", ^" << lend << "\n";
    fn_ << "^" << lbody << ":\n";
    terminated_ = false;
    pushScope();
    {
      MlBinding mb;
      mb.slot = itemSlot;
      scopes_.back()[cp.var] = mb;
    }
    // optional filter
    bool doAppend = true;
    if (cp.condition) {
      TypedVal ctv = evalExprT(*cp.condition);
      std::string cb = truthyT(ctv);
      std::string lskip = nl(), lapp = nl();
      fn_ << "  llvm.cond_br " << cb << ", ^" << lapp << ", ^" << lskip << "\n";
      fn_ << "^" << lskip << ":\n";
      terminated_ = false;
      fn_ << "  llvm.br ^" << lhead << "\n";
      fn_ << "^" << lapp << ":\n";
      terminated_ = false;
    }
    {
      std::string ev = evalExpr(*cp.element);
      if (cp.isSet) callI64("a_set_add", {acc, ev});
      else callI64("a_list_append", {acc, ev});
    }
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lhead << "\n";
    fn_ << "^" << lend << ":\n";
    terminated_ = false;
    (void)doAppend;
    if (!cp.isSet && arrayElemIsF32(cp.inferredType))
      acc = callI64("a_list_to_f32", {acc});
    else if (!cp.isSet && !arrayElemKindOf(cp.inferredType).empty())
      acc = callI64("arr_try_scalar", {acc});
    return acc;
  }

  // NUL-terminated C string global for a_method names etc. Returns the
  // global symbol; caller emits a.addressof in the function.
  std::string cstrGlobalSym(const std::string& text) {
    std::string bytes = text;
    bytes.push_back('\0');
    std::string g = privPrefix() + "cstr" + std::to_string(strCounter_++);
    pre_ << "  llvm.mlir.global private constant @" << g << "() : !llvm.array<"
         << bytes.size() << " x i8> {\n";
    pre_ << "    %u = llvm.mlir.undef : !llvm.array<" << bytes.size() << " x i8>\n";
    std::string cur = "%u";
    for (size_t i = 0; i < bytes.size(); ++i) {
      std::string cv = "%cb" + std::to_string(i);
      pre_ << "    " << cv << " = llvm.mlir.constant(" << (int)(unsigned char)bytes[i]
           << " : i8) : i8\n";
      std::string nx = "%r" + std::to_string(i);
      pre_ << "    " << nx << " = llvm.insertvalue " << cv << ", " << cur << "["
           << i << "] : !llvm.array<" << bytes.size() << " x i8>\n";
      cur = nx;
    }
    pre_ << "    llvm.return " << cur << " : !llvm.array<" << bytes.size() << " x i8>\n";
    pre_ << "  }\n";
    return g;
  }
  std::string cstrPtr(const std::string& text) {
    std::string g = cstrGlobalSym(text);
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
    return r;
  }

  // python:module.member(args...) -> py_call builtin (id 162).
  // argv = [module_str, member_str, nkw, pos..., (kname, kval)*]
  std::string evalPyCall(const std::string& module, const std::string& member,
                         const CallExpr& call) {
    std::vector<std::string> pos, named;
    for (const CallArg& a : call.args) {
      if (a.name.empty()) pos.push_back(evalExpr(*a.value));
      else { named.push_back(a.name); named.push_back(evalExpr(*a.value)); }
    }
    int nkw = (int)named.size() / 2;
    std::vector<std::string> payload;
    payload.push_back(stringLiteralAval(module));
    payload.push_back(stringLiteralAval(member));
    payload.push_back(avalInt(nkw));
    for (auto& v : pos) payload.push_back(v);
    for (size_t i = 0; i < named.size(); i += 2) {
      payload.push_back(stringLiteralAval(named[i]));
      payload.push_back(named[i + 1]);
    }
    std::string av = argvPack(payload);
    return callI64T("a_bi_call",
        {{"i64", c64(162)}, {"i64", c64((std::int64_t)payload.size())},
         {"!llvm.ptr", av}});
  }

  // Static method fast path: Sema's receiver type names the concrete runtime
  // entry for a handful of container/string methods, so the call skips
  // a_method's kind switch and method_seq/method_str's name dispatch. The
  // receiver's *runtime* kind is still guarded in the emitted IR — a view, a
  // tuple, or a value whose runtime kind Sema's type does not pin down takes
  // the ordinary dynamic call, error text included — and a method name a user
  // type could own (the receiver is then not a container at run time) is
  // covered by the same guard. Arguments are evaluated once, before the
  // guard, and used by both branches. Returns "" to leave the call alone.
  std::string tryStaticMethodCall(const Expr& objExpr, const std::string& field,
                                  const CallExpr& call) {
    if (!typed_ || !objExpr.inferredType) return "";
    TypePtr rt = resolveType(objExpr.inferredType);
    if (!rt) return "";
    for (const CallArg& a : call.args)
      if (!a.name.empty()) return "";  // keyword args: dynamic path only
    const std::size_t na = call.args.size();
    enum Fast { F_NONE, F_APPEND, F_POP, F_GET, F_LEN, F_CASE } fast = F_NONE;
    int objType = 0;            // AObj::type the fast entry requires
    std::int64_t caseMode = 0;
    if (rt->kind == TypeKind::Array) {
      objType = 2;  // T_LIST
      if (field == "append" && na == 1) fast = F_APPEND;
      else if (field == "pop" && na <= 1) fast = F_POP;
      else if (field == "len" && na == 0) fast = F_LEN;
    } else if (rt->kind == TypeKind::Map) {
      objType = 4;  // T_DICT
      if (field == "get" && (na == 1 || na == 2)) fast = F_GET;
      else if (field == "len" && na == 0) fast = F_LEN;
    } else if (rt->kind == TypeKind::String) {
      objType = 1;  // T_STR
      if (field == "len" && na == 0) fast = F_LEN;
      else if (na == 0) {
        static const char* const kCase[4] = {"lower", "upper", "capitalize", "title"};
        for (int i = 0; i < 4; ++i)
          if (field == kCase[i]) { fast = F_CASE; caseMode = i; break; }
      }
    }
    if (fast == F_NONE) return "";

    std::string obj = evalExpr(objExpr);
    if (obj.empty() || failed_) return "";
    std::vector<std::string> av;
    for (const CallArg& a : call.args) {
      av.push_back(evalExpr(*a.value));
      if (failed_) return "";
    }
    std::string lguard = nl(), lfast = nl(), lslow = nl(), ldone = nl();
    std::string ip = isPtrAval(obj);
    fn_ << "  llvm.cond_br " << ip << ", ^" << lguard << ", ^" << lslow << "\n";
    fn_ << "^" << lguard << ":\n";
    std::string op = avalPayload(obj);
    std::string tyv = ld(objField(op, 0), "i32");
    std::string tc = nv();
    fn_ << "  " << tc << " = llvm.mlir.constant(" << objType << " : i32) : i32\n";
    std::string ok = icmp("eq", tyv, tc, "i32");
    fn_ << "  llvm.cond_br " << ok << ", ^" << lfast << ", ^" << lslow << "\n";
    fn_ << "^" << lfast << ":\n";
    std::string none = c64((std::int64_t)kAvalTag | 0x2);  // A_NONE
    std::string r1;
    switch (fast) {
      case F_APPEND: r1 = callI64("a_list_append", {obj, av[0]}); break;
      case F_POP:
        r1 = callI64("a_list_pop", {obj, na ? av[0] : none,
                                    c64(na ? 1 : 0)});
        break;
      case F_GET:
        r1 = callI64("a_dict_get", {obj, av[0], na == 2 ? av[1] : none});
        break;
      case F_LEN: r1 = callI64("a_len", {obj}); break;
      case F_CASE:
        r1 = callI64T("a_str_case0", {{"i64", obj}, {"i64", c64(caseMode)}});
        break;
      default: return "";
    }
    fn_ << "  llvm.br ^" << ldone << "(" << r1 << " : i64)\n";
    fn_ << "^" << lslow << ":\n";
    std::string avp = av.empty() ? nullPtr() : argvPack(av);
    std::string r2 = callI64T("a_method",
        {{"i64", obj}, {"!llvm.ptr", cstrPtr(field)},
         {"i64", c64((std::int64_t)na)}, {"i64", c64(0)}, {"!llvm.ptr", avp}});
    fn_ << "  llvm.br ^" << ldone << "(" << r2 << " : i64)\n";
    std::string rres = nv();
    fn_ << "^" << ldone << "(" << rres << ": i64):\n";
    return rres;
  }

  // obj.name(args...) -> a_method(obj, "name", npos, nkw, argv)
  // named args become (name,value) aval pairs appended after positionals.
  std::string evalMethodCall(const Expr& objExpr, const std::string& field,
                             const CallExpr& call) {
    std::string stat = tryStaticMethodCall(objExpr, field, call);
    if (!stat.empty()) return stat;
    std::string obj = evalExpr(objExpr);
    if (obj.empty()) return "";
    std::string nm = cstrPtr(field);
    std::vector<std::string> pos, named;
    for (const CallArg& a : call.args) {
      if (a.name.empty()) pos.push_back(evalExpr(*a.value));
      else {
        named.push_back(stringLiteralAval(a.name));
        named.push_back(evalExpr(*a.value));
      }
    }
    // variadic method: pack args beyond fixed params into a list.
    // Resolve obj's struct type -> method cname -> FnDecl.
    int varFixed = -1;  // -1 = not variadic; else # fixed params (excl self)
    int methFixed = -1;   // non-variadic fixed params (excl self), -1 unknown
    bool methHasDefault = false;
    {
      TypePtr ot = objExpr.inferredType ? resolveType(objExpr.inferredType) : nullptr;
      if (ot && ot->kind == TypeKind::Struct) {
        std::string sn = shortName(ot->structName);
        auto si = structByName_.find(sn);
        if (si == structByName_.end()) si = structByName_.find(ot->structName);
        if (si != structByName_.end()) {
          for (const auto& mp : structs_[si->second].methods)
            if (mp.first == field) {
              auto di = methodDecls_.find(mp.second);
              if (di != methodDecls_.end()) {
                const FnDecl* md = di->second;
                if (!md->params.empty() && md->params.back().variadic) {
                  // fixed = params minus self minus variadic
                  varFixed = (int)md->params.size() - 2;
                  if (varFixed < 0) varFixed = 0;
                } else {
                  methFixed = (int)md->params.size() - 1;  // excl self
                  for (size_t pi = 1; pi < md->params.size(); ++pi)
                    if (md->params[pi].defaultValue) methHasDefault = true;
                }
              }
              break;
            }
        }
      }
    }
    if (varFixed >= 0) {
      // keep first varFixed positional args; pack the rest (maybe empty) into a list
      int kp = varFixed < (int)pos.size() ? varFixed : (int)pos.size();
      std::vector<std::string> keep(pos.begin(), pos.begin() + kp);
      std::vector<std::string> extras(pos.begin() + kp, pos.end());
      std::string exav = argvPack(extras);
      std::string exlist = callI64T("a_list_new",
          {{"i64", c64((std::int64_t)extras.size())}, {"!llvm.ptr", exav}});
      keep.push_back(exlist);
      pos = keep;
    }
    // pad missing args for methods with default params -> A_MISSING
    if (varFixed < 0 && methHasDefault && methFixed > 0 &&
        (int)pos.size() < methFixed) {
      std::string km = c64(kAvalTag);
      while ((int)pos.size() < methFixed) pos.push_back(km);
    }
    int nkw = (int)named.size() / 2;
    int total = (int)pos.size() + (int)named.size();
    std::string av = argvPack(total > 0 ? [&]{
      std::vector<std::string> all = pos; all.insert(all.end(), named.begin(), named.end()); return all;
    }() : std::vector<std::string>{});
    if (total == 0) { av = nullPtr(); }
    return callI64T("a_method",
        {{"i64", obj}, {"!llvm.ptr", nm}, {"i64", c64((std::int64_t)pos.size())},
         {"i64", c64((std::int64_t)nkw)}, {"!llvm.ptr", av}});
  }

  std::string evalStringLit(const StringLitExpr& se) {
    // concat parts: text -> a_str_new, expr -> a_str(eval)
    std::string acc;
    bool first = true;
    for (const StringPart& p : se.parts) {
      std::string pv;
      if (p.isExpr) {
        pv = callI64("a_str", {evalExpr(*p.expr)});
      } else {
        pv = stringLiteralAval(p.text);
      }
      if (first) { acc = pv; first = false; }
      else acc = callI64("a_str_concat", {acc, pv});
    }
    if (first) return stringLiteralAval("");
    return acc;
  }

  // ++/-- on ident/index/field targets. Returns old (postfix) or new (prefix).
  std::string emitIncDec(const Expr& target, bool inc, bool prefix,
                         const UnaryExpr& u) {
    auto bump = [&](const std::string& cur) {
      return callI64(inc ? "a_add_fast" : "a_sub_fast", {cur, avalInt(1)});
    };
    if (target.kind == ExprKind::Ident) {
      const std::string& nm = static_cast<const IdentExpr&>(target).name;
      bool isG = false;
      std::string cur = bindingValue(nm, isG);
      if (cur.empty()) { failAt("++/-- on unbound name '" + nm + "'", &u); return ""; }
      std::string nv2 = bump(cur);
      storeBinding(nm, nv2);
      return prefix ? nv2 : cur;
    }
    if (target.kind == ExprKind::Index) {
      const IndexExpr& ix = static_cast<const IndexExpr&>(target);
      std::string obj = evalExpr(*ix.object);
      std::string idx = evalExpr(*ix.index);
      std::string cur = emitIndexGet(obj, idx);
      std::string nv2 = bump(cur);
      emitIndexSet(obj, idx, nv2);
      return prefix ? nv2 : cur;
    }
    if (target.kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(target);
      std::string obj = evalExpr(*fx.object);
      std::string namev = cstrPtr(fx.field);
      std::string cur = callI64T("a_getattr", {{"i64", obj}, {"!llvm.ptr", namev}});
      std::string nv2 = bump(cur);
      callI64T("a_setattr", {{"i64", obj}, {"!llvm.ptr", namev}, {"i64", nv2}});
      return prefix ? nv2 : cur;
    }
    failAt("++/-- target not supported", &u);
    return "";
  }

  std::string evalUnary(const UnaryExpr& u) {
    if (u.postfix && (u.op == "++" || u.op == "--")) {
      return emitIncDec(*u.operand, u.op == "++", /*prefix=*/false, u);
    }
    if (u.postfix) {
      if (u.op == "!") return callI64("a_unwrap", {evalExpr(*u.operand)});
      failAt("postfix ++/-- not supported", &u); return "";
    }
    std::string v = evalExpr(*u.operand);
    if (u.op == "-") return callI64("a_neg_fast", {v});
    if (u.op == "~") return callI64("a_bnot_fast", {v});
    if (u.op == "!") return callI64("a_unwrap", {v});
    if (u.op == "not") return callI64("a_not_fast", {v});
    if (u.op == "++" || u.op == "--") {
      return emitIncDec(*u.operand, u.op == "++", /*prefix=*/true, u);
    }
    failAt("unary op '" + u.op + "' not supported", &u);
    return "";
  }

  std::string emitBinOp(BinOp op, const std::string& l, const std::string& r,
                        const Span& span) {
    const char* sym = nullptr;
    switch (op) {
      case BinOp::Add: sym = "a_add_fast"; break;
      case BinOp::Sub: sym = "a_sub_fast"; break;
      case BinOp::Mul: sym = "a_mul_fast"; break;
      case BinOp::Div: sym = "a_div_fast"; break;
      case BinOp::FloorDiv: sym = "a_floordiv_fast"; break;
      case BinOp::Mod: sym = "a_mod_fast"; break;
      case BinOp::Pow: sym = "a_pow_fast"; break;
      case BinOp::Eq: sym = "a_eq_fast"; break;
      case BinOp::Ne: sym = "a_ne_fast"; break;
      case BinOp::Lt: sym = "a_lt_fast"; break;
      case BinOp::Le: sym = "a_le_fast"; break;
      case BinOp::Gt: sym = "a_gt_fast"; break;
      case BinOp::Ge: sym = "a_ge_fast"; break;
      case BinOp::BitAnd: sym = "a_band_fast"; break;
      case BinOp::BitOr: sym = "a_bor_fast"; break;
      case BinOp::BitXor: sym = "a_bxor_fast"; break;
      case BinOp::Shl: sym = "a_shl_fast"; break;
      case BinOp::Shr: sym = "a_shr_fast"; break;
      case BinOp::In: {
        // a_contains(container, item) — rhs is container
        return callI64("a_contains", {r, l});
      }
      case BinOp::NotIn: {
        std::string c = callI64("a_contains", {r, l});
        return callI64("a_not_fast", {c});
      }
      case BinOp::Range:
        return callI64("a_range_new", {l, r, avalInt(1)});
      default: break;
    }
    if (sym) return callI64(sym, {l, r});
    (void)span;
    fail("binary operator not supported by the mlir backend yet");
    return "";
  }

  std::string evalBinary(const BinaryExpr& b) {
    // and/or short-circuit (word and symbol forms)
    if (b.op == "and" || b.op == "&&" || b.binop == BinOp::And)
      return logicExpr(*b.lhs, *b.rhs, true);
    if (b.op == "or" || b.op == "||" || b.binop == BinOp::Or)
      return logicExpr(*b.lhs, *b.rhs, false);
    if (b.binop == BinOp::Coalesce) return coalesceExpr(*b.lhs, *b.rhs);
    std::string r = emitBinOp(b.binop, evalExpr(*b.lhs), evalExpr(*b.rhs), b.opSpan);
    // `[scalar] * n` list repeats: densify the fresh list's storage when
    // Sema proved the element kind (runtime re-verifies homogeneity).
    if (b.binop == BinOp::Mul && arrayElemIsF32(b.inferredType)) {
      r = callI64("a_list_to_f32", {r});
    } else if (b.binop == BinOp::Mul && !arrayElemKindOf(b.inferredType).empty()) {
      r = callI64("arr_try_scalar", {r});
    }
    return r;
  }

  // `l ?? r`: l is None -> r, else a_unwrap(l) (Some/Ok payload or l itself)
  std::string coalesceExpr(const Expr& lhs, const Expr& rhs) {
    std::string slot = allocaI64();
    std::string lv = evalExpr(lhs);
    std::string isNone = nv();
    { std::string kn = c64(kAvalTag | 0x2);
      fn_ << "  " << isNone << " = llvm.icmp \"eq\" " << lv << ", " << kn << " : i64\n"; }
    std::string lr = nl(), le = nl(), lm = nl();
    fn_ << "  llvm.cond_br " << isNone << ", ^" << lr << ", ^" << le << "\n";
    fn_ << "^" << lr << ":\n";
    terminated_ = false;
    pushScope();
    store(slot, evalExpr(rhs));
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lm << "\n";
    fn_ << "^" << le << ":\n";
    terminated_ = false;
    pushScope();
    store(slot, callI64("a_unwrap", {lv}));
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lm << "\n";
    fn_ << "^" << lm << ":\n";
    terminated_ = false;
    return load(slot);
  }

  // `and`: truthy(lhs) ? rhs : lhs ; `or`: truthy(lhs) ? lhs : rhs
  std::string logicExpr(const Expr& lhs, const Expr& rhs, bool isAnd) {
    std::string slot = allocaI64();
    std::string lv = evalExpr(lhs);
    store(slot, lv);
    std::string lb = truthyI1(lv);
    std::string lr = nl(), le = nl();
    if (isAnd) {
      fn_ << "  llvm.cond_br " << lb << ", ^" << lr << ", ^" << le << "\n";
      fn_ << "^" << lr << ":\n";
      terminated_ = false;
      pushScope();
      store(slot, evalExpr(rhs));
      popScope();
      if (!terminated_) fn_ << "  llvm.br ^" << le << "\n";
      fn_ << "^" << le << ":\n";
    } else {
      fn_ << "  llvm.cond_br " << lb << ", ^" << le << ", ^" << lr << "\n";
      fn_ << "^" << lr << ":\n";
      terminated_ = false;
      pushScope();
      store(slot, evalExpr(rhs));
      popScope();
      if (!terminated_) fn_ << "  llvm.br ^" << le << "\n";
      fn_ << "^" << le << ":\n";
    }
    terminated_ = false;
    return load(slot);
  }

  // if-expression helper
  std::string ifExprResult(const Expr& cond, const Expr& thenE, const Expr& elseE) {
    std::string slot = allocaI64();
    std::string c = evalExpr(cond);
    std::string b = truthyI1(c);
    std::string lt = nl(), le = nl(), lm = nl();
    fn_ << "  llvm.cond_br " << b << ", ^" << lt << ", ^" << le << "\n";
    fn_ << "^" << lt << ":\n";
    terminated_ = false;
    pushScope();
    store(slot, evalExpr(thenE));
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lm << "\n";
    fn_ << "^" << le << ":\n";
    terminated_ = false;
    pushScope();
    store(slot, evalExpr(elseE));
    popScope();
    if (!terminated_) fn_ << "  llvm.br ^" << lm << "\n";
    fn_ << "^" << lm << ":\n";
    terminated_ = false;
    return load(slot);
  }

  std::string truthyI1(const std::string& aval) {
    std::string t = callI64("a_truthy_raw_fast", {aval});
    std::string r = nv();
    { std::string z = c64(0);
      fn_ << "  " << r << " = llvm.icmp \"ne\" " << t << ", " << z << " : i64\n"; }
    return r;
  }

  // ---- typed scalars ---------------------------------------------------------
  // Unboxed i64/f64/i1 values flow only inside evalExprT-produced expression
  // trees and typed local slots. Every legacy aval consumer goes through
  // boxToAval (typed -> raw i64 aval word); every aval producer feeding a
  // typed slot goes through unboxFromAval. NOTE: `a.to_aval`/`a.from_aval`
  // are deliberately NOT emitted: their !a.aval result/operand type cannot
  // feed the i64-pinned llvm.store/load/return/argv consumers of this
  // emitter at MLIR text level, and `a.from_aval` inside SingleBlock regions
  // (llvm.func bodies) requires an already-i64 operand (ALowerTyped.cpp).
  // The inline sequences below replicate ALowerTyped's emitBoxI64/
  // emitBoxFloat/emitBoxBool1 bit-for-bit.

  // Sema scalar type -> MLIR scalar kind ("" = not an M1 scalar). All int
  // widths map to i64: Sema's i32/uN annotations are not range-enforced at
  // runtime (the aval payload is a full i64), so narrowing would corrupt.
  static std::string scalarKindOfT(TypePtr t) {
    if (!t) return "";
    t = resolveType(t);
    if (!t) return "";
    switch (t->kind) {
      case TypeKind::Int: return "i64";
      case TypeKind::Float: return "f64";
      case TypeKind::Bool: return "i1";
      default: return "";
    }
  }
  static int scalarKindBit(const std::string& kind) {
    if (kind == "i64") return 1;
    if (kind == "f64") return 2;
    if (kind == "i1") return 4;
    return 8;  // aval/unknown/other
  }

  std::string ci1(bool b) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.mlir.constant(" << (b ? 1 : 0) << " : i1) : i1\n";
    return r;
  }
  // f64 constant via i64 bitcast: exact for nan/inf/-0.0, no float-parser
  // edge cases.
  std::string emitF64Const(double d) {
    std::uint64_t u;
    std::memcpy(&u, &d, 8);
    std::string i = c64((std::int64_t)u);
    std::string r = nv();
    fn_ << "  " << r << " = llvm.bitcast " << i << " : i64 to f64\n";
    return r;
  }
  std::string f64Zero() { return emitF64Const(0.0); }

  // Materialize a TypedVal as an SSA name of its kind (consts emitted lazily).
  std::string tvalSSA(const TypedVal& v) {
    if (!v.isConst) return v.name;
    if (v.kind == "i64") return c64(v.iConst);
    if (v.kind == "f64") return emitF64Const(v.fConst);
    if (v.kind == "i1") return ci1(v.iConst != 0);
    return v.name;
  }

  // typed scalar -> raw i64 aval word (the phase-1 boxed representation).
  std::string boxToAval(const TypedVal& v) {
    if (v.kind == "aval" || (v.name.empty() && !v.isConst)) return v.name;
    if (v.isConst) {
      if (v.kind == "i64") return avalInt(v.iConst);
      if (v.kind == "f64") return avalDbl(v.fConst);
      if (v.kind == "i1") return avalBool(v.iConst != 0);
      return v.name;
    }
    if (v.kind == "i64") {
      // a_boxint_fast (fastpath clone of mkint_full): inline tag encoding
      // for |v| < 2^46, real a_i64n boxing only out of range. Inlined by
      // LLVM, so the common case is ~6 instructions with no call.
      return callI64("a_boxint_fast", {v.name});
    }
    if (v.kind == "f64") {
      // NaN canonicalization (runtime mkdouble) then bitcast to i64.
      std::string isNaN = nv();
      fn_ << "  " << isNaN << " = llvm.fcmp \"uno\" " << v.name << ", " << v.name << " : f64\n";
      std::string nanBits = c64((std::int64_t)0x7FF8000000000000ULL);
      std::string nanI = nv(), canon = nv(), sel = nv(), r = nv();
      fn_ << "  " << nanI << " = llvm.bitcast " << nanBits << " : i64 to f64\n";
      fn_ << "  " << sel << " = llvm.select " << isNaN << ", " << nanI << ", " << v.name << " : i1, f64\n";
      fn_ << "  " << r << " = llvm.bitcast " << sel << " : f64 to i64\n";
      return r;
    }
    if (v.kind == "i1") {
      // select(A_TRUE, A_FALSE) on (v == true)
      std::string t = ci1(true);
      std::string isT = nv();
      fn_ << "  " << isT << " = llvm.icmp \"eq\" " << v.name << ", " << t << " : i1\n";
      std::string tv = c64(kAvalTag + 6), fv = c64(kAvalTag + 4), r = nv();
      fn_ << "  " << r << " = llvm.select " << isT << ", " << tv << ", " << fv << " : i1, i64\n";
      return r;
    }
    return v.name;
  }

  // aval i64 word -> typed scalar (unchecked ABI unpack; only emitted where
  // Sema proved the dynamic type, mirroring a.from_aval's contract).
  TypedVal unboxFromAval(const std::string& aval, const std::string& kind) {
    if (kind == "i64") return {callI64("a_unboxint_fast", {aval}), "i64"};
    if (kind == "f64") {
      std::string r = nv();
      fn_ << "  " << r << " = a.runtime.call \"num_to_double\"(" << aval
          << ") {signature = \"(i64) -> f64\"} : (i64) -> f64\n";
      return {r, "f64"};
    }
    if (kind == "i1") {
      // bool aval is exactly A_TRUE/A_FALSE.
      std::string at = c64(kAvalTag + 6), r = nv();
      fn_ << "  " << r << " = llvm.icmp \"eq\" " << aval << ", " << at << " : i64\n";
      return {r, "i1"};
    }
    return {aval, "aval"};
  }

  // ---- typed local slots -------------------------------------------------------
  std::string allocaF64() {
    std::string r = nv();
    std::string sz = nv();
    fnAllocs_ << "  " << sz << " = llvm.mlir.constant(1 : i64) : i64\n";
    fnAllocs_ << "  " << r << " = llvm.alloca " << sz
              << " x !llvm.array<1 x f64> : (i64) -> !llvm.ptr\n";
    return r;
  }
  std::string loadTy(const std::string& p, const std::string& ty) {
    std::string r = nv();
    fn_ << "  " << r << " = llvm.load " << p << " : !llvm.ptr -> " << ty << "\n";
    return r;
  }
  void storeTy(const std::string& p, const std::string& v, const std::string& ty) {
    fn_ << "  llvm.store " << v << ", " << p << " : " << ty << ", !llvm.ptr\n";
  }
  // load a typed binding's slot as a TypedVal ("i1" slots store i64 0/1).
  TypedVal loadTypedVal(const MlBinding& b) {
    if (b.type == "f64") return {loadTy(b.slot, "f64"), "f64"};
    if (b.type == "i1") {
      std::string w = loadTy(b.slot, "i64"), r = nv();
      fn_ << "  " << r << " = llvm.trunc " << w << " : i64 to i1\n";
      return {r, "i1"};
    }
    return {loadTy(b.slot, "i64"), "i64"};
  }
  void storeTypedVal(const MlBinding& b, const TypedVal& v) {
    // Kind mismatches must round-trip through the aval representation:
    // an "aval"-kind value is a raw i64 word and a different scalar kind
    // needs conversion — storing either directly into the typed slot
    // would emit an ill-typed llvm.store (and wrong bits).
    if (v.kind == "aval" && !v.name.empty()) {
      storeTypedFromAval(b, v.name);
      return;
    }
    if (v.kind != b.type) {
      storeTypedFromAval(b, boxToAval(v));
      return;
    }
    if (b.type == "f64") { storeTy(b.slot, tvalSSA(v), "f64"); return; }
    if (b.type == "i1") {
      // i1 -> i64 slot (zext; consts store 0/1 directly)
      if (v.isConst) { storeTy(b.slot, c64(v.iConst != 0 ? 1 : 0), "i64"); return; }
      std::string w = nv();
      fn_ << "  " << w << " = llvm.zext " << v.name << " : i1 to i64\n";
      storeTy(b.slot, w, "i64");
      return;
    }
    storeTy(b.slot, tvalSSA(v), "i64");
  }
  // store an aval i64 word into a typed slot (decode; unchecked per Sema).
  void storeTypedFromAval(const MlBinding& b, const std::string& aval) {
    storeTypedVal(b, unboxFromAval(aval, b.type));
  }

  // may `name` get a typed binding of `kind`? Requires every AssignStmt
  // value targeting `name` in this function to have the same scalar kind.
  bool canTypeBind(const std::string& name, const std::string& kind) {
    auto it = assignKindMask_.find(name);
    if (it == assignKindMask_.end()) return true;
    return it->second == scalarKindBit(kind);
  }
  void noteAssignKind(const std::string& name, TypePtr t) {
    assignKindMask_[name] |= scalarKindBit(scalarKindOfT(t));
  }
  void scanStmtAssigns(const Stmt& s) {
    switch (s.kind) {
      case StmtKind::Assign: {
        const AssignStmt& as = static_cast<const AssignStmt&>(s);
        if (as.target->kind == ExprKind::Ident && as.value)
          noteAssignKind(static_cast<const IdentExpr*>(as.target.get())->name,
                         as.value->inferredType);
        break;
      }
      case StmtKind::If: {
        const IfStmt& is = static_cast<const IfStmt&>(s);
        for (const auto& br : is.branches) scanAssignKinds(br.body);
        scanAssignKinds(is.elseBody);
        break;
      }
      case StmtKind::While:
        scanAssignKinds(static_cast<const WhileStmt&>(s).body); break;
      case StmtKind::DoWhile:
        scanAssignKinds(static_cast<const DoWhileStmt&>(s).body); break;
      case StmtKind::For:
        scanAssignKinds(static_cast<const ForStmt&>(s).body); break;
      case StmtKind::Loop:
        scanAssignKinds(static_cast<const LoopStmt&>(s).body); break;
      case StmtKind::Defer: {
        const DeferStmt& ds = static_cast<const DeferStmt&>(s);
        if (ds.body) scanStmtAssigns(*ds.body);
        break;
      }
      default: break;
    }
  }
  void scanAssignKinds(const std::vector<StmtPtr>& stmts) {
    for (const StmtPtr& s : stmts) if (s) scanStmtAssigns(*s);
  }

  // typed-aware binding producers/consumers
  void bindLocalT(const std::string& name, const TypedVal& tv) {
    if (typed_ && tv.kind != "aval" && canTypeBind(name, tv.kind)) {
      MlBinding b;
      b.type = tv.kind;
      if (tv.kind == "f64") b.slot = allocaF64();
      else b.slot = allocaI64();  // i64 and i1 (i1 stored as i64 0/1)
      storeTypedVal(b, tv);
      scopes_.back()[name] = b;
      return;
    }
    bindLocal(name, boxToAval(tv));
  }
  // TypedVal view of a binding (typed slot -> typed load; everything else
  // aval). Globals/module members are always aval.
  TypedVal bindingValueT(const std::string& name, bool& isGlobal) {
    if (MlBinding* b = lookup(name)) {
      isGlobal = false;
      if (b->type == "aval") return {load(b->slot), "aval"};
      return loadTypedVal(*b);
    }
    // reuse the aval global-resolution tail of bindingValue
    auto mga = moduleGlobalAliases_.find(name);
    if (mga != moduleGlobalAliases_.end()) {
      auto rm = resolveModuleMember(graph_, mga->second.first, mga->second.second);
      auto mg = moduleGlobals_.find({rm.first, rm.second});
      if (mg != moduleGlobals_.end()) {
        isGlobal = true;
        std::string r = nv();
        fn_ << "  " << r << " = llvm.mlir.addressof @" << mg->second << " : !llvm.ptr\n";
        return {load(r), "aval"};
      }
    }
    std::string sym = globalSymFor(name);
    if (!sym.empty()) {
      isGlobal = true;
      std::string r = nv();
      fn_ << "  " << r << " = llvm.mlir.addressof @" << sym << " : !llvm.ptr\n";
      return {load(r), "aval"};
    }
    isGlobal = false;
    return {"", "aval"};
  }
  void storeBindingT(const std::string& name, const TypedVal& tv) {
    if (MlBinding* b = lookup(name)) {
      if (b->type == "aval") { store(b->slot, boxToAval(tv)); return; }
      storeTypedVal(*b, tv);
      if (!b->avalSlot.empty()) store(b->avalSlot, boxToAval(tv));
      return;
    }
    storeBinding(name, boxToAval(tv));
  }

  // truthiness of a TypedVal -> i1 (for if/while/&& conditions)
  std::string truthyT(const TypedVal& v) {
    if (v.kind == "i1") return tvalSSA(v);
    if (v.kind == "i64") {
      std::string s = tvalSSA(v), z = c64(0), r = nv();
      fn_ << "  " << r << " = llvm.icmp \"ne\" " << s << ", " << z << " : i64\n";
      return r;
    }
    if (v.kind == "f64") {
      std::string s = tvalSSA(v), z = f64Zero(), r = nv();
      fn_ << "  " << r << " = llvm.fcmp \"une\" " << s << ", " << z << " : f64\n";
      return r;
    }
    return truthyI1(v.name);
  }

  // ---- typed constant folding --------------------------------------------------
  // Signed-overflow-checked i64 arithmetic. GCC/Clang have
  // __builtin_*_overflow; MSVC does not, so fall back to explicit range
  // checks there (and anywhere else the builtins are unavailable).
  static bool i64AddOverflow(std::int64_t a, std::int64_t b,
                             std::int64_t& out) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_add_overflow(a, b, &out);
#else
    if ((b > 0 && a > INT64_MAX - b) || (b < 0 && a < INT64_MIN - b))
      return true;
    out = a + b;
    return false;
#endif
  }
  static bool i64SubOverflow(std::int64_t a, std::int64_t b,
                             std::int64_t& out) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_sub_overflow(a, b, &out);
#else
    if ((b < 0 && a > INT64_MAX + b) || (b > 0 && a < INT64_MIN + b))
      return true;
    out = a - b;
    return false;
#endif
  }
  static bool i64MulOverflow(std::int64_t a, std::int64_t b,
                             std::int64_t& out) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_mul_overflow(a, b, &out);
#else
    if (a > 0) {
      if (b > 0) {
        if (a > INT64_MAX / b) return true;
      } else if (b < 0) {
        if (b < INT64_MIN / a) return true;
      } else {
        out = 0;
        return false;
      }
    } else if (a < 0) {
      if (b > 0) {
        if (a < INT64_MIN / b) return true;
      } else if (b < 0) {
        if (a != 0 && b < INT64_MAX / a) return true;
      } else {
        out = 0;
        return false;
      }
    } else {
      out = 0;
      return false;
    }
    out = a * b;
    return false;
#endif
  }

  static bool foldI64BinOp(BinOp op, std::int64_t a, std::int64_t b,
                           std::int64_t& out, bool& isBool) {
    isBool = false;
    switch (op) {
      case BinOp::Add:
        if (i64AddOverflow(a, b, out)) return false;
        return true;
      case BinOp::Sub:
        if (i64SubOverflow(a, b, out)) return false;
        return true;
      case BinOp::Mul:
        if (i64MulOverflow(a, b, out)) return false;
        return true;
      case BinOp::BitAnd: out = a & b; return true;
      case BinOp::BitOr: out = a | b; return true;
      case BinOp::BitXor: out = a ^ b; return true;
      case BinOp::Shl:
        if (b < 0 || b > 63) return false;
        out = (std::int64_t)((std::uint64_t)a << b); return true;
      case BinOp::Shr:
        if (b < 0 || b > 63) return false;
        out = a >> b; return true;  // arithmetic (matches a_shr_slow)
      case BinOp::Eq: out = a == b; isBool = true; return true;
      case BinOp::Ne: out = a != b; isBool = true; return true;
      case BinOp::Lt: out = a < b; isBool = true; return true;
      case BinOp::Le: out = a <= b; isBool = true; return true;
      case BinOp::Gt: out = a > b; isBool = true; return true;
      case BinOp::Ge: out = a >= b; isBool = true; return true;
      default: return false;
    }
  }
  static bool foldF64BinOp(BinOp op, double a, double b, double& out, bool& isBool) {
    isBool = false;
    switch (op) {
      case BinOp::Add: out = a + b; return true;
      case BinOp::Sub: out = a - b; return true;
      case BinOp::Mul: out = a * b; return true;
      case BinOp::Eq: out = a == b; isBool = true; return true;
      case BinOp::Ne: out = a != b; isBool = true; return true;
      case BinOp::Lt: out = a < b; isBool = true; return true;
      case BinOp::Le: out = a <= b; isBool = true; return true;
      case BinOp::Gt: out = a > b; isBool = true; return true;
      case BinOp::Ge: out = a >= b; isBool = true; return true;
      default: return false;
    }
  }
  TypedVal foldI64Cmp(BinOp op, std::int64_t a, std::int64_t b) {
    bool isB; std::int64_t o;
    foldI64BinOp(op, a, b, o, isB);
    return {"", "i1", true, o != 0, 0.0};
  }
  TypedVal foldF64Cmp(BinOp op, double a, double b) {
    bool isB; double o;
    foldF64BinOp(op, a, b, o, isB);
    return {"", "i1", true, o != 0.0 ? 1 : 0, 0.0};
  }

  // emit `r = llvm.<op> l, r2 : ty` helpers
  std::string llvm2(const char* op, const std::string& l, const std::string& r,
                    const std::string& ty) {
    std::string res = nv();
    fn_ << "  " << res << " = llvm." << op << " " << l << ", " << r << " : " << ty << "\n";
    return res;
  }
  std::string llvm1(const char* op, const std::string& a, const std::string& ty) {
    std::string res = nv();
    fn_ << "  " << res << " = llvm." << op << " " << a << " : " << ty << "\n";
    return res;
  }
  std::string icmp(const char* pred, const std::string& l, const std::string& r,
                   const std::string& ty) {
    std::string res = nv();
    fn_ << "  " << res << " = llvm.icmp \"" << pred << "\" " << l << ", " << r
        << " : " << ty << "\n";
    return res;
  }
  std::string fcmp(const char* pred, const std::string& l, const std::string& r) {
    std::string res = nv();
    fn_ << "  " << res << " = llvm.fcmp \"" << pred << "\" " << l << ", " << r << " : f64\n";
    return res;
  }

  // i64 binop with runtime-exact edge handling: the raw op runs in a fast
  // block guarded by an i1 `bad` condition; on `bad` (int64 overflow -> the
  // runtime promotes to f64, div-by-zero / INT64_MIN/-1 / out-of-range shift
  // -> *_slow panic) control merges through the same aval fallback the
  // untyped path uses, then a_int_full unboxes (panicking on f64->i64
  // exactly like storeTypedFromAval does today). Merge is a block arg, so
  // callers see a plain i64 SSA value.
  TypedVal checkedI64BinOp(BinOp op, const TypedVal& lt, const TypedVal& rt,
                           const Span& span) {
    std::string l = tvalSSA(lt), r = tvalSSA(rt);
    std::string ls = nl(), lf = nl(), lm = nl(), pv = nv();
    std::string bad, res;
    bool preGuard = true;  // raw op may be poison: emit inside ^lf
    switch (op) {
      case BinOp::Add:
      case BinOp::Sub:
      case BinOp::Mul: {
        // Canonical with.overflow intrinsics: LLVM lowers these to the
        // hardware op + overflow-flag branch, cheaper than hand-rolled
        // sign checks and recognized by IndVarSimplify for elimination.
        const char* intr = op == BinOp::Add ? "llvm.sadd.with.overflow.i64"
                            : op == BinOp::Sub ? "llvm.ssub.with.overflow.i64"
                                               : "llvm.smul.with.overflow.i64";
        std::string p = nv();
        fn_ << "  " << p << " = llvm.call @" << intr << "("
            << l << ", " << r
            << ") : (i64, i64) -> !llvm.struct<(i64, i1)>\n";
        res = nv();
        fn_ << "  " << res << " = llvm.extractvalue " << p
            << "[0] : !llvm.struct<(i64, i1)>\n";
        bad = nv();
        fn_ << "  " << bad << " = llvm.extractvalue " << p
            << "[1] : !llvm.struct<(i64, i1)>\n";
        preGuard = false;
        break;
      }
      case BinOp::FloorDiv: {
        // bad: b==0 (panic) or INT64_MIN/-1 (promotes to f64 -> i64 panic)
        std::string bz = icmp("eq", r, c64(0), "i64");
        std::string m1 = icmp("eq", l, c64(INT64_MIN), "i64");
        std::string m2 = icmp("eq", r, c64(-1), "i64");
        bad = llvm2("or", bz, llvm2("and", m1, m2, "i1"), "i1");
        break;
      }
      case BinOp::Mod: {
        std::string bz = icmp("eq", r, c64(0), "i64");
        std::string m1 = icmp("eq", l, c64(INT64_MIN), "i64");
        std::string m2 = icmp("eq", r, c64(-1), "i64");
        bad = llvm2("or", bz, llvm2("and", m1, m2, "i1"), "i1");
        break;
      }
      case BinOp::Shl: case BinOp::Shr: {
        // bad: shift amount outside [0,63] -> *_slow panics
        std::string lo = icmp("slt", r, c64(0), "i64");
        std::string hi = icmp("sgt", r, c64(63), "i64");
        bad = llvm2("or", lo, hi, "i1");
        break;
      }
      default:
        return {"", "", false, 0, 0.0};
    }
    fn_ << "  llvm.cond_br " << bad << ", ^" << ls << ", ^" << lf << "\n";
    fn_ << "^" << lf << ":\n";
    if (preGuard) {
      // Raw op here is safe: all poison cases were excluded by `bad`.
      switch (op) {
        case BinOp::FloorDiv: {
          std::string q = llvm2("sdiv", l, r, "i64");
          std::string rem = llvm2("srem", l, r, "i64");
          // --q iff a%b!=0 && (a<0)!=(b<0)  (value_arith.c a_floordiv_slow)
          std::string rz = icmp("ne", rem, c64(0), "i64");
          std::string s1 = icmp("slt", l, c64(0), "i64");
          std::string s2 = icmp("slt", r, c64(0), "i64");
          std::string fix = llvm2("and", rz, llvm2("xor", s1, s2, "i1"), "i1");
          std::string qm1 = llvm2("sub", q, c64(1), "i64");
          res = nv();
          fn_ << "  " << res << " = llvm.select " << fix << ", " << qm1
              << ", " << q << " : i1, i64\n";
          break;
        }
        case BinOp::Mod: {
          // r += b iff r!=0 && (r<0)!=(b<0)  (value_arith.c '%' case)
          std::string rem = llvm2("srem", l, r, "i64");
          std::string rz = icmp("ne", rem, c64(0), "i64");
          std::string s1 = icmp("slt", rem, c64(0), "i64");
          std::string s2 = icmp("slt", r, c64(0), "i64");
          std::string fix = llvm2("and", rz, llvm2("xor", s1, s2, "i1"), "i1");
          std::string adj = llvm2("add", rem, r, "i64");
          res = nv();
          fn_ << "  " << res << " = llvm.select " << fix << ", " << adj
              << ", " << rem << " : i1, i64\n";
          break;
        }
        case BinOp::Shl:
          res = llvm2("shl", l, r, "i64");
          break;
        case BinOp::Shr:
          res = llvm2("ashr", l, r, "i64");
          break;
        default: break;
      }
    }
    fn_ << "  llvm.br ^" << lm << "(" << res << " : i64)\n";
    fn_ << "^" << ls << ":\n";
    // Identical to the untyped fallback: boxed aval op, then a_int_full
    // (panics on non-int results, matching storeTypedFromAval).
    std::string av = emitBinOp(op, boxToAval(lt), boxToAval(rt), span);
    std::string ri = callI64("a_int_full", {av});
    fn_ << "  llvm.br ^" << lm << "(" << ri << " : i64)\n";
    fn_ << "^" << lm << "(" << pv << " : i64):\n";
    return {pv, "i64"};
  }

  // typed binary operator on two same-kind scalar TypedVals; returns "" when
  // the op must stay on the aval runtime path (caller falls back).
  // `lt`/`rt` are the operand TypedVals; `kind` is their shared kind.
  TypedVal typedBinOp(BinOp op, const TypedVal& lt, const TypedVal& rt,
                      const std::string& kind, const Span& span = Span()) {
    // constant folding first (overflow/out-of-range -> aval path, which keeps
    // the runtime's promote-to-double / panic semantics for those cases)
    if (lt.isConst && rt.isConst) {
      if (kind == "i64") {
        if (op == BinOp::Eq || op == BinOp::Ne || op == BinOp::Lt ||
            op == BinOp::Le || op == BinOp::Gt || op == BinOp::Ge)
          return foldI64Cmp(op, lt.iConst, rt.iConst);
        std::int64_t o; bool isB;
        if (foldI64BinOp(op, lt.iConst, rt.iConst, o, isB))
          return {"", kind, true, o, 0.0};
        return {"", "", false, 0, 0.0};  // signal: fall back
      }
      if (kind == "f64") {
        if (op == BinOp::Eq || op == BinOp::Ne || op == BinOp::Lt ||
            op == BinOp::Le || op == BinOp::Gt || op == BinOp::Ge)
          return foldF64Cmp(op, lt.fConst, rt.fConst);
        double o; bool isB;
        if (foldF64BinOp(op, lt.fConst, rt.fConst, o, isB))
          return {"", "f64", true, 0, o};
        return {"", "", false, 0, 0.0};
      }
      if (kind == "i1") {
        bool a = lt.iConst != 0, b = rt.iConst != 0, o = false;
        if (op == BinOp::BitAnd) o = a && b;
        else if (op == BinOp::BitOr) o = a || b;
        else if (op == BinOp::BitXor) o = a != b;
        else if (op == BinOp::Eq) o = a == b;
        else if (op == BinOp::Ne) o = a != b;
        else return {"", "", false, 0, 0.0};
        return {"", "i1", true, o ? 1 : 0, 0.0};
      }
    }

    std::string l = tvalSSA(lt), r = tvalSSA(rt);
    // kind == "i1": only ==/!= are meaningful on Bool (the runtime bitwise
    // ops panic on non-int operands, and ordering comparisons are rejected
    // by Sema); anything else falls back to the aval path.
    if (kind == "i1") {
      if (op == BinOp::Eq) return {icmp("eq", l, r, "i1"), "i1"};
      if (op == BinOp::Ne) return {icmp("ne", l, r, "i1"), "i1"};
      return {"", "", false, 0, 0.0};
    }
    switch (op) {
      // i64 + - * promote to f64 on int64 overflow and //,%,<<,>> have
      // div-by-zero / INT64_MIN/-1 / shift-range edge cases — all handled
      // by checkedI64BinOp's guarded fast block + aval fallback.
      case BinOp::FloorDiv: case BinOp::Mod:
      case BinOp::Shl: case BinOp::Shr:
        if (kind == "i64") return checkedI64BinOp(op, lt, rt, span);
        break;
      case BinOp::Add:
        if (kind == "i64") return checkedI64BinOp(op, lt, rt, span);
        if (kind == "f64") return {llvm2("fadd", l, r, "f64"), "f64"};
        break;
      case BinOp::Sub:
        if (kind == "i64") return checkedI64BinOp(op, lt, rt, span);
        if (kind == "f64") return {llvm2("fsub", l, r, "f64"), "f64"};
        break;
      case BinOp::Mul:
        if (kind == "i64") return checkedI64BinOp(op, lt, rt, span);
        if (kind == "f64") return {llvm2("fmul", l, r, "f64"), "f64"};
        break;
      case BinOp::BitAnd:
        if (kind == "i64") return {llvm2("and", l, r, kind), kind};
        break;
      case BinOp::BitOr:
        if (kind == "i64") return {llvm2("or", l, r, kind), kind};
        break;
      case BinOp::BitXor:
        if (kind == "i64") return {llvm2("xor", l, r, kind), kind};
        break;
      case BinOp::Eq: case BinOp::Ne: case BinOp::Lt:
      case BinOp::Le: case BinOp::Gt: case BinOp::Ge: {
        const char* ip = nullptr, *fp = nullptr;
        switch (op) {
          case BinOp::Eq: ip = "eq"; fp = "oeq"; break;
          case BinOp::Ne: ip = "ne"; fp = "une"; break;
          case BinOp::Lt: ip = "slt"; fp = "olt"; break;
          case BinOp::Le: ip = "sle"; fp = "ole"; break;
          case BinOp::Gt: ip = "sgt"; fp = "ogt"; break;
          case BinOp::Ge: ip = "sge"; fp = "oge"; break;
          default: break;
        }
        if (kind == "i64") return {icmp(ip, l, r, kind), "i1"};
        if (kind == "f64") return {fcmp(fp, l, r), "i1"};
        break;
      }
      default: break;
    }
    return {"", "", false, 0, 0.0};  // fall back to aval runtime path
  }

  // Eval call args packed for a specific FnDecl: positional order, kwargs
  // mapped to param names, variadic extras collected into a list.
  std::vector<std::string> evalFnArgs(const FnDecl* fn, const CallExpr& c) {
    int nparams = (int)fn->params.size();
    bool variadic = nparams > 0 && fn->params.back().variadic;
    int fixed = variadic ? nparams - 1 : nparams;
    std::vector<std::string> vals((size_t)std::max(nparams, 0), "");
    std::vector<std::string> extras;
    for (const CallArg& a : c.args) {
      std::string v = evalExpr(*a.value);
      if (!a.name.empty()) {
        for (int i = 0; i < nparams; ++i)
          if (fn->params[i].name == a.name) { vals[i] = v; break; }
        continue;
      }
      int slot = -1;
      for (int i = 0; i < fixed; ++i) if (vals[i].empty()) { slot = i; break; }
      if (slot < 0) { if (variadic) extras.push_back(v); }
      else vals[slot] = v;
    }
    if (variadic) {
      std::string lst = callI64T("a_list_new", {{"i64", c64(0)}, {"!llvm.ptr", nullPtr()}});
      for (auto& e : extras) callI64("a_list_append", {lst, e});
      vals[fixed] = lst;
    }
    // absent args -> A_MISSING sentinel; callee fills defaults in-scope
    for (int i = 0; i < nparams; ++i)
      if (vals[i].empty()) vals[i] = c64(kAvalTag);
    return vals;
  }

  // resolve mod.StructName -> ctor cname through re-export chains
  std::string resolveModuleStruct(int moduleId, const std::string& name, int depth = 0) {
    if (depth > 8) return "";
    auto it = moduleStructCtors_.find({moduleId, name});
    if (it != moduleStructCtors_.end()) return it->second;
    auto ri = moduleReexports_.find(moduleId);
    if (ri != moduleReexports_.end()) {
      auto ni = ri->second.find(name);
      if (ni != ri->second.end())
        return resolveModuleStruct(ni->second.first, ni->second.second, depth + 1);
    }
    return "";
  }

  // resolve mod.name through re-export chains (depth-limited)
  const FnDecl* resolveModuleFn(int moduleId, const std::string& name, int depth = 0) {
    if (depth > 8) return nullptr;
    auto it = moduleFns_.find({moduleId, name});
    if (it != moduleFns_.end()) return it->second;
    auto ri = moduleReexports_.find(moduleId);
    if (ri != moduleReexports_.end()) {
      auto ni = ri->second.find(name);
      if (ni != ri->second.end())
        return resolveModuleFn(ni->second.first, ni->second.second, depth + 1);
    }
    return nullptr;
  }

  // Resolve `mod.name` used as a value (module-level let, fn value, or a
  // native member re-exported through an A module). Follows re-export chains
  // via resolveModuleMember. Returns "" after failAt on failure.
  std::string moduleMemberValue(int moduleId, const std::string& name,
                                const Expr* e) {
    auto rm = resolveModuleMember(graph_, moduleId, name);
    int mid = rm.first;
    const std::string& nm = rm.second;
    auto g = moduleGlobals_.find({mid, nm});
    if (g != moduleGlobals_.end()) {
      std::string r = nv();
      fn_ << "  " << r << " = llvm.mlir.addressof @" << g->second << " : !llvm.ptr\n";
      return load(r);
    }
    const FnDecl* fd = resolveModuleFn(mid, nm);
    if (fd) {
      auto cit = fnDeclCnames_.find(fd);
      if (cit != fnDeclCnames_.end()) {
        std::string r = nv();
        fn_ << "  " << r << " = llvm.mlir.addressof @" << cit->second << " : !llvm.ptr\n";
        std::string fp = nv();
        fn_ << "  " << fp << " = llvm.ptrtoint " << r << " : !llvm.ptr to i64\n";
        std::string envN = c64(kAvalTag | 0x2);
        std::string nmc = cstrPtr(nm);
        return callI64T("a_fnon_new",
                        {{"i64", fp}, {"i64", envN}, {"!llvm.ptr", nmc}});
      }
    }
    // native member re-exported by the resolved A module
    // (`from math import PI` inside an __init__.astra)
    if (mid >= 0 && mid < (int)graph_.modules.size()) {
      const Module& mod = graph_.at(mid);
      if (mod.program) {
        for (const StmtPtr& s : mod.program->statements) {
          if (s->kind != StmtKind::FromImport) continue;
          const FromImportStmt* fi = static_cast<const FromImportStmt*>(s.get());
          if (!fi->nativeModule || fi->bareName.empty()) continue;
          const NativeModuleSpec* spec = nativeModuleSpec(fi->bareName);
          if (!spec) continue;
          for (const auto& item : fi->items) {
            if (item.name != nm && (!item.alias.empty() && item.alias != nm))
              continue;
            auto cn = spec->constants.find(item.name);
            if (cn != spec->constants.end()) {
              if (cn->second == "PI") return avalDbl(3.14159265358979323846);
              if (cn->second == "E") return avalDbl(2.71828182845904523536);
              return avalInt(0);
            }
            auto fn = spec->functions.find(item.name);
            if (fn != spec->functions.end()) {
              int bid = builtinRuntimeId(fn->second);
              if (bid >= 0)
                return callI64T("a_builtin", {{"i64", c64(bid)}});
            }
          }
        }
      }
    }
    failAt("module member '" + name + "' is not a value", e);
    return "";
  }

  // `mod.name` -> global symbol when the member is a module-level let/assign
  // global (possibly re-exported); "" otherwise.
  std::string moduleGlobalSym(int moduleId, const std::string& name) {
    auto rm = resolveModuleMember(graph_, moduleId, name);
    auto g = moduleGlobals_.find({rm.first, rm.second});
    return g != moduleGlobals_.end() ? g->second : "";
  }

  std::string evalCall(const CallExpr& c) {
    // cast<T>(x) / x as T: compile-time annotation, runtime identity
    if (c.callee->kind == ExprKind::Ident &&
        static_cast<const IdentExpr&>(*c.callee).name == "cast" && !c.args.empty())
      return evalExpr(*c.args[0].value);
    // kwargs: only method calls support them in the MVP; reject early for
    // other callee shapes below. Args are evaluated lazily per path so the
    // method-call path doesn't double-evaluate them.
    bool hasKw = false;
    for (const CallArg& a : c.args) if (!a.name.empty()) hasKw = true;
    auto evalArgs = [&]() {
      std::vector<std::string> v;
      for (const CallArg& a : c.args) v.push_back(evalExpr(*a.value));
      return v;
    };

    // sema-resolved direct function (covers ic/prelude/lambda-resolved calls)
    if (c.calleeFunction) {
      auto it = fnDeclCnames_.find(c.calleeFunction);
      if (c.calleeFunction->isExtern) {
        if (hasKw) { failAt("keyword arguments not supported for extern calls", &c); return ""; }
        return callExtern(c.calleeFunction, evalFnArgs(c.calleeFunction, c));
      }
      if (it != fnDeclCnames_.end())
        return callAFunction(it->second, evalFnArgs(c.calleeFunction, c));
    }
    // builtin?
    if (c.calleeIsBuiltin) {
      if (hasKw) { failAt("keyword arguments not supported by the mlir backend yet", &c); return ""; }
      int id = builtinRuntimeId(c.calleeBuiltin);
      if (id < 0) id = builtinIdForBuiltin(c.builtinId);
      if (id < 0) {
        // ic()/__ic_format__ resolve to a prelude function, not a runtime id
        auto icf = fnCnames_.find("ic_impl");
        if (icf != fnCnames_.end()) return callAFunction(icf->second, evalArgs());
        failAt("unknown builtin", &c); return "";
      }
      return callBuiltin(id, evalArgs());
    }
    // ident callee -> fn decl, local/global callable, or builtin by name
    if (c.callee->kind == ExprKind::Ident) {
      const IdentExpr& id = static_cast<const IdentExpr&>(*c.callee);
      if (c.builtinId != BuiltinId::None) {
        int bid = builtinIdForBuiltin(c.builtinId);
        if (bid >= 0) return callBuiltin(bid, evalArgs());
      }
      // A local, param, or module-level binding shadows from-imported names,
      // builtin aliases, and same-named functions from other modules. This
      // must run first: `f` imported by some other module (e.g. randomgen's
      // Fisher-Snedecor `f`) used to capture calls to a local `f`.
      {
        bool isG = false;
        std::string fv = bindingValue(id.name, isG);
        if (!fv.empty()) return callValue(fv, evalArgs());
      }
      auto ama = aModuleFnAliases_.find(id.name);
      if (ama != aModuleFnAliases_.end()) {
        auto cit = fnDeclCnames_.find(ama->second);
        if (cit != fnDeclCnames_.end())
          return callAFunction(cit->second, evalFnArgs(ama->second, c));
      }
      auto pma = pyMemberAliases_.find(id.name);
      if (pma != pyMemberAliases_.end())
        return evalPyCall(pma->second.first, pma->second.second, c);
      auto ba = builtinAliases_.find(id.name);
      if (ba != builtinAliases_.end()) {
        int bid = builtinRuntimeId(ba->second);
        if (bid >= 0) return callBuiltin(bid, evalArgs());
      }
      auto fn = fnCnames_.find(id.name);
      if (fn != fnCnames_.end()) {
        auto fit = fnByCname_.find(fn->second);
        return callAFunction(fn->second,
            fit != fnByCname_.end() ? evalFnArgs(fit->second, c) : evalArgs());
      }
      auto sc = structCtors_.find(id.name);
      if (sc != structCtors_.end()) {
        if (!hasKw) return callAFunction(sc->second, evalArgs());
        // kwargs: map names to field positions
        for (auto& ms : structs_) {
          if (ms.ctorCname != sc->second) continue;
          std::vector<std::string> pos(ms.fieldNames.size());
          std::vector<char> seen(ms.fieldNames.size(), 0);
          for (const CallArg& a : c.args) {
            if (a.name.empty()) continue;
            for (size_t i = 0; i < ms.fieldNames.size(); ++i) {
              if (ms.fieldNames[i] == a.name) {
                pos[i] = evalExpr(*a.value); seen[i] = 1; break;
              }
            }
          }
          for (size_t i = 0; i < pos.size(); ++i)
            if (!seen[i]) { failAt("missing struct field '" + ms.fieldNames[i] + "'", &c); return ""; }
          return callAFunction(sc->second, pos);
        }
        return callAFunction(sc->second, evalArgs());
      }
      if (hasKw) { failAt("keyword arguments not supported by the mlir backend yet", &c); return ""; }
      int bid = builtinRuntimeId(id.name);
      if (bid >= 0) return callBuiltin(bid, evalArgs());
      // capitalized Result/Option constructors map to the same runtime
      // builtins as their lowercase spellings (ok=37, err=38, some=36)
      if (id.name == "Ok" || id.name == "Result") return callBuiltin(37, evalArgs());
      if (id.name == "Err") return callBuiltin(38, evalArgs());
      if (id.name == "Some") return callBuiltin(36, evalArgs());
      failAt("call to unbound name '" + id.name + "'", &c);
      return "";
    }
    // python module member call: pymod.member(...)
    if (c.callee->kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(*c.callee);
      if (fx.object->kind == ExprKind::Ident) {
        const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
        auto pa = pythonAliases_.find(oid.name);
        if (pa != pythonAliases_.end())
          return evalPyCall(pa->second, fx.field, c);
      }
    }
    // enum variant ctor: Enum.Variant(payload...) or mod.Enum.Variant(...)
    if (c.callee->kind == ExprKind::Field) {
      std::vector<std::string> parts = flattenField(c.callee.get());
      if (parts.size() >= 2) {
        if (const MlVariant* mv = findVariant(parts)) {
          std::vector<std::string> payload;
          for (const CallArg& a : c.args) payload.push_back(evalExpr(*a.value));
          return variantValue(*mv, parts.back(), &payload);
        }
      }
    }
    // A-module member call: modalias.fn(...)
    if (c.callee->kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(*c.callee);
      if (fx.object->kind == ExprKind::Ident) {
        const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
        // A local or parameter named like the module alias shadows it. The
        // stdlib relies on this (`fn join(parts)` builds a local `path` and
        // calls `path.endswith("/")`); resolving the alias first made the
        // whole std:path package fail to compile.
        const bool shadowed = lookup(oid.name) != nullptr;
        auto ma = aModuleAliases_.find(oid.name);
        if (!shadowed && ma != aModuleAliases_.end()) {
          const FnDecl* fd = resolveModuleFn(ma->second, fx.field);
          if (fd) {
            auto cit = fnDeclCnames_.find(fd);
            if (cit != fnDeclCnames_.end())
              return callAFunction(cit->second, evalFnArgs(fd, c));
          }
          // struct ctor: mod.StructName(args...)
          std::string sctor = resolveModuleStruct(ma->second, fx.field);
          if (!sctor.empty()) {
            std::vector<std::string> pos;
            for (const CallArg& a : c.args) pos.push_back(evalExpr(*a.value));
            return callAFunction(sctor, pos);
          }
          failAt("module '" + oid.name + "' has no member '" + fx.field + "'", &c);
          return "";
        }
      }
    }
    // native module member call: alias.member(...)
    if (c.callee->kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(*c.callee);
      if (fx.object->kind == ExprKind::Ident) {
        const IdentExpr& oid = static_cast<const IdentExpr&>(*fx.object);
        const bool shadowed = lookup(oid.name) != nullptr;
        auto na = nativeAliases_.find(oid.name);
        if (!shadowed && na != nativeAliases_.end()) {
          const NativeModuleSpec* spec = nativeModuleSpec(na->second);
          if (spec) {
            auto f = spec->functions.find(fx.field);
            if (f != spec->functions.end()) {
              int bid = builtinRuntimeId(f->second);
              if (bid >= 0) return callBuiltin(bid, evalArgs());
            }
            auto cn = spec->constants.find(fx.field);
            if (cn != spec->constants.end()) {
              // constant member used as call -> error unless callable
              failAt("native constant '" + na->second + "." + fx.field + "' is not callable", &c);
              return "";
            }
          }
        }
      }
    }
    // method call: obj.field(args...) -> a_method dispatch
    if (c.callee->kind == ExprKind::Field) {
      const FieldExpr& fx = static_cast<const FieldExpr&>(*c.callee);
      // native module member handled above; everything else is a_method
      return evalMethodCall(*fx.object, fx.field, c);
    }
    // generic callee expr -> a_call
    if (hasKw) { failAt("keyword arguments not supported by the mlir backend yet", &c); return ""; }
    std::string fv = evalExpr(*c.callee);
    if (fv.empty()) return "";
    return callValue(fv, evalArgs());
  }

  // Per-module emission helpers (runModule path; emitOnlyModule_ >= 0).
  // emitModuleDecls: scans the emitted text for `@symbol` references and
  // inserts declarations (no body) for every referenced symbol this module
  // does not itself define — the consumer links per-module objects, so calls
  // to `__a_f_m<id>_*`/`__a_m*`/`__a_ctor_*`/`__a_lam_*`/`__a_pf_*` owned by
  // other modules must be declared, and foreign `__a_g_<id>_*` globals need
  // `llvm.mlir.global external` decls so `llvm.mlir.addressof` resolves.
  // Runs AFTER all bodies are emitted so locally-defined symbols are known
  // and never redeclared. `a_*` runtime symbols need no decls here: they
  // are invoked via `a.runtime.call "sym"` (string callee, not an @ref) and
  // a-lower-to-llvm materializes the llvm.func decl itself.
  void emitModuleDecls() {
    const std::string text = pre_.str() + body_.str();
    std::set<std::string> defined, referenced;
    // function + global definitions: `llvm.func @sym(` /
    // `llvm.mlir.global ... @sym(` — match the op name first so
    // calls/addressofs of the same symbol don't count as definitions.
    mlirutil::collectModuleSymbolRefs(text, defined, referenced);
    std::vector<std::string> funcDecls, globalDecls;
    for (const std::string& sym : referenced) {
      if (defined.count(sym)) continue;
      if (sym.rfind("__a_tc_", 0) == 0) {
        // Typed-call core owned by another module: redeclare with its real
        // scalar signature — the generic boxed decl below would mismatch.
        auto fit = fnByCname_.find(sym.substr(6));
        if (fit == fnByCname_.end() || typedCoreStatus(fit->second) != 1)
          continue;  // leave undeclared: a loud link error beats a wrong sig
        const FnDecl* tf = fit->second;
        auto pit = sema_.fnParamTypes.find(tf);
        auto rit = sema_.fnReturnTypes.find(tf);
        std::string tsig;
        for (size_t i = 0; i < tf->params.size(); ++i) {
          if (i) tsig += ", ";
          tsig += "%p" + std::to_string(i) + ": " +
                  kindLLVMType(scalarKindOfT(pit->second[i]));
        }
        funcDecls.push_back("  llvm.func @" + sym + "(" + tsig + ") -> " +
                            kindLLVMType(scalarKindOfT(rit->second)) + "\n");
        continue;
      }
      if (sym.rfind("__a_g_", 0) == 0) {
        // Foreign module global: declare it exactly like the owning unit's
        // definition (external linkage + zero initializer — the real init
        // runs in that module's __a_m<id>_init). addressof only needs the
        // symbol to resolve; the i64 element type matches every __a_g_*.
        globalDecls.push_back(
            "  llvm.mlir.global external @" + sym +
            "(0 : i64) {addr_space = 0 : i32} : i64\n");
        continue;
      }
      // Uniform A-function ABI: every user fn/method/ctor/lambda/parfor
      // takes the packed argv pointer and returns an aval i64.
      funcDecls.push_back("  llvm.func @" + sym +
                          "(%argv: !llvm.ptr) -> i64\n");
    }
    if (funcDecls.empty() && globalDecls.empty()) return;
    std::sort(funcDecls.begin(), funcDecls.end());
    std::sort(globalDecls.begin(), globalDecls.end());
    std::ostringstream ins;
    for (const std::string& d : globalDecls) ins << d;
    for (const std::string& d : funcDecls) ins << d;
    // insert right after `module {\n` at the top of pre_
    std::string p = pre_.str();
    auto nl = p.find('\n');
    if (nl == std::string::npos) {
      p += ins.str();
    } else {
      p.insert(nl + 1, ins.str());
    }
    pre_.str("");
    pre_ << p;
  }

  // emitModuleInit: `__a_m<id>_init` — this module's global initializers and
  // top-level statements, in module order. This is the per-module unit the
  // program-global `__a_main_body` calls; see emitModuleMLIRDialect docs.
  // Mirrors MlirEmitter::emitModuleInit / the emitMainBody preamble.
  void emitModuleInit() {
    FnDecl dummy;
    dummy.moduleId = emitOnlyModule_;
    const std::string sym =
        "__a_m" + std::to_string(emitOnlyModule_) + "_init";
    beginFunction(sym, &dummy);
    // Same fix as emitMainBody: the dummy's empty body leaves the assign-kind
    // scan unarmed for this module's top-level stmts; scan them up front so
    // a nested emitStatements cannot consume it on a partial body.
    assignScanPending_ = false;
    for (const auto& ts : topStmts_)
      if (ts.moduleId == emitOnlyModule_) scanStmtAssigns(*ts.stmt);
    for (const auto& gi : globalInits_) {
      if (gi.moduleId != emitOnlyModule_) continue;
      curModuleId_ = gi.moduleId;
      if (gi.stmt->init) {
        std::string v = evalExpr(*gi.stmt->init);
        if (isFreshArrayCtor(gi.stmt->init.get()))
          v = f32ConvertFresh(gi.stmt->init.get(), v,
                              isF32ArrayAnnotation(gi.stmt->type.get()));
        std::string g = globalSymFor(gi.stmt->name);
        if (g.empty()) g = globals_[gi.stmt->name];
        std::string r = nv();
        fn_ << "  " << r << " = llvm.mlir.addressof @" << g << " : !llvm.ptr\n";
        store(r, v);
      }
      if (failed_) return;
    }
    for (const auto& ts : topStmts_) {
      if (ts.moduleId != emitOnlyModule_) continue;
      curModuleId_ = ts.moduleId;
      emitStmt(*ts.stmt);
      if (failed_) return;
    }
    endFunction();
  }
};

// Defined below with the public entry points; declared here so
// runEntryBody can use it.
std::string moduleTextWithDeclsAD(const std::string& text);

// Emits the entry fn's body ops — the same statements emitMainBody inlines
// into __a_main_body for the entry portion — WITHOUT a function wrapper:
// `out` is splice-ready text for the consumer's synthesized __a_main_body
// (hoisted allocas first, then the statements). `support` receives a
// `module { ... }` document holding the module-level ops the body created
// (literal globals, auto-vivified __a_g_ globals, lambda/parfor helpers)
// for the precompile step to merge into the entry module's .ambc.
// Mirrors MlirEmitter::runEntryBody.
bool MlirDialectEmitter::runEntryBody(std::string& out, std::string& support,
                                      std::string& error) {
  error_ = &error;
  entryBodyMode_ = true;
  collectTopLevel();
  resolveImpls();
  if (failed_) return false;
  out.clear();
  support.clear();
  if (!entry_) return true;  // no entry fn: empty body, no support ops

  // Mirror emitMainBody's entry portion exactly: inFnBody_=true while
  // inUserFn_ stays false (bare `x = ...` binds a global, same as
  // whole-graph), module context = the entry's module so __a_g_<id>_*
  // names match the per-module units. No beginFunction: the consumer's
  // __a_main_body supplies the func frame (and deliberately no
  // a_frame_push, hence suppressFramePop_ for the body's own return).
  // assignScanPending_ is set manually because there is no beginFunction
  // call to arm the typed-binding assign-kind scan.
  curModuleId_ = entry_->moduleId;
  curFnName_ = entry_->name;
  curFnFile_ = (entry_->moduleId >= 0 &&
                entry_->moduleId < (int)graph_.modules.size())
                   ? graph_.at(entry_->moduleId).path
                   : "";
  curFnLine_ = entry_->span.line > 0 ? entry_->span.line : 0;
  pushScope();
  assignScanPending_ = true;
  assignKindMask_.clear();
  inFnBody_ = true;
  inEntryBody_ = true;
  suppressFramePop_ = true;
  emitStatements(entry_->body);
  if (!terminated_) {
    // endFunction's tail for the non-returning case: deferred stmts and
    // live-binding drops run before the consumer's appended none-return.
    emitPendingDefers();
    emitAllDrops();
  }
  suppressFramePop_ = false;
  inFnBody_ = false;
  inEntryBody_ = false;
  if (failed_) return false;
  if (terminated_) {
    // The entry body emitted `return` (llvm.return is a terminator). The
    // consumer always appends its own none-constant + llvm.return after
    // the splice, so open an unreachable block to keep __a_main_body
    // well-formed (ops after a terminator in one block are invalid).
    fn_ << "^a_entry_tail:\n";
    terminated_ = false;
  }
  // Snapshot the statement stream BEFORE draining helpers: emitLambdas
  // reuses fn_/fnAllocs_ for the helper function bodies.
  out = fnAllocs_.str() + fn_.str();
  emitLambdas();  // lambda/parfor helpers created by the entry body
  if (failed_) return false;
  // The support document is parsed standalone by the precompile step, so
  // it must declare every foreign/runtime symbol its helper funcs use —
  // the same job emitModuleDecls does for per-module units.
  support = moduleTextWithDeclsAD("module {\n" + pre_.str() + body_.str() +
                                  "}\n");
  return true;
}

// Inserts the declarations a standalone `module { ... }` parse needs:
// every @symbol referenced but not defined locally gets an llvm.func
// declaration (the uniform (!llvm.ptr) -> i64 A-function signature for
// user functions/methods/ctors/lambda+parfor helpers) or an
// llvm.mlir.global external declaration for global-shaped symbols.
// Mirrors MlirEmitter::moduleTextWithDecls, but for `a`-dialect emitter
// text: `a.runtime.call "sym"` ops carry their callee as a string attr
// (no @ref), and a-lower-to-llvm materializes their llvm.func decls, so
// only llvm.* @refs need declarations here.
std::string moduleTextWithDeclsAD(const std::string& text) {
  std::set<std::string> defined, referenced;
  mlirutil::collectModuleSymbolRefs(text, defined, referenced);
  std::vector<std::string> funcDecls, globalDecls;
  for (const std::string& sym : referenced) {
    if (defined.count(sym)) continue;
    if (sym.rfind("__a_g_", 0) == 0) {
      globalDecls.push_back("llvm.mlir.global external @" + sym +
                            "(0 : i64) {addr_space = 0 : i32} : i64\n");
      continue;
    }
    funcDecls.push_back("llvm.func @" + sym +
                        "(%argv: !llvm.ptr) -> i64\n");
  }
  if (funcDecls.empty() && globalDecls.empty()) return text;
  std::sort(funcDecls.begin(), funcDecls.end());
  std::sort(globalDecls.begin(), globalDecls.end());
  std::ostringstream ins;
  for (const std::string& d : globalDecls) ins << d;
  for (const std::string& d : funcDecls) ins << d;
  const auto nl = text.find('\n');
  if (nl == std::string::npos) return ins.str() + text;
  return text.substr(0, nl + 1) + ins.str() + text.substr(nl + 1);
}

}  // namespace

bool emitMLIRDialect(const ModuleGraph& graph, const SemaResult& sema,
              std::string& out, std::string& error, bool testMode,
              const std::string* testFilter) {
  MlirDialectEmitter emitter(graph, sema, testMode, testFilter ? *testFilter : "");
  return emitter.run(out, error);
}

bool emitModuleMLIRDialect(const ModuleGraph& graph, const SemaResult& sema,
                           int moduleId, std::string& out,
                           std::string& error) {
  MlirDialectEmitter emitter(graph, sema);
  return emitter.runModule(moduleId, out, error);
}

bool emitEntryBodyMLIRDialect(const ModuleGraph& graph,
                              const SemaResult& sema, std::string& out,
                              std::string& error) {
  MlirDialectEmitter emitter(graph, sema);
  std::string support;
  return emitter.runEntryBody(out, support, error);
}

bool emitEntrySupportMLIRDialect(const ModuleGraph& graph,
                                 const SemaResult& sema, std::string& out,
                                 std::string& error) {
  MlirDialectEmitter emitter(graph, sema);
  std::string stmts;
  return emitter.runEntryBody(stmts, out, error);
}

bool emitEntryBodyAndSupportMLIRDialect(const ModuleGraph& graph,
                                        const SemaResult& sema,
                                        std::string& bodyOut,
                                        std::string& supportOut,
                                        std::string& error) {
  MlirDialectEmitter emitter(graph, sema);
  return emitter.runEntryBody(bodyOut, supportOut, error);
}

}  // namespace a
