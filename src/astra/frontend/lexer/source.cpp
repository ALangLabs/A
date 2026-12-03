#include "lexer/source.hpp"

#include <utility>

namespace a {

SourceFile::SourceFile(std::string path, std::string text)
    : path_(std::move(path)), text_(std::move(text)) {
  // Split into per-line views (same boundaries as std::getline: a trailing
  // newline does not produce an extra empty line, '\r' is stripped).
  std::size_t start = 0;
  while (start < text_.size()) {
    std::size_t nl = text_.find('\n', start);
    std::size_t end = nl == std::string::npos ? text_.size() : nl;
    std::size_t len = end - start;
    if (len > 0 && text_[start + len - 1] == '\r') --len;
    lines_.emplace_back(text_.data() + start, len);
    if (nl == std::string::npos) break;
    start = nl + 1;
  }
  if (lines_.empty()) lines_.push_back({});
}

std::string_view SourceFile::lineText(int line) const {
  if (line < 1 || line > static_cast<int>(lines_.size())) return {};
  return lines_[static_cast<std::size_t>(line - 1)];
}

}  // namespace a
