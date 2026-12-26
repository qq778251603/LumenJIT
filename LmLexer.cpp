#include "LmLexer.hpp"

#include <algorithm>
#include <cctype>

std::vector<std::string> lumen::rpSymbol = {
    "+",  "-",  "*",  "/",  "=",   "!=",  "==", "<",  ">",  "<=", ">=", "!",
    "%",  "^",  "<-", "->", "(",   ")",   "{",  "}",  "[",  "]",  ",",  ".",
    "++", "--", "+=", ";",  "-=",  "*=",  "/=", "||", "&&", "|",  "&",  "::",
    ":",  "~",  "<<", ">>", "<<=", ">>=", "%=", "&=", "|=", "^=",
};

std::vector<std::string> lumen::rpKeyword = {
    "void",     "int",     "long",   "float",     "double",  "char",
    "wchar_t",  "bool",    "string", "null",      "true",    "false",
    "return",   "struct",  "class",  "enum",      "const",   "static",
    "union",    "if",      "else",   "while",     "for",     "break",
    "continue", "switch",  "case",   "short",     "default", "fn",
    "let",      "this",    "malloc", "free",      "sizeof",  "print",
    "println",  "input",   "memcpy", "new",       "delete",  "import",
    "from",     "typedef", "_cdecl", "__stdcall", "__cdecl", "unsigned",
    "signed",
};

namespace {
bool isRpsSymbol(const std::string &s) {
  return std::find(lumen::rpSymbol.begin(), lumen::rpSymbol.end(), s) !=
         lumen::rpSymbol.end();
}

bool allDigits(const std::string &s) {
  if (s.empty()) {
    return false;
  }
  return std::all_of(s.begin(), s.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string unescapeString(const std::string &raw) {
  std::string out;
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] != '\\' || i + 1 >= raw.size()) {
      out += raw[i];
      continue;
    }
    char c = raw[++i];
    switch (c) {
    case 'a':
      out += '\a';
      break;
    case 'b':
      out += '\b';
      break;
    case 'f':
      out += '\f';
      break;
    case 'n':
      out += '\n';
      break;
    case 'r':
      out += '\r';
      break;
    case 't':
      out += '\t';
      break;
    case 'v':
      out += '\v';
      break;
    case '0':
      out += '\0';
      break;
    case '\\':
      out += '\\';
      break;
    case '\'':
      out += '\'';
      break;
    case '\"':
      out += '\"';
      break;
    case '?':
      out += '\?';
      break;
    case 'x': {

      unsigned v = 0;
      int n = 0;
      while (n < 2 && i + 1 < raw.size() &&
             std::isxdigit(static_cast<unsigned char>(raw[i + 1]))) {
        char h = raw[++i];
        v = v * 16 +
            static_cast<unsigned>(
                std::isdigit(static_cast<unsigned char>(h))
                    ? h - '0'
                    : (std::tolower(static_cast<unsigned char>(h)) - 'a' + 10));
        ++n;
      }
      if (n == 0) {
        out += "\\x";
      } else {
        out += static_cast<char>(v & 0xFF);
      }
      break;
    }
    case 'u':
    case 'U': {

      int digits = (c == 'u') ? 4 : 8;
      unsigned v = 0;
      int n = 0;
      while (n < digits && i + 1 < raw.size() &&
             std::isxdigit(static_cast<unsigned char>(raw[i + 1]))) {
        char h = raw[++i];
        v = v * 16 +
            static_cast<unsigned>(
                std::isdigit(static_cast<unsigned char>(h))
                    ? h - '0'
                    : (std::tolower(static_cast<unsigned char>(h)) - 'a' + 10));
        ++n;
      }
      if (n == 0) {
        out += '\\';
        out += c;
        break;
      }
      if (v <= 0x7F) {
        out += static_cast<char>(v);
      } else if (v <= 0x7FF) {
        out += static_cast<char>(0xC0 | (v >> 6));
        out += static_cast<char>(0x80 | (v & 0x3F));
      } else if (v <= 0xFFFF) {
        out += static_cast<char>(0xE0 | (v >> 12));
        out += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (v & 0x3F));
      } else if (v <= 0x10FFFF) {
        out += static_cast<char>(0xF0 | (v >> 18));
        out += static_cast<char>(0x80 | ((v >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((v >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (v & 0x3F));
      }
      break;
    }
    default:
      out += '\\';
      out += c;
      break;
    }
  }
  return out;
}

unsigned utf8CodePoint(const std::string &s) {
  if (s.empty()) {
    return 0;
  }
  unsigned char c0 = static_cast<unsigned char>(s[0]);
  if (c0 < 0x80) {
    return c0;
  }
  int need = 0;
  unsigned cp = 0;
  if ((c0 & 0xE0) == 0xC0) {
    need = 1;
    cp = c0 & 0x1Fu;
  } else if ((c0 & 0xF0) == 0xE0) {
    need = 2;
    cp = c0 & 0x0Fu;
  } else if ((c0 & 0xF8) == 0xF0) {
    need = 3;
    cp = c0 & 0x07u;
  } else {
    return c0;
  }
  if (static_cast<int>(s.size()) < need + 1) {
    return c0;
  }
  for (int k = 1; k <= need; ++k) {
    unsigned char ck =
        static_cast<unsigned char>(s[static_cast<std::size_t>(k)]);
    if ((ck & 0xC0) != 0x80) {
      return c0;
    }
    cp = (cp << 6) | (ck & 0x3Fu);
  }
  return cp;
}

lumen::TokenPos lineColAt(const std::string &code, std::size_t offset) {
  std::uint32_t line = 1;
  std::uint32_t col = 1;
  std::size_t limit = offset < code.size() ? offset : code.size();
  for (std::size_t i = 0; i < limit; ++i) {
    if (code[i] == '\n') {
      ++line;
      col = 1;
    } else {
      ++col;
    }
  }
  return {line, col};
}
} // namespace

std::vector<std::string>
lumen::getTokens(const std::string &code, std::vector<std::string> &strings,
                 std::vector<TokenPos> *positions,
                 const std::vector<SourceLineInfo> *lineMap) {
  std::vector<std::string> result;
  strings.clear();
  if (positions != nullptr) {
    positions->clear();
  }

  std::string clean;
  std::vector<std::size_t> cleanSrc;
  clean.reserve(code.size());
  cleanSrc.reserve(code.size());

  auto appendClean = [&](char c, std::size_t srcOffset) {
    clean += c;
    cleanSrc.push_back(srcOffset);
  };
  auto appendMarker = [&](const std::string &marker, std::size_t srcOffset) {
    for (char c : marker) {
      appendClean(c, srcOffset);
    }
  };

  for (size_t i = 0; i < code.size(); ++i) {

    if (code[i] == 'L' && i + 1 < code.size() && code[i + 1] == '\'') {
      ++i;
      std::string raw;
      ++i;
      while (i < code.size() && code[i] != '\'') {
        if (code[i] == '\\' && i + 1 < code.size()) {
          raw += code[i];
          raw += code[i + 1];
          i += 2;
        } else {
          raw += code[i];
          ++i;
        }
      }
      std::string one = unescapeString(raw);

      std::uint32_t cp = utf8CodePoint(one);
      if (cp <= 0xFFFF) {
        appendMarker("#wc" + std::to_string(cp) + " ", i);
      } else {
        appendMarker(std::to_string(cp) + " ", i);
      }
      continue;
    }

    if (code[i] == 'L' && i + 1 < code.size() && code[i + 1] == '\"') {
      ++i;
      std::string raw;
      ++i;
      while (i < code.size() && code[i] != '\"') {
        if (code[i] == '\\' && i + 1 < code.size()) {
          raw += code[i];
          raw += code[i + 1];
          i += 2;
        } else {
          raw += code[i];
          ++i;
        }
      }
      strings.push_back(unescapeString(raw));
      appendMarker("#w" + std::to_string(strings.size()), i);
      continue;
    }
    if (code[i] == '\"') {
      std::string raw;
      ++i;
      while (i < code.size() && code[i] != '\"') {
        if (code[i] == '\\' && i + 1 < code.size()) {
          raw += code[i];
          raw += code[i + 1];
          i += 2;
        } else {
          raw += code[i];
          ++i;
        }
      }
      strings.push_back(unescapeString(raw));
      appendMarker("#" + std::to_string(strings.size()), i);
      continue;
    }
    if (code[i] == '\'') {
      std::string raw;
      ++i;
      while (i < code.size() && code[i] != '\'') {
        if (code[i] == '\\' && i + 1 < code.size()) {
          raw += code[i];
          raw += code[i + 1];
          i += 2;
        } else {
          raw += code[i];
          ++i;
        }
      }
      std::string one = unescapeString(raw);
      if (one.size() <= 1) {

        appendMarker(
            "#b" +
                std::to_string(one.empty()
                                   ? 0
                                   : static_cast<int>(
                                         static_cast<unsigned char>(one[0]))) +
                " ",
            i);
      } else {

        appendMarker(std::to_string(utf8CodePoint(one)) + " ", i);
      }
      continue;
    }
    if (code[i] == '/' && i + 1 < code.size() && code[i + 1] == '/') {
      i += 2;
      while (i < code.size() && code[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (code[i] == '/' && i + 1 < code.size() && code[i + 1] == '*') {
      i += 2;
      while (i + 1 < code.size() && !(code[i] == '*' && code[i + 1] == '/')) {
        ++i;
      }
      if (i + 1 < code.size()) {
        ++i;
      }
      continue;
    }
    appendClean(code[i], i);
  }

  std::string current;
  std::size_t currentOffset = 0;
  auto flush = [&]() {
    if (!current.empty()) {
      result.push_back(current);
      if (positions != nullptr) {
        std::size_t src =
            currentOffset < cleanSrc.size() ? cleanSrc[currentOffset] : 0;
        positions->push_back(lineColAt(code, src));
      }
      current.clear();
    }
  };

  for (size_t i = 0; i < clean.size(); ++i) {
    unsigned char uc = static_cast<unsigned char>(clean[i]);
    if (std::isspace(uc)) {
      flush();
      continue;
    }

    if (current.empty() && std::isdigit(static_cast<unsigned char>(clean[i]))) {
      std::size_t j = i;
      bool hex = clean[j] == '0' && j + 1 < clean.size() &&
                 (clean[j + 1] == 'x' || clean[j + 1] == 'X');
      bool binary = clean[j] == '0' && j + 1 < clean.size() &&
                    (clean[j + 1] == 'b' || clean[j + 1] == 'B');
      if (hex || binary) {
        j += 2;
        while (j < clean.size() &&
               (std::isalnum(static_cast<unsigned char>(clean[j])) ||
                clean[j] == '_')) {
          ++j;
        }
      } else {
        while (j < clean.size() &&
               std::isdigit(static_cast<unsigned char>(clean[j]))) {
          ++j;
        }
        if (j < clean.size() && clean[j] == '.' && j + 1 < clean.size() &&
            std::isdigit(static_cast<unsigned char>(clean[j + 1]))) {
          ++j;
          while (j < clean.size() &&
                 std::isdigit(static_cast<unsigned char>(clean[j]))) {
            ++j;
          }
        }
        if (j < clean.size() && (clean[j] == 'e' || clean[j] == 'E')) {
          std::size_t k = j + 1;
          if (k < clean.size() && (clean[k] == '+' || clean[k] == '-')) {
            ++k;
          }
          if (k < clean.size() &&
              std::isdigit(static_cast<unsigned char>(clean[k]))) {
            j = k;
            while (j < clean.size() &&
                   std::isdigit(static_cast<unsigned char>(clean[j]))) {
              ++j;
            }
          }
        }
      }
      while (j < clean.size() &&
             std::string("uUlLfFzZ").find(clean[j]) != std::string::npos) {
        ++j;
      }
      currentOffset = i;
      current.assign(clean, i, j - i);
      flush();
      i = j - 1;
      continue;
    }
    std::string one(1, clean[i]);
    bool isSymbol = isRpsSymbol(one);
    if (isSymbol && clean[i] == '.' && allDigits(current) &&
        i + 1 < clean.size() &&
        std::isdigit(static_cast<unsigned char>(clean[i + 1]))) {
      isSymbol = false;
    }
    if (!isSymbol) {
      if (current.empty()) {
        currentOffset = i;
      }
      current += clean[i];
      continue;
    }
    flush();
    std::string matched = one;
    size_t len = 1;
    while (i + len < clean.size()) {
      std::string candidate = matched + clean[i + len];
      if (!isRpsSymbol(candidate)) {
        break;
      }
      matched = candidate;
      ++len;
    }
    result.push_back(matched);
    if (positions != nullptr) {
      positions->push_back(lineColAt(code, cleanSrc[i]));
    }
    i += len - 1;
  }
  flush();
  if (positions != nullptr && lineMap != nullptr) {
    for (TokenPos &pos : *positions) {
      if (pos.line >= 1 && pos.line <= lineMap->size()) {
        const SourceLineInfo &src =
            (*lineMap)[static_cast<std::size_t>(pos.line - 1)];
        pos.file = src.file;
        pos.sourceLine = src.line;
        pos.sourceText = src.text;
      }
    }
  }
  return result;
}
