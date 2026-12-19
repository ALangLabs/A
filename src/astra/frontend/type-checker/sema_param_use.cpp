#include "type-checker/sema_internal.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <utility>

namespace a {

namespace {

// How deep the checker has walked from a parameter to reach a value: the
// parameter itself is depth 0, `p[i]` yields depth 1, `p[i][j]` depth 2. A
// `for x in p` binds `x` at the element's depth, so the same number describes
// both indexing and iteration.
using Flow = std::pair<int, int>;  // (parameter index, depth); -1 = unrelated

bool arithmeticOp(const std::string& op) {
  return op == "+" || op == "-" || op == "*" || op == "/" || op == "//" ||
         op == "%" || op == "**" || op == "&" || op == "|" || op == "^" ||
         op == "<<" || op == ">>";
}

struct ParamUse {
  const std::vector<std::string>* params = nullptr;
  // True when a bare identifier names a function of this program. Passing a
  // value to one of those may give it a shape this scan cannot model, so the
  // parameter goes silent; a container method (`out.append(x)`) is agnostic
  // and says nothing about the value's shape.
  std::function<bool(const std::string&)> isUserFunction;
  std::map<std::string, Flow> bind;  // local name -> (param, depth)
  std::vector<int> valueDepth;       // deepest depth used as a scalar value
  std::vector<int> seqDepth;         // deepest depth required to be a sequence
  std::vector<char> unknown;         // handed to a callee / field of it
};

}  // namespace

// Walks a function's checked body and records, per parameter, whether the body
// treats the parameter's element as a value (arithmetic, unary negation — a
// list there would break) or as a sequence (indexed or iterated again). The
// result feeds the call-site shape check: 0 means the body says nothing (never
// touched, only compared, handed onward, or mixed), and 0 is always silent.
//
// This is deliberately a conservative reading of what the body *does* rather
// than of any type: a parameter's unannotated type is pinned by call sites, so
// the type cannot separate `fn _add(a, b)` (element used in `+`) from
// `fn assert_eq(a, b)` (elements only compared).
class ParamUseScanner {
 public:
  ParamUseScanner(const std::vector<std::string>& params,
                  std::function<bool(const std::string&)> isUserFunction) {
    use_.params = &params;
    use_.isUserFunction = std::move(isUserFunction);
    use_.valueDepth.assign(params.size(), 0);
    use_.seqDepth.assign(params.size(), 0);
    use_.unknown.assign(params.size(), 0);
    for (std::size_t i = 0; i < params.size(); ++i)
      use_.bind[params[i]] = Flow{static_cast<int>(i), 0};
  }

  void statements(const std::vector<StmtPtr>& body) {
    std::map<std::string, Flow> saved = use_.bind;
    for (const auto& stmt : body)
      if (stmt) statement(*stmt);
    use_.bind = std::move(saved);
  }

  // Per parameter: >0 when the body uses the value at that depth as a scalar,
  // <0 when the body requires the value at depth |n| to be a sequence (so the
  // parameter needs |n|+1 levels), 0 when the body is silent.
  std::vector<int> result() const {
    std::vector<int> out(use_.valueDepth.size(), 0);
    for (std::size_t i = 0; i < out.size(); ++i) {
      if (use_.unknown[i]) continue;
      const int value = use_.valueDepth[i];
      const int seq = use_.seqDepth[i];
      if (value > 0 && seq > 0) continue;          // mixed
      if (value > 0) out[i] = value;
      else if (seq > 0) out[i] = -seq;
    }
    return out;
  }

 private:
  void statement(const Stmt& stmt) {
    switch (stmt.kind) {
      case StmtKind::Expr: {
        const auto& s = static_cast<const ExprStmt&>(stmt);
        if (s.expr) expr(*s.expr);
        return;
      }
      case StmtKind::Let: {
        const auto& s = static_cast<const LetStmt&>(stmt);
        if (s.init) expr(*s.init);
        forget(s.name);
        return;
      }
      case StmtKind::Assign: {
        const auto& s = static_cast<const AssignStmt&>(stmt);
        if (s.value) expr(*s.value);
        if (s.target) expr(*s.target);
        return;
      }
      case StmtKind::Destructure: {
        const auto& s = static_cast<const DestructureStmt&>(stmt);
        if (s.value) expr(*s.value);
        for (const auto& name : s.names) forget(name);
        return;
      }
      case StmtKind::Return: {
        const auto& s = static_cast<const ReturnStmt&>(stmt);
        if (s.value) expr(*s.value);
        return;
      }
      case StmtKind::If: {
        const auto& s = static_cast<const IfStmt&>(stmt);
        for (const auto& branch : s.branches) {
          if (branch.cond) expr(*branch.cond);
          statements(branch.body);
        }
        statements(s.elseBody);
        return;
      }
      case StmtKind::While: {
        const auto& s = static_cast<const WhileStmt&>(stmt);
        if (s.cond) expr(*s.cond);
        statements(s.body);
        return;
      }
      case StmtKind::DoWhile: {
        const auto& s = static_cast<const DoWhileStmt&>(stmt);
        statements(s.body);
        if (s.cond) expr(*s.cond);
        return;
      }
      case StmtKind::For: {
        const auto& s = static_cast<const ForStmt&>(stmt);
        const Flow source = s.iterable ? expr(*s.iterable) : Flow{-1, -1};
        if (source.first >= 0) requireSequence(source);
        std::map<std::string, Flow> saved = use_.bind;
        if (source.first >= 0)
          use_.bind[s.var] = Flow{source.first, source.second + 1};
        else
          use_.bind.erase(s.var);
        for (const auto& inner : s.body)
          if (inner) statement(*inner);
        use_.bind = std::move(saved);
        return;
      }
      case StmtKind::Loop: {
        const auto& s = static_cast<const LoopStmt&>(stmt);
        statements(s.body);
        return;
      }
      case StmtKind::Defer: {
        const auto& s = static_cast<const DeferStmt&>(stmt);
        if (s.body) statement(*s.body);
        return;
      }
      default:
        return;   // declarations, imports, trivially safe statements
    }
  }

  void forget(const std::string& name) { use_.bind.erase(name); }

  void requireSequence(const Flow& value) {
    const int param = value.first;
    if (param < 0) return;
    if (value.second > use_.seqDepth[static_cast<std::size_t>(param)])
      use_.seqDepth[static_cast<std::size_t>(param)] = value.second;
  }

  void requireValue(const Flow& value) {
    const int param = value.first;
    if (param < 0 || value.second < 1) return;   // the parameter itself is a list
    if (value.second > use_.valueDepth[static_cast<std::size_t>(param)])
      use_.valueDepth[static_cast<std::size_t>(param)] = value.second;
  }

  void markUnknown(const Flow& value) {
    if (value.first >= 0) use_.unknown[static_cast<std::size_t>(value.first)] = 1;
  }

  Flow expr(const Expr& e) {
    switch (e.kind) {
      case ExprKind::Ident: {
        const auto& id = static_cast<const IdentExpr&>(e);
        auto found = use_.bind.find(id.name);
        return found == use_.bind.end() ? Flow{-1, -1} : found->second;
      }
      case ExprKind::Unary: {
        const auto& u = static_cast<const UnaryExpr&>(e);
        const Flow operand = u.operand ? expr(*u.operand) : Flow{-1, -1};
        if (u.op == "-" || u.op == "~") requireValue(operand);
        return Flow{operand.first, operand.second};
      }
      case ExprKind::Binary: {
        const auto& b = static_cast<const BinaryExpr&>(e);
        const Flow lhs = b.lhs ? expr(*b.lhs) : Flow{-1, -1};
        const Flow rhs = b.rhs ? expr(*b.rhs) : Flow{-1, -1};
        if (arithmeticOp(b.op)) {
          requireValue(lhs);
          requireValue(rhs);
        }
        // Comparisons are silent: `a == b` works at any depth.
        return Flow{-1, -1};
      }
      case ExprKind::Index: {
        const auto& ix = static_cast<const IndexExpr&>(e);
        const Flow object = ix.object ? expr(*ix.object) : Flow{-1, -1};
        if (ix.index) expr(*ix.index);
        if (object.first < 0) return Flow{-1, -1};
        requireSequence(object);
        return Flow{object.first, object.second + 1};
      }
      case ExprKind::Slice: {
        const auto& sl = static_cast<const SliceExpr&>(e);
        const Flow object = sl.object ? expr(*sl.object) : Flow{-1, -1};
        if (sl.start) expr(*sl.start);
        if (sl.end) expr(*sl.end);
        if (object.first < 0) return Flow{-1, -1};
        requireSequence(object);
        return Flow{object.first, object.second};   // same depth, a slice
      }
      case ExprKind::Field: {
        const auto& fx = static_cast<const FieldExpr&>(e);
        const Flow object = fx.object ? expr(*fx.object) : Flow{-1, -1};
        if (object.first >= 0 && object.second >= 1) markUnknown(object);
        return Flow{-1, -1};
      }
      case ExprKind::Call: {
        const auto& call = static_cast<const CallExpr&>(e);
        // A user function's expectations are its own body's business, so a
        // value handed to one leaves this parameter unclassified (silence).
        // A builtin or container method (`len`, `append`, `print`) is
        // shape-agnostic and contributes nothing either way.
        bool userCallee = false;
        if (call.callee && call.callee->kind == ExprKind::Ident && use_.isUserFunction) {
          const auto& id = static_cast<const IdentExpr&>(*call.callee);
          userCallee = use_.isUserFunction(id.name);
        }
        if (call.callee) expr(*call.callee);
        for (const auto& arg : call.args) {
          if (!arg.value) continue;
          const Flow value = expr(*arg.value);
          if (userCallee && value.first >= 0 && value.second >= 1) markUnknown(value);
        }
        return Flow{-1, -1};
      }
      case ExprKind::Ternary: {
        const auto& t = static_cast<const TernaryExpr&>(e);
        if (t.cond) expr(*t.cond);
        if (t.thenValue) expr(*t.thenValue);
        if (t.elseValue) expr(*t.elseValue);
        return Flow{-1, -1};
      }
      case ExprKind::ArrayLit: {
        const auto& lit = static_cast<const ArrayLitExpr&>(e);
        for (const auto& element : lit.elements)
          if (element) expr(*element);
        return Flow{-1, -1};
      }
      default:
        return Flow{-1, -1};
    }
  }

  ParamUse use_;
};

std::vector<int> Sema::paramUseDepth(const FnDecl& decl, const std::vector<TypePtr>& params) {
  (void)params;
  std::vector<std::string> names;
  names.reserve(decl.params.size());
  for (const auto& param : decl.params) names.push_back(param.name);
  ParamUseScanner scanner(names, [this](const std::string& name) {
    auto found = functionsByName_.find(name);
    return found != functionsByName_.end() && found->second != nullptr;
  });
  scanner.statements(decl.body);
  return scanner.result();
}

// The depth a callee's body demands of a parameter's element (see
// paramUseDepth): 1 when the element is used as a value, 2 when the element is
// itself a sequence, 0 when the body says nothing and the call site is free.
int Sema::bodyElementDepth(const FnDecl* decl, std::size_t param) const {
  if (!decl) return 0;
  auto found = paramBodyUse_.find(decl);
  if (found == paramBodyUse_.end() || param >= found->second.size()) return 0;
  const int use = found->second[param];
  if (use > 0) return use;
  if (use < 0) return -use + 1;
  return 0;
}

void Sema::recordParamBodyUse(FnDecl& decl, const std::vector<TypePtr>& params) {
  paramBodyUse_[&decl] = paramUseDepth(decl, params);
  if (!std::getenv("A_DEBUG_PARAM_USE")) return;
  const std::vector<int>& use = paramBodyUse_[&decl];
  for (std::size_t i = 0; i < decl.params.size() && i < use.size(); ++i)
    std::fprintf(stderr, "param-use %s %s=%d (depth %d)\n", decl.name.c_str(),
                 decl.params[i].name.c_str(), use[i], bodyElementDepth(&decl, i));
}

}  // namespace a
