#pragma once

#include "lexer/lexer.hpp"

#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>

namespace a {

// Transparent hash/equality so keywordTable() can be queried with a
// std::string_view (the lexer's token span) without building a std::string.
struct StringHash {
  using is_transparent = void;
  std::size_t operator()(std::string_view v) const noexcept {
    return std::hash<std::string_view>{}(v);
  }
};

struct StringEq {
  using is_transparent = void;
  bool operator()(std::string_view a, std::string_view b) const noexcept {
    return a == b;
  }
};

inline const std::unordered_map<std::string, Tok, StringHash, StringEq>& keywordTable() {
  static const std::unordered_map<std::string, Tok, StringHash, StringEq> table = {
      {"fn", Tok::KwFn},         {"if", Tok::KwIf},
      {"elif", Tok::KwElif},     {"else", Tok::KwElse},     {"while", Tok::KwWhile},
      {"for", Tok::KwFor},       {"in", Tok::KwIn},         {"loop", Tok::KwLoop},
      {"break", Tok::KwBreak},   {"continue", Tok::KwContinue},
      {"return", Tok::KwReturn}, {"defer", Tok::KwDefer},
      {"class", Tok::KwClass},   {"metaclass", Tok::KwMetaclass},
      {"pass", Tok::KwPass},
      {"self", Tok::KwSelf},     {"true", Tok::KwTrue},     {"false", Tok::KwFalse},
      {"and", Tok::KwAnd},       {"or", Tok::KwOr},         {"not", Tok::KwNot},
      {"import", Tok::KwImport}, {"from", Tok::KwFrom},       {"as", Tok::KwAs},
      {"match", Tok::KwMatch},   {"None", Tok::KwNone},
       {"enum", Tok::KwEnum},     {"do", Tok::KwDo},     {"type", Tok::KwType},
      {"trait", Tok::KwTrait},   {"where", Tok::KwWhere}, {"comptime", Tok::KwComptime},
      {"impl", Tok::KwImpl},   {"is", Tok::KwIs},   {"del", Tok::KwDel},
      {"extern", Tok::KwExtern},
  };
  return table;
}

inline bool isIdentStart(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}

inline bool isIdentContinue(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

inline bool isDigit(char c) { return std::isdigit(static_cast<unsigned char>(c)) != 0; }

}  // namespace a
