#pragma once

#include "server.hpp"
#include "diagnostics.hpp"
#include "docs.hpp"
#include "synth_docs.hpp"
#include "text_utils.hpp"

#include "analysis.hpp"
#include "json.hpp"
#include "name-resolution/builtin_docs.hpp"
#include "name-resolution/native_modules.hpp"
#include "tooling/formatter.hpp"
#include "type-checker/method_signatures.hpp"

#include <algorithm>
#include <cctype>
#include <climits>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace a::lsp {

namespace fs = std::filesystem;
using a::Diagnostic;
using a::Severity;
using a::Span;
using a::Tok;
using a::Token;
using a::lsp::Compilation;
using a::lsp::FileIndex;
using a::lsp::ResolvedSymbol;
using a::lsp::SymbolDef;
using a::lsp::SymbolKind;

// canonicalPath is a filesystem syscall; per-request loops that resolve many
// tokens should memoize it per module path.
inline std::string canonicalPathCached(std::unordered_map<std::string, std::string>& cache,
                                       const std::string& path) {
  const auto it = cache.find(path);
  if (it != cache.end()) return it->second;
  return cache.emplace(path, canonicalPath(path)).first->second;
}

// Feature-handler translation units include this header and must
// close namespace a::lsp at the end of the file.
