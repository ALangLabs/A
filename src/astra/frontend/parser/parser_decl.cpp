#include "parser/parser_internal.hpp"

namespace a {

bool Parser::matchPass() {
  if (!check(Tok::KwPass)) return false;
  advance();
  expectNewline();
  return true;
}

std::unique_ptr<FnDecl> Parser::parseMethodDecl(PendingDoc& docs) {
  auto method = parseFnDecl();
  static_cast<FnDecl*>(method.get())->doc = docs.takePending();
  return std::unique_ptr<FnDecl>(static_cast<FnDecl*>(method.release()));
}

void Parser::parseTypeParams(std::vector<std::string>& typeParams,
                             std::vector<std::string>& bounds,
                             std::vector<Span>& boundSpans) {
  // Current token is '<'.
  advance();
  while (!check(Tok::Gt) && !check(Tok::Eof)) {
    const Token& tp = expect(Tok::Ident, "a type parameter name");
    typeParams.push_back(tp.lexeme);
    if (match(Tok::Colon)) {
      // Inline trait bounds: `T: Speak` or `T: Speak + Sized`. Comma still
      // separates type parameters, so `+` is the bound separator (as in
      // Rust); each bound name lands in the declaration's constraint list.
      while (true) {
        const Token& bound = expect(Tok::Ident, "a trait name after ':'");
        bounds.push_back(bound.lexeme);
        boundSpans.push_back(bound.span);
        if (!match(Tok::Plus)) break;
      }
    }
    if (!match(Tok::Comma)) break;
  }
  expect(Tok::Gt, "'>' after type parameters");
}

StmtPtr Parser::parseExternDecl() {
  Span start = cur().span;
  advance();  // consume 'extern'
  // Optional linkage specifier: `extern "C" fn ...`. Only "C" is supported
  // (the only ABI the LLVM backend emits); anything else is rejected.
  if (check(Tok::String)) {
    const Token& lit = advance();
    std::string text = decodeEscapes(lit.strValue, lit.span);
    if (text != "C") {
      fail(lit.span,
           "Unsupported extern linkage '" + text + "'.",
           "Only 'extern \"C\"' is supported.");
    }
  }
  expect(Tok::KwFn, "'fn' after 'extern'");
  // Rewind one token so parseFnDecl sees the 'fn' keyword itself.
  --pos_;
  StmtPtr decl = parseFnDecl(false, true);
  const auto* fn = dynamic_cast<FnDecl*>(decl.get());
  // C FFI is not implemented: a declaration parsed, but every call died with
  // "call to unbound name" because no backend lowers an extern call. Parse the
  // signature so this is the only diagnostic, then reject it.
  fail(start,
       "'" + (fn ? fn->name : std::string()) +
           "' cannot be declared `extern fn`: the A toolchain has no C FFI "
           "yet.",
       "Remove the declaration and call the runtime/stdlib instead; extern "
       "calls are not lowered by any backend.");
}

StmtPtr Parser::parseOffloadDecl() {
  Span start = cur().span;
  const std::string kind = cur().lexeme;  // 'kernel' or 'device'
  advance();  // consume 'kernel'/'device'
  expect(Tok::KwFn, "'fn' after '" + kind + "'");
  // Rewind one token so parseFnDecl sees the 'fn' keyword itself.
  --pos_;
  StmtPtr decl = parseFnDecl(false, false);
  const auto* fn = dynamic_cast<FnDecl*>(decl.get());
  // GPU offload was removed: kernels used to compile to a device blob that
  // nothing could launch. Parse the declaration so this is the only
  // diagnostic, then reject it.
  fail(start,
       "'" + (fn ? fn->name : std::string()) +
           "' cannot be a kernel/device function: GPU offload is not "
           "supported.",
       "Device code compiled but had no host launch path; declare a plain "
       "function instead.");
}

StmtPtr Parser::parseFnDecl(bool entryKw, bool externFn) {
  Span start = cur().span;
  // Mojo-style inlining control as a contextual keyword before `fn`
  // (`always_inline` / `noinline` / `inline`); identifiers keep their
  // ordinary meaning anywhere else. `entry` is a separate modifier.
  FnDecl::InlineHint inlineHint = FnDecl::InlineHint::Default;
  if (!entryKw && cur().kind == Tok::Ident &&
      peek(1).kind == Tok::KwFn) {
    const std::string& mod = cur().lexeme;
    if (mod == "always_inline") {
      inlineHint = FnDecl::InlineHint::Always;
      advance();
    } else if (mod == "noinline") {
      inlineHint = FnDecl::InlineHint::Never;
      advance();
    } else if (mod == "inline") {
      inlineHint = FnDecl::InlineHint::Hint;
      advance();
    }
  }
  if (entryKw) {
    advance();  // consume 'entry'
  } else {
    expect(Tok::KwFn, "'fn'");
  }
  const Token& nameTok = expect(Tok::Ident, "a function name");
  const bool nestedFn = fnDepth_ > 0;

  auto decl = std::make_unique<FnDecl>();
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;
  decl->isEntry = entryKw;
  decl->inlineHint = inlineHint;

  if (check(Tok::Lt)) {
    parseTypeParams(decl->typeParams, decl->whereClause, decl->whereSpans);
  }

  expect(Tok::LParen, "'(' after the function name");
  if (!check(Tok::RParen)) {
    bool seenVariadic = false;
    while (true) {
      if (check(Tok::KwComptime)) {
        // Compile-time parameter: `comptime N: int`. Recorded for future
        // specialization; treated as a typed value inside the body today.
        Span paramSpan = cur().span;
        advance();
        ComptimeParam param;
        const Token& nameTok2 = expect(Tok::Ident, "a compile-time parameter name");
        param.name = nameTok2.lexeme;
        param.span = paramSpan;
        // Position in the combined positional list: regular params seen so
        // far plus comptime params seen so far.
        param.position = decl->params.size() + decl->comptimeParams.size();
        if (match(Tok::Colon)) param.type = parseTypeExpr();
        decl->comptimeParams.push_back(std::move(param));
      } else {
        ParamDecl pd = parseParam(true);
        if (seenVariadic) {
          fail(pd.span, "No parameters may follow a variadic '*" + pd.name + "' parameter.");
        }
        if (pd.variadic) seenVariadic = true;
        decl->params.push_back(std::move(pd));
      }
      if (!match(Tok::Comma)) break;
      if (check(Tok::RParen)) break;
    }
  }
  expect(Tok::RParen, "')' after the parameter list");

  if (match(Tok::Arrow)) {
    decl->returnType = parseTypeExpr();
  }

  // Trait constraints: `fn f[T](x: T) -> bool where Equatable:`
  if (match(Tok::KwWhere)) {
    decl->whereSpan = previousSpan();
    while (true) {
      const Token& wTok = expect(Tok::Ident, "a trait name after 'where'");
      decl->whereClause.push_back(wTok.lexeme);
      decl->whereSpans.push_back(wTok.span);
      if (!match(Tok::Comma)) break;
    }
  }

  // Allow either ':' or direct '=' (expression body) without requiring ':'
  ++fnDepth_;
  if (externFn) {
    // `extern fn name(params) -> ret` — signature only, no body. An
    // optional `= "c_symbol"` names the C symbol being declared.
    if (match(Tok::Eq)) {
      if (!check(Tok::String)) {
        fail(cur().span, "Expected a string literal C symbol name after '='.",
             "Write extern fn name(...) -> T = \"real_c_name\".");
      }
      const Token& sym = advance();
      if (decodeEscapes(sym.strValue, sym.span).empty()) {
        fail(sym.span, "The C symbol name cannot be empty.");
      }
    }
    expectNewline();
    decl->span = Span::join(start, previousSpan());
    --fnDepth_;
    return decl;
  }
  // `name: expr` / `name = expr` expression bodies all become `return expr`.
  auto exprBody = [&]() {
    auto value = parseExpression();
    auto ret = std::make_unique<ReturnStmt>();
    ret->span = spanOf(value);
    ret->value = std::move(value);
    expectNewline();
    decl->body.push_back(std::move(ret));
  };
  if (match(Tok::Colon)) {
    if (match(Tok::Eq)) {
      exprBody();
    } else {
      decl->body = parseSuite();
    }
  } else if (match(Tok::Eq)) {
    exprBody();
  } else {
    fail(cur().span, "Expected ':' or '=' after function signature.");
  }
  --fnDepth_;

  decl->span = Span::join(start, previousSpan());
  if (nestedFn) {
    // Nested `fn` desugars to a lambda binding when the body is a single
    // `return <expr>`; lambdas already capture enclosing locals.
    if (!decl->typeParams.empty() || !decl->whereClause.empty() ||
        !decl->comptimeParams.empty()) {
      fail(decl->nameSpan,
           "Nested functions cannot be generic.",
           "Move the function to top level or drop the type parameters.");
    }
    if (decl->body.size() == 1) {
      if (auto* ret = dynamic_cast<ReturnStmt*>(decl->body[0].get())) {
        if (ret->value != nullptr) {
          auto lam = std::make_unique<LambdaExpr>();
          lam->span = decl->span;
          lam->params = std::move(decl->params);
          lam->returnType = std::move(decl->returnType);
          lam->body = std::move(ret->value);
          auto asg = std::make_unique<AssignStmt>();
          asg->span = decl->span;
          asg->op = "=";
          asg->binop = BinOp::Invalid;
          asg->opSpan = decl->nameSpan;
          asg->target = makeIdent(decl->name, decl->nameSpan);
          asg->value = std::move(lam);
          return asg;
        }
      }
    }
    fail(decl->nameSpan,
         "Nested functions must have a single 'return <expr>' body.",
         "Write `name = fn(args) => expr` for expression bodies, or move "
         "the function to top level.");
  }
  return decl;
}

ParamDecl Parser::parseParam(bool allowDefault) {
  ParamDecl param;
  if (allowDefault && check(Tok::Star)) {
    // Variadic parameter: `*args` or `*args: T` (T is the element type; the
    // runtime value is a list of T). Must be the last parameter.
    advance();
    param.variadic = true;
    const Token& nameTok = expect(Tok::Ident, "a parameter name after '*'");
    param.name = nameTok.lexeme;
    param.span = nameTok.span;
    if (match(Tok::Colon)) {
      param.type = parseTypeExpr();
    }
    return param;
  }
  if (check(Tok::KwSelf)) {
    param.span = cur().span;
    param.name = "self";
    advance();
  } else {
    const Token& nameTok = expect(Tok::Ident, "a parameter name");
    param.name = nameTok.lexeme;
    param.span = nameTok.span;
  }
  if (match(Tok::Colon)) {
    param.type = parseTypeExpr();
  }
  if (check(Tok::Eq)) {
    if (param.name == "self" || !allowDefault) {
      fail(cur().span, "Default parameter values are not supported here.");
    }
    advance();
    param.defaultValue = parseExpression();
  }
  return param;
}

StmtPtr Parser::parseStructDecl() {
  Span start = cur().span;
  advance(); // consume class or metaclass

  const Token& nameTok = expect(Tok::Ident, "a class name");

  auto decl = std::make_unique<StructDecl>();
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;

  // `parseTypeParamNames` consumes the '<' itself, so peek with `check`
  // rather than `match` (matching would eat the '<' and drop every name).
  if (check(Tok::Lt)) {
    parseTypeParamNames(decl->typeParams);
  }

  // Support class(BaseClass) ...
  if (match(Tok::LParen)) {
    while (!check(Tok::RParen) && !check(Tok::Eof)) {
      if (check(Tok::Ident) && peek(1).kind == Tok::Eq) {
        std::string kw = advance().lexeme;
        advance(); // consume '='
        const Token& valTok = expect(Tok::Ident, "a metaclass name");
        if (kw == "metaclass") {
          decl->metaclass = valTok.lexeme;
        }
      } else if (check(Tok::KwMetaclass) && peek(1).kind == Tok::Eq) {
        advance(); // consume metaclass
        advance(); // consume '='
        const Token& valTok = expect(Tok::Ident, "a metaclass name");
        decl->metaclass = valTok.lexeme;
      } else {
        const Token& baseTok = expect(Tok::Ident, "a base class name");
        decl->baseClass = baseTok.lexeme;
      }
      if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')' after inheritance list");
  }

  expect(Tok::Colon, "':' after the name");
  expectNewline();
  expect(Tok::Indent, "an indented body");

  PendingDoc docs;
  while (!check(Tok::Dedent) && !check(Tok::Eof)) {
    if (match(Tok::Newline)) continue;
    if (matchPass()) continue;
    // Python-style docstring inside struct / class body
    if (consumeBodyDocstring(docs, !(decl->fields.empty() && decl->methods.empty()))) {
      continue;
    }
    if (check(Tok::KwFn) ||
        (check(Tok::Ident) && peek(1).kind == Tok::KwFn &&
         (cur().lexeme == "always_inline" || cur().lexeme == "noinline" ||
          cur().lexeme == "inline"))) {
      decl->methods.push_back(parseMethodDecl(docs));
      continue;
    }
    const Token& fieldTok = expect(Tok::Ident, "a field or method declaration");
    FieldDecl field;
    field.name = fieldTok.lexeme;
    field.span = fieldTok.span;
    if (match(Tok::Colon)) field.type = parseTypeExpr();
    field.doc = docs.takePending();
    expectNewline();
    decl->fields.push_back(std::move(field));
  }
  expect(Tok::Dedent, "the end of the struct body");
  decl->doc = std::move(docs.typeDoc);

  decl->span = Span::join(start, previousSpan());
  return decl;
}

StmtPtr Parser::parseTypeAliasDecl() {
  Span start = cur().span;
  expect(Tok::KwType, "'type'");
  const Token& nameTok = expect(Tok::Ident, "a type name");
  auto decl = std::make_unique<TypeAliasDecl>();
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;
  expect(Tok::Eq, "'=' after the type alias name");
  decl->type = parseTypeExpr();
  expectNewline();
  decl->span = Span::join(start, previousSpan());
  return decl;
}



StmtPtr Parser::parseTraitDecl() {
  Span start = cur().span;
  expect(Tok::KwTrait, "'trait'");
  const Token& nameTok = expect(Tok::Ident, "a trait name");
  auto decl = std::make_unique<TraitDecl>();
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;

  if (check(Tok::Lt)) {
    parseTypeParams(decl->typeParams, decl->whereClause, decl->whereSpans);
  }

  // Trait inheritance: trait Equatable(Comparable):
  if (match(Tok::LParen)) {
    while (!check(Tok::RParen) && !check(Tok::Eof)) {
      const Token& parentTok = expect(Tok::Ident, "a parent trait name");
      decl->parents.push_back(parentTok.lexeme);
      if (!match(Tok::Comma)) break;
    }
    expect(Tok::RParen, "')' after parent traits");
  }

  if (match(Tok::KwWhere)) {
    while (true) {
      const Token& wTok = expect(Tok::Ident, "a trait name after 'where'");
      decl->whereClause.push_back(wTok.lexeme);
      decl->whereSpans.push_back(wTok.span);
      if (!match(Tok::Comma)) break;
    }
  }

  expect(Tok::Colon, "':' after the trait name");
  expectNewline();
  expect(Tok::Indent, "an indented body");
  PendingDoc docs;
  while (!check(Tok::Dedent) && !check(Tok::Eof)) {
    if (match(Tok::Newline)) continue;
    if (matchPass()) continue;
    if (consumeBodyDocstring(docs, !decl->methods.empty())) continue;
    expect(Tok::KwFn, "a trait method signature");
    const Token& methodTok = expect(Tok::Ident, "a method name");
    TraitSig sig;
    sig.name = methodTok.lexeme;
    sig.span = methodTok.span;
    sig.doc = docs.takePending();
    expect(Tok::LParen, "'(' after the method name");
    if (!check(Tok::RParen)) {
      while (true) {
        sig.params.push_back(parseParam());
        if (!match(Tok::Comma)) break;
        if (check(Tok::RParen)) break;
      }
    }
    expect(Tok::RParen, "')' after the parameter list");
    if (match(Tok::Arrow)) sig.returnType = parseTypeExpr();
    expectNewline();
    decl->methods.push_back(std::move(sig));
  }
  expect(Tok::Dedent, "the end of the trait body");
  decl->doc = std::move(docs.typeDoc);

  decl->span = Span::join(start, previousSpan());
  return decl;
}

// impl Trait for Type:
//     pass
StmtPtr Parser::parseImplDecl() {
  Span start = cur().span;
  expect(Tok::KwImpl, "'impl'");
  const Token& traitTok = expect(Tok::Ident, "a trait name after 'impl'");
  auto decl = std::make_unique<ImplDecl>();
  decl->traitName = traitTok.lexeme;
  decl->traitSpan = traitTok.span;

  expect(Tok::KwFor, "'for' after the trait name");
  const Token& targetTok = expect(Tok::Ident, "a type name after 'for'");
  decl->targetName = targetTok.lexeme;
  decl->targetSpan = targetTok.span;

  // Optional body: `pass`, or method definitions.
  if (match(Tok::Colon)) {
    expectNewline();
    expect(Tok::Indent, "an indented body");
    // Impl bodies have no type docstring; every docstring attaches to the
    // next method.
    PendingDoc docs;
    docs.allowTypeDoc = false;
    while (!check(Tok::Dedent) && !check(Tok::Eof)) {
      if (match(Tok::Newline)) continue;
      if (matchPass()) continue;
      if (consumeBodyDocstring(docs, !decl->methods.empty())) continue;
      if (check(Tok::KwFn) ||
          (check(Tok::Ident) && peek(1).kind == Tok::KwFn &&
           (cur().lexeme == "always_inline" || cur().lexeme == "noinline" ||
            cur().lexeme == "inline"))) {
        decl->methods.push_back(parseMethodDecl(docs));
        continue;
      }
      fail(cur().span, "Expected a method definition or 'pass' in the impl body.");
    }
    expect(Tok::Dedent, "the end of the impl body");
  } else {
    expectNewline();
  }

  decl->span = Span::join(start, previousSpan());
  return decl;
}

    StmtPtr Parser::parseEnumDecl() {
  Span start = cur().span;
  expect(Tok::KwEnum, "'enum'");
  const Token& nameTok = expect(Tok::Ident, "an enum name");

  auto decl = std::make_unique<EnumDecl>();
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;

  if (check(Tok::Lt)) {
    parseTypeParamNames(decl->typeParams);
  }

  expect(Tok::Colon, "':' after the enum name");
  expectNewline();
  expect(Tok::Indent, "an indented enum body");
  PendingDoc docs;
  while (!check(Tok::Dedent) && !check(Tok::Eof)) {
    if (match(Tok::Newline)) continue;
    if (consumeBodyDocstring(docs, !decl->variants.empty())) continue;
    // 'None' is a keyword, but the prelude's Option declares a variant with
    // that name; allow it in this one position.
    Token variantTok;
    if (check(Tok::KwNone)) {
      variantTok = advance();
    } else {
      variantTok = expect(Tok::Ident, "an enum variant name");
    }
    EnumVariant variant;
    variant.name = variantTok.lexeme;
    variant.span = variantTok.span;
    variant.doc = docs.takePending();
    if (match(Tok::LParen)) {
      if (!check(Tok::RParen)) {
        while (true) {
          const Token& fieldTok = expect(Tok::Ident, "a payload field name");
          FieldDecl field;
          field.name = fieldTok.lexeme;
          field.span = fieldTok.span;
          if (match(Tok::Colon)) field.type = parseTypeExpr();
          variant.fields.push_back(std::move(field));
          if (!match(Tok::Comma)) break;
          if (check(Tok::RParen)) break;
        }
      }
      expect(Tok::RParen, "')' after the payload fields");
    } else if (match(Tok::Eq)) {
      variant.value = parseExpression();
    }
    expectNewline();
    decl->variants.push_back(std::move(variant));
  }
  expect(Tok::Dedent, "the end of the enum body");
  decl->doc = std::move(docs.typeDoc);
  if (decl->variants.empty()) {
    fail(start, "An enum needs at least one variant.");
  }

  decl->span = Span::join(start, previousSpan());
  return decl;
}

StmtPtr Parser::parseTypedDeclaration() {
  Span start = cur().span;
  const Token& nameTok = advance();
  expect(Tok::Colon, "':'");
  auto type = parseTypeExpr();
  expect(Tok::Eq, "'=' (variables must be initialized)");
  auto init = parseExpression();
  expectNewline();

  auto decl = std::make_unique<LetStmt>();
  decl->span = Span::join(start, previousSpan());
  decl->name = nameTok.lexeme;
  decl->nameSpan = nameTok.span;
  decl->type = std::move(type);
  decl->init = std::move(init);
  decl->mutableBinding = true;
  return decl;
}

StmtPtr Parser::buildDestructure(ExprPtr target, ExprPtr value, bool mutableBinding,
                                 Span span) {
  auto* tuple = dynamic_cast<TupleExpr*>(target.get());
  if (!tuple) {
    fail(spanOf(target), "Only a tuple target may be destructured.");
  }
  auto stmt = std::make_unique<DestructureStmt>();
  stmt->span = span;
  stmt->mutableBinding = mutableBinding;
  for (auto& element : tuple->elements) {
    auto* ident = dynamic_cast<IdentExpr*>(element.get());
    if (!ident) {
      fail(spanOf(element),
           "Destructuring targets must be names or '_'.",
           "Write (a, b) = ... with plain names.");
    }
    stmt->names.push_back(ident->name);
    stmt->nameSpans.push_back(element->span);
  }
  stmt->value = std::move(value);
  return stmt;
}
}  // namespace a
