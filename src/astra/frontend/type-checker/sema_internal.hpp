#pragma once

#include "type-checker/sema.hpp"

#include <algorithm>
#include <atomic>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "name-resolution/native_modules.hpp"
#include "tooling/source_text.hpp"
#include "type-checker/debug/magic_identifiers.hpp"
#include "type-checker/method_signatures.hpp"

namespace a {

// Shared by bindVar/unify/constrainVar and the final type-variable check.
inline std::recursive_mutex gVarMutex;

// True when control can never continue past this statement.
namespace detail {
// A `break` that targets the current loop: found directly or inside an `if`,
// but not inside a nested loop/for/while/do (their breaks belong to them).
inline bool hasLoopBreak(const Stmt& stmt);
inline bool hasLoopBreakInBody(const std::vector<StmtPtr>& body) {
  for (const auto& s : body)
    if (s && hasLoopBreak(*s)) return true;
  return false;
}
inline bool hasLoopBreak(const Stmt& stmt) {
  if (dynamic_cast<const BreakStmt*>(&stmt)) return true;
  if (const auto* node = dynamic_cast<const IfStmt*>(&stmt)) {
    for (const auto& branch : node->branches)
      if (hasLoopBreakInBody(branch.body)) return true;
    if (!node->elseBody.empty() && hasLoopBreakInBody(node->elseBody)) return true;
  }
  return false;
}
}  // namespace detail

inline bool terminatesFlow(const Stmt& stmt) {
  if (dynamic_cast<const ReturnStmt*>(&stmt)) return true;
  if (dynamic_cast<const BreakStmt*>(&stmt)) return true;
  if (dynamic_cast<const ContinueStmt*>(&stmt)) return true;
  // `loop` only continues forever when nothing can `break` out of it.
  if (const auto* node = dynamic_cast<const LoopStmt*>(&stmt))
    return !detail::hasLoopBreakInBody(node->body);
  if (const auto* node = dynamic_cast<const IfStmt*>(&stmt)) {
    if (node->elseBody.empty()) return false;
    for (const auto& branch : node->branches) {
      if (branch.body.empty() || !terminatesFlow(*branch.body.back())) return false;
    }
    return terminatesFlow(*node->elseBody.back());
  }
  return false;
}

inline bool isConversionBuiltin(const std::string& name) {
  static const std::unordered_set<std::string> names = {
      "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64", "f32", "f64"};
  return names.count(name) != 0;
}

// If `expr` is an integer literal (possibly behind unary '-'), writes its
// mathematical value to `out`, sets `negated` when a '-' was applied, and
// returns true. Used by conversion builtins (`u8(-1)`) for range checks.
inline bool intLiteralValue(const Expr& expr, std::int64_t& out, bool& negated) {
  const Expr* cur = &expr;
  bool neg = false;
  while (true) {
    const auto* un = dynamic_cast<const UnaryExpr*>(cur);
    if (!un || un->op != "-" || un->postfix || !un->operand) break;
    neg = !neg;
    cur = un->operand.get();
  }
  if (const auto* lit = dynamic_cast<const IntLitExpr*>(cur)) {
    // Guard the INT64_MIN edge (reachable via hex literals like 0x8000...).
    out = neg && lit->value != INT64_MIN ? -lit->value : lit->value;
    negated = neg;
    return true;
  }
  return false;
}

// True when `value` is representable by the sized integer `type` (TypeKind::Int
// with bits/isSigned set). `negated` marks values produced by an explicit
// unary '-', which matters for u64: a raw literal is a 64-bit pattern (any
// bit pattern is valid), while `-1` is not.
inline bool sizedIntHolds(const TypePtr& type, std::int64_t value, bool negated) {
  const int bits = type->bits < 1 ? 64 : type->bits;
  if (type->isSigned) {
    if (bits >= 64) return true;
    const std::int64_t lo = -(std::int64_t{1} << (bits - 1));
    const std::int64_t hi = (std::int64_t{1} << (bits - 1)) - 1;
    return value >= lo && value <= hi;
  }
  if (bits >= 64) return !negated || value >= 0;
  return value >= 0 && value <= ((std::int64_t{1} << bits) - 1);
}

inline bool isMathBuiltin(const std::string& name) {
  static const std::unordered_set<std::string> names = {
      "sqrt", "sin", "cos", "tan", "asin", "acos", "atan", "exp", "log",
      "floor", "ceil", "round", "trunc", "log2", "log10"};
  return names.count(name) != 0;
}

inline bool isKnownBuiltin(const std::string& name) {
  static const std::unordered_set<std::string> names = {
      "print",    "eprint",   "input",     "len",      "str",      "abs",
      "int",      "float",    "bool",      "min",      "max",      "pow",
      "flush",    "type",     "isinstance",
      "read_file", "write_file",
      "read_bytes", "write_bytes",
      "append_file", "file_exists", "file_size", "dot", "matvec", "matvec_t",
      "matvec_add_t",
      "linalg_dot", "linalg_matvec", "linalg_matvec_t", "linalg_matvec_add_t",
      "matmul", "softmax", "attention",
      "linalg_matmul", "linalg_softmax", "linalg_attention", "f32s",
      "f32list", "array_dtype",
      "bulk_decode", "arr_shares_memory", "f16s", "bf16s",
      "math_ew_un", "math_ew_bin", "math_ew_bin_scalar", "math_ew_reduce",
      "math_ew_norm", "math_ew_softmax",
      "linalg_bmm", "linalg_einsum2",
      "fib_spawn", "fib_join", "fib_done",
      "list_dir", "remove_file", "create_dir",
      "remove_dir", "rename", "current_dir", "args", "now", "sleep", "panic", "assert",
      "open", "close",
      "assert_eq", "map",  "filter",   "reduce",   "any",
      "all",      "sum",      "join",      "random",   "random_int", "atan2",
      "set",      "tuple",    "list",      "dict",     "range",
      "sorted",   "reversed", "enumerate", "zip",
      "some",     "ok",       "err",
      "unsafe_get", "unsafe_set",
      "arena_new", "arena_pool", "arena_region", "arena_alloc", "arena_release",
      "arena_reset", "arena_used", "arena_total", "move", "copy",
      "borrow", "borrow_mut", "unsafe_address_of", "unsafe_load", "unsafe_store",
      "unsafe_offset", "py_buffer",
      "Some", "Ok", "Err", "ic", "repr", "Bytes", "bytes", "divmod", "cast",
      "bytes_new", "bytes_append", "bytes_to_str",
      "__repr__", "__debug_repr__", "__ic_format__",
      // LLVM-style intrinsics
      "ctz", "clz", "popcount", "bswap", "rotl", "rotr",
      "fma", "fabs", "copysign",
      "smin", "smax", "umin", "umax",
      "sadd_overflow", "ssub_overflow", "smul_overflow",
      "uadd_overflow", "usub_overflow", "umul_overflow",
      "expect", "likely", "unlikely"};
  if (names.count(name) != 0) return true;
  return isConversionBuiltin(name) || isMathBuiltin(name) || isStdlibBuiltin(name);
}

inline TypePtr builtinConstantType(const std::string& name) {
  if (name == "PI" || name == "E") return typeFloat(64);
  if (name == "stdout" || name == "stderr") return typeIO();
  // (bits, isSigned) per sized-int constant.
  static const std::unordered_map<std::string, std::pair<int, bool>> ints = {
      {"I8_MIN", {8, true}},   {"I8_MAX", {8, true}},
      {"I16_MIN", {16, true}}, {"I16_MAX", {16, true}},
      {"I32_MIN", {32, true}}, {"I32_MAX", {32, true}},
      {"I64_MIN", {64, true}}, {"I64_MAX", {64, true}},
      {"U8_MAX", {8, false}},  {"U16_MAX", {16, false}},
      {"U32_MAX", {32, false}}};
  if (auto it = ints.find(name); it != ints.end()) {
    return typeInt(it->second.first, it->second.second);
  }
  static const std::unordered_map<std::string, int> floats = {
      {"F32_MIN", 32}, {"F32_MAX", 32}, {"F64_MIN", 64}, {"F64_MAX", 64}};
  if (auto it = floats.find(name); it != floats.end()) {
    return typeFloat(it->second);
  }
  return nullptr;
}

inline bool isBuiltinConstant(const std::string& name) {
  return builtinConstantType(name) != nullptr;
}

// A fresh unconstrained type variable for values whose type is only known at
// runtime (Python interop results, dynamic builtin returns).
inline TypePtr dynamicType() {
  auto type = makeType(TypeKind::Var);
  type->allowUnresolved = true;
  return type;
}

// Promote the element types seen in a container literal so `[1, 2.0]` infers
// `[float]` instead of keeping the first element's integer constraint.
// Returns nullptr when no promotion is needed.
inline TypePtr promotedNumeric(const TypePtr& a, const TypePtr& b) {
  auto isFloatish = [](TypePtr t) {
    t = resolveType(t);
    if (!t) return false;
    return t->kind == TypeKind::Float ||
           (t->kind == TypeKind::Var && t->constraint == Constraint::Floating);
  };
  auto isIntish = [](TypePtr t) {
    t = resolveType(t);
    if (!t) return false;
    return t->kind == TypeKind::Int ||
           (t->kind == TypeKind::Var && t->constraint == Constraint::Integer);
  };
  TypePtr ar = resolveType(a);
  TypePtr br = resolveType(b);
  if (!ar || !br) return nullptr;
  if (ar->kind == TypeKind::Float && br->kind == TypeKind::Float) {
    return ar->bits >= br->bits ? a : b;
  }
  if ((isFloatish(a) && isIntish(b)) || (isIntish(a) && isFloatish(b))) {
    return typeFloat(64);
  }
  return nullptr;
}

// Element type of a homogeneous tuple (including `tuple[T, ...]`), or nullptr
// when the tuple is heterogeneous and iteration must stay dynamic.
inline TypePtr homogeneousTupleElement(const TypePtr& tuple) {
  TypePtr t = resolveType(tuple);
  if (!t || t->kind != TypeKind::Tuple || t->params.empty()) return nullptr;
  if (t->length == -2) return t->params[0];
  TypePtr first = resolveType(t->params[0]);
  if (!first) return nullptr;
  for (std::size_t i = 1; i < t->params.size(); ++i) {
    TypePtr p = resolveType(t->params[i]);
    if (!p || p->kind != first->kind) return nullptr;
    if (p->kind == TypeKind::Var && p->constraint != first->constraint)
      return nullptr;
  }
  return t->params[0];
}

// Collapses every whitespace run in an `ic` argument's source slice to a
// single space and trims the ends, so multi-line expressions stay on one
// debug line.
inline std::string collapseIcWhitespace(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool pendingSpace = false;
  for (char c : text) {
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
      pendingSpace = !out.empty();
      continue;
    }
    if (pendingSpace) {
      out.push_back(' ');
      pendingSpace = false;
    }
    out.push_back(c);
  }
  return out;
}

}  // namespace a
