#pragma once

// Semantic index for the A language server. The compiler already provides the
// lexer, parser, module loader, and type checker; this layer keeps the parsed
// program around and records the declaration/scope information that an editor
// needs for go-to-definition, references, hover, and completion.

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast/ast.hpp"
#include "diagnostics/diagnostics.hpp"
#include "lexer/lexer.hpp"
#include "name-resolution/module_loader.hpp"
#include "type-checker/sema.hpp"
#include "type-checker/types.hpp"

namespace a::lsp {

enum class SymbolKind : int {
  File = 1,
  Module = 2,
  Namespace = 3,
  Package = 4,
  Class = 5,
  Method = 6,
  Property = 7,
  Field = 8,
  Constructor = 9,
  Enum = 10,
  Interface = 11,
  Function = 12,
  Variable = 13,
  Constant = 14,
  String = 15,
  Number = 16,
  Boolean = 17,
  Array = 18,
  Object = 19,
  Key = 20,
  Null = 21,
  EnumMember = 22,
  Struct = 23,
  Event = 24,
  Operator = 25,
  TypeParameter = 26,
};

enum class CompletionKind : int {
  Text = 1,
  Method = 2,
  Function = 3,
  Constructor = 4,
  Field = 5,
  Variable = 6,
  Class = 7,
  Interface = 8,
  Module = 9,
  Property = 10,
  Unit = 11,
  Value = 12,
  Enum = 13,
  Keyword = 14,
  Snippet = 15,
  Color = 16,
  File = 17,
  Reference = 18,
  Folder = 19,
  EnumMember = 20,
  Constant = 21,
  Struct = 22,
  Event = 23,
  Operator = 24,
  TypeParameter = 25,
};

struct ScopeInfo {
  int parent = -1;
  int depth = 0;
  Span span;
  // For scopes opened by `impl Trait for Type`: the implemented type name,
  // so member lookup can find impl methods through the type's memberScope
  // chain, and the trait name for trait-impl hover hints. Empty for
  // ordinary scopes.
  std::string implTarget;
  std::string implTrait;
};

struct SymbolDef {
  std::string name;
  Span span;  // the name token
  SymbolKind kind = SymbolKind::Variable;
  std::string detail;
  std::string typeName;  // struct/enum type for variables/fields
  int scope = 0;
  bool hoisted = false;
  bool topLevel = false;
  bool parameter = false;   // fn/method/lambda parameter (semantic token `parameter`)
  int memberScope = -1;  // type member scope, or a callable's body scope
  std::string implementedTrait;  // trait this method implements, when known
};

// `alias` refers either to a whole module or to one name imported with
// `from ... import ...`. `span` covers the alias/member name used at the
// import site; `moduleSpan` covers the module specifier of a from-import
// (empty for whole-module imports, where `span` already covers it), so
// go-to-definition can jump both to members and to the module file itself.
struct ImportDef {
  std::string alias;
  std::string modulePath;
  int moduleId = -1;
  std::string member;
  bool wholeModule = true;
  Span span;
  Span moduleSpan;
};

struct FileIndex {
  std::string path;
  std::vector<ScopeInfo> scopes;
  std::vector<SymbolDef> symbols;
  std::vector<ImportDef> imports;
  // Lookup indices into `symbols`, filled by IndexBuilder while symbols are
  // added, so name/scope resolution does not rescan every symbol.
  std::unordered_map<std::string, std::vector<int>> symbolsByName;
  std::unordered_map<int, std::vector<int>> symbolsByScope;
};

// A member of a native module: `json.parse`, `math.PI`, ... Names are ordered
// as the editor should present them, with signature and documentation taken
// from the shared builtin table.
struct MemberInfo {
  std::string name;
  std::string signature;
  std::string documentation;
  bool isConstant = false;
};

std::vector<MemberInfo> nativeModuleMembers(const std::string& alias);

struct Compilation {
  std::string path;
  std::string text;
  DiagnosticSink sink;
  ModuleGraph graph;
  SemaResult sema;
  std::vector<FileIndex> indexes;                  // by module id
  std::vector<std::vector<Token>> tokensByModule;  // by module id
  std::vector<std::vector<Comment>> commentsByModule;  // by module id
  std::vector<std::string> textsByModule;          // by module id
  bool analyzed = false;                           // Sema ran without errors
  // textForPath memoization, filled lazily on first lookup
  // (canonicalPath is a filesystem syscall): module path -> canonical path,
  // and query path -> resolved text (nullptr cached for misses).
  mutable std::unordered_map<std::string, std::string> moduleCanonicals_;
  mutable std::unordered_map<std::string, const std::string*> textForPathCache_;

  const FileIndex* entryIndex() const;
  const FileIndex* indexForModule(int moduleId) const;
  const std::vector<Token>* entryTokens() const;
  const std::vector<Comment>* commentsForModule(int moduleId) const;
  const std::string* textForModule(int moduleId) const;
  const std::string* textForPath(const std::string& path) const;
};

struct ResolvedSymbol {
  const SymbolDef* symbol = nullptr;
  const FileIndex* file = nullptr;
  bool valid() const { return symbol != nullptr && file != nullptr; }
};

std::unique_ptr<Compilation> analyzeDocument(const std::string& path, const std::string& text,
                                             const std::vector<std::string>& modulePaths,
                                             const std::string& stdlibRoot);

// Resolves the identifier at `line`/`byteColumn` (both 1-based, byte columns).
ResolvedSymbol resolveAt(const Compilation& compilation, const FileIndex& file,
                         const std::vector<Token>& tokens, int line, int byteColumn);

// Resolves a specific identifier token. Used by reference search.
ResolvedSymbol resolveToken(const Compilation& compilation, const FileIndex& file,
                            const std::vector<Token>& tokens, int tokenIndex);

const SymbolDef* findTopLevel(const FileIndex& file, const std::string& name);
const SymbolDef* findStructMember(const Compilation& compilation, const FileIndex& file,
                                  const std::string& typeName, const std::string& member);
std::vector<const SymbolDef*> structMembers(const Compilation& compilation,
                                            const FileIndex& file, const std::string& typeName);

// All names visible at a position (scope chain plus imports and builtins).
std::vector<const SymbolDef*> visibleSymbols(const Compilation& compilation,
                                             const FileIndex& file, int line, int byteColumn);

// A call expression found by walking the module ASTs. Used by call hierarchy
// and parameter-name inlay hints; callee resolution stays with the caller
// (it needs the token stream).
struct CallSite {
  int moduleId = -1;
  Span callSpan;     // the whole call expression
  Span calleeSpan;   // the callee's name token (identifier or member name)
  std::vector<Span> positionalArgSpans;  // positional argument value spans, in order
  bool inCallable = false;
  SymbolKind callableKind = SymbolKind::Function;
  std::string callableName;    // "Type.method" for methods, plain name otherwise
  std::string callableDetail;  // signature text
  Span callableNameSpan;       // the callable's name token
  Span callableSpan;           // the callable's full declaration span
};

std::vector<CallSite> collectCallSites(const Compilation& compilation);

// A class/enum/trait declaration for textDocument/typeHierarchy.
struct TypeDeclInfo {
  int moduleId = -1;
  std::string name;
  SymbolKind kind = SymbolKind::Class;
  std::string detail;
  std::vector<std::string> parents;  // class base / trait parents
  Span nameSpan;
  Span span;
};

std::vector<TypeDeclInfo> collectTypeDecls(const Compilation& compilation);

// Finds the declaration (function, method, type, trait, alias) whose name
// span matches `line`/`col` (1-based) in the module at `path`. Returns nullptr
// when the module or declaration is absent; `moduleIdOut` receives the module.
const Stmt* findDeclAt(const Compilation& compilation, const std::string& path,
                       int line, int col, int* moduleIdOut = nullptr);

std::string typeExprText(const TypeExpr* type);
std::string signatureText(const FnDecl& decl);
std::string describeSymbol(const SymbolDef& symbol);

}  // namespace a::lsp
