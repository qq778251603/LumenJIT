#ifndef RPLEXER_HPP
#define RPLEXER_HPP
#include <cstdint>
#include <string>
#include <vector>

namespace lumen {
extern std::vector<std::string> rpSymbol;
extern std::vector<std::string> rpKeyword;

struct SourceLineInfo {
  std::string file;
  std::uint32_t line = 1;
  std::string text;
};

struct TokenPos {
  std::uint32_t line = 1;
  std::uint32_t col = 1;
  std::string file;
  std::uint32_t sourceLine = 0;
  std::string sourceText;
};

std::vector<std::string>
getTokens(const std::string &code, std::vector<std::string> &strings,
          std::vector<TokenPos> *positions = nullptr,
          const std::vector<SourceLineInfo> *lineMap = nullptr);
} // namespace lumen

#endif