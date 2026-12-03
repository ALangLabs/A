#pragma once
// Small helpers shared verbatim by the two MLIR emitters:
// mlir_emit.cpp (boxed llvm-dialect emitter) and mlir_emit_ad.cpp
// (`a`-dialect emitter). Keep this header to truly emitter-agnostic,
// identical utilities — the emit()/evalExpr() method bodies intentionally
// stay per-emitter.
#include <cstdint>
#include <cstdlib>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace a {
namespace mlirutil {

// A_TAG NaN-box tag and the inline-int magnitude limit shared by both
// emitters' aval encoding.
inline constexpr std::int64_t kAvalTag = -281474976710656LL;  // A_TAG
inline constexpr std::int64_t kInlineLim = INT64_C(1) << 46;
inline constexpr std::uint64_t kAvalPayloadMask = 0x0000FFFFFFFFFFFFULL;
inline constexpr std::int64_t kAvalNone = kAvalTag | 0x2;
inline constexpr std::int64_t kAvalNaNCanon = 9221120237041090560LL;
// Aval bool small constants (a_runtime.h A_TRUE/A_FALSE).
inline constexpr std::int64_t kAvalTrue = kAvalTag | 0x6;
inline constexpr std::int64_t kAvalFalse = kAvalTag | 0x4;

inline std::int64_t avalIntEncode(std::int64_t v) {
  std::uint64_t p = ((std::uint64_t)v << 1) | 1ULL;
  p &= 281474976710655ULL;
  return (std::int64_t)(kAvalTag | (std::int64_t)p);
}

// filename stem of a module path: "lib/mathx.astra" -> "mathx",
// "pkg/__init__.astra" -> "pkg".
// NOTE: distinct from name-resolution's stemOf() (module_loader.cpp),
// which uses std::filesystem and has different __init__ semantics.
inline std::string stemOf(const std::string& p) {
  std::string s = p;
  auto slash = s.find_last_of('/');
  if (slash != std::string::npos) s = s.substr(slash + 1);
  auto dot = s.find_last_of('.');
  if (dot != std::string::npos) s = s.substr(0, dot);
  if (s == "__init__") {
    std::string d = p.substr(0, slash == std::string::npos ? 0 : slash);
    auto s2 = d.find_last_of('/');
    d = s2 == std::string::npos ? d : d.substr(s2 + 1);
    return d;
  }
  return s;
}

// Builtin constants resolved for bare identifiers in evalIdent
// (mirrors LlvmEmitter::evalIdent kConsts).
inline const std::unordered_map<std::string, double> kBuiltinDConsts = {
    {"PI", 3.14159265358979323846}, {"E", 2.71828182845904523536},
    {"F32_MIN", -3.4028234663852886e38}, {"F32_MAX", 3.4028234663852886e38},
    {"F64_MIN", -1.7976931348623157e308}, {"F64_MAX", 1.7976931348623157e308},
};
inline const std::unordered_map<std::string, std::int64_t> kBuiltinIConsts = {
    {"I8_MIN", -128}, {"I8_MAX", 127},
    {"I16_MIN", -32768}, {"I16_MAX", 32767},
    {"I32_MIN", -2147483648LL}, {"I32_MAX", 2147483647LL},
    {"U8_MAX", 255}, {"U16_MAX", 65535}, {"U32_MAX", 4294967295LL},
};

// ---- auto-parfor helpers ---------------------------------------------------
// Deny-list of callee names that must not run inside a parfor worker
// (shared mutable state / side-effecting builtins).
inline bool pfDenyName(const std::string& n) {
  static const char* k[] = {
      "print","println","eprint","eprintln","printerr","panic","assert",
      "assert_eq","input","exit","write_file","append_file","write_bytes",
      "remove_file","remove_dir","create_dir","rename","system","popen",
      "kill","exec","spawn","join","done","cancel","append","extend",
      "insert","remove","pop","clear","update","add","discard","push",
      "send","sendall","sendto","write","writeall","recv","recvfrom",
      "accept","connect","bind","listen"};
  for (const char* d : k) if (n == d) return true;
  return false;
}

// A_PARFOR=0/off/no/false disables auto-parfor; default on.
inline bool parforEnabled() {
  const char* e = std::getenv("A_PARFOR");
  if (!e) return true;
  std::string v = e;
  return !(v == "0" || v == "off" || v == "no" || v == "false");
}

// Renders "  llvm.func @<name>(<typed args>) -> <ret>" for a compact
// "(args) -> ret" signature string (the runtime_sigs.hpp form; also used
// for the `a`-dialect emitter's local *_slow/floor/fmod sig table).
inline std::string runtimeDeclText(const std::string& name, const char* sig) {
  std::string s = sig;
  std::string args = s.substr(1, s.find(')') - 1);
  std::string ret = s.substr(s.find("->") + 3);
  while (!ret.empty() && ret.front() == ' ') ret.erase(ret.begin());
  // split arg types on commas not inside <>
  std::vector<std::string> tys;
  {
    std::string cur;
    int depth = 0;
    for (char ch : args) {
      if (ch == '<') ++depth;
      if (ch == '>') --depth;
      if (ch == ',' && depth == 0) { tys.push_back(cur); cur.clear(); }
      else cur += ch;
    }
    if (!cur.empty()) tys.push_back(cur);
  }
  std::string decl = "  llvm.func @" + name + "(";
  for (size_t i = 0; i < tys.size(); ++i) {
    if (i) decl += ", ";
    decl += "%a" + std::to_string(i) + ": " + tys[i];
  }
  decl += ")";
  if (ret != "()") decl += " -> " + ret;
  return decl;
}

// ---- module-text symbol scan ----------------------------------------------
// One-pass replacement for the defRe/refRe std::sregex_iterator pair used by
// emitModuleDecls/moduleTextWithDecls in both emitters:
//   defRe = "llvm\\.(?:func|mlir\\.global)[^@\\n]*@([A-Za-z_][A-Za-z0-9_]*)"
//   refRe = "@([A-Za-z_][A-Za-z0-9_]*)"
// `defined` collects the @ident introduced by an llvm.func/llvm.mlir.global
// op on the same line (a definition site); `referenced` collects every
// @ident in the text. Results are identical to the two regex passes.
inline bool isSymIdentStart(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
inline bool isSymIdentChar(char c) {
  return isSymIdentStart(c) || (c >= '0' && c <= '9');
}
// Two independent O(n) scans mirroring the old defRe/refRe regex passes:
//   defRe = "llvm\\.(?:func|mlir\\.global)[^@\\n]*@([A-Za-z_][A-Za-z0-9_]*)"
//   refRe = "@([A-Za-z_][A-Za-z0-9_]*)"
// They must stay independent: a keyword can start inside what refRe considers
// an identifier (`@xxllvm.func @y` defines y), and def-site names also count
// as referenced (callers subtract `defined` anyway). Keyword match is a
// plain substring test — `llvm.funcx`/`llvm.mlir.globalx` match, same as
// the unanchored regex.
inline void collectModuleSymbolRefs(const std::string& text,
                                    std::set<std::string>& defined,
                                    std::set<std::string>& referenced) {
  const std::size_t n = text.size();
  // refRe: every '@' + ident, anywhere in the text.
  for (std::size_t i = 0; i < n; ++i) {
    if (text[i] != '@' || i + 1 >= n || !isSymIdentStart(text[i + 1]))
      continue;
    std::size_t j = i + 1;
    while (j < n && isSymIdentChar(text[j])) ++j;
    referenced.insert(text.substr(i + 1, j - i - 1));
    i = j - 1;  // for-loop ++i lands on j
  }
  // defRe: leftmost non-overlapping matches. On a failed match the regex
  // engine advances ONE char, so a later keyword overlapping the failed
  // region still matches; on success scanning resumes after the ident.
  std::size_t i = 0;
  while (i < n) {
    std::size_t kwLen = 0;
    if (text.compare(i, 9, "llvm.func") == 0) {
      kwLen = 9;
    } else if (text.compare(i, 16, "llvm.mlir.global") == 0) {
      kwLen = 16;
    }
    if (kwLen == 0) {
      ++i;
      continue;
    }
    // [^@\n]*: only the FIRST '@' before the next newline can capture; if
    // it is not followed by an ident the whole match fails.
    std::size_t j = i + kwLen;
    while (j < n && text[j] != '@' && text[j] != '\n') ++j;
    if (j < n && text[j] == '@' && j + 1 < n &&
        isSymIdentStart(text[j + 1])) {
      std::size_t k = j + 1;
      while (k < n && isSymIdentChar(text[k])) ++k;
      defined.insert(text.substr(j + 1, k - j - 1));
      i = k;
      continue;
    }
    ++i;
  }
}

}  // namespace mlirutil
}  // namespace a
