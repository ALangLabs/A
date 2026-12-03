#pragma once

#include <string>
#include <vector>

#include "diagnostics/diagnostics.hpp"
#include "lexer/token.hpp"

namespace a {

class Lexer {
 public:
  // When `inlineMode` is true the lexer is tokenizing a fragment (such as the
  // inside of a string interpolation): no NEWLINE/INDENT/DEDENT tokens are
  // produced and physical indentation is not significant.
  Lexer(std::string text, DiagnosticSink& sink, int fileId, int baseLine = 1, int baseCol = 1,
        bool inlineMode = false);

  std::vector<Token> tokenize();

  // Comments encountered while tokenizing, in source order. Valid after
  // tokenize() has run.
  const std::vector<Comment>& comments() const { return comments_; }
  std::vector<Comment> takeComments() { return std::move(comments_); }

 private:
  bool atEnd() const { return pos_ >= text_.size(); }
  char peek(std::size_t ahead = 0) const;
  char advance();
  bool matchChar(char expected);

  bool handleLineStart();
  void skipComment();
  void emitNewline();
  void finalize();

  void scanIdentifier();
  void scanNumber();
  void scanString();
  void scanChar();
  // Scans a `0x`/`0b`/`0o` prefixed integer literal body (prefix char already
  // peeked). `base` selects the digit set and strtoull base; `kind`/`hint`
  // feed the diagnostics (e.g. "Hexadecimal", "Write digits after '0x'...").
  void scanPrefixedInt(std::size_t start, int startLine, int startCol, int base,
                       const char* kind, const char* hint);
  // Scans a `q q q ... q q q` raw string where `quote` is '"' or '\''.
  void scanTripleQuoted(char quote, const char* closeHint);

  void add(Tok kind, std::size_t start, int startLine, int startCol);
  void error(Span span, std::string message, std::string help = {});
  Span makeSpan(std::size_t start, int startLine, int startCol) const;

  std::string text_;
  DiagnosticSink& sink_;
  int fileId_ = 0;
  std::size_t pos_ = 0;
  int line_ = 1;
  int col_ = 1;
  int baseLine_;
  int baseCol_;
  bool inlineMode_ = false;
  bool atLineStart_ = true;
  int bracketDepth_ = 0;
  std::vector<int> indentStack_{0};
  std::vector<Token> tokens_;
  std::vector<Comment> comments_;
};

}  // namespace a
