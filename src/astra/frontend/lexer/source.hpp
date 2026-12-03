#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace a {

// Immutable source text plus cached line boundaries for diagnostics.
class SourceFile {
 public:
  SourceFile(std::string path, std::string text);

  const std::string& path() const { return path_; }
  const std::string& text() const { return text_; }

  // Returns the text of a 1-based line without its line terminator. Out of
  // range requests return an empty view.
  std::string_view lineText(int line) const;

 private:
  std::string path_;
  std::string text_;
  // Views into text_; populated once at construction, stable thereafter.
  std::vector<std::string_view> lines_;
};

}  // namespace a
