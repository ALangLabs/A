#include "type-checker/sema_internal.hpp"

#include <cctype>

namespace a {
namespace {

bool patternIrrefutable(const Pattern& p) {
  switch (p.kind) {
    case Pattern::Kind::Wildcard:
    case Pattern::Kind::Binding:
      return true;
    case Pattern::Kind::Literal:
    case Pattern::Kind::Range:
      return false;
    case Pattern::Kind::Variant:
    case Pattern::Kind::Tuple:
    case Pattern::Kind::Or:
      for (const Pattern& sub : p.subpatterns) {
        if (!patternIrrefutable(sub)) return false;
      }
      return true;
  }
  return false;
}

}  // namespace

void Sema::checkPattern(Pattern& pattern, TypePtr subjectType, std::vector<PatternBinding>& bindings) {
  switch (pattern.kind) {
    case Pattern::Kind::Wildcard:
      return;
    case Pattern::Kind::Literal: {
      TypePtr valueType = inferExpr(*pattern.value);
      if (!unify(valueType, subjectType)) {
        sink_.error(pattern.span,
                    "This pattern has type " + typeName(valueType) + ", but the match subject has "
                    "type " + typeName(subjectType) + ".");
      }
      return;
    }
    case Pattern::Kind::Range:
      break;
    case Pattern::Kind::Binding: {
      for (const PatternBinding& b : bindings) {
        if (b.name == pattern.name) {
          sink_.error(pattern.span, "Duplicate pattern binding '" + pattern.name + "'.",
                      "Each name bound by one pattern must be unique.");
          return;
        }
      }
      PatternBinding binding;
      binding.name = pattern.name;
      binding.span = pattern.span;
      binding.type = subjectType;
      bindings.push_back(std::move(binding));
      return;
    }
    case Pattern::Kind::Tuple: {
      TypePtr subject = resolveType(subjectType);
      if (subject->kind != TypeKind::Tuple) {
        if (subject->kind != TypeKind::Error) {
          sink_.error(pattern.span, "A tuple pattern cannot match a value of type " +
                                        typeName(subjectType) + ".");
        }
        return;
      }
      // `tuple[T, ...]` matches a tuple of any arity, binding every name to T.
      if (subject->length == -2 && !subject->params.empty()) {
        for (std::size_t i = 0; i < pattern.subpatterns.size(); ++i) {
          checkPattern(pattern.subpatterns[i], subject->params[0], bindings);
        }
        return;
      }
      if (subject->params.size() != pattern.subpatterns.size()) {
        sink_.error(pattern.span,
                    "This tuple has " + std::to_string(subject->params.size()) +
                        " element(s), but the pattern binds " +
                        std::to_string(pattern.subpatterns.size()) + ".");
        return;
      }
      for (std::size_t i = 0; i < pattern.subpatterns.size(); ++i) {
        checkPattern(pattern.subpatterns[i], subject->params[i], bindings);
      }
      return;
    }
    case Pattern::Kind::Or: {
      std::vector<PatternBinding> common;
      bool first = true;
      for (Pattern& alt : pattern.subpatterns) {
        std::vector<PatternBinding> local;
        checkPattern(alt, subjectType, local);
        if (first) {
          common = std::move(local);
          first = false;
          continue;
        }
        bool mismatch = local.size() != common.size();
        for (const PatternBinding& b : local) {
          bool found = false;
          for (const PatternBinding& c : common) {
            if (c.name == b.name && unify(b.type, c.type)) {
              found = true;
              break;
            }
          }
          if (!found) mismatch = true;
        }
        if (mismatch) {
          sink_.error(alt.span, "All '|' pattern alternatives must bind the same names and types.",
                      "Add bindings to the other alternatives, or use '_'.");
          return;
        }
      }
      for (PatternBinding& b : common) bindings.push_back(std::move(b));
      return;
    }
    case Pattern::Kind::Variant:
      break;
  }

  if (pattern.kind == Pattern::Kind::Variant) {
    TypePtr subject = resolveType(subjectType);
    auto* ctor = dynamic_cast<FieldExpr*>(pattern.ctor.get());
    if (!ctor) {
      sink_.error(pattern.span, "Variant patterns must be qualified, e.g. Shape.Circle(...).");
      return;
    }
    const bool dynamicSubject =
        subject->kind == TypeKind::Var || subject->kind == TypeKind::Error;
    EnumInfo* infoPtr = nullptr;
    if (!dynamicSubject) {
      if (subject->kind != TypeKind::Enum) {
        sink_.error(pattern.span,
                    "A variant pattern cannot match a value of type " + typeName(subjectType) +
                        ".",
                    "Variant patterns require a subject of algebraic enum type.");
        return;
      }
      auto infoIt = enums_.find(subject->structName);
      if (infoIt == enums_.end() || !infoIt->second.algebraic) {
        sink_.error(pattern.span,
                    "A variant pattern cannot match a value of type " + typeName(subjectType) + ".",
                    "Only enums with payload variants support destructuring patterns.");
        return;
      }
      infoPtr = &infoIt->second;
    } else {
      // Dynamic (unannotated) subject: identify the enum from the pattern's
      // namespace (Shape.Circle / mod.Shape.Circle).
      std::string ns;
      if (auto* ie = dynamic_cast<IdentExpr*>(ctor->object.get())) ns = ie->name;
      else if (auto* fe = dynamic_cast<FieldExpr*>(ctor->object.get())) ns = fe->field;
      if (!ns.empty()) {
        auto it = enums_.find(qualified(ns));
        if (it == enums_.end()) it = enums_.find(ns);
        if (it != enums_.end() && it->second.algebraic) {
          infoPtr = &it->second;
        } else {
          for (auto& kv : enums_)
            if (kv.second.algebraic && shortName(kv.first) == ns) {
              infoPtr = &kv.second;
              break;
            }
        }
      }
      if (!infoPtr) {
        // Cannot identify the enum statically: check payloads as dynamic values.
        for (auto& sub : pattern.subpatterns) {
          auto v = std::make_shared<Type>();
          v->kind = TypeKind::Var;
          v->allowUnresolved = true;
          checkPattern(sub, v, bindings);
        }
        return;
      }
    }
    EnumInfo& info = *infoPtr;
    if (!dynamicSubject && !enumNamespaceUse(ctor->object, info.name)) {
      sink_.error(pattern.span,
                  "Variant pattern '" + ctor->field + "' does not belong to enum '" +
                      shortName(info.name) + "'.");
      return;
    }
    const VariantInfo* variant = info.findVariant(ctor->field);
    if (!variant) {
      sink_.error(ctor->fieldSpan, "Enum '" + shortName(info.name) + "' has no variant named '" +
                                       ctor->field + "'.");
      return;
    }
    if (variant->fields.size() != pattern.subpatterns.size()) {
      sink_.error(pattern.span,
                  "Variant '" + shortName(info.name) + "." + variant->name + "' has " +
                      std::to_string(variant->fields.size()) + " payload field(s), but the pattern "
                      "binds " +
                      std::to_string(pattern.subpatterns.size()) + ".",
                  "Bind each payload field, or use '_' for fields you do not need.");
      return;
    }
    auto mapping = typeParamMapping(info.typeParamVars, subject->params);
    pattern.variantFields.clear();
    for (const auto& field : variant->fields) pattern.variantFields.push_back(field.first);
    for (std::size_t i = 0; i < pattern.subpatterns.size(); ++i) {
      TypePtr fieldType =
          mapping.empty() ? variant->fields[i].second
                          : instantiateType(variant->fields[i].second, mapping);
      checkPattern(pattern.subpatterns[i], fieldType, bindings);
    }
    return;
  }

  // Range pattern.
  TypePtr start = inferExpr(*pattern.rangeStart);
  TypePtr end = inferExpr(*pattern.rangeEnd);
  requireInteger(start, pattern.rangeStart->span, "The range pattern start");
  requireInteger(end, pattern.rangeEnd->span, "The range pattern end");
  if (!unify(start, end)) {
    sink_.error(pattern.span, "Range pattern endpoints must have the same type, found " +
                                  typeName(start) + " and " + typeName(end) + ".");
    return;
  }
  if (!unify(start, subjectType)) {
    sink_.error(pattern.span,
                "This range pattern has type " + typeName(start) + ", but the match subject has "
                "type " + typeName(subjectType) + ".");
    return;
  }
}

void Sema::collectPatternCoverage(Pattern& pattern, const EnumInfo& info,
                                  std::vector<std::string>& covered, bool& catchAll) {
  if (pattern.kind == Pattern::Kind::Wildcard) {
    catchAll = true;
    return;
  }
  if (pattern.kind == Pattern::Kind::Literal) {
    auto* field = dynamic_cast<FieldExpr*>(pattern.value.get());
    if (!field || !enumNamespaceUse(field->object, info.name)) return;
    const VariantInfo* variant = info.findVariant(field->field);
    if (!variant || !variant->fields.empty()) return;
    if (std::find(covered.begin(), covered.end(), variant->name) == covered.end()) {
      covered.push_back(variant->name);
    }
    return;
  }
  if (!patternIrrefutable(pattern)) return;
  if (pattern.kind == Pattern::Kind::Variant) {
    auto* ctor = dynamic_cast<FieldExpr*>(pattern.ctor.get());
    const VariantInfo* variant = ctor ? info.findVariant(ctor->field) : nullptr;
    if (variant && std::find(covered.begin(), covered.end(), variant->name) == covered.end()) {
      covered.push_back(variant->name);
    }
    return;
  }
  if (pattern.kind == Pattern::Kind::Or) {
    for (Pattern& alt : pattern.subpatterns) {
      collectPatternCoverage(alt, info, covered, catchAll);
    }
  }
}

TypePtr Sema::inferMatch(MatchExpr& expr) {
  TypePtr subject = inferExpr(*expr.subject);
  TypePtr result;
  bool sawResult = false;

  const EnumInfo* enumInfo = nullptr;
  TypePtr subjectResolved = resolveType(subject);
  if (subjectResolved->kind == TypeKind::Enum) {
    auto found = enums_.find(subjectResolved->structName);
    if (found != enums_.end() && found->second.algebraic) enumInfo = &found->second;
  }

  for (auto& arm : expr.arms) {
    pushScope();
    std::vector<PatternBinding> bindings;
    checkPattern(arm.pattern, subject, bindings);
    for (const PatternBinding& binding : bindings) {
      declareVar(binding.name, binding.span, binding.type, false, "pattern binding");
    }
    if (arm.guard) {
      requireBool(inferExpr(*arm.guard), arm.guard->span, "A match guard");
    }
    TypePtr armType = inferExpr(*arm.result);
    if (resolveType(armType)->kind == TypeKind::Void) {
      sink_.error(arm.result->span, "A match arm must produce a value.");
      armType = typeError();
    }
    if (!sawResult) {
      result = armType;
      sawResult = true;
    } else if (!unify(result, armType)) {
      sink_.error(arm.result->span,
                  "All match arms must produce the same type, found " + typeName(result) +
                      " and " + typeName(armType) + ".");
    }
    popScope();
  }

  if (enumInfo) {
    std::vector<std::string> covered;
    bool catchAll = false;
    for (auto& arm : expr.arms) {
      if (arm.guard) continue;
      collectPatternCoverage(arm.pattern, *enumInfo, covered, catchAll);
      if (catchAll) break;
    }
    if (!catchAll) {
      std::vector<std::string> missing;
      for (const VariantInfo& variant : enumInfo->variants) {
        if (std::find(covered.begin(), covered.end(), variant.name) == covered.end()) {
          missing.push_back(variant.name);
        }
      }
      if (!missing.empty()) {
        std::string list;
        for (std::size_t i = 0; i < missing.size(); ++i) {
          if (i) list += i + 1 == missing.size() ? " and " : ", ";
          list += "'" + missing[i] + "'";
        }
        sink_.error(expr.span, std::string("Non-exhaustive match: no arm covers variant") +
                                  (missing.size() == 1 ? "" : "s") + " " + list + ".",
                    "Add arms for the missing variant(s), or a final '_ => ...' arm.");
      }
    }
  } else {
    const MatchArm& last = expr.arms.back();
    if (last.pattern.kind != Pattern::Kind::Wildcard || last.guard) {
      sink_.error(expr.span,
                  "A match expression must end with an unguarded '_' arm.",
                  "Add '_ => ...' so every value is handled.");
    }
  }

  return sawResult ? result : typeError();
}

TypePtr Sema::inferTry(TryExpr& expr) {
  TypePtr operand = inferExpr(*expr.operand);
  TypePtr resolved = resolveType(operand);
  if (resolved->kind == TypeKind::Optional) {
    if (currentReturnType_) {
      TypePtr ret = resolveType(currentReturnType_);
      if (ret->kind == TypeKind::Optional) {
        if (!unify(ret->elem, resolved->elem)) {
          sink_.error(expr.span, "The value produced by '? does not match the function's "
                                 "optional return type.");
        }
      } else if (ret->kind == TypeKind::Var) {
        // Unannotated (inferred/dynamic) return type: accept the propagation
        // and let the first concrete return refine the signature.
        unify(currentReturnType_, operand);
      } else if (ret->kind != TypeKind::Error) {
        sink_.error(expr.span,
                    "Using '?' on an optional requires the function to return an optional.",
                    "Return '" + typeName(resolved) + "' or change the function's return type "
                    "to " + typeName(resolved) + ".");
      }
    }
    return resolved->elem;
  }
  if (resolved->kind == TypeKind::Var || resolved->kind == TypeKind::Any ||
      resolved->kind == TypeKind::Union) {
    // Dynamic value: propagate whatever optional/result shape it carries at
    // runtime; the unwrapped value stays dynamic.
    return dynamicType();
  }
  if (resolved->kind != TypeKind::Result) {
    // `prelude.Err(...)`/`prelude.Ok(...)` return the plain `prelude.Result`
    // struct (fields ok/value/error), which is a different runtime
    // representation from the Ok/Err builtins' Result<T, E> value. `?` can
    // only propagate the builtin kind, so say so instead of the generic
    // "requires a Result" diagnostic.
    if (resolved->kind == TypeKind::Struct) {
      // Identify the prelude Result struct by shape (fields ok/value/error)
      // so the diagnostic does not depend on the module's qualified name.
      auto structIt = structs_.find(resolved->structName);
      bool isPreludeResult = structIt != structs_.end() &&
                             shortName(resolved->structName) == "Result";
      if (isPreludeResult) {
        bool hasOk = false, hasValue = false, hasError = false;
        for (const auto& f : structIt->second.fields) {
          hasOk = hasOk || f.first == "ok";
          hasValue = hasValue || f.first == "value";
          hasError = hasError || f.first == "error";
        }
        isPreludeResult = hasOk && hasValue && hasError;
      }
      if (isPreludeResult) {
        sink_.error(expr.operand->span,
                    "The '?' operator requires a Result value from Ok(...)/Err(...); "
                    "'prelude.Result' is a plain struct, not a Result<T, E>.",
                    "Use prelude.is_ok(r)/prelude.unwrap(r), or return Ok(...)/Err(...).");
        return typeError();
      }
    }
    if (resolved->kind != TypeKind::Error) {
      std::string message =
          "The '?' operator requires a Result or Optional value, found '" +
          typeName(resolved) + "'.";
      if (resolved->kind == TypeKind::Enum) {
        sink_.error(expr.operand->span, message,
                    "Match on the enum value, or return a Result from a helper instead.");
      } else {
        sink_.error(expr.operand->span, message);
      }
    }
    return typeError();
  }
  // The enclosing function must return a compatible Result.
  if (currentReturnType_) {
    TypePtr ret = resolveType(currentReturnType_);
    if (ret->kind == TypeKind::Result) {
      if (!unify(ret->errorType, resolved->errorType)) {
        sink_.error(expr.span, "The error type of '?' does not match the function's return type.");
      }
    } else if (ret->kind == TypeKind::Var) {
      // Inferred/dynamic return type: accept Result propagation too.
      unify(currentReturnType_, operand);
    } else if (ret->kind == TypeKind::Optional) {
      sink_.error(expr.span,
                  "Using '?' on a Result inside a function returning an optional loses the "
                  "error value.",
                  "Return a Result, or map the error to a value first.");
    }
  }
  return resolved->elem;
}

TypePtr Sema::inferComprehension(ComprehensionExpr& expr) {
  TypePtr elementType =
      iterableElementType(inferExpr(*expr.iterable), expr.iterable->span, "and comprehensions");

  pushScope();
  declareVar(expr.var, expr.varSpan, elementType, false, "loop variable");
  if (expr.condition) {
    requireBool(inferExpr(*expr.condition), expr.condition->span, "The comprehension condition");
  }
  TypePtr result = inferExpr(*expr.element);
  if (resolveType(result)->kind == TypeKind::Void) {
    sink_.error(expr.element->span, "A comprehension element must produce a value.");
    result = typeError();
  }
  popScope();
  return expr.isSet ? typeSet(result) : typeArray(result);
}

// ---------------------------------------------------------------- helpers

void Sema::requireBool(TypePtr type, Span span, const std::string& what) {
      TypePtr resolved = resolveType(type);
      if (resolved->kind == TypeKind::Bool) return;
      if (resolved->kind == TypeKind::Var) { unify(type, typeBool()); return; }
      // Union/any operands are decided at runtime.
      if (resolved->kind == TypeKind::Union || resolved->kind == TypeKind::Any) return;
      if (resolved->kind == TypeKind::Error) return;
      sink_.error(span, what + " must be bool, found " + typePhrase(type) + ".");
    }

    TypePtr Sema::dynamicOptionalElem(const TypePtr& type) const {
      TypePtr resolved = resolveType(type);
      if (!resolved || resolved->kind != TypeKind::Optional) return nullptr;
      TypePtr elem = resolveType(resolved->elem);
      return (elem && elem->kind == TypeKind::Var) ? elem : nullptr;
    }

    void Sema::requireInteger(TypePtr type, Span span, const std::string& what) {
  TypePtr resolved = resolveType(type);
  if (resolved->kind == TypeKind::Int) return;
  // A dynamic optional (e.g. `map.get` on an untyped receiver) may hold an
  // integer at runtime; concrete optionals still error below.
  if (dynamicOptionalElem(type)) return;
  if (resolved->kind == TypeKind::Var) {
    // A float-constrained variable (e.g. a `1.5` literal) can never become an
    // integer: constrainVar would merely merge the constraints to Numeric,
    // which still admits floats. Reject it outright.
    if (resolved->constraint == Constraint::Floating) {
      sink_.error(span, what + " must be an integer, found " + typePhrase(type) + ".");
      return;
    }
    if (constrainVar(type, Constraint::Integer)) return;
    return;
  }
  // Union/any operands are decided at runtime.
  if (resolved->kind == TypeKind::Union || resolved->kind == TypeKind::Any) return;
  if (resolved->kind == TypeKind::Error) return;
  sink_.error(span, what + " must be an integer, found " + typePhrase(type) + ".");
}

TypePtr Sema::requireNumeric(TypePtr type, Span span, const std::string& what) {
  TypePtr resolved = resolveType(type);
  if (resolved->kind == TypeKind::Int || resolved->kind == TypeKind::Float) return type;
  // Dynamic optional payload: the runtime value decides (None would panic,
  // same as any other dynamic operand).
  if (dynamicOptionalElem(type)) return type;
  if (resolved->kind == TypeKind::Var && constrainVar(type, Constraint::Numeric)) return type;
  // Union/any operands are decided at runtime.
  if (resolved->kind == TypeKind::Union || resolved->kind == TypeKind::Any) return type;
  sink_.error(span, what + " must be numeric, found " + typePhrase(type) + ".");
  return typeError();
}

void Sema::checkCompoundOp(TypePtr targetType) {
      if (resolveType(targetType)->kind == TypeKind::Var) {
        constrainVar(targetType, Constraint::Numeric);
      }
    }

    // NumPy hands out `array(...)` for both 1-D and n-D input; A carries the
    // rank in the parameter type, so a flat list where a nested one is wanted
    // (and vice versa) is a compile error. Neither message is self-evident to
    // someone porting NumPy code, so spell the fix out.
    std::string Sema::listCoercionHint(const TypePtr& actual, const TypePtr& expected) const {
      // Classify by the rendered type name so unresolved element types
      // ("[a float type]") are handled the same as concrete ones ("[float]").
      std::string actName = actual ? typeName(resolveType(actual)) : "";
      std::string expName = expected ? typeName(resolveType(expected)) : "";
      bool actualList = !actName.empty() && actName[0] == '[';
      if (!actualList) return "";
      bool actualNested = actName.size() > 1 && actName[1] == '[';
      bool expectedList = !expName.empty() && expName[0] == '[';
      bool expectedNested = expName.size() > 1 && expName[1] == '[';
      if (expectedList) {
        if (expectedNested && !actualNested)
          return "Wrap each row in its own list, e.g. [[1.0, 2.0], [3.0, 4.0]]; "
                 "for a 1-D array use the *_flat helper (array_flat/asarray_flat).";
        if (!expectedNested && actualNested)
          return "Pass a flat list of numbers, e.g. [1.0, 2.0, 3.0]; for a 2-D "
                 "array use the *_list helper (array/asarray_list).";
        return "";
      }
      if (expName.find("NDArray") != std::string::npos)
        return "Lists are not NDArrays; convert first with the module's "
               "constructor, e.g. array(...), array_flat(...), asarray_list(...) "
               "or asarray_flat(...).";
      return "";
    }

    int Sema::listRank(const TypePtr& type) const {
      TypePtr current = resolveType(type);
      int depth = 0;
      while (current && current->kind == TypeKind::Array) {
        ++depth;
        current = resolveType(current->elem);
      }
      return depth;
    }

    std::string Sema::shapeName(const TypePtr& type) const {
      TypePtr current = resolveType(type);
      int depth = 0;
      while (current && current->kind == TypeKind::Array) {
        ++depth;
        current = resolveType(current->elem);
      }
      if (depth == 0) return typeName(current);
      std::string leaf = current ? typeName(current) : "any";
      // An unresolved element type renders as constraint prose ("a float
      // type"); a shape is about nesting, so name the plain type a reader of
      // the literal would call it.
      if (leaf == "a float type") leaf = "float";
      else if (leaf == "an integer type") leaf = "i64";
      else if (leaf == "a numeric type") leaf = "number";
      else if (leaf == "an unknown type") leaf = "any";
      std::string out = leaf;
      for (int i = 0; i < depth; ++i) out = "[" + out + "]";
      return out;
    }

    bool Sema::reportShapeMismatch(TypePtr actual, TypePtr expected, Span span,
                                   const std::string& context) {
      // A dynamic argument fits any shape: the runtime decides. Same for a
      // parameter that is still a placeholder, and for anything already
      // failed.
      if (isOpenDynamic(actual) || isOpenDynamic(expected)) return false;
      TypePtr actualResolved = resolveType(actual);
      TypePtr expectedResolved = resolveType(expected);
      if (!actualResolved || !expectedResolved) return false;
      if (actualResolved->kind == TypeKind::Error || expectedResolved->kind == TypeKind::Error)
        return false;
      if (actualResolved->kind == TypeKind::Var || actualResolved->kind == TypeKind::Any ||
          actualResolved->kind == TypeKind::Union)
        return false;
      if (expectedResolved->kind == TypeKind::Var || expectedResolved->kind == TypeKind::Any ||
          expectedResolved->kind == TypeKind::Union)
        return false;
      const int actualRank = listRank(actualResolved);
      const int expectedRank = listRank(expectedResolved);
      if (actualRank == 0 || expectedRank == 0 || actualRank == expectedRank) return false;
      // A dynamic leaf on either side means the shape is not knowable here:
      // `[]`/`[any]` fit any nesting, and the runtime decides.
      auto leafDynamic = [this](const TypePtr& t) {
        TypePtr current = resolveType(t);
        while (current && current->kind == TypeKind::Array) current = resolveType(current->elem);
        if (!current) return true;
        switch (current->kind) {
          case TypeKind::Any: case TypeKind::Union: case TypeKind::Error: return true;
          case TypeKind::Var: return current->constraint == Constraint::None;
          default: return false;
        }
      };
      if (leafDynamic(actualResolved) || leafDynamic(expectedResolved)) return false;
      std::string what = context;
      if (what.rfind("in ", 0) == 0) what = what.substr(3);
      if (!what.empty()) what[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(what[0])));
      std::string message = what + " has shape " + shapeName(actualResolved) +
                            ", but the parameter expects " + shapeName(expectedResolved) + ".";
      std::string hint = "The argument is a " + std::to_string(actualRank) +
                         "-D list and the parameter is a " +
                         std::to_string(expectedRank) + "-D list.";
      std::string fix = listCoercionHint(actualResolved, expectedResolved);
      if (!fix.empty()) hint += " " + fix;
      sink_.error(span, message, hint);
      return true;
    }

    void Sema::reportMismatch(TypePtr actual, TypePtr expected, Span span,
                              const std::string& context) {
      TypePtr actualResolved = resolveType(actual);
      TypePtr expectedResolved = resolveType(expected);
      // Never complain about an already-failed check.
      if (actualResolved->kind == TypeKind::Error || expectedResolved->kind == TypeKind::Error)
        return;
      // Only enforce types the programmer wrote down. Element/return types that
      // were merely inferred (e.g. a list element type from its first append)
      // stay dynamic, matching the language's Python-style collection behavior.
      // Note: callers only reach this after unify() failed, and a failed
      // unify is conclusive — an unresolved variable either binds to the
      // expected type successfully or its constraint forbids the match — so
      // unresolved vars in `actual` do not suppress the diagnostic.
      if (!expectedResolved->fromAnnotation) return;
      std::string message = "Expected " + typePhrase(expected) + ", found " + typePhrase(actual);
      if (!context.empty()) message += " " + context;
      message += ".";
      sink_.error(span, message, listCoercionHint(actualResolved, expectedResolved));
    }

    std::string Sema::typePhrase(const TypePtr& type) const {
  TypePtr resolved = resolveType(type);
  if (!resolved) return "a value";
  if (resolved->kind == TypeKind::Var) {
    switch (resolved->constraint) {
      case Constraint::Integer: return "an integer";
      case Constraint::Floating: return "a float";
      case Constraint::Numeric: return "a number";
      case Constraint::None: return "a value of unknown type";
    }
  }
  if (resolved->kind == TypeKind::Any) return "any value";
  std::string name = typeName(resolved);
  // typeName() already includes an article for unresolved-variable shapes
  // (e.g. Optional<int-var> renders "an integer type?"); don't double it.
  if (name.rfind("an ", 0) == 0 || name.rfind("a ", 0) == 0) return name;
  char first = name.empty() ? 'x' : name[0];
  bool vowelSound = first == 'a' || first == 'e' || first == 'i' || first == 'o';
  return (vowelSound ? "an " : "a ") + name;
}

}  // namespace a
