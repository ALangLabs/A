#include "type-checker/sema_internal.hpp"

namespace a {
// ------------------------------------------------------------- statement checks

void Sema::checkStatements(std::vector<StmtPtr>& statements) {
  bool terminated = false;
  bool warned = false;
  for (auto& stmt : statements) {
    if (terminated && !warned) {
      sink_.warning(stmt->span, "W0002", "Unreachable statement.",
                    "Control cannot reach this statement because an earlier one always exits.");
      warned = true;
    }
    checkStatement(*stmt);
    if (!terminated && terminatesFlow(*stmt)) terminated = true;
  }
}

void Sema::checkStatement(Stmt& stmt) {
  if (auto* node = dynamic_cast<LetStmt*>(&stmt)) {
    checkLet(*node);
    return;
  }
  if (auto* node = dynamic_cast<AssignStmt*>(&stmt)) {
    checkAssign(*node);
    return;
  }
  if (auto* node = dynamic_cast<DestructureStmt*>(&stmt)) {
    checkDestructure(*node);
    return;
  }
  if (auto* node = dynamic_cast<ExprStmt*>(&stmt)) {
    inferExpr(*node->expr);
    return;
  }
  if (auto* node = dynamic_cast<IfStmt*>(&stmt)) {
    checkIf(*node);
    return;
  }
  if (auto* node = dynamic_cast<WhileStmt*>(&stmt)) {
    checkWhile(*node);
    return;
  }
  if (auto* node = dynamic_cast<DoWhileStmt*>(&stmt)) {
    checkDoWhile(*node);
    return;
  }
  if (auto* node = dynamic_cast<ForStmt*>(&stmt)) {
    checkFor(*node);
    return;
  }
  if (auto* node = dynamic_cast<LoopStmt*>(&stmt)) {
    checkLoop(*node);
    return;
  }
  if (auto* node = dynamic_cast<ReturnStmt*>(&stmt)) {
    checkReturn(*node);
    return;
  }
  if (auto* node = dynamic_cast<DeferStmt*>(&stmt)) {
    checkDefer(*node);
    return;
  }
  if (auto* node = dynamic_cast<BreakStmt*>(&stmt)) {
    if (loopDepth_ == 0) {
      sink_.error(node->span, "'break' used outside of a loop.");
    }
    if (deferDepth_ > 0) {
      sink_.error(node->span, "'break' cannot be used inside a defer statement.");
    }
    return;
  }
  if (auto* node = dynamic_cast<ContinueStmt*>(&stmt)) {
    if (loopDepth_ == 0) {
      sink_.error(node->span, "'continue' used outside of a loop.");
    }
    if (deferDepth_ > 0) {
      sink_.error(node->span, "'continue' cannot be used inside a defer statement.");
    }
    return;
  }
  if (auto* node = dynamic_cast<FnDecl*>(&stmt)) {
    sink_.error(node->nameSpan, "Functions can only be declared at the top level.");
    return;
  }
  if (auto* node = dynamic_cast<TraitDecl*>(&stmt)) {
    sink_.error(node->nameSpan, "Traits can only be declared at the top level.");
    return;
  }
  if (auto* node = dynamic_cast<ImplDecl*>(&stmt)) {
    sink_.error(node->span, "Conformances ('impl ... for') can only be declared at the top level.");
    return;
  }
  if (auto* node = dynamic_cast<StructDecl*>(&stmt)) {
    sink_.error(node->nameSpan, "Structs can only be declared at the top level.");
    return;
  }
  if (auto* node = dynamic_cast<EnumDecl*>(&stmt)) {
    sink_.error(node->nameSpan, "Enums can only be declared at the top level.");
    return;
  }
  if (auto* node = dynamic_cast<ImportStmt*>(&stmt)) {
    sink_.error(node->span, "Imports are only allowed at module top level.");
    return;
  }
  if (auto* node = dynamic_cast<FromImportStmt*>(&stmt)) {
    sink_.error(node->span, "Imports are only allowed at module top level.");
    return;
  }
}

void Sema::checkLet(LetStmt& stmt) {
  TypePtr initType = inferExpr(*stmt.init);
  TypePtr variableType = initType;
  TypePtr declaredTypeForCheck;
  if (stmt.type) {
    TypePtr declared = resolveTypeExpr(*stmt.type);
    if (resolveType(declared)->kind == TypeKind::Void) {
      sink_.error(stmt.span, "A variable cannot have type void.");
      declared = typeError();
    }
    declaredTypeForCheck = declared;
    if (coerceVectorInit(*stmt.init, declared)) {
      // List literal / scalar broadcast adopted as vector[T, N].
      variableType = declared;
    } else if (isOpenDynamic(initType)) {
      // A dynamic value fits any annotation without pinning its source type.
      variableType = declared;
    } else if (!unify(initType, declared)) {
      reportMismatch(initType, declared, stmt.init->span,
                     "in the initializer for '" + stmt.name + "'");
      variableType = declared;
    } else {
      checkFixedArrayLength(*stmt.init, declared);
      variableType = declared;
      // `int` and `float` are sizeless hints: when the initializer has a
      // concrete numeric type the binding adopts its width (int stays int,
      // float widens an int initializer to f64). Explicit-width spellings
      // like i32/u8/f32 keep their declared type.
      if (auto* named = dynamic_cast<NamedTypeExpr*>(stmt.type.get());
          named && named->qualifiers.empty() && named->typeArgs.empty()) {
        TypePtr initResolved = resolveType(initType);
        if (named->name == "int" && initResolved &&
            initResolved->kind == TypeKind::Int) {
          variableType = initType;
        } else if (named->name == "float" && initResolved) {
          if (initResolved->kind == TypeKind::Float) variableType = initType;
          if (initResolved->kind == TypeKind::Int) variableType = typeFloat(64);
        }
      }
    }
  } else if (resolveType(initType)->kind == TypeKind::Void) {
    sink_.error(stmt.init->span,
                "Cannot initialize '" + stmt.name + "' with a void value.");
    variableType = typeError();
  }

  declareVar(stmt.name, stmt.nameSpan, variableType, stmt.mutableBinding,
             "variable", false);
  // Remember the written annotation (if any) so later `x = ...` assignments
  // are checked against it even though the binding itself may rebind.
  if (VarSym* sym = lookupVar(stmt.name)) {
    sym->declaredType = stmt.type ? declaredTypeForCheck : nullptr;
  }
}

void Sema::checkAssign(AssignStmt& stmt) {
  if (auto* ident = dynamic_cast<IdentExpr*>(stmt.target.get())) {
    VarSym* sym = lookupVar(ident->name);
    if (!sym) {
      if (isBuiltinConstant(ident->name) || ident->name == "None") {
        sink_.error(ident->span,
                    "Cannot assign to the builtin constant '" + ident->name + "'.");
        inferExpr(*stmt.value);
        return;
      }
      if (stmt.op != "=") {
        sink_.error(stmt.target->span,
                    "Undefined variable '" + ident->name + "' in compound assignment.");
        return;
      }
      TypePtr valueType = inferExpr(*stmt.value);
      if (resolveType(valueType)->kind == TypeKind::Void) {
        sink_.error(stmt.value->span,
                    "Cannot initialize '" + ident->name + "' with a void value.");
        valueType = typeError();
      }
      declareVar(ident->name, ident->span, valueType, true);
      return;
    }

    TypePtr valueType = inferExpr(*stmt.value);
    if (stmt.op != "=") {
      sym->used = true;
      checkCompoundOp(sym->type);
      if (!unify(valueType, sym->type)) {
        reportMismatch(valueType, sym->type, stmt.value->span,
                       "in assignment to '" + ident->name + "'");
      } else {
        checkFixedArrayLength(*stmt.value, sym->type);
      }
    } else {
      // A binding with a written type annotation keeps that type on
      // reassignment; unannotated bindings rebind freely (Python-style).
      TypePtr declared = sym->declaredType ? resolveType(sym->declaredType) : nullptr;
      if (declared && declared->kind != TypeKind::Var &&
          declared->kind != TypeKind::Error && declared->kind != TypeKind::Void) {
        if (!coerceVectorInit(*stmt.value, sym->declaredType) &&
            !isOpenDynamic(valueType) &&
            !unify(valueType, sym->declaredType)) {
          reportMismatch(valueType, sym->declaredType, stmt.value->span,
                         "in assignment to '" + ident->name + "'");
        } else {
          checkFixedArrayLength(*stmt.value, sym->declaredType);
        }
      }
      sym->type = valueType;
    }
    return;
  }

  if (dynamic_cast<FieldExpr*>(stmt.target.get()) ||
      dynamic_cast<IndexExpr*>(stmt.target.get())) {
    TypePtr targetType = inferExpr(*stmt.target);
    // `Enum.Variant = value` addresses the enum's namespace, not a mutable
    // location; codegen has no assignment target for it, so reject it here
    // instead of silently accepting (and crashing at run time).
    if (auto* field = dynamic_cast<FieldExpr*>(stmt.target.get())) {
      auto objectIt = exprTypes_.find(field->object.get());
      if (objectIt != exprTypes_.end()) {
        TypePtr object = resolveType(objectIt->second);
        if (object->kind == TypeKind::Enum &&
            enumNamespaceUse(field->object, object->structName)) {
          sink_.error(stmt.target->span,
                      "Cannot assign to enum variant '" + shortName(object->structName) + "." +
                          field->field + "'.",
                      "Enum variants are constants; assign to a variable instead.");
          inferExpr(*stmt.value);
          return;
        }
      }
    }
    TypePtr valueType = inferExpr(*stmt.value);
    if (stmt.op != "=") {
      checkCompoundOp(targetType);
    }
    if (!unify(valueType, targetType)) {
      reportMismatch(valueType, targetType, stmt.value->span, "in assignment");
    } else {
      checkFixedArrayLength(*stmt.value, targetType);
    }
    return;
  }

  sink_.error(stmt.target->span,
              "Invalid assignment target.",
              "Only variables, struct fields, and array elements can be assigned to.");
}

void Sema::checkDestructure(DestructureStmt& stmt) {
  TypePtr valueType = inferExpr(*stmt.value);
  TypePtr resolved = resolveType(valueType);
  const std::size_t arity = stmt.names.size();

  // Destructuring iterates the right-hand side, so reject statically known
  // non-iterables and fixed-length arity mismatches. Dynamic iterables
  // (lists, strings, maps, sets, ranges) keep runtime-length semantics.
  if (resolved->kind != TypeKind::Error) {
    if (resolved->kind == TypeKind::Var) {
      // An unconstrained variable stays dynamic; a constrained one (e.g. an
      // integer literal that never unified) can never be iterable.
      if (resolved->constraint != Constraint::None) {
        sink_.error(stmt.value->span,
                    "Cannot destructure " + typePhrase(resolved) + ".",
                    "Destructuring requires an iterable value (array, tuple, string, map, "
                    "set, or range).");
      }
    } else {
      // A dynamic optional payload may be iterable at runtime.
      if (resolved->kind == TypeKind::Optional && dynamicOptionalElem(valueType)) {
        // fall through to dynamic binding below
      } else {
      bool iterable = true;
      std::int64_t knownLength = -1;
      switch (resolved->kind) {
        case TypeKind::Tuple:
          // `tuple[T, ...]` has any arity; fixed tuples have a known length.
          knownLength = resolved->length == -2
                            ? -1
                            : static_cast<std::int64_t>(resolved->params.size());
          break;
        case TypeKind::Array:
          knownLength = resolved->length;  // -1 for dynamically sized arrays
          break;
        case TypeKind::Range:
        case TypeKind::Set:
        case TypeKind::Map:
        case TypeKind::String:
        case TypeKind::Bytes:
          break;
        default:
          iterable = false;
          break;
      }
      if (!iterable) {
        sink_.error(stmt.value->span,
                    "Cannot destructure " + typePhrase(resolved) + ".",
                    "Destructuring requires an iterable value (array, tuple, string, map, "
                    "set, or range).");
      } else if (knownLength >= 0 && static_cast<std::int64_t>(arity) != knownLength) {
        sink_.error(stmt.value->span,
                    "Cannot destructure " + typeName(resolved) + " into " +
                        std::to_string(arity) + " name" + (arity == 1 ? "" : "s") + ".",
                    "The value has " + std::to_string(knownLength) + " element" +
                        (knownLength == 1 ? "" : "s") + "; the pattern binds " +
                        std::to_string(arity) + ".");
      }
      }
    }
  }

  // Infer each bound name from the iterable's element type so destructuring
  // keeps full type information (arrays, ranges, strings, maps, sets, bytes,
  // tuples) instead of falling back to a dynamic binding.
  auto elementAt = [&](std::size_t i) -> TypePtr {
    switch (resolved->kind) {
      case TypeKind::Tuple:
        if (resolved->length == -2 && !resolved->params.empty())
          return resolved->params[0];
        if (i < resolved->params.size()) return resolved->params[i];
        return dynamicType();
      case TypeKind::Array:
      case TypeKind::Range:
      case TypeKind::Set:
      case TypeKind::Map:
        return resolved->elem ? resolved->elem : dynamicType();
      case TypeKind::String:
        return typeChar();
      case TypeKind::Bytes:
        return typeInt(64, true);
      case TypeKind::Optional:
      default:
        return dynamicType();
    }
  };
  for (std::size_t i = 0; i < stmt.names.size(); ++i) {
    const std::string& name = stmt.names[i];
    if (name == "_") continue;
    TypePtr element = elementAt(i);
    if (resolveType(element)->kind == TypeKind::Void) element = dynamicType();
    declareVar(name, stmt.nameSpans[i], element, stmt.mutableBinding);
  }
}

std::vector<std::pair<std::string, bool>> Sema::narrowingFacts(Expr& cond, bool truthy) {
  std::vector<std::pair<std::string, bool>> facts;
  auto isNoneExpr = [](Expr* e) -> bool {
    if (!e) return false;
    if (auto* id = dynamic_cast<IdentExpr*>(e)) return id->name == "None";
    return false;
  };
  if (auto* unary = dynamic_cast<UnaryExpr*>(&cond)) {
    if ((unary->op == "not" || unary->op == "!") && unary->operand) {
      return narrowingFacts(*unary->operand, !truthy);
    }
    return facts;
  }
  if (auto* bin = dynamic_cast<BinaryExpr*>(&cond)) {
    if (bin->op == "and") {
      if (truthy) {
        facts = narrowingFacts(*bin->lhs, true);
        auto more = narrowingFacts(*bin->rhs, true);
        facts.insert(facts.end(), more.begin(), more.end());
      }
      // `a and b` false: neither operand is known, no facts.
      return facts;
    }
    if (bin->op == "or") {
      if (!truthy) {
        facts = narrowingFacts(*bin->lhs, false);
        auto more = narrowingFacts(*bin->rhs, false);
        facts.insert(facts.end(), more.begin(), more.end());
      }
      return facts;
    }
    if (bin->op == "==" || bin->op == "!=") {
      std::string varName;
      if (auto* lhs = dynamic_cast<IdentExpr*>(bin->lhs.get())) {
        if (isNoneExpr(bin->rhs.get())) varName = lhs->name;
      } else if (auto* rhs = dynamic_cast<IdentExpr*>(bin->rhs.get())) {
        if (isNoneExpr(bin->lhs.get())) varName = rhs->name;
      }
      if (!varName.empty()) {
        bool nonNone = (bin->op == "!=") == truthy;
        facts.emplace_back(varName, nonNone);
      }
    }
  }
  return facts;
}

std::vector<Sema::NarrowRestore> Sema::applyNarrowing(Expr& cond, bool truthy) {
  std::vector<NarrowRestore> restores;
  for (auto& [name, nonNone] : narrowingFacts(cond, truthy)) {
    VarSym* sym = lookupVar(name);
    if (!sym) continue;
    // Avoid double-narrowing the same symbol in one condition.
    bool already = false;
    for (auto& r : restores) if (r.sym == sym) { already = true; break; }
    if (already) continue;
    TypePtr resolved = resolveType(sym->type);
    if (!nonNone) continue;  // only refine the non-None branch (T? -> T)
    if (resolved && resolved->kind == TypeKind::Optional && resolved->elem) {
      restores.push_back(NarrowRestore{sym, sym->type});
      sym->type = resolved->elem;
    }
  }
  return restores;
}

void Sema::restoreNarrowing(std::vector<NarrowRestore>& restores) {
  for (auto& r : restores) {
    if (r.sym) r.sym->type = r.saved;
  }
  restores.clear();
}

void Sema::checkIf(IfStmt& stmt) {
  for (std::size_t i = 0; i < stmt.branches.size(); ++i) {
    auto& branch = stmt.branches[i];
    TypePtr condType = inferExpr(*branch.cond);
    requireBool(condType, branch.cond->span, "The 'if' condition");
    // Elif: previous branches were false, so their negated facts apply.
    std::vector<NarrowRestore> outerRestores;
    for (std::size_t j = 0; j < i; ++j) {
      auto nested = applyNarrowing(*stmt.branches[j].cond, false);
      outerRestores.insert(outerRestores.end(), nested.begin(), nested.end());
    }
    auto restores = applyNarrowing(*branch.cond, true);
    pushScope();
    checkStatements(branch.body);
    popScope();
    restoreNarrowing(restores);
    restoreNarrowing(outerRestores);
  }
  if (!stmt.elseBody.empty()) {
    std::vector<NarrowRestore> outerRestores;
    for (auto& branch : stmt.branches) {
      auto nested = applyNarrowing(*branch.cond, false);
      outerRestores.insert(outerRestores.end(), nested.begin(), nested.end());
    }
    pushScope();
    checkStatements(stmt.elseBody);
    popScope();
    restoreNarrowing(outerRestores);
  }
}

void Sema::checkWhile(WhileStmt& stmt) {
  TypePtr condType = inferExpr(*stmt.cond);
  requireBool(condType, stmt.cond->span, "The 'while' condition");
  ++loopDepth_;
  pushScope();
  checkStatements(stmt.body);
  popScope();
  --loopDepth_;
}

void Sema::checkDoWhile(DoWhileStmt& stmt) {
  ++loopDepth_;
  pushScope();
  checkStatements(stmt.body);
  popScope();
  --loopDepth_;
  TypePtr condType = inferExpr(*stmt.cond);
  requireBool(condType, stmt.cond->span, "The 'while' condition");
}

TypePtr Sema::iterableElementType(TypePtr iterableType, Span span, const std::string& hint) {
  TypePtr resolved = resolveType(iterableType);
  if (resolved->kind == TypeKind::Var) {
    // A numeric-constrained variable (int/float literal or numeric
    // expression) can never become an iterable; only a fully unconstrained
    // variable stays dynamic.
    if (resolved->constraint != Constraint::None) {
      sink_.error(span,
                  "Cannot iterate over " + typePhrase(resolved) + ".",
                  "Loops " + hint + " iterate over arrays, tuples, strings, maps (keys), sets, "
                  "and integer "
                  "ranges ('0..10').");
      return typeError();
    }
    /* dynamic: inferred at runtime */ auto t=std::make_shared<Type>(); t->kind=TypeKind::Var; t->allowUnresolved=true; return t;
  }
  if (resolved->kind == TypeKind::Array || resolved->kind == TypeKind::Range ||
      resolved->kind == TypeKind::Set) {
    return resolved->elem;
  }
  // Vectors iterate their lanes; the boxed representation is a plain list,
  // so the backend's normal iteration path handles them unchanged.
  if (resolved->kind == TypeKind::Vector) return resolved->elem;
  if (resolved->kind == TypeKind::Map) return resolved->elem;  // keys
  if (resolved->kind == TypeKind::String) return typeChar();
  if (resolved->kind == TypeKind::Bytes) return typeInt(64, true);
  // A dynamic optional payload may be iterable at runtime.
  if (dynamicOptionalElem(iterableType)) {
    return freshVar(Constraint::None, span,
                    "the element type iterated over an optional");
  }
  if (resolved->kind == TypeKind::Tuple) {
    // Homogeneous tuples (including tuple[T, ...]) keep their element type;
    // heterogeneous tuples stay dynamic because iteration mixes types.
    if (TypePtr elem = homogeneousTupleElement(iterableType)) return elem;
    return freshVar(Constraint::None, span,
                    "the element type iterated over a tuple");
  }
  sink_.error(span,
              "Cannot iterate over " + typePhrase(resolved) + ".",
              "Loops " + hint + " iterate over arrays, tuples, strings, maps (keys), sets, "
              "and integer "
              "ranges ('0..10').");
  return typeError();
}

void Sema::checkFor(ForStmt& stmt) {
  TypePtr elementType =
      iterableElementType(inferExpr(*stmt.iterable), stmt.iterable->span, "and comprehensions");

  ++loopDepth_;
  pushScope();
  declareVar(stmt.var, stmt.varSpan, elementType, false, "loop variable");
  checkStatements(stmt.body);
  popScope();
  --loopDepth_;
}

void Sema::checkLoop(LoopStmt& stmt) {
  ++loopDepth_;
  pushScope();
  checkStatements(stmt.body);
  popScope();
  --loopDepth_;
}

void Sema::checkReturn(ReturnStmt& stmt) {
  if (!currentFunction_) {
    sink_.error(stmt.span, "'return' used outside of a function.");
    return;
  }
  if (deferDepth_ > 0) {
    sink_.error(stmt.span, "'return' cannot be used inside a defer statement.");
  }
  sawReturn_ = true;

  TypePtr expected = currentReturnType_;
  TypePtr resolvedExpected = resolveType(expected);

  if (stmt.value) {
    TypePtr valueType = inferExpr(*stmt.value);
    if (resolvedExpected->kind == TypeKind::Void && currentFunction_->returnType) {
      sink_.error(stmt.value->span,
                  "Function '" + currentFunction_->name +
                      "' has return type void and cannot return a value.");
      return;
    }
    if (isOpenDynamic(valueType) && isOpenDynamic(expected)) {
      // Returning an open dynamic value keeps the unannotated return open
      // (do not couple the function's return variable to a parameter's).
    } else if (!coerceVectorInit(*stmt.value, expected) &&
               !isOpenDynamic(valueType) && !unify(valueType, expected)) {
      // A function with no declared return type has its return inferred (and is
      // dynamically typed in practice), so do not hard-fail later `return`s
      // that disagree with the first one; only enforce an explicit `-> T`.
      if (currentFunction_->returnType)
        reportMismatch(valueType, expected, stmt.value->span,
                       "in the return value of '" + currentFunction_->name + "'");
    } else {
      checkFixedArrayLength(*stmt.value, expected);
    }
  } else {
    if (resolvedExpected->kind != TypeKind::Var &&
        resolvedExpected->kind != TypeKind::Void) {
      sink_.error(stmt.span,
                  "Function '" + currentFunction_->name + "' must return a value of type '" +
                      typeName(resolvedExpected) + "'.");
      return;
    }
    if (!unify(expected, typeVoid())) {
      sink_.error(stmt.span,
                  "Function '" + currentFunction_->name +
                      "' is expected to return a value, but this 'return' has none.");
    }
  }
}

void Sema::checkDefer(DeferStmt& stmt) {
  ++deferDepth_;
  pushScope();
  checkStatement(*stmt.body);
  popScope();
  --deferDepth_;
}

}  // namespace a
