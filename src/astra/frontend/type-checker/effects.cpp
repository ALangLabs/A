#include "type-checker/effects.hpp"

#include <set>

#include "ast/ast.hpp"
#include "name-resolution/module_loader.hpp"
#include "type-checker/sema.hpp"

namespace a {
namespace {

bool barrier(Effects e) { return (e & kEffectBarrier) != 0; }

// Builtins that only read their arguments and allocate results. Everything
// that is not listed here (or below) is kEffectUnknown on purpose: a new
// runtime builtin is assumed to be able to touch shared state until it is
// classified.
const std::unordered_set<std::string>& pureBuiltins() {
  static const std::unordered_set<std::string> k = {
      // scalars and conversions
      "len", "str", "int", "float", "bool", "abs", "min", "max", "sum",
      "pow", "sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "atan2",
      "exp", "log", "log2", "log10", "floor", "ceil", "round", "trunc",
      "i8", "i16", "i32", "u8", "u16", "u32", "f32", "f64",
      "ctz", "clz", "popcount", "bswap", "rotl", "rotr", "fma", "fabs",
      "copysign", "smin", "smax", "umin", "umax",
      "sadd_ovf", "ssub_ovf", "smul_ovf", "uadd_ovf", "usub_ovf", "umul_ovf",
      "expect", "likely", "unlikely",
      // collection construction and element reads
      "range", "list", "dict", "set", "tuple", "some", "ok", "err",
      "any", "all", "enumerate", "zip", "reversed", "repr", "type",
      "isinstance", "join", "sorted",
      // value parsing / serialization (no shared state)
      "json_parse", "json_stringify", "json_pretty", "json_is_valid",
      "json_get", "json_at", "json_len", "json_has", "json_keys",
      "json_type", "json_as_str", "json_as_int", "json_as_float",
      "json_as_bool", "json_as_array", "json_as_map",
      "binary_encode", "binary_decode",
      // clocks and environment reads
      "now", "time_now", "current_dir", "file_exists", "env_get",
      "net_tls_available",
  };
  return k;
}

// Builtins that can suspend the calling fiber or be offloaded to the blocking
// pool. These are the ones fiber-based parallelism actually overlaps.
const std::unordered_set<std::string>& yieldingBuiltins() {
  static const std::unordered_set<std::string> k = {
      "sleep", "input", "read_file", "read_bytes", "net_recv", "net_recv_buf",
      "net_recv_bytes", "net_recv_exact", "net_recv_body", "net_recv_body_all",
      "net_recv_buf_all", "net_udp_recv", "net_accept", "net_connect",
      "net_tcp_connect", "terminal_read_char", "terminal_read_char_ms",
      "fib_join", "fib_done", "fib_cancel", "channel_recv", "channel_send",
  };
  return k;
}

// Order-sensitive, observable effects.
const std::unordered_set<std::string>& ioBuiltins() {
  static const std::unordered_set<std::string> k = {
      "print", "println", "eprint", "eprintln", "printerr", "flush", "exit",
      "panic", "assert", "assert_eq", "write_file", "append_file",
      "write_bytes", "remove_file", "remove_dir", "create_dir", "rename",
      "system", "popen", "list_dir", "open", "close", "seek",
      "terminal_write", "terminal_flush", "terminal_raw_mode",
      "terminal_size", "terminal_home", "terminal_isatty",
      "metrics_render", "metrics_reset", "repl_eval", "repl_quiet",
  };
  return k;
}

// Builtins that mutate shared state reachable from the caller.
const std::unordered_set<std::string>& sharedBuiltins() {
  static const std::unordered_set<std::string> k = {
      "random", "random_int", "unsafe_set", "unsafe_store",
      "unsafe_address_of", "arena_new", "arena_reset", "arena_release",
      "arena_alloc", "fib_spawn", "spawn",
  };
  return k;
}

bool hasPrefix(const std::string& s, const char* p) {
  return s.rfind(p, 0) == 0;
}

bool isArrayBase(const Expr& e) { return e.kind == ExprKind::Ident; }

// `base[<disjointVar>] = ...` — the emitter has already proven this write
// touches only the element this iteration owns.
bool isDisjointIndex(const Expr& target, const std::string& disjointVar) {
  if (disjointVar.empty() || target.kind != ExprKind::Index) return false;
  const auto& ix = static_cast<const IndexExpr&>(target);
  if (!ix.object || !ix.index) return false;
  if (!isArrayBase(*ix.object)) return false;
  if (ix.index->kind != ExprKind::Ident) return false;
  return static_cast<const IdentExpr&>(*ix.index).name == disjointVar;
}

}  // namespace

EffectAnalysis::EffectAnalysis(const ModuleGraph& graph, const SemaResult& sema)
    : graph_(graph), sema_(sema) {}

Effects EffectAnalysis::builtinEffects(const std::string& name) {
  if (name.empty()) return kEffectUnknown;
  Effects e = kEffectNone;
  if (yieldingBuiltins().count(name)) e |= kEffectMayYield;
  if (ioBuiltins().count(name)) e |= kEffectIo;
  if (sharedBuiltins().count(name)) e |= kEffectSharedWrite;
  if (pureBuiltins().count(name)) return e;
  // Families whose members are uniformly classified.
  if (hasPrefix(name, "log_")) return e | kEffectIo;          // log.debug/info/...
  if (hasPrefix(name, "trace_")) return e | kEffectIo;        // tracing spans
  if (hasPrefix(name, "metrics_")) return e | kEffectIo;      // shared counters
  if (hasPrefix(name, "net_")) return e | kEffectMayYield;    // socket I/O
  if (hasPrefix(name, "terminal_")) return e | kEffectIo;
  if (hasPrefix(name, "py_")) return e | kEffectUnknown;      // CPython GIL/state
  if (hasPrefix(name, "repl_")) return e | kEffectIo;
  if (hasPrefix(name, "unsafe_")) return e | kEffectSharedWrite;
  if (hasPrefix(name, "arena_")) return e | kEffectSharedWrite;
  if (hasPrefix(name, "channel_")) return e | kEffectMayYield;
  if (hasPrefix(name, "fib_")) return e | kEffectMayYield;
  if (e != kEffectNone) return e;  // classified by an explicit table above
  return kEffectUnknown;
}

struct EffectWalker {
  const EffectAnalysis& ea;
  const std::string& disjointVar;
  const FnDecl* fn = nullptr;
  std::vector<std::set<std::string>> scopes;

  EffectWalker(const EffectAnalysis& a, const FnDecl* f,
               const std::string& dv)
      : ea(a), disjointVar(dv), fn(f) {}

  bool declared(const std::string& n) const {
    for (auto it = scopes.rbegin(); it != scopes.rend(); ++it)
      if (it->count(n)) return true;
    return false;
  }
  bool isParam(const std::string& n) const {
    if (!fn) return false;
    for (const ParamDecl& p : fn->params)
      if (p.name == n) return true;
    return false;
  }

  Effects stmts(const std::vector<StmtPtr>& list) {
    scopes.emplace_back();
    Effects out = kEffectNone;
    for (const StmtPtr& s : list)
      if (s) out |= stmt(*s);
    scopes.pop_back();
    return out;
  }

  Effects condBody(const ExprPtr& c, const std::vector<StmtPtr>& b) {
    Effects out = c ? expr(*c) : kEffectNone;
    return out | stmts(b);
  }

  Effects stmt(const Stmt& s) {
    switch (s.kind) {
      case StmtKind::Let: {
        const auto& l = static_cast<const LetStmt&>(s);
        Effects out = l.init ? expr(*l.init) : kEffectNone;
        if (!scopes.empty()) scopes.back().insert(l.name);
        return out;
      }
      case StmtKind::Destructure: {
        const auto& d = static_cast<const DestructureStmt&>(s);
        Effects out = d.value ? expr(*d.value) : kEffectNone;
        if (!scopes.empty())
          for (const std::string& n : d.names)
            if (!n.empty() && n != "_") scopes.back().insert(n);
        return out;
      }
      case StmtKind::Assign: {
        const auto& a = static_cast<const AssignStmt&>(s);
        Effects out = a.value ? expr(*a.value) : kEffectNone;
        if (a.target) out |= target(*a.target);
        // Compound assignment also reads the target.
        return out;
      }
      case StmtKind::Expr:
        return expr(*static_cast<const ExprStmt&>(s).expr);
      case StmtKind::Return: {
        const auto& r = static_cast<const ReturnStmt&>(s);
        return r.value ? expr(*r.value) : kEffectNone;
      }
      case StmtKind::Defer: {
        const auto& d = static_cast<const DeferStmt&>(s);
        return d.body ? stmt(*d.body) : kEffectNone;
      }
      case StmtKind::If: {
        const auto& f = static_cast<const IfStmt&>(s);
        Effects out = kEffectNone;
        for (const auto& br : f.branches) out |= condBody(br.cond, br.body);
        out |= stmts(f.elseBody);
        return out;
      }
      case StmtKind::While: {
        const auto& w = static_cast<const WhileStmt&>(s);
        return condBody(w.cond, w.body);
      }
      case StmtKind::DoWhile: {
        const auto& d = static_cast<const DoWhileStmt&>(s);
        return condBody(d.cond, d.body);
      }
      case StmtKind::For: {
        const auto& f = static_cast<const ForStmt&>(s);
        Effects out = f.iterable ? expr(*f.iterable) : kEffectNone;
        // A loop body may write its own variable: treat it as local.
        scopes.emplace_back();
        scopes.back().insert(f.var);
        for (const StmtPtr& b : f.body)
          if (b) out |= stmt(*b);
        scopes.pop_back();
        return out;
      }
      case StmtKind::Loop: {
        const auto& l = static_cast<const LoopStmt&>(s);
        return stmts(l.body);
      }
      case StmtKind::Break:
      case StmtKind::Continue:
      case StmtKind::Import:
      case StmtKind::FromImport:
      case StmtKind::FnDecl:
      case StmtKind::StructDecl:
      case StmtKind::EnumDecl:
      case StmtKind::TypeAlias:
      case StmtKind::TraitDecl:
      case StmtKind::ImplDecl:
        // Declarations and module plumbing have no runtime effect at the
        // point they appear.
        return kEffectNone;
    }
    return kEffectUnknown;
  }

  // Assignment target: local rebinding is free, everything reachable through
  // a parameter, global, or captured binding is shared.
  Effects target(const Expr& t) {
    if (t.kind == ExprKind::Ident) {
      const std::string& n = static_cast<const IdentExpr&>(t).name;
      if (declared(n)) return kEffectLocalWrite;   // rebinds a local slot
      if (isParam(n)) return kEffectLocalWrite;    // rebinds the parameter slot
      return kEffectSharedWrite;                   // global / captured
    }
    if (t.kind == ExprKind::Index) {
      const auto& ix = static_cast<const IndexExpr&>(t);
      Effects out = expr(*ix.index);
      if (isDisjointIndex(t, disjointVar)) return out | kEffectLocalWrite;
      // Mutating an element of a locally created array is private; any other
      // base (parameter, captured, global) is visible to the caller.
      const bool localBase = ix.object && ix.object->kind == ExprKind::Ident &&
                             declared(static_cast<const IdentExpr&>(*ix.object).name);
      if (ix.object) out |= expr(*ix.object);
      return out | (localBase ? kEffectLocalWrite : kEffectSharedWrite);
    }
    if (t.kind == ExprKind::Field || t.kind == ExprKind::SafeNav) {
      const auto& f = static_cast<const FieldExpr&>(t);
      return (f.object ? expr(*f.object) : kEffectNone) | kEffectSharedWrite;
    }
    return (t.kind == ExprKind::Tuple || t.kind == ExprKind::ArrayLit)
               ? expr(t) | kEffectSharedWrite
               : expr(t) | kEffectUnknown;
  }

  Effects expr(const Expr& e) {
    switch (e.kind) {
      case ExprKind::IntLit:
      case ExprKind::FloatLit:
      case ExprKind::BoolLit:
      case ExprKind::CharLit:
      case ExprKind::StringLit:
      case ExprKind::Ident:
      case ExprKind::Lambda:
        return kEffectNone;
      case ExprKind::Unary:
        return expr(*static_cast<const UnaryExpr&>(e).operand);
      case ExprKind::Binary: {
        const auto& b = static_cast<const BinaryExpr&>(e);
        return expr(*b.lhs) | expr(*b.rhs);
      }
      case ExprKind::Call: {
        const auto& c = static_cast<const CallExpr&>(e);
        Effects out = ea.call(c);
        for (const CallArg& a : c.args)
          if (a.value) out |= expr(*a.value);
        return out;
      }
      case ExprKind::Index: {
        const auto& x = static_cast<const IndexExpr&>(e);
        return expr(*x.object) | expr(*x.index);
      }
      case ExprKind::Slice: {
        const auto& x = static_cast<const SliceExpr&>(e);
        Effects out = expr(*x.object);
        if (x.start) out |= expr(*x.start);
        if (x.end) out |= expr(*x.end);
        if (x.step) out |= expr(*x.step);
        return out;
      }
      case ExprKind::SliceSpec: {
        const auto& x = static_cast<const SliceSpecExpr&>(e);
        Effects out = kEffectNone;
        if (x.start) out |= expr(*x.start);
        if (x.end) out |= expr(*x.end);
        if (x.step) out |= expr(*x.step);
        return out;
      }
      case ExprKind::Field:
        return expr(*static_cast<const FieldExpr&>(e).object);
      case ExprKind::SafeNav:
        return expr(*static_cast<const SafeNavExpr&>(e).object);
      case ExprKind::ArrayLit: {
        Effects out = kEffectNone;
        for (const ExprPtr& el : static_cast<const ArrayLitExpr&>(e).elements)
          if (el) out |= expr(*el);
        return out;
      }
      case ExprKind::Tuple: {
        Effects out = kEffectNone;
        for (const ExprPtr& el : static_cast<const TupleExpr&>(e).elements)
          if (el) out |= expr(*el);
        return out;
      }
      case ExprKind::MapLit: {
        Effects out = kEffectNone;
        for (const auto& kv : static_cast<const MapLitExpr&>(e).entries) {
          if (kv.first) out |= expr(*kv.first);
          if (kv.second) out |= expr(*kv.second);
        }
        return out;
      }
      case ExprKind::SetLit: {
        Effects out = kEffectNone;
        for (const ExprPtr& el : static_cast<const SetLitExpr&>(e).elements)
          if (el) out |= expr(*el);
        return out;
      }
      case ExprKind::Range: {
        const auto& r = static_cast<const RangeExpr&>(e);
        Effects out = kEffectNone;
        if (r.start) out |= expr(*r.start);
        if (r.end) out |= expr(*r.end);
        if (r.step) out |= expr(*r.step);
        return out;
      }
      case ExprKind::Ternary: {
        const auto& t = static_cast<const TernaryExpr&>(e);
        Effects out = kEffectNone;
        if (t.cond) out |= expr(*t.cond);
        if (t.thenValue) out |= expr(*t.thenValue);
        if (t.elseValue) out |= expr(*t.elseValue);
        return out;
      }
      case ExprKind::Comprehension: {
        const auto& c = static_cast<const ComprehensionExpr&>(e);
        Effects out = c.iterable ? expr(*c.iterable) : kEffectNone;
        scopes.emplace_back();
        scopes.back().insert(c.var);
        if (c.element) out |= expr(*c.element);
        if (c.condition) out |= expr(*c.condition);
        scopes.pop_back();
        return out;
      }
      case ExprKind::Match: {
        const auto& m = static_cast<const MatchExpr&>(e);
        Effects out = m.subject ? expr(*m.subject) : kEffectNone;
        for (const MatchArm& arm : m.arms) {
          if (arm.guard) out |= expr(*arm.guard);
          if (arm.result) out |= expr(*arm.result);
        }
        return out;
      }
      case ExprKind::Try:
        return expr(*static_cast<const TryExpr&>(e).operand);
    }
    return kEffectUnknown;
  }
};

Effects EffectAnalysis::resolveFn(const FnDecl* fn) const {
  if (!fn) return kEffectUnknown;
  EffectWalker w(*this, fn, std::string());
  return w.stmts(fn->body);
}

Effects EffectAnalysis::fn(const FnDecl* fn) const {
  if (!fn) return kEffectUnknown;
  auto it = memo_.find(fn);
  if (it != memo_.end()) return it->second;
  if (!onStack_.insert(fn).second) return kEffectNone;  // optimistic cycle edge
  Effects e = resolveFn(fn);
  onStack_.erase(fn);
  memo_[fn] = e;
  close_();
  return memo_[fn];
}

void EffectAnalysis::close_() const {
  if (closing_) return;
  closing_ = true;
  // Every function reachable from the request is memoized now; re-evaluate
  // until the summaries stop growing so recursion and mutual recursion in a
  // strongly connected component settle on the conservative fixed point.
  for (int round = 0; round < 16; ++round) {
    bool changed = false;
    for (const auto& kv : memo_) {
      Effects e = resolveFn(kv.first);
      if (e != kv.second) {
        memo_[kv.first] = e;
        changed = true;
      }
    }
    if (!changed) break;
  }
  closing_ = false;
}

Effects EffectAnalysis::call(const CallExpr& c) const {
  Effects out = kEffectNone;
  for (const CallArg& a : c.args)
    if (a.value) out |= expr(*a.value);
  if (c.calleeFunction) return out | fn(c.calleeFunction);
  if (c.calleeIsBuiltin || !c.calleeBuiltin.empty())
    return out | builtinEffects(c.calleeBuiltin);
  // Dynamic dispatch (method on a value, function-typed binding) or an
  // unresolved callee: nothing can be assumed about what it touches.
  return out | kEffectUnknown;
}

Effects EffectAnalysis::body(const std::vector<StmtPtr>& stmts,
                            const std::string& disjointVar) const {
  EffectWalker w(*this, nullptr, disjointVar);
  return w.stmts(stmts);
}

Effects EffectAnalysis::expr(const Expr& e) const {
  EffectWalker w(*this, nullptr, std::string());
  return w.expr(e);
}

std::string EffectAnalysis::describe(Effects e) {
  if (!barrier(e) && !(e & kEffectMayYield)) return "pure";
  std::string s;
  auto add = [&s](const char* n) {
    if (!s.empty()) s += "|";
    s += n;
  };
  if (e & kEffectSharedWrite) add("shared-write");
  if (e & kEffectIo) add("io");
  if (e & kEffectUnknown) add("unknown-call");
  if (e & kEffectMayYield) add("may-yield");
  return s.empty() ? "local-write" : s;
}

}  // namespace a
