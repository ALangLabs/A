#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "lexer/span.hpp"

namespace a {

enum class TypeKind {
  Error,
  Void,
  Bool,
  Int,
  Float,
  Char,
  String,
  Array,
  Range,
  Optional,
  Result,
  Tuple,
  Struct,
  Enum,
  Function,
  Module,
  Map,
  Set,
  Allocator,
  Pointer,
  // Opaque structured value produced by the json and binary modules. It has
  // no operators of its own; json.* and binary.* builtins inspect it.
  Json,
  // Opaque file/stream handle produced by open(), stdout, and stderr. The
  // runtime stores it as an integer handle; only print/eprint (via file=)
  // and close() inspect it.
  IO,
  // First-class byte buffer (Bytes(...)): a growable char buffer. Indexing
  // yields i64 0..255, iteration yields bytes, and len() is O(1).
  Bytes,
  // Fixed-width numeric SIMD vector `vector[T, N]` (also spelled `simd[T, N]`):
  // N lanes of numeric element type T, lowered to a native LLVM `<N x ty>`
  // vector inside expressions and boxed as a list of N avals at boundaries.
  Vector,
  // Python-typing `any`/`Any`: the dynamic top type. Unifies with (and is
  // unified by) every type without binding anything; use sites treat values
  // of this type like untyped (Var) values.
  Any,
  // Python-typing union `T | U | ...` (also `Union[T, U]`). Members live in
  // `params`. `None` members are folded into Optional at resolution time, so
  // a Union never directly contains a None member.
  Union,
  Var,
};

enum class Constraint { None, Integer, Floating, Numeric };

struct Type;
using TypePtr = std::shared_ptr<Type>;

struct Type {
  TypeKind kind = TypeKind::Error;
  int bits = 0;
  bool isSigned = true;
  TypePtr elem;
  TypePtr errorType;  // for Result<T, E>
  std::string structName;
  int moduleId = -1;
  std::vector<TypePtr> params;
  TypePtr ret;
  // Static length for fixed-size arrays; -1 means dynamically sized.
  std::int64_t length = -1;

  // Used when kind == Var.
  int varId = 0;
  Constraint constraint = Constraint::None;
  bool allowDefault = false;
  // Set on the concrete type a type variable defaults to (e.g. an unconstrained
  // integer literal becoming int). Literal range checks skip these so broad
  // inferred defaults never turn into spurious range errors.
  bool implicitDefault = false;
  bool allowUnresolved = false;  // e.g. the element type of a bare `None`
  // True for the inferred type of an unannotated parameter: its type comes
  // from call sites, and they may disagree (`assert_eq("a", "b")` and
  // `assert_eq(["a"], ["b"])`), so no single one of them may pin it.
  bool paramPlaceholder = false;
  // True when this type was written explicitly in source (a variable/field/
  // parameter/return annotation) rather than inferred. Type errors are only
  // hard-failed against annotated types, so dynamically inferred container
  // element types keep the language's Python-style permissiveness.
  bool fromAnnotation = false;
  std::string varDescription;
  Span varSpan;
  TypePtr link;
};

inline TypePtr resolveType(TypePtr type) {
  while (type && type->kind == TypeKind::Var && type->link) type = type->link;
  return type;
}

inline TypePtr makeType(TypeKind kind) {
  auto type = std::make_shared<Type>();
  type->kind = kind;
  return type;
}

inline TypePtr typeError() { return makeType(TypeKind::Error); }
inline TypePtr typeVoid() { return makeType(TypeKind::Void); }
inline TypePtr typeBool() { return makeType(TypeKind::Bool); }
inline TypePtr typeChar() { return makeType(TypeKind::Char); }
inline TypePtr typeString() { return makeType(TypeKind::String); }

inline TypePtr typeInt(int bits, bool isSigned) {
  auto type = makeType(TypeKind::Int);
  type->bits = bits;
  type->isSigned = isSigned;
  return type;
}

inline TypePtr typeFloat(int bits) {
  auto type = makeType(TypeKind::Float);
  type->bits = bits;
  return type;
}

inline TypePtr typeArray(TypePtr elem, std::int64_t length = -1) {
  auto type = makeType(TypeKind::Array);
  type->elem = std::move(elem);
  type->length = length;
  return type;
}

inline TypePtr typeVector(TypePtr elem, std::int64_t lanes) {
  auto type = makeType(TypeKind::Vector);
  type->elem = std::move(elem);
  type->length = lanes;
  return type;
}

inline TypePtr typeRange(TypePtr elem) {
  auto type = makeType(TypeKind::Range);
  type->elem = std::move(elem);
  return type;
}

inline TypePtr typeOptional(TypePtr elem) {
  auto type = makeType(TypeKind::Optional);
  type->elem = std::move(elem);
  return type;
}

inline TypePtr typeResult(TypePtr value, TypePtr error) {
  auto type = makeType(TypeKind::Result);
  type->elem = std::move(value);
  type->errorType = std::move(error);
  return type;
}

inline TypePtr typeMap(TypePtr key, TypePtr value) {
  auto type = makeType(TypeKind::Map);
  type->elem = std::move(key);
  type->params = {std::move(value)};
  return type;
}

inline TypePtr typeSet(TypePtr elem) {
  auto type = makeType(TypeKind::Set);
  type->elem = std::move(elem);
  return type;
}

inline TypePtr typeAllocator() { return makeType(TypeKind::Allocator); }
inline TypePtr typeJson() { return makeType(TypeKind::Json); }
inline TypePtr typeIO() { return makeType(TypeKind::IO); }
inline TypePtr typeBytes() { return makeType(TypeKind::Bytes); }

inline TypePtr typePointer(TypePtr elem) {
  auto type = makeType(TypeKind::Pointer);
  type->elem = std::move(elem);
  return type;
}

inline TypePtr typeTuple(std::vector<TypePtr> elements) {
  auto type = makeType(TypeKind::Tuple);
  type->params = std::move(elements);
  return type;
}

// `tuple[T, ...]` — homogeneous variable-length tuple (Python typing). Stored
// as Tuple with length == -2 and params == {T}; unify() treats it as "any
// arity of T".
inline TypePtr typeTupleVariadic(TypePtr elem) {
  auto type = makeType(TypeKind::Tuple);
  type->params = {std::move(elem)};
  type->length = -2;
  return type;
}

inline TypePtr typeUnion(std::vector<TypePtr> members) {
  auto type = makeType(TypeKind::Union);
  type->params = std::move(members);
  return type;
}

inline TypePtr typeAny() { return makeType(TypeKind::Any); }

inline TypePtr typeStruct(const std::string& name) {
  auto type = makeType(TypeKind::Struct);
  type->structName = name;
  return type;
}

inline TypePtr typeModule(int moduleId) {
  auto type = makeType(TypeKind::Module);
  type->moduleId = moduleId;
  return type;
}

inline TypePtr typeEnum(const std::string& name) {
  auto type = makeType(TypeKind::Enum);
  type->structName = name;
  return type;
}

inline TypePtr typeNativeModule(const std::string& name) {
  auto type = makeType(TypeKind::Module);
  type->structName = name;
  return type;
}

inline std::string shortName(const std::string& qualified) {
  std::size_t pos = qualified.rfind("::");
  return pos == std::string::npos ? qualified : qualified.substr(pos + 2);
}

inline TypePtr typeFunction(std::vector<TypePtr> params, TypePtr ret) {
  auto type = makeType(TypeKind::Function);
  type->params = std::move(params);
  type->ret = std::move(ret);
  return type;
}

inline bool isIntegerType(const TypePtr& type) {
  TypePtr t = resolveType(type);
  return t && t->kind == TypeKind::Int;
}

inline bool isFloatType(const TypePtr& type) {
  TypePtr t = resolveType(type);
  return t && t->kind == TypeKind::Float;
}

inline bool isNumericType(const TypePtr& type) {
  TypePtr t = resolveType(type);
  return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float);
}

// True for the dynamic placeholder type: an unresolved variable left open on
// purpose (`allowUnresolved`). Unannotated parameters/returns stay like this
// when the body never pins them, so each use is polymorphic.
inline bool isOpenDynamic(const TypePtr& type) {
  TypePtr t = resolveType(type);
  return t && t->kind == TypeKind::Var && t->constraint == Constraint::None &&
         t->allowUnresolved;
}

inline TypePtr builtinTypeByName(const std::string& name) {
  if (name == "bool") return typeBool();
  if (name == "char") return typeChar();
  if (name == "String" || name == "str") return typeString();
  if (name == "int") return typeInt(64, true);
  if (name == "float") return typeFloat(64);
  if (name == "void") return typeVoid();
  if (name == "Allocator") return typeAllocator();
  if (name == "Json") return typeJson();
  if (name == "IO") return typeIO();
  if (name == "Bytes") return typeBytes();
  if (name == "Pointer") return typePointer(typeError());
  if (name == "i8") return typeInt(8, true);
  if (name == "i16") return typeInt(16, true);
  if (name == "i32") return typeInt(32, true);
  if (name == "i64") return typeInt(64, true);
  if (name == "u8") return typeInt(8, false);
  if (name == "u16") return typeInt(16, false);
  if (name == "u32") return typeInt(32, false);
  if (name == "u64") return typeInt(64, false);
  if (name == "f32") return typeFloat(32);
  if (name == "f64") return typeFloat(64);
  return nullptr;
}

inline std::string typeName(const TypePtr& type) {
  TypePtr t = resolveType(type);
  if (!t) return "unknown";
  switch (t->kind) {
    case TypeKind::Error: return "error";
    case TypeKind::Void: return "void";
    case TypeKind::Bool: return "bool";
    case TypeKind::Char: return "char";
    case TypeKind::String: return "String";
    case TypeKind::Int:
      // The 64-bit defaults display as the canonical `int`/`float` names;
      // explicit-width types keep their spellings.
      if (t->bits == 64 && t->isSigned) return "int";
      return (t->isSigned ? "i" : "u") + std::to_string(t->bits);
    case TypeKind::Float:
      if (t->bits == 64) return "float";
      return "f" + std::to_string(t->bits);
    case TypeKind::Array: {
      if (t->length < 0) return "[" + typeName(t->elem) + "]";
      std::string dims;
      TypePtr current = t;
      while (current && current->kind == TypeKind::Array && current->length >= 0) {
        dims += "[" + std::to_string(current->length) + "]";
        current = resolveType(current->elem);
      }
      return typeName(current) + dims;
    }
    case TypeKind::Vector:
      return "vector[" + typeName(t->elem) + ", " +
             std::to_string(t->length) + "]";
    case TypeKind::Range: return "range<" + typeName(t->elem) + ">";
    case TypeKind::Optional: return typeName(t->elem) + "?";
    case TypeKind::Result: return "Result<" + typeName(t->elem) + ", " + typeName(t->errorType) + ">";
    case TypeKind::Map: return "map<" + typeName(t->elem) + ", " + typeName(t->params[0]) + ">";
    case TypeKind::Set: return "set<" + typeName(t->elem) + ">";
    case TypeKind::Allocator: return "Allocator";
    case TypeKind::Pointer: return "Pointer<" + typeName(t->elem) + ">";
    case TypeKind::Json: return "Json";
    case TypeKind::IO: return "IO";
    case TypeKind::Bytes: return "Bytes";
    case TypeKind::Tuple: {
      if (t->length == -2) {
        // `tuple[T, ...]`: homogeneous variable-length tuple.
        return "tuple[" + typeName(t->params[0]) + ", ...]";
      }
      std::string s = "(";
      for (std::size_t i = 0; i < t->params.size(); ++i) {
        if (i) s += ", ";
        s += typeName(t->params[i]);
      }
      s += ")";
      return s;
    }
    case TypeKind::Struct: return shortName(t->structName);
    case TypeKind::Enum: return shortName(t->structName);
    case TypeKind::Module:
      return t->moduleId >= 0 ? "<module>" : "<native module " + t->structName + ">";
    case TypeKind::Function: {
      std::string s = "fn(";
      for (std::size_t i = 0; i < t->params.size(); ++i) {
        if (i) s += ", ";
        s += typeName(t->params[i]);
      }
      s += ") -> " + typeName(t->ret);
      return s;
    }
    case TypeKind::Union: {
      std::string s;
      for (std::size_t i = 0; i < t->params.size(); ++i) {
        if (i) s += " | ";
        s += typeName(t->params[i]);
      }
      return s.empty() ? "any" : s;
    }
    case TypeKind::Any: return "any";
    case TypeKind::Var:
      switch (t->constraint) {
        case Constraint::Integer: return "an integer type";
        case Constraint::Floating: return "a float type";
        case Constraint::Numeric: return "a numeric type";
        default: return "an unknown type";
      }
  }
  return "unknown";
}

}  // namespace a
