#include "LmParser.hpp"

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <sstream>
#include <unordered_set>

namespace lumen {
namespace {

std::uint32_t alignUp(std::uint32_t value, std::uint32_t align) {
  if (align == 0) {
    return value;
  }
  return (value + align - 1) / align * align;
}

std::string utf8ToUtf16Le(const std::string &in) {
  std::string out;
  std::size_t i = 0;
  while (i < in.size()) {
    unsigned char c = static_cast<unsigned char>(in[i]);
    std::uint32_t cp = c;
    std::size_t n = 1;
    if ((c & 0xE0) == 0xC0 && i + 1 < in.size()) {
      cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(in[i + 1]) & 0x3F);
      n = 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < in.size()) {
      cp = ((c & 0x0F) << 12) |
           ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 6) |
           (static_cast<unsigned char>(in[i + 2]) & 0x3F);
      n = 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < in.size()) {
      cp = ((c & 0x07) << 18) |
           ((static_cast<unsigned char>(in[i + 1]) & 0x3F) << 12) |
           ((static_cast<unsigned char>(in[i + 2]) & 0x3F) << 6) |
           (static_cast<unsigned char>(in[i + 3]) & 0x3F);
      n = 4;
    }
    i += n;
    auto pushUnit = [&](std::uint16_t unit) {
      out.push_back(static_cast<char>(unit & 0xFF));
      out.push_back(static_cast<char>((unit >> 8) & 0xFF));
    };
    if (cp <= 0xFFFF) {
      pushUnit(static_cast<std::uint16_t>(cp));
    } else {
      cp -= 0x10000;
      pushUnit(static_cast<std::uint16_t>(0xD800 | (cp >> 10)));
      pushUnit(static_cast<std::uint16_t>(0xDC00 | (cp & 0x3FF)));
    }
  }
  out.push_back('\0');
  out.push_back('\0');
  return out;
}

std::uint32_t typeSize(const TypeRef &t) {
  switch (t.kind) {
  case ValueKind::Byte:
  case ValueKind::Bool:
    return 1;
  case ValueKind::Short:
  case ValueKind::WChar:
    return 2;
  case ValueKind::Int:
  case ValueKind::UInt:
  case ValueKind::Float:
    return 4;
  case ValueKind::UByte:
    return 1;
  case ValueKind::UShort:
    return 2;
  case ValueKind::Array:
    return static_cast<std::uint32_t>(sizeof(void *));
  case ValueKind::Void:
    return 0;
  case ValueKind::Ptr:
  case ValueKind::String:
    return static_cast<std::uint32_t>(sizeof(void *));
  default:
    return 8;
  }
}

std::uint32_t typeAlign(const TypeRef &t, const Program *prog = nullptr,
                        int depth = 0) {
  if (t.kind == ValueKind::Struct && prog != nullptr && depth < 16 &&
      t.structId >= 0 &&
      static_cast<std::size_t>(t.structId) < prog->structs.size()) {
    std::uint32_t a = 1;
    for (const FieldInfo &f :
         prog->structs[static_cast<std::size_t>(t.structId)].fields) {
      a = std::max(a, typeAlign(f.type, prog, depth + 1));
    }
    return a;
  }
  if (t.kind == ValueKind::Array && t.arrayLength >= 0 && t.element) {

    return typeAlign(*t.element, prog, depth + 1);
  }
  return std::min(typeSize(t), std::uint32_t(8));
}

std::uint32_t cSizeOf(const TypeRef &t, const Program *prog = nullptr,
                      int depth = 0) {
  if (t.kind == ValueKind::Array && t.arrayLength >= 0 && t.element &&
      depth < 16) {
    std::uint32_t es = cSizeOf(*t.element, prog, depth + 1);
    return static_cast<std::uint32_t>(t.arrayLength) * es;
  }
  if (t.kind == ValueKind::Struct && prog != nullptr && depth < 16 &&
      t.structId >= 0 &&
      static_cast<std::size_t>(t.structId) < prog->structs.size()) {
    return prog->structs[static_cast<std::size_t>(t.structId)].size;
  }
  return typeSize(t);
}

inline bool isBitfieldType(ValueKind k) {
  switch (runtimeKind(k)) {
  case ValueKind::Byte:
  case ValueKind::Bool:
  case ValueKind::UByte:
  case ValueKind::Short:
  case ValueKind::UShort:
  case ValueKind::WChar:
  case ValueKind::Int:
  case ValueKind::UInt:
  case ValueKind::Long:
  case ValueKind::ULong:
  case ValueKind::LongLong:
  case ValueKind::ULongLong:
    return true;
  default:
    return false;
  }
}

bool isPrimitiveKeyword(const std::string &s) {

  static const char *names[] = {
      "void",  "int",  "long",   "float",   "double", "char",     "wchar_t",
      "short", "bool", "string", "wstring", "vector", "unsigned", "signed"};
  for (const char *n : names) {
    if (s == n) {
      return true;
    }
  }
  return false;
}

bool isCastBuiltin(const std::string &s, ValueKind &target) {
  if (s == "string") {
    target = ValueKind::String;
    return true;
  }
  if (s == "char") {
    target = ValueKind::Byte;
    return true;
  }
  if (s == "wchar_t") {
    target = ValueKind::WChar;
    return true;
  }
  if (s == "short") {
    target = ValueKind::Short;
    return true;
  }
  if (s == "int") {
    target = ValueKind::Int;
    return true;
  }
  if (s == "long") {
    target = ValueKind::Long;
    return true;
  }
  if (s == "float") {
    target = ValueKind::Float;
    return true;
  }
  if (s == "double") {
    target = ValueKind::Double;
    return true;
  }
  if (s == "bool") {
    target = ValueKind::Bool;
    return true;
  }
  if (s == "unsigned byte" || s == "unsigned char") {
    target = ValueKind::UByte;
    return true;
  }
  if (s == "unsigned short") {
    target = ValueKind::UShort;
    return true;
  }
  if (s == "unsigned" || s == "unsigned int") {
    target = ValueKind::UInt;
    return true;
  }
  if (s == "unsigned long") {
    target = ValueKind::ULong;
    return true;
  }
  if (s == "long long" || s == "long long int") {
    target = ValueKind::LongLong;
    return true;
  }
  if (s == "unsigned long long" || s == "unsigned long long int") {
    target = ValueKind::ULongLong;
    return true;
  }
  if (s == "long double") {
    target = ValueKind::LongDouble;
    return true;
  }

  if (s == "ubyte") {
    target = ValueKind::UByte;
    return true;
  }
  if (s == "ushort") {
    target = ValueKind::UShort;
    return true;
  }
  if (s == "uint") {
    target = ValueKind::UInt;
    return true;
  }
  if (s == "ulong") {
    target = ValueKind::ULong;
    return true;
  }
  if (s == "longlong") {
    target = ValueKind::LongLong;
    return true;
  }
  if (s == "ulonglong") {
    target = ValueKind::ULongLong;
    return true;
  }
  if (s == "longdouble") {
    target = ValueKind::LongDouble;
    return true;
  }
  return false;
}

inline const char *castFuncNameFor(const TypeRef &t) {
  switch (t.kind) {
  case ValueKind::String:
    return "string";
  case ValueKind::Byte:
    return "char";
  case ValueKind::Short:
    return "short";
  case ValueKind::Int:
    return "int";
  case ValueKind::Long:
    return "long";
  case ValueKind::Float:
    return "float";
  case ValueKind::Double:
    return "double";
  case ValueKind::Bool:
    return "bool";
  case ValueKind::UByte:
    return "uchar";
  case ValueKind::UShort:
    return "ushort";
  case ValueKind::UInt:
    return "uint";
  case ValueKind::ULong:
    return "ulong";
  case ValueKind::LongLong:
    return "longlong";
  case ValueKind::ULongLong:
    return "ulonglong";
  case ValueKind::LongDouble:
    return "longdouble";
  case ValueKind::WChar:
    return "wchar";
  default:
    return "int";
  }
}

struct ParsedNumber {
  bool valid = false;
  std::string digits;
  ValueKind kind = ValueKind::Int;
  bool floating = false;
  std::int64_t intValue = 0;
  double floatValue = 0.0;
};

bool allHexDigits(const std::string &s) {
  if (s.empty()) {
    return false;
  }
  for (char ch : s) {
    if (!std::isxdigit(static_cast<unsigned char>(ch))) {
      return false;
    }
  }
  return true;
}

ParsedNumber parseNumberLiteral(const std::string &text) {
  ParsedNumber out;
  if (text.empty()) {
    return out;
  }
  std::string s = text;
  if (s[0] == '-') {
    s = s.substr(1);
    if (s.empty()) {
      return out;
    }
  }
  const bool hex = s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
  const bool binary =
      s.size() > 2 && s[0] == '0' && (s[1] == 'b' || s[1] == 'B');

  const std::string suffixChars = (hex || binary) ? "uUlL" : "uUlLfF";
  std::size_t suffixStart = s.size();
  while (suffixStart > 0 &&
         suffixChars.find(s[suffixStart - 1]) != std::string::npos) {
    --suffixStart;
  }
  const std::string suffix = s.substr(suffixStart);
  const std::string digits = s.substr(0, suffixStart);
  if (digits.empty()) {
    return out;
  }
  const bool floating = !hex && !binary &&
                        (digits.find('.') != std::string::npos ||
                         digits.find('e') != std::string::npos ||
                         digits.find('E') != std::string::npos);
  out.digits = digits;
  out.floating = floating;

  if (floating) {
    std::size_t consumed = 0;
    try {
      out.floatValue = std::stod(digits, &consumed);
    } catch (...) {
      return out;
    }
    if (consumed != digits.size()) {
      return out;
    }
    if (suffix.empty()) {
      out.kind = ValueKind::Double;
    } else if (suffix == "f" || suffix == "F") {
      out.kind = ValueKind::Float;
    } else if (suffix == "l" || suffix == "L") {
      out.kind = ValueKind::LongDouble;
    } else {
      return out;
    }
    if (text[0] == '-') {
      out.floatValue = -out.floatValue;
    }
    out.valid = true;
    return out;
  }

  int unsignedCount = 0;
  std::string longSuffix;
  for (char ch : suffix) {
    if (ch == 'u' || ch == 'U') {
      ++unsignedCount;
    } else if (ch == 'l' || ch == 'L') {
      longSuffix += ch;
    } else {
      return out;
    }
  }
  if (unsignedCount > 1) {
    return out;
  }
  if (!(longSuffix.empty() || longSuffix == "l" || longSuffix == "L" ||
        longSuffix == "ll" || longSuffix == "LL")) {
    return out;
  }
  const bool isUnsigned = unsignedCount != 0;
  const int longCount = static_cast<int>(longSuffix.size());

  std::uint64_t raw = 0;
  if (binary) {
    for (std::size_t i = 2; i < digits.size(); ++i) {
      if (digits[i] != '0' && digits[i] != '1') {
        return out;
      }
      raw = (raw << 1) | static_cast<unsigned>(digits[i] - '0');
    }
  } else if (hex) {
    if (!allHexDigits(digits.substr(2))) {
      return out;
    }
    try {
      std::size_t consumed = 0;
      raw = std::stoull(digits, &consumed, 0);
      if (consumed != digits.size()) {
        return out;
      }
    } catch (...) {
      return out;
    }
  } else {
    if (!std::all_of(digits.begin(), digits.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
      return out;
    }
    try {
      std::size_t consumed = 0;
      raw = std::stoull(digits, &consumed, 10);
      if (consumed != digits.size()) {
        return out;
      }
    } catch (...) {
      return out;
    }
  }
  if (text[0] == '-' && isUnsigned) {
    return out;
  }
  if (longCount == 2) {
    out.kind = isUnsigned ? ValueKind::ULongLong : ValueKind::LongLong;
  } else if (longCount == 1) {
    out.kind = isUnsigned ? ValueKind::ULong : ValueKind::Long;
  } else if (isUnsigned) {
    out.kind = raw <= 0xffffffffULL ? ValueKind::UInt : ValueKind::ULong;
  } else {
    out.kind = raw <= 0x7fffffffULL ? ValueKind::Int : ValueKind::Long;
  }
  out.intValue = static_cast<std::int64_t>(raw);
  if (text[0] == '-') {
    out.intValue = -out.intValue;
  }
  out.valid = true;
  return out;
}

bool isNumberToken(const std::string &s) { return parseNumberLiteral(s).valid; }

std::int64_t parseInt64(const std::string &s) {
  try {
    return std::stoll(s, nullptr, 0);
  } catch (...) {
    return 0;
  }
}

double parseDouble(const std::string &s) {
  try {
    return std::stod(s);
  } catch (...) {
    return 0.0;
  }
}

int parseIndex(const std::string &s) {
  try {
    return std::stoi(s);
  } catch (...) {
    return 0;
  }
}

} // namespace

struct LValue {
  enum class Kind : std::uint8_t {
    None,
    Local,
    Global,
    ModuleGlobal,
    Deref,
    Field,
    Index
  };
  Kind kind = Kind::None;
  std::int32_t index = 0;
  TypeRef type;
  std::uint32_t offset = 0;
  std::string moduleName;
  std::string moduleSymbol;
  bool libraryData = false;
  bool isBitfield = false;
  std::uint8_t bitOffset = 0;
  std::uint8_t bitWidth = 0;
  std::vector<std::uint8_t> prefix;
};

struct ExprResult {
  TypeRef type;
  bool lvalue = false;
  LValue lv;
  bool producesValue = true;
  bool funcRef = false;
  std::string funcName;
  bool externalRef = false;
  std::string externalName;
  bool moduleRef = false;
  std::string moduleName;
  std::string moduleSymbol;
  bool usingRef = false;
  std::string usingName;
  TypeRef funcRetHint;
  bool hasRetHint = false;

  std::vector<std::uint8_t> deferredCode;
  bool pushedRef = false;
  std::size_t codeStart = static_cast<std::size_t>(-1);
  bool stringLiteral = false;
};

class Parser {
public:
  Parser(const std::vector<std::string> &tokens,
         const std::vector<std::string> &strings,
         const std::unordered_map<std::string, funcInfo> &externals,
         const std::unordered_map<std::string, moduleInfo> &modules,
         const std::vector<TokenPos> &positions, const std::string &source,
         std::string &err)
      : tokens_(tokens), strings_(strings), externals_(externals),
        modules_(modules), positions_(positions), source_(source), err_(err) {}

  Program run() {
    collectDeclarations();
    if (fatal_) {
      err_ = errStream_.str();
      return Program{};
    }
    laidOut_.assign(program_.structs.size(), false);
    for (const PendingStruct &ps : pendingStructs_) {
      ensureStructLayout(ps.id);
      if (fatal_) {
        err_ = errStream_.str();
        return Program{};
      }
    }
    buildVTables();
    compileGlobals();
    if (fatal_) {
      err_ = errStream_.str();
      return Program{};
    }
    for (const BodyTask &task : bodies_) {
      compileFunction(task.id, task.begin, task.end);
      if (fatal_) {
        err_ = errStream_.str();
        return Program{};
      }
    }
    for (const UsingWrapperTask &task : usingWrappers_) {
      compileUsingWrapper(task.id, task.uc);
      if (fatal_) {
        err_ = errStream_.str();
        return Program{};
      }
    }
    for (const ImportedMethodTask &task : importedMethodTasks_) {
      compileImportedMethod(task);
      if (fatal_) {
        err_ = errStream_.str();
        return Program{};
      }
    }
    if (fatal_) {
      err_ = errStream_.str();
      return Program{};
    }
    err_ = errStream_.str();

    if (hadError_) {
      return Program{};
    }
    return std::move(program_);
  }

private:
  struct PendingStruct {
    std::int32_t id;
    std::size_t begin;
    std::size_t end;
  };
  struct BodyTask {
    std::int32_t id;
    std::size_t begin;
    std::size_t end;
  };

  struct ImportedMethodTask {
    std::int32_t id = -1;
    std::string moduleName;
    std::string symbol;
    TypeRef ret;
    std::vector<TypeRef> params;
  };

  struct PendingGlobal {
    std::string name;
    TypeRef type;
    std::size_t initBegin = 0;
    std::size_t initEnd = 0;
    std::int32_t funcHandleFid = -1;
    std::uint8_t callConv = 0;
    bool isConst = false;
    bool isStatic = false;
    bool ctorInit = false;
    std::size_t declPos = 0;
  };
  struct LoopContext {
    std::vector<std::size_t> breaks;
    std::vector<std::size_t> continues;
  };

  const std::vector<std::string> &tokens_;

  std::unordered_map<std::size_t, int> pendingCloseAngles_;
  const std::vector<std::string> &strings_;
  const std::unordered_map<std::string, funcInfo> &externals_;
  const std::unordered_map<std::string, moduleInfo> &modules_;

  struct ModuleSymbol {
    std::string moduleName;
    std::string symbolName;
    bool isFunction = false;
    bool libraryData = false;
    funcInfo signature;
    TypeRef globalType;
  };
  std::unordered_map<std::string, ModuleSymbol> moduleSymbols_;

  struct UsingCallable {
    enum Kind { Native, External, Module, Lumen } kind = Native;
    std::int32_t sigIdx = -1;
    std::int32_t varIdx = -1;
    std::string targetName;
  };
  std::unordered_map<std::string, UsingCallable> usingCallables_;

  struct UsingWrapperTask {
    std::int32_t id;
    UsingCallable uc;
  };
  std::vector<UsingWrapperTask> usingWrappers_;

  std::unordered_set<std::int32_t> constLocals_;
  std::unordered_set<std::int32_t> constGlobals_;
  bool suppressConstCheck_ = false;
  const std::vector<TokenPos> &positions_;
  const std::string &source_;
  std::string &err_;
  std::ostringstream errStream_;
  bool fatal_ = false;
  bool hadError_ = false;
  Program program_;
  std::unordered_map<std::string, std::int32_t> structByName_;
  std::unordered_map<std::string, std::int32_t> importedStructIds_;
  std::unordered_map<std::string, std::string> importedStructModules_;
  std::unordered_map<std::string, TypeRef> aliasByName_;
  std::unordered_map<std::string, std::int64_t> enumValues_;

  std::int32_t nextEnumId_ = -100;
  std::unordered_map<std::string, std::int32_t> enumTypeIds_;
  std::unordered_map<std::string, std::int32_t> enumMemberIds_;
  std::unordered_map<std::string, std::vector<std::int32_t>> funcsByName_;
  std::unordered_map<std::string, std::int32_t> globalsByName_;
  std::vector<PendingStruct> pendingStructs_;
  std::vector<PendingGlobal> pendingGlobals_;
  std::vector<BodyTask> bodies_;
  std::vector<ImportedMethodTask> importedMethodTasks_;
  std::vector<bool> laidOut_;

  std::size_t pos_ = 0;
  std::size_t end_ = 0;
  std::vector<std::uint8_t> *code_ = nullptr;
  std::vector<TypeRef> locals_;
  std::vector<std::unordered_map<std::string, std::int32_t>> scopes_;
  std::vector<std::vector<std::int32_t>> scopeLocals_;
  std::unordered_map<std::int32_t, TypeRef> refLocals_;

  std::vector<std::int32_t> staticLocalGlobal_;
  std::vector<std::int32_t> staticLocalGuard_;

  std::unordered_map<std::string, std::int32_t> staticMemberGlobals_;
  std::int32_t currentFunctionId_ = -1;
  std::vector<LoopContext> loops_;
  std::vector<std::vector<std::size_t>> switchBreaks_;
  std::int32_t currentStructId_ = -1;
  TypeRef currentReturnType_;

  void reportError(const std::string &message, std::size_t where) {
    hadError_ = true;
    TokenPos pos;
    if (where < positions_.size()) {
      pos = positions_[where];
    } else if (!positions_.empty()) {
      pos = positions_.back();
    }

    std::string lineText;
    std::size_t caretCol = pos.col;
    if (pos.sourceLine != 0) {
      lineText = pos.sourceText;
    } else if (!source_.empty()) {
      std::size_t offset = 0;
      std::uint32_t currentLine = 1;
      while (offset < source_.size() && currentLine < pos.line) {
        if (source_[offset] == '\n') {
          ++currentLine;
        }
        ++offset;
      }
      std::size_t lineBegin = offset;
      std::size_t lineEnd = source_.find('\n', lineBegin);
      if (lineEnd == std::string::npos) {
        lineEnd = source_.size();
      }
      lineText = source_.substr(lineBegin, lineEnd - lineBegin);
    }
    const std::string file = pos.file.empty() ? "<source>" : pos.file;
    const std::uint32_t line = pos.sourceLine != 0 ? pos.sourceLine : pos.line;
    errStream_ << file << ":" << line << ":" << pos.col
               << ": error: " << message << "\n";
    if (!lineText.empty()) {
      errStream_ << lineText << "\n";
      errStream_ << std::string(caretCol > 0 ? caretCol - 1 : 0, ' ') << "^\n";
    }
  }

  void fail(const std::string &message, std::size_t where) {
    if (fatal_) {
      return;
    }
    fatal_ = true;
    reportError(message, where);
  }

  void fail(const std::string &message) { fail(message, pos_); }

  const std::string &tok(std::size_t p) {
    static const std::string empty;
    if (p >= tokens_.size()) {
      fail("unexpected end of script", p);
      return empty;
    }
    return tokens_[p];
  }

  bool at(const std::string &s, std::size_t p) const {
    return p < tokens_.size() && tokens_[p] == s;
  }

  void expect(const std::string &s, std::size_t &p) {
    if (!at(s, p)) {
      fail("expected '" + s + "'", p);
      return;
    }
    ++p;
  }

  std::size_t matchBrace(std::size_t open) const {
    int depth = 0;
    for (std::size_t i = open; i < tokens_.size(); ++i) {
      if (tokens_[i] == "{") {
        ++depth;
      } else if (tokens_[i] == "}") {
        --depth;
        if (depth == 0) {
          return i;
        }
      }
    }
    const_cast<Parser *>(this)->fail("unmatched '{'", open);
    return static_cast<std::size_t>(-1);
  }

  bool hasQualifiedType(std::size_t p) const {
    if (p + 2 >= tokens_.size() || tokens_[p + 1] != "::") {
      return false;
    }
    const std::string qualified = tokens_[p] + "::" + tokens_[p + 2];
    return structByName_.count(qualified) != 0 ||
           aliasByName_.count(qualified) != 0;
  }

  bool isTypeStart(const std::string &s) const {
    if (s == "*" || s == "const" || isPrimitiveKeyword(s) ||
        structByName_.count(s) != 0 || aliasByName_.count(s) != 0) {
      return true;
    }
    for (const auto &kv : structByName_) {
      if (kv.first.rfind(s + "::", 0) == 0) {
        return true;
      }
    }
    for (const auto &kv : aliasByName_) {
      if (kv.first.rfind(s + "::", 0) == 0) {
        return true;
      }
    }
    return false;
  }

  bool startsQualifiedModuleSymbol(std::size_t p) const {
    if (p + 2 >= tokens_.size() || tokens_[p + 1] != "::") {
      return false;
    }
    const std::string qualified = tokens_[p] + "::" + tokens_[p + 2];
    bool isSymbol = moduleSymbols_.find(qualified) != moduleSymbols_.end();
    if (!isSymbol) {

      isSymbol = externals_.count(qualified) != 0;
    }
    if (!isSymbol) {
      return false;
    }

    if (p + 3 < tokens_.size() && isIdentifierToken(tokens_[p + 3])) {
      return false;
    }
    return true;
  }

  TypeRef resolveArgType(const std::string &s) const {
    if (s.empty()) {
      return TypeRef(ValueKind::Void);
    }
    bool isReference = s.back() == '&';
    std::string text = isReference ? s.substr(0, s.size() - 1) : s;
    std::size_t bracket = text.find('[');
    std::string base =
        bracket != std::string::npos ? text.substr(0, bracket) : text;
    TypeRef t(ValueKind::Void);
    if (base == "*" || base == "ptr" || base == "void*") {
      t = TypeRef(ValueKind::Ptr);
    } else if (!base.empty()) {
      t = kindFromTypename(base);
      if (t.kind == ValueKind::Void) {
        if (base.size() > 1 && base.back() == '*') {

          std::string pointee = base.substr(0, base.size() - 1);
          auto st = structByName_.find(pointee);
          if (st != structByName_.end()) {
            t = TypeRef(ValueKind::Ptr, st->second);
          } else {
            auto alias = aliasByName_.find(pointee);
            if (alias != aliasByName_.end() &&
                alias->second.kind == ValueKind::Struct) {
              t = TypeRef(ValueKind::Ptr, alias->second.structId);
            } else {
              t = TypeRef(ValueKind::Ptr);
            }
          }
        } else {
          auto st = structByName_.find(base);
          if (st != structByName_.end()) {
            t = TypeRef(ValueKind::Struct, st->second);
          } else {
            auto alias = aliasByName_.find(base);
            if (alias != aliasByName_.end()) {
              t = alias->second;
            }
          }
        }
      }
    }
    if (bracket == std::string::npos || t.kind == ValueKind::Void) {
      t.reference = isReference;
      return t;
    }
    std::size_t q = bracket;
    while (q < text.size() && text[q] == '[') {
      std::size_t close = text.find(']', q);
      if (close == std::string::npos) {
        break;
      }
      std::string dim = text.substr(q + 1, close - q - 1);
      TypeRef arr = TypeRef::arrayOf(t);
      arr.arrayLength = dim.empty() ? -1 : parseInt64(dim);
      t = arr;
      q = close + 1;
    }
    t.reference = isReference;
    return t;
  }

  static bool isIdentifierToken(const std::string &s) {
    if (s.empty()) {
      return false;
    }
    auto isStart = [](char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    };
    auto isBody = [](char c) {
      return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
             (c >= '0' && c <= '9') || c == '_';
    };
    if (!isStart(s[0])) {
      return false;
    }
    for (char c : s) {
      if (!isBody(c)) {
        return false;
      }
    }
    return true;
  }

  bool looksLikeFunctionDecl(std::size_t pos) const {
    if (pos >= tokens_.size()) {
      return false;
    }
    if (tokens_[pos] == "virtual" || tokens_[pos] == "static") {
      ++pos;
      if (pos >= tokens_.size()) {
        return false;
      }
    }
    const std::string &first = tokens_[pos];
    if (!(first == "*" || first == "const" || isPrimitiveKeyword(first) ||
          hasQualifiedType(pos) || structByName_.count(first) != 0 ||
          aliasByName_.count(first) != 0)) {
      return false;
    }

    std::size_t q = pos;
    if (tokens_[q] == "virtual" || tokens_[q] == "override" ||
        tokens_[q] == "static") {
      ++q;
    }
    int guard = 0;
    while (q < tokens_.size() && guard++ < 16) {
      if (hasQualifiedType(q)) {
        q += 3;
        continue;
      }
      const std::string &t = tokens_[q];
      if (t == "*" || t == "&" || t == "const" || isPrimitiveKeyword(t) ||
          isCallConvToken(t) || structByName_.count(t) != 0 ||
          aliasByName_.count(t) != 0) {
        ++q;
        continue;
      }

      if (t == "[") {
        std::size_t r = q + 1;
        while (r < tokens_.size() && tokens_[r] != "]") {
          ++r;
        }
        if (r < tokens_.size()) {
          q = r + 1;
          continue;
        }
      }

      if (t == "<") {
        int depth = 0;
        std::size_t r = q;
        while (r < tokens_.size()) {
          if (tokens_[r] == "<") {
            ++depth;
          } else if (tokens_[r] == ">") {
            if (--depth == 0) {
              q = r + 1;
              break;
            }
          } else if (tokens_[r] == ">>") {
            depth -= 2;
            if (depth <= 0) {
              q = r + 1;
              break;
            }
          }
          ++r;
        }
        if (r < tokens_.size()) {
          continue;
        }
      }
      break;
    }
    if (q >= tokens_.size()) {
      return false;
    }

    if (tokens_[q] == "operator" && q + 2 < tokens_.size() &&
        tokens_[q + 2] == "(") {
      return true;
    }
    if (!isIdentifierToken(tokens_[q])) {
      return false;
    }
    if (q + 1 >= tokens_.size() || tokens_[q + 1] != "(") {
      return false;
    }

    std::size_t r = q + 2;
    if (r >= tokens_.size()) {
      return true;
    }
    if (tokens_[r] == ")") {
      return true;
    }
    const std::string &ft = tokens_[r];
    if (ft != "..." &&
        !(ft == "*" || ft == "&" || ft == "const" || isPrimitiveKeyword(ft) ||
          hasQualifiedType(r) || structByName_.count(ft) != 0 ||
          aliasByName_.count(ft) != 0)) {
      return false;
    }
    return true;
  }

  std::int32_t structIdOf(const TypeRef &t) const {
    if (t.kind == ValueKind::Struct) {
      return t.structId;
    }
    return t.structId;
  }

  bool atCloseAngle(std::size_t p) const {
    return at(">", p) || at(">>", p) || pendingCloseAngles_.count(p) != 0;
  }

  void consumeCloseAngle(std::size_t &p) {
    auto it = pendingCloseAngles_.find(p);
    if (it != pendingCloseAngles_.end()) {
      if (--it->second <= 0) {
        pendingCloseAngles_.erase(it);
        ++p;
      }
      return;
    }
    if (at(">>", p)) {
      pendingCloseAngles_[p] = 1;
      return;
    }
    if (at(">", p)) {
      ++p;
    }
  }

  TypeRef parseType(std::size_t &p) {
    if (fatal_) {
      return TypeRef{};
    }
    std::string name = tok(p++);
    if (p < tokens_.size() && tokens_[p] == "::" && p + 1 < tokens_.size()) {
      name = name + "::" + tok(p + 1);
      p += 2;
    }
    TypeRef base;
    if (name == "const") {
      base = parseType(p);
    } else if (name == "*") {

      TypeRef ptr(ValueKind::Ptr);
      ptr.element = std::make_shared<TypeRef>(TypeRef(ValueKind::Void));
      base = ptr;
      if (at("<", p)) {
        ++p;
        TypeRef inner = parseType(p);
        expect(">", p);
        base.structId = inner.structId;
        base.element = inner.element;
      }
    } else if (name == "void") {
      base = TypeRef(ValueKind::Void);
    } else if (name == "char") {
      base = TypeRef(ValueKind::Byte);
    } else if (name == "wchar_t") {
      base = TypeRef(ValueKind::WChar);
    } else if (name == "short") {
      base = TypeRef(ValueKind::Short);
    } else if (name == "bool") {
      base = TypeRef(ValueKind::Bool);
    } else if (name == "int") {
      base = TypeRef(ValueKind::Int);
    } else if (name == "unsigned" || name == "signed") {

      const bool uns = (name == "unsigned");
      if (at("char", p)) {
        ++p;
        base = TypeRef(uns ? ValueKind::UByte : ValueKind::Byte);
      } else if (at("short", p)) {
        ++p;
        if (at("int", p)) {
          ++p;
        }
        base = TypeRef(uns ? ValueKind::UShort : ValueKind::Short);
      } else if (at("long", p)) {
        ++p;
        if (at("long", p)) {
          ++p;
          if (at("int", p)) {
            ++p;
          }
          base = TypeRef(uns ? ValueKind::ULongLong : ValueKind::LongLong);
        } else {
          if (at("int", p)) {
            ++p;
          }
          base = TypeRef(uns ? ValueKind::ULong : ValueKind::Long);
        }
      } else if (at("float", p)) {
        ++p;
        base = TypeRef(ValueKind::Float);
      } else if (at("double", p)) {
        ++p;
        base = TypeRef(ValueKind::Double);
      } else {
        if (at("int", p)) {
          ++p;
        }
        base = TypeRef(uns ? ValueKind::UInt : ValueKind::Int);
      }
    } else if (name == "long") {
      if (at("double", p)) {
        ++p;
        base = TypeRef(ValueKind::LongDouble);
      } else if (at("long", p)) {
        ++p;
        if (at("int", p)) {
          ++p;
        }
        base = TypeRef(ValueKind::LongLong);
      } else {
        if (at("int", p)) {
          ++p;
        }
        base = TypeRef(ValueKind::Long);
      }
    } else if (name == "float") {
      base = TypeRef(ValueKind::Float);
    } else if (name == "double") {
      base = TypeRef(ValueKind::Double);
    } else if (name == "string") {
      base = TypeRef(ValueKind::String);
    } else if (name == "wstring") {

      TypeRef ptr(ValueKind::Ptr);
      ptr.element = std::make_shared<TypeRef>(ValueKind::WChar);
      base = ptr;
    } else if (name == "vector") {

      if (!at("<", p)) {
        fail("expected '<' after 'vector'", p);
        return TypeRef{};
      }
      ++p;
      TypeRef element = parseType(p);
      if (fatal_) {
        return TypeRef{};
      }
      if (!atCloseAngle(p)) {
        fail("expected '>' after vector element type", p);
        return TypeRef{};
      }
      consumeCloseAngle(p);
      base = TypeRef::arrayOf(element);
      base.arrayLength = -1;
    } else {
      TypeRef builtin = kindFromTypename(name);
      if (builtin.kind != ValueKind::Void) {
        base = builtin;
      } else {
        auto alias = aliasByName_.find(name);
        if (alias != aliasByName_.end()) {
          base = alias->second;
        } else {
          auto it = structByName_.find(name);
          if (it == structByName_.end()) {
            fail(appendDidYouMean("unknown type '" + name + "'", name,
                                  typeCandidates()),
                 p - 1);
            return TypeRef{};
          }
          base = TypeRef(ValueKind::Struct, it->second);
        }
      }
    }
    if (fatal_) {
      return TypeRef{};
    }
    while (at("*", p)) {
      TypeRef ptr(ValueKind::Ptr);
      ptr.element = std::make_shared<TypeRef>(base);
      ptr.structId = base.structId;
      base = ptr;
      ++p;
    }
    while (at("&", p)) {
      base.reference = true;
      ++p;
    }

    std::vector<std::int64_t> dims;
    while (at("[", p)) {
      std::int64_t length = -1;
      if (!at("]", p + 1)) {
        std::size_t q = p + 1;
        std::string lengthText = tok(q);
        if (!isNumberToken(lengthText)) {
          fail("expected integer constant in array type", q);
          return TypeRef{};
        }
        length = parseInt64(lengthText);
        ++q;
        if (!at("]", q)) {
          fail("expected ']' in array type", q);
          return TypeRef{};
        }
        p = q;
      }
      ++p;
      if (at("]", p)) {
        ++p;
      }
      dims.push_back(length);
      if (fatal_) {
        return TypeRef{};
      }
    }
    for (auto it = dims.rbegin(); it != dims.rend(); ++it) {
      TypeRef arr = TypeRef::arrayOf(base);
      arr.arrayLength = *it;
      base = arr;
    }
    if (at("&", p)) {
      ++p;
      base.reference = true;
    }
    return base;
  }

  std::int32_t getOrCreateStruct(const std::string &name) {
    auto it = structByName_.find(name);
    if (it != structByName_.end()) {
      return it->second;
    }
    std::int32_t id = static_cast<std::int32_t>(program_.structs.size());
    StructInfo info;
    info.name = name;
    program_.structs.push_back(info);
    structByName_[name] = id;
    return id;
  }

  std::size_t findDefaultExprEnd(std::size_t p) const {
    int par = 0, brk = 0, brc = 0, ang = 0;
    while (p < tokens_.size()) {
      const std::string &s = tokens_[p];
      if (s == "(") {
        ++par;
      } else if (s == ")") {
        if (par == 0 && brk == 0 && brc == 0 && ang == 0) {
          break;
        }
        if (par > 0) {
          --par;
        }
      } else if (s == "[") {
        ++brk;
      } else if (s == "]") {
        if (brk > 0) {
          --brk;
        }
      } else if (s == "{") {
        ++brc;
      } else if (s == "}") {
        if (brc > 0) {
          --brc;
        }
      } else if (s == "<") {
        ++ang;
      } else if (s == ">" || s == ">>") {
        ang -= (s == ">>" ? 2 : 1);
        if (ang < 0) {
          ang = 0;
        }
      } else if (s == "," && par == 0 && brk == 0 && brc == 0 && ang == 0) {
        break;
      }
      ++p;
    }
    return p;
  }

  bool tryEncodeScalarDefault(const TypeRef &t, std::size_t begin,
                              std::size_t end, std::int64_t &def) {
    if (begin >= end) {
      return false;
    }
    if (t.kind == ValueKind::String) {
      const std::string &lit = tok(begin);
      if (begin + 1 != end || lit.size() < 2 || lit[0] != '#') {
        return false;
      }
      std::size_t index = 0;
      try {
        index = static_cast<std::size_t>(std::stoi(lit.substr(1)));
      } catch (...) {
        return false;
      }
      if (index == 0 || index > strings_.size()) {
        return false;
      }
      def = addStringConstant(strings_[index - 1]);
      return true;
    }
    if (t.kind == ValueKind::Bool && begin + 1 == end &&
        (tok(begin) == "true" || tok(begin) == "false")) {
      def = tok(begin) == "true" ? 1 : 0;
      return true;
    }
    if ((t.kind == ValueKind::Float || t.kind == ValueKind::Double) &&
        (begin + 1 == end || (tok(begin) == "-" && begin + 2 == end))) {
      std::string text = tok(begin);
      if (text == "-") {
        text += tok(begin + 1);
      }
      ParsedNumber number = parseNumberLiteral(text);
      if (!number.valid) {
        return false;
      }
      double d = number.floating ? number.floatValue
                                 : static_cast<double>(number.intValue);
      std::memcpy(&def, &d, sizeof(def));
      return true;
    }
    switch (t.kind) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::Int:
    case ValueKind::Long:
    case ValueKind::Short: {
      if (begin + 1 == end) {
        if (isNumberToken(tok(begin))) {
          def = parseInt64(tok(begin));
          return true;
        }
        auto it = enumValues_.find(tok(begin));
        if (it != enumValues_.end()) {
          def = it->second;
          return true;
        }
      }
      if (tok(begin) == "-" && begin + 2 == end &&
          isNumberToken(tok(begin + 1))) {
        def = -parseInt64(tok(begin + 1));
        return true;
      }
      return false;
    }
    default:
      return false;
    }
  }

  void parseParams(std::size_t &p, std::vector<TypeRef> &types,
                   std::vector<std::string> &names,
                   std::vector<std::int64_t> &defaults,
                   std::vector<FunctionInfo::DefaultArgExpr> &exprDefaults) {
    expect("(", p);
    if (fatal_ || at(")", p)) {
      if (!fatal_) {
        ++p;
      }
      return;
    }
    while (!fatal_) {
      TypeRef t = parseType(p);
      std::string n = tok(p++);
      if (fatal_) {
        return;
      }
      bool hasDefault = false;
      std::int64_t def = 0;
      FunctionInfo::DefaultArgExpr expr;
      if (at("=", p)) {
        ++p;
        if (fatal_) {
          return;
        }
        const std::size_t begin = p;
        const std::size_t end = findDefaultExprEnd(begin);
        hasDefault = true;

        expr.hasExpr = true;
        expr.begin = begin;
        expr.end = end;

        tryEncodeScalarDefault(t, begin, end, def);
        p = end;
      }
      types.push_back(t);
      names.push_back(n);
      defaults.push_back(hasDefault ? def : kNoParamDefault);
      exprDefaults.push_back(std::move(expr));
      if (at(",", p)) {
        ++p;
        continue;
      }
      break;
    }
    if (!fatal_) {
      expect(")", p);
    }
  }

  static bool isCallConvToken(const std::string &s) {
    return s == "_cdecl" || s == "__cdecl" || s == "__stdcall";
  }

  void parseFunctionDeclaration(std::size_t &p, std::int32_t owner, bool isCtor,
                                bool isDtor,
                                AccessLevel access = AccessLevel::Public) {

    TypeRef retType(ValueKind::Void);
    std::uint8_t callConv = 0;
    std::string name;
    bool isVirtualMember = false;
    bool isOverrideMember = false;
    bool isStaticFn = false;
    if (owner >= 0 && at("virtual", p)) {
      isVirtualMember = true;
      ++p;
    }
    if (at("static", p)) {
      isStaticFn = true;
      ++p;
    }
    if (at("~", p)) {
      ++p;
      name = "~" + tok(p++);
      isDtor = true;
    } else if (owner >= 0 &&
               tok(p) ==
                   program_.structs[static_cast<std::size_t>(owner)].name &&
               at("(", p + 1)) {
      name = tok(p++);
      isCtor = true;
    } else {
      retType = parseType(p);
      if (fatal_) {
        return;
      }
      if (at("__stdcall", p)) {
        callConv = 1;
        ++p;
      } else if (isCallConvToken(tok(p))) {
        ++p;
      }

      if (tok(p) == "operator" && owner >= 0) {
        ++p;
        name = "operator" + tok(p++);
      } else {
        name = tok(p++);
      }
    }
    if (fatal_) {
      return;
    }

    while (!fatal_) {
      std::vector<TypeRef> paramTypes;
      std::vector<std::string> paramNames;
      std::vector<std::int64_t> paramDefaults;
      std::vector<FunctionInfo::DefaultArgExpr> paramDefaultExprs;
      parseParams(p, paramTypes, paramNames, paramDefaults, paramDefaultExprs);
      if (fatal_) {
        return;
      }

      bool isConstMember = false;
      if (owner >= 0 && at("const", p)) {
        isConstMember = true;
        ++p;
      }
      if (owner >= 0 && at("override", p)) {
        isOverrideMember = true;
        ++p;
      }
      for (std::size_t i = 0; i < paramDefaults.size(); ++i) {
        if (paramDefaults[i] != kNoParamDefault) {
          for (std::size_t j = i + 1; j < paramDefaults.size(); ++j) {
            if (paramDefaults[j] == kNoParamDefault) {
              fail("default argument missing for parameter '" +
                       (j < paramNames.size() ? paramNames[j] : std::string()) +
                       "'",
                   p);
              return;
            }
          }
          break;
        }
      }

      FunctionInfo info;
      info.callName = name;
      info.sig.params = paramTypes;
      info.sig.ret = retType;
      info.paramNames = paramNames;
      info.paramDefaults = paramDefaults;
      info.paramDefaultExprs = std::move(paramDefaultExprs);
      info.structId = owner;
      info.paramCount =
          static_cast<std::int32_t>(paramTypes.size()) + (owner >= 0 ? 1 : 0);
      info.isCtor = isCtor;
      info.isDtor = isDtor;
      info.isConst = isConstMember;
      info.isVirtual = isVirtualMember;
      info.isOverride = isOverrideMember;
      info.isStatic = isStaticFn;
      info.callConv = callConv;
      if (owner >= 0) {
        const std::string &ownerName = program_.structs[owner].name;
        info.name = ownerName + "." + (isDtor ? name : name);
        std::int32_t id = static_cast<std::int32_t>(program_.functions.size());
        program_.functions.push_back(info);
        if (isCtor) {
          program_.structs[owner].ctorFuncs.push_back(id);
          if (program_.structs[owner].ctorFunc < 0) {
            program_.structs[owner].ctorFunc = id;
          }
        } else if (name.rfind("operator", 0) == 0 && name.size() > 8) {
          program_.structs[owner].operators[name] = id;
        } else if (isDtor) {
          if (program_.structs[owner].dtorFunc < 0) {
            program_.structs[owner].dtorFunc = id;
          }
        } else if (program_.structs[owner].methods.find(name) ==
                   program_.structs[owner].methods.end()) {
          program_.structs[owner].methods[name] = id;
          program_.structs[owner].methodAccess[name] = access;
        }
      } else {
        info.name = name;
        std::int32_t id = static_cast<std::int32_t>(program_.functions.size());
        program_.functions.push_back(info);
        funcsByName_[name].push_back(id);
        if (name == "main" && program_.mainFunc < 0) {
          program_.mainFunc = id;
        }
      }

      if (p < tokens_.size() && isCallConvToken(tok(p))) {
        if (at("__stdcall", p)) {
          callConv = 1;
          info.callConv = callConv;
        }
        ++p;
      }
      expect("{", p);
      if (fatal_) {
        return;
      }
      std::size_t begin = p;
      std::size_t end = matchBrace(begin - 1);
      if (fatal_) {
        return;
      }
      bodies_.push_back(
          {static_cast<std::int32_t>(program_.functions.size() - 1), begin,
           end});
      p = end + 1;

      if (p < tokens_.size() && isCallConvToken(tok(p))) {
        if (at("__stdcall", p)) {
          callConv = 1;
          program_.functions.back().callConv = callConv;
        }
        ++p;
      }

      if (at(",", p) && at("(", p + 1)) {
        ++p;
        continue;
      }
      break;
    }
  }

  void parseStructDeclaration(std::size_t &p, bool isUnion = false) {
    const bool isClass = at("class", p);
    ++p;
    std::string name = tok(p++);
    if (fatal_) {
      return;
    }
    std::int32_t id = getOrCreateStruct(name);
    program_.structs[static_cast<std::size_t>(id)].isClass = isClass;
    program_.structs[static_cast<std::size_t>(id)].isUnion = isUnion;
    if (at(":", p)) {
      ++p;
      std::string baseName = tok(p++);
      if (fatal_) {
        return;
      }
      program_.structs[id].baseId = getOrCreateStruct(baseName);
      while (at(",", p) && !fatal_) {
        ++p;
        getOrCreateStruct(tok(p++));
      }
    }
    if (fatal_) {
      return;
    }
    expect("{", p);
    if (fatal_) {
      return;
    }
    std::size_t begin = p;
    std::size_t end = matchBrace(begin - 1);
    if (fatal_) {
      return;
    }
    pendingStructs_.push_back({id, begin, end});
    p = end + 1;
  }

  std::int64_t parseConstInt(std::size_t &p) {
    const std::string s = tok(p);
    if (fatal_) {
      return 0;
    }
    if (s == "-") {
      ++p;
      if (!isNumberToken(tok(p))) {
        fail("expected integer constant", p);
        return 0;
      }
      std::int64_t v = parseInt64(tok(p));
      ++p;
      return -v;
    }
    if (isNumberToken(s)) {
      ++p;
      return parseInt64(s);
    }
    auto it = enumValues_.find(s);
    if (it != enumValues_.end()) {
      ++p;
      return it->second;
    }
    fail("expected integer constant", p);
    return 0;
  }

  bool parseFieldDefault(std::size_t &p, FieldInfo &field) {
    if (!at("=", p)) {
      return true;
    }
    ++p;
    if (fatal_) {
      return false;
    }
    const std::string token = tok(p);
    if (token.size() > 1 && token[0] == '#') {
      std::size_t index = 0;
      try {
        index = static_cast<std::size_t>(std::stoi(token.substr(1)));
      } catch (...) {
        fail("invalid string default", p);
        return false;
      }
      if (index == 0 || index > strings_.size()) {
        fail("invalid string default", p);
        return false;
      }
      field.hasDefault = true;
      field.defaultKind = ValueKind::String;
      field.defaultString = strings_[index - 1];
      ++p;
      return true;
    }
    if (token == "true" || token == "false") {
      field.hasDefault = true;
      field.defaultKind = ValueKind::Bool;
      field.defaultInt = token == "true" ? 1 : 0;
      ++p;
      return true;
    }
    std::string text = token;
    if (text == "-") {
      ++p;
      text = "-" + tok(p);
    }
    ParsedNumber number = parseNumberLiteral(text);
    if (!number.valid) {
      fail("expected constant default for field", p);
      return false;
    }
    field.hasDefault = true;
    field.defaultKind = number.kind;
    field.defaultInt = number.intValue;
    field.defaultDouble = number.floatValue;
    ++p;
    return true;
  }

  void parseTypedef(std::size_t &p) {
    ++p;
    if (!isTypeStart(tok(p))) {
      fail("expected type after typedef", p);
      return;
    }
    TypeRef type = parseType(p);
    if (fatal_) {
      return;
    }
    std::string name = tok(p++);
    if (fatal_) {
      return;
    }
    expect(";", p);
    if (fatal_) {
      return;
    }
    aliasByName_[name] = type;
    program_.aliases.push_back({name, type});
  }

  std::int32_t findOrAddNativeSig(const TypeRef &ret,
                                  const std::vector<TypeRef> &params,
                                  NativeSig::CallConv conv,
                                  std::uint32_t namedCount) {
    for (std::size_t i = 0; i < program_.nativeSigs.size(); ++i) {
      const NativeSig &s = program_.nativeSigs[i];
      if (s.variadic && s.namedParams == namedCount && s.conv == conv &&
          s.ret == ret && s.params == params) {
        return static_cast<std::int32_t>(i);
      }
    }
    NativeSig s;
    s.ret = ret;
    s.params = params;
    s.conv = conv;
    s.variadic = true;
    s.namedParams = namedCount;
    program_.nativeSigs.push_back(s);
    return static_cast<std::int32_t>(program_.nativeSigs.size() - 1);
  }

  void parseUsing(std::size_t &p) {
    ++p;
    std::string name = tok(p++);
    if (fatal_) {
      return;
    }
    expect("=", p);
    if (fatal_) {
      return;
    }
    NativeSig::CallConv conv = NativeSig::CallConv::Cdecl;
    if (at("_cdecl", p) || at("__cdecl", p)) {
      ++p;
    } else if (at("__stdcall", p)) {
      conv = NativeSig::CallConv::StdCall;
      ++p;
    }
    if (!isTypeStart(tok(p))) {
      fail("expected return type in using declaration", p);
      return;
    }
    TypeRef ret = parseType(p);
    if (fatal_) {
      return;
    }
    expect("(", p);
    if (fatal_) {
      return;
    }
    std::string target = tok(p++);
    if (fatal_) {
      return;
    }

    std::size_t initBegin = 0;
    std::size_t initEnd = 0;
    if (at("=", p)) {
      ++p;
      initBegin = p;
      int depth = 0;
      while (p < tokens_.size()) {
        const std::string &t = tok(p);
        if (t == "(") {
          ++depth;
        } else if (t == ")") {
          if (depth == 0) {
            break;
          }
          --depth;
        }
        ++p;
      }
      initEnd = p;
      if (p >= tokens_.size()) {
        fail("unterminated address initializer in using declaration", p);
        return;
      }
    }
    expect(")", p);
    if (fatal_) {
      return;
    }
    expect("(", p);
    if (fatal_) {
      return;
    }
    std::vector<TypeRef> params;
    bool variadic = false;
    if (!at(")", p)) {
      while (!fatal_) {

        if (tok(p) == "." && p + 2 < tokens_.size() && tok(p + 1) == "." &&
            tok(p + 2) == ".") {
          variadic = true;
          p += 3;
          break;
        }
        if (!isTypeStart(tok(p))) {
          fail("expected parameter type in using declaration", p);
          return;
        }
        params.push_back(parseType(p));
        if (fatal_) {
          return;
        }
        if (!at(",", p) && !at(")", p)) {
          ++p;
        }
        if (at(",", p)) {
          ++p;
          continue;
        }
        break;
      }
    }
    expect(")", p);
    if (fatal_) {
      return;
    }
    expect(";", p);
    if (fatal_) {
      return;
    }
    if (usingCallables_.count(name) != 0 || funcsByName_.count(name) != 0 ||
        globalsByName_.count(name) != 0 || enumValues_.count(name) != 0) {
      fail("redefinition of '" + name + "'", p - 1);
      return;
    }

    std::int32_t sigIdx = static_cast<std::int32_t>(program_.nativeSigs.size());
    NativeSig sig;
    sig.ret = ret;
    sig.params = params;
    sig.conv = conv;
    sig.variadic = variadic;
    sig.namedParams = variadic ? static_cast<std::uint32_t>(params.size()) : 0;
    program_.nativeSigs.push_back(sig);

    UsingCallable uc;
    uc.sigIdx = sigIdx;

    auto finish = [&](const UsingCallable &item) {
      usingCallables_[name] = item;
      FunctionInfo wf;
      wf.name = name;
      wf.callName = name;
      wf.sig.ret = ret;
      wf.sig.params = params;
      wf.paramCount = static_cast<std::int32_t>(params.size());
      for (std::size_t i = 0; i < params.size(); ++i) {
        wf.paramNames.push_back("p" + std::to_string(i));
        wf.paramDefaults.push_back(kNoParamDefault);
      }
      wf.isLeaf = false;
      std::int32_t wid = static_cast<std::int32_t>(program_.functions.size());
      program_.functions.push_back(wf);
      usingWrappers_.push_back({wid, item});
    };

    if (initBegin != 0) {
      if (globalsByName_.count(target) != 0 || enumValues_.count(target) != 0 ||
          funcsByName_.count(target) != 0) {
        fail("redefinition of '" + target + "'", p - 1);
        return;
      }
      PendingGlobal g;
      g.name = target;
      g.type = TypeRef(ValueKind::Ptr);
      g.initBegin = initBegin;
      g.initEnd = initEnd;
      pendingGlobals_.push_back(g);
      uc.kind = UsingCallable::Native;
      uc.varIdx = static_cast<std::int32_t>(pendingGlobals_.size()) - 1;
      globalsByName_[target] = uc.varIdx;
      finish(uc);
      usingCallables_[target] = uc;
      return;
    }

    auto fnIt = funcsByName_.find(target);
    if (fnIt != funcsByName_.end() && !fnIt->second.empty()) {
      std::int32_t fid = -1;
      for (std::int32_t cand : fnIt->second) {
        const FunctionInfo &info =
            program_.functions[static_cast<std::size_t>(cand)];
        if (static_cast<std::size_t>(info.paramCount) == params.size()) {
          fid = cand;
          break;
        }
      }
      if (fid < 0) {
        fail("no overload of '" + target + "' takes " +
                 std::to_string(params.size()) + " argument(s)",
             p - 1);
        return;
      }
      const FunctionInfo &info =
          program_.functions[static_cast<std::size_t>(fid)];
      for (std::size_t i = 0; i < params.size(); ++i) {
        const TypeRef &dp = params[i];
        const TypeRef &ap = info.sig.params[static_cast<std::size_t>(i)];
        if (!(dp == ap) &&
            !(isNumericKind(dp.kind) && isNumericKind(ap.kind))) {
          fail("parameter " + std::to_string(i + 1) + " of '" + name +
                   "' does not match '" + target + "'",
               p - 1);
          return;
        }
      }
      PendingGlobal g;
      g.name = target;
      g.type = TypeRef(ValueKind::Ptr);
      g.funcHandleFid = fid;
      g.callConv = static_cast<std::uint8_t>(
          conv == NativeSig::CallConv::StdCall ? 1 : 0);
      pendingGlobals_.push_back(g);
      uc.kind = UsingCallable::Lumen;
      uc.varIdx = static_cast<std::int32_t>(pendingGlobals_.size()) - 1;
      finish(uc);
      return;
    }

    if (externals_.count(target) != 0) {
      uc.kind = UsingCallable::External;
      uc.targetName = target;
      finish(uc);
      return;
    }

    auto msIt = moduleSymbols_.find(target);
    if (msIt != moduleSymbols_.end() && msIt->second.isFunction) {
      uc.kind = UsingCallable::Module;
      uc.targetName = target;
      finish(uc);
      return;
    }

    if (globalsByName_.count(target) != 0 || enumValues_.count(target) != 0 ||
        funcsByName_.count(target) != 0) {
      fail("redefinition of '" + target + "'", p - 1);
      return;
    }
    PendingGlobal g;
    g.name = target;
    g.type = TypeRef(ValueKind::Ptr);
    pendingGlobals_.push_back(g);
    uc.kind = UsingCallable::Native;
    uc.varIdx = static_cast<std::int32_t>(pendingGlobals_.size()) - 1;
    globalsByName_[target] = uc.varIdx;
    finish(uc);
    usingCallables_[target] = uc;
  }

  void parseEnum(std::size_t &p) {
    ++p;
    bool scoped = false;
    if (at("class", p)) {
      ++p;
      scoped = true;
    }
    std::string enumName;
    if (p < tokens_.size()) {
      enumName = tok(p);
      ++p;
    }
    expect("{", p);
    if (fatal_) {
      return;
    }
    std::int32_t enumId = -1;
    if (scoped && !enumName.empty()) {
      enumId = nextEnumId_--;
      enumTypeIds_[enumName] = enumId;
    }
    std::int64_t next = 0;
    while (p < tokens_.size() && !at("}", p) && !fatal_) {
      std::string name = tok(p++);
      if (fatal_) {
        return;
      }
      if (at("=", p)) {
        ++p;
        next = parseConstInt(p);
      }
      if (fatal_) {
        return;
      }
      enumValues_[name] = next;

      if (scoped && !enumName.empty()) {
        const std::string qualified = enumName + "::" + name;
        enumValues_[qualified] = next;
        enumMemberIds_[qualified] = enumId;
      }
      ++next;
      if (at(",", p)) {
        ++p;
      }
    }
    expect("}", p);
    if (fatal_) {
      return;
    }
    if (at(";", p)) {
      ++p;
    }

    if (!enumName.empty()) {
      aliasByName_[enumName] = TypeRef(ValueKind::Int);
    }
  }

  void collectDeclarations() {
    while (pos_ < tokens_.size() && !fatal_) {
      if (at("struct", pos_) || at("class", pos_) || at("union", pos_)) {
        parseStructDeclaration(pos_, at("union", pos_));
      } else if (at("using", pos_)) {
        parseUsing(pos_);
      } else if (at("typedef", pos_)) {
        parseTypedef(pos_);
      } else if (at("enum", pos_)) {
        parseEnum(pos_);
      } else if (at("from", pos_) || at("import", pos_)) {
        parseModuleImport(pos_);
      } else if (looksLikeFunctionDecl(pos_)) {

        parseFunctionDeclaration(pos_, -1, false, false);
      } else if (at("~", pos_) && pos_ + 2 < tokens_.size() &&
                 at("(", pos_ + 2)) {

        parseFunctionDeclaration(pos_, -1, false, true);
      } else if (at("const", pos_) || at("static", pos_)) {
        parseGlobalDeclaration(pos_);
      } else if (isTypeStart(tok(pos_)) && pos_ + 1 < tokens_.size() &&
                 !at(";", pos_ + 1)) {
        parseGlobalDeclaration(pos_);
      } else {
        ++pos_;
      }
    }
    pos_ = 0;
  }

  void parseModuleImport(std::size_t &p) {
    bool isFrom = at("from", p);
    std::string moduleName;
    std::vector<std::string> names;
    bool importAll = false;
    if (isFrom) {
      ++p;
      moduleName = tok(p++);
      if (fatal_) {
        return;
      }
      if (!at("import", p)) {
        fail("expected 'import' after 'from " + moduleName + "'", p);
        return;
      }
      ++p;
      if (at("*", p)) {
        importAll = true;
        ++p;
      } else {
        while (!fatal_ && p < tokens_.size() && !at(";", p)) {
          std::string n = tok(p++);
          if (n != ",") {
            names.push_back(n);
          }
          if (fatal_) {
            return;
          }
        }
      }
    } else {
      ++p;
      moduleName = tok(p++);
      if (fatal_) {
        return;
      }
    }
    while (p < tokens_.size() && !at(";", p)) {
      ++p;
    }
    if (p < tokens_.size()) {
      ++p;
    }

    auto it = modules_.find(moduleName);
    if (it == modules_.end()) {
      return;
    }
    const moduleInfo &mod = it->second;

    std::unordered_set<std::string> readOnly(mod.readOnlyDatas.begin(),
                                             mod.readOnlyDatas.end());
    auto registerSymbol = [&](const std::string &visible,
                              const std::string &symbol, const funcInfo *fn,
                              const TypeRef *gt, bool readOnlyData = false) {
      ModuleSymbol ms;
      ms.moduleName = moduleName;
      ms.symbolName = symbol;
      ms.isFunction = fn != nullptr;
      ms.libraryData = readOnlyData;
      if (fn) {
        ms.signature = *fn;
      }
      if (gt) {
        ms.globalType = *gt;
      }
      moduleSymbols_[visible] = ms;
    };
    auto want = [&](const std::string &n) {
      return importAll ||
             std::find(names.begin(), names.end(), n) != names.end();
    };

    for (const funcInfo &fn : mod.functions) {
      const std::string &sym = fn.symbolName.empty() ? fn.name : fn.symbolName;
      registerSymbol(moduleName + "::" + fn.name, sym, &fn, nullptr);
    }
    for (const dataInfo &d : mod.datas) {
      TypeRef gt = resolveArgType(d.type);
      registerSymbol(moduleName + "::" + d.name, d.name, nullptr, &gt,
                     readOnly.count(d.name) != 0);
    }

    std::unordered_map<std::string, std::int32_t> importedIds;
    for (const moduleStructInfo &src : mod.structs) {
      const std::string qualified = moduleName + "::" + src.name;
      if (importedStructIds_.count(qualified) != 0) {
        continue;
      }
      std::int32_t id = static_cast<std::int32_t>(program_.structs.size());
      StructInfo info;
      info.name = qualified;
      program_.structs.push_back(info);
      structByName_[qualified] = id;
      importedStructIds_[qualified] = id;
      importedStructModules_[qualified] = moduleName;
      importedIds[qualified] = id;
      if (isFrom && want(src.name) && !structByName_.count(src.name)) {
        structByName_[src.name] = id;
      }
    }
    for (const moduleStructInfo &src : mod.structs) {
      const std::string qualified = moduleName + "::" + src.name;
      auto idIt = importedIds.find(qualified);
      if (idIt == importedIds.end()) {
        continue;
      }
      StructInfo &info =
          program_.structs[static_cast<std::size_t>(idIt->second)];
      for (const moduleFieldInfo &f : src.fields) {
        info.fields.push_back({f.name, resolveArgType(f.type), f.offset});
      }
      info.size = src.size;
      info.isClass = src.isClass;

      auto addMethod = [&](const funcInfo &fi, bool isCtor, bool isDtor) {
        if (fi.name.empty()) {
          return;
        }
        FunctionInfo wf;
        wf.name = qualified + "." + fi.name;
        wf.callName = wf.name;
        wf.sig.ret = resolveArgType(fi.reType);

        std::size_t argBegin = 0;
        if (!fi.argTypes.empty()) {
          TypeRef first = resolveArgType(fi.argTypes[0]);
          if (first.kind == ValueKind::Ptr && first.structId == idIt->second) {
            argBegin = 1;
          }
        }
        for (std::size_t ai = argBegin; ai < fi.argTypes.size(); ++ai) {
          wf.sig.params.push_back(resolveArgType(fi.argTypes[ai]));
        }
        wf.paramNames.clear();
        wf.paramDefaults.clear();

        for (std::size_t ai = argBegin; ai < fi.argTypes.size(); ++ai) {
          wf.paramNames.push_back(ai < fi.paramNames.size() ? fi.paramNames[ai]
                                                            : std::string());
          wf.paramDefaults.push_back(ai < fi.paramDefaults.size()
                                         ? fi.paramDefaults[ai]
                                         : kNoParamDefault);
        }
        wf.structId = idIt->second;
        wf.paramCount = static_cast<std::int32_t>(wf.sig.params.size()) + 1;
        wf.isCtor = isCtor;
        wf.isDtor = isDtor;
        wf.isLeaf = false;
        std::int32_t wid = static_cast<std::int32_t>(program_.functions.size());
        program_.functions.push_back(wf);
        if (isCtor) {
          info.ctorFuncs.push_back(wid);
          if (info.ctorFunc < 0) {
            info.ctorFunc = wid;
          }
        } else if (isDtor) {
          info.dtorFunc = wid;
        } else {
          std::string methodName = fi.name;
          const std::string prefix = src.name + "_";
          if (methodName.rfind(prefix, 0) == 0) {
            methodName = methodName.substr(prefix.size());
          }
          if (methodName.rfind("operator", 0) == 0 && methodName.size() > 8) {
            info.operators[methodName] = wid;
          } else {
            info.methods[methodName] = wid;
          }
        }
        const std::string methodSymbol =
            fi.symbolName.empty() ? fi.name : fi.symbolName;
        importedMethodTasks_.push_back(
            {wid, moduleName, methodSymbol, wf.sig.ret, wf.sig.params});
      };

      if (!src.ctors.empty()) {
        for (const funcInfo &c : src.ctors) {
          addMethod(c, true, false);
        }
      } else if (!src.ctor.name.empty()) {
        addMethod(src.ctor, true, false);
      }
      if (!src.dtor.name.empty()) {
        addMethod(src.dtor, false, true);
      }
      for (const funcInfo &m : src.operators) {
        addMethod(m, false, false);
      }
      for (const funcInfo &m : src.methods) {
        addMethod(m, false, false);
      }

      for (const auto &vs : src.virtualSlots) {
        std::int32_t fid = -1;
        if (vs.first == "~dtor") {
          fid = info.dtorFunc;
        } else {
          auto mit = info.methods.find(vs.first);
          if (mit != info.methods.end()) {
            fid = mit->second;
          }
        }
        if (fid < 0) {
          continue;
        }
        if (info.vtable.size() <= static_cast<std::size_t>(vs.second)) {
          info.vtable.resize(static_cast<std::size_t>(vs.second) + 1, -1);
        }
        info.vtable[static_cast<std::size_t>(vs.second)] = fid;
        info.virtualSlots[vs.first] = vs.second;
      }
    }

    for (const moduleAliasInfo &a : mod.aliases) {
      TypeRef underlying = resolveArgType(a.type);
      aliasByName_[moduleName + "::" + a.name] = underlying;
      if (isFrom && want(a.name) && !aliasByName_.count(a.name)) {
        aliasByName_[a.name] = underlying;
      }
    }

    if (isFrom) {
      for (const funcInfo &fn : mod.functions) {
        if (want(fn.name)) {
          registerSymbol(fn.name, fn.name, &fn, nullptr);
        }
      }
      for (const dataInfo &d : mod.datas) {
        if (want(d.name)) {
          TypeRef gt = resolveArgType(d.type);
          registerSymbol(d.name, d.name, nullptr, &gt,
                         readOnly.count(d.name) != 0);
        }
      }
    }
  }

  void parseGlobalDeclaration(std::size_t &p) {
    bool isConst = false;
    bool isStatic = false;
    while (at("const", p) || at("static", p)) {
      if (at("const", p)) {
        isConst = true;
      } else {
        isStatic = true;
      }
      ++p;
    }
    TypeRef base = parseType(p);
    if (fatal_) {
      return;
    }
    while (!fatal_) {
      TypeRef type = parseArraySuffix(base, p);
      if (fatal_) {
        return;
      }
      std::string name = tok(p++);
      if (fatal_) {
        return;
      }
      if (globalsByName_.count(name) != 0 || funcsByName_.count(name) != 0 ||
          enumValues_.count(name) != 0) {
        fail("redefinition of '" + name + "'", p - 1);
        return;
      }
      PendingGlobal g;
      g.name = name;
      g.type = type;
      g.isConst = isConst;
      g.isStatic = isStatic;
      g.declPos = p - 1;
      std::int32_t index = static_cast<std::int32_t>(pendingGlobals_.size());
      pendingGlobals_.push_back(g);
      globalsByName_[name] = index;
      if (at("=", p)) {
        ++p;
        pendingGlobals_[static_cast<std::size_t>(index)].initBegin = p;
        std::size_t depth = 0;
        while (p < tokens_.size()) {
          if (at("(", p) || at("[", p) || at("{", p)) {
            ++depth;
          } else if (at(")", p) || at("]", p) || at("}", p)) {
            if (depth == 0) {
              break;
            }
            --depth;
          } else if (at(",", p) && depth == 0) {
            break;
          } else if (at(";", p) && depth == 0) {
            break;
          }
          ++p;
        }
        pendingGlobals_[static_cast<std::size_t>(index)].initEnd = p;
      } else if (at("(", p) && type.kind == ValueKind::Struct) {

        pendingGlobals_[static_cast<std::size_t>(index)].ctorInit = true;
        pendingGlobals_[static_cast<std::size_t>(index)].initBegin = p;
        std::size_t depth = 0;
        while (p < tokens_.size()) {
          if (at("(", p)) {
            ++depth;
          } else if (at(")", p)) {
            --depth;
            if (depth == 0) {
              break;
            }
          }
          ++p;
        }
        pendingGlobals_[static_cast<std::size_t>(index)].initEnd = p;
        if (p < tokens_.size()) {
          ++p;
        }
      }
      if (at(",", p)) {
        ++p;
        continue;
      }
      if (at(";", p)) {
        ++p;
      }
      break;
    }
  }

  void compileGlobals() {
    if (pendingGlobals_.empty()) {
      return;
    }
    for (const PendingGlobal &g : pendingGlobals_) {
      GlobalInfo gi;
      gi.name = g.name;
      gi.type = g.type;
      gi.isStatic = g.isStatic;
      program_.globals.push_back(std::move(gi));
    }
    FunctionInfo init;
    init.name = "@__global_init";
    init.callName = init.name;
    init.sig.ret = TypeRef(ValueKind::Void);
    std::int32_t initId = static_cast<std::int32_t>(program_.functions.size());
    program_.functions.push_back(init);
    program_.globalInitFunc = initId;

    code_ = &program_.functions[static_cast<std::size_t>(initId)].code;
    code_->clear();
    locals_.clear();
    staticLocalGlobal_.clear();
    staticLocalGuard_.clear();
    currentFunctionId_ = initId;
    scopes_.clear();
    scopeLocals_.clear();
    refLocals_.clear();
    constLocals_.clear();
    loops_.clear();
    switchBreaks_.clear();
    end_ = tokens_.size();
    currentStructId_ = -1;
    currentReturnType_ = TypeRef(ValueKind::Void);
    enterScope();
    suppressConstCheck_ = true;

    for (std::size_t i = 0; i < pendingGlobals_.size() && !fatal_; ++i) {
      const PendingGlobal &g = pendingGlobals_[i];
      if (g.isConst) {
        constGlobals_.insert(static_cast<std::int32_t>(i));
      }
      std::size_t p = g.initBegin;
      LValue lv;
      lv.kind = LValue::Kind::Global;
      lv.index = static_cast<std::int32_t>(i);
      lv.type = g.type;
      bool aggregate = false;
      if (g.funcHandleFid >= 0) {

        op(Op::FunctionAddress);
        i32(g.funcHandleFid);
        u8(g.callConv);
      } else if (g.ctorInit && g.type.kind == ValueKind::Struct &&
                 g.type.structId >= 0) {

        ensureStructLayout(g.type.structId);
        if (fatal_) {
          break;
        }
        emitDefaultValue(g.type);
        emitStore(lv);
        aggregate = true;
        std::size_t cp = g.initBegin;
        const std::vector<TypeRef> *ctorParams = nullptr;
        const StructInfo &sinfo =
            program_.structs[static_cast<std::size_t>(g.type.structId)];
        if (sinfo.ctorFunc >= 0) {
          ctorParams =
              &program_.functions[static_cast<std::size_t>(sinfo.ctorFunc)]
                   .sig.params;
        }
        std::vector<ExprResult> init = parseArgs(cp, ctorParams);
        if (fatal_) {
          break;
        }
        std::int32_t ctor = resolveCtorOverload(g.type.structId, init);
        if (ctor < 0) {
          fail("no matching constructor for '" + typeName(g.type) + "'",
               g.initBegin);
          break;
        }
        emitCtorCall(lv, g.type, init, ctor);
      } else if (g.initBegin != 0 && p < g.initEnd && at("{", p) &&
                 (g.type.kind == ValueKind::Struct ||
                  g.type.kind == ValueKind::Array)) {
        emitDefaultValue(g.type);
        emitStore(lv);
        parseAggregateInit(lv, g.type, p);
        aggregate = true;
      } else if (g.initBegin != 0 && p < g.initEnd) {
        ExprResult value = asValue(parseExpression(p));
        if (fatal_) {
          break;
        }
        if (!valueCompatible(g.type, value.type)) {
          fail("cannot initialize global '" + g.name + "' of type '" +
                   typeName(g.type) + "' with value of type '" +
                   typeName(value.type) + "'",
               g.initBegin);
          break;
        }
        convertStreamedValue(value, g.type);
        if (g.type.kind == ValueKind::Array ||
            g.type.kind == ValueKind::Struct) {
          emitCloneValue(g.type);
        }
      } else {
        emitDefaultValue(g.type);
      }
      if (fatal_) {
        break;
      }
      if (!aggregate) {
        emitStore(lv);
      }

      if (g.initBegin == 0 && g.type.kind == ValueKind::Struct &&
          g.type.structId >= 0) {
        ensureStructLayout(g.type.structId);
        if (fatal_) {
          break;
        }
        const auto &ctors =
            program_.structs[static_cast<std::size_t>(g.type.structId)]
                .ctorFuncs;
        if (!ctors.empty()) {
          std::int32_t ctor = resolveCtorOverload(g.type.structId, {});
          if (ctor < 0) {
            fail("no matching constructor for '" + typeName(g.type) + "'",
                 g.declPos);
            break;
          }
          emitCtorCall(lv, g.type, {}, ctor);
        }
      }
    }
    leaveScope();
    suppressConstCheck_ = false;
    if (!fatal_) {
      op(Op::Return);
      u8(0);
    }
    code_ = nullptr;
  }

  void ensureStructLayout(std::int32_t id) {
    if (fatal_ || id < 0 || laidOut_[static_cast<std::size_t>(id)]) {
      return;
    }
    laidOut_[static_cast<std::size_t>(id)] = true;
    StructInfo &info = program_.structs[static_cast<std::size_t>(id)];

    auto pendingIt =
        std::find_if(pendingStructs_.begin(), pendingStructs_.end(),
                     [id](const PendingStruct &ps) { return ps.id == id; });

    bool needsVptr = !info.virtualSlots.empty();
    if (pendingIt != pendingStructs_.end()) {
      for (std::size_t q = pendingIt->begin; q < pendingIt->end && !needsVptr;
           ++q) {
        if (tok(q) == "virtual" || tok(q) == "override" || tok(q) == "~") {
          needsVptr = true;
        }
      }
    }
    if (info.baseId >= 0) {
      ensureStructLayout(info.baseId);
      if (fatal_) {
        return;
      }
      if (program_.structs[static_cast<std::size_t>(info.baseId)].hasVptr) {
        needsVptr = true;
      }
    }
    if (info.isUnion) {
      needsVptr = false;
    }
    info.hasVptr = needsVptr;
    std::uint32_t size = needsVptr ? 8 : 0;
    std::uint32_t maxAlign = needsVptr ? 8 : 1;
    if (info.isUnion) {
      size = 0;
      maxAlign = 1;
    }
    if (info.baseId >= 0 && !info.isUnion) {
      const StructInfo &base =
          program_.structs[static_cast<std::size_t>(info.baseId)];
      info.fields = base.fields;

      size = base.size;
      maxAlign = std::max(maxAlign, base.size >= 8 ? 8u : 1u);
    }

    if (pendingIt == pendingStructs_.end()) {

      for (const FieldInfo &f : info.fields) {
        std::uint32_t fsz =
            f.isBitfield
                ? (static_cast<std::uint32_t>(f.bitOffset) + f.bitWidth + 7) / 8
                : cSizeOf(f.type, &program_);
        if (info.isUnion) {
          size = std::max(size, fsz);
        } else {
          size = std::max(size, f.offset + fsz);
        }
        maxAlign = std::max(maxAlign, typeAlign(f.type, &program_));
      }
      info.size = alignUp(size, maxAlign);
      return;
    }
    std::size_t p = pendingIt->begin;
    const std::size_t end = pendingIt->end;

    AccessLevel currentAccess =
        info.isClass ? AccessLevel::Private : AccessLevel::Public;

    std::uint32_t bfUnitBase = 0;
    std::uint32_t bfUnitSize = 0;
    std::uint32_t bfUsed = 0;
    auto flushBitfield = [&]() {
      if (bfUnitSize > 0) {
        size = std::max(size, bfUnitBase + bfUnitSize);
        bfUnitSize = 0;
        bfUsed = 0;
      }
    };
    while (p < end && !fatal_) {
      if ((tok(p) == "public" || tok(p) == "protected" ||
           tok(p) == "private") &&
          p + 1 < end && at(":", p + 1)) {
        currentAccess = tok(p) == "public"      ? AccessLevel::Public
                        : tok(p) == "protected" ? AccessLevel::Protected
                                                : AccessLevel::Private;
        p += 2;
      } else if (tok(p) == "virtual" && tok(p + 1) == "~" && p + 3 < end &&
                 at("(", p + 3)) {

        parseFunctionDeclaration(p, id, false, true, currentAccess);
      } else if ((tok(p) == "virtual" || tok(p) == "override") &&
                 looksLikeFunctionDecl(p)) {

        parseFunctionDeclaration(p, id, false, false, currentAccess);
      } else if (at("~", p) && p + 2 < end && at("(", p + 2)) {

        parseFunctionDeclaration(p, id, false, true, currentAccess);
      } else if (tok(p) == info.name && at("(", p + 1)) {

        parseFunctionDeclaration(p, id, true, false, currentAccess);
      } else if (looksLikeFunctionDecl(p)) {

        parseFunctionDeclaration(p, id, false, false, currentAccess);
      } else if (at("static", p) && isTypeStart(tok(p + 1))) {

        ++p;
        TypeRef base = parseType(p);
        if (fatal_) {
          return;
        }
        while (!fatal_) {
          TypeRef type = parseArraySuffix(base, p);
          if (fatal_) {
            return;
          }
          std::string fieldName = tok(p++);
          if (fatal_) {
            return;
          }
          const std::string key = info.name + "::" + fieldName;
          std::int32_t globalIndex =
              static_cast<std::int32_t>(pendingGlobals_.size());
          PendingGlobal g;
          g.name = key;
          g.type = type;
          g.declPos = p - 1;
          if (at("=", p)) {
            ++p;
            g.initBegin = p;
            std::size_t depth = 0;
            while (p < end_) {
              if (at("(", p) || at("[", p) || at("{", p)) {
                ++depth;
              } else if (at(")", p) || at("]", p) || at("}", p)) {
                if (depth == 0) {
                  break;
                }
                --depth;
              } else if (at(",", p) && depth == 0) {
                break;
              } else if (at(";", p) && depth == 0) {
                break;
              }
              ++p;
            }
            g.initEnd = p;
          }
          pendingGlobals_.push_back(std::move(g));
          staticMemberGlobals_[key] = globalIndex;
          if (at(",", p)) {
            ++p;
            continue;
          }
          break;
        }
        expect(";", p);
      } else if (isTypeStart(tok(p))) {
        TypeRef t = parseType(p);
        if (fatal_) {
          return;
        }
        const std::uint32_t tAlign = typeAlign(t, &program_);
        const std::uint32_t tSize = cSizeOf(t, &program_);
        while (!fatal_) {

          bool named = !at(":", p);
          std::string fieldName;
          if (named) {
            fieldName = tok(p++);
            if (fatal_) {
              return;
            }
          }
          bool isBit = false;
          std::uint32_t width = 0;
          if (at(":", p)) {
            ++p;
            if (!isBitfieldType(t.kind)) {
              fail("bitfield requires an integer type", p - 1);
              return;
            }
            if (!isNumberToken(tok(p))) {
              fail("expected constant bitfield width", p);
              return;
            }
            std::int64_t w = parseInt64(tok(p));
            ++p;
            if (w < 0 || w > 64) {
              fail("invalid bitfield width", p - 1);
              return;
            }
            width = static_cast<std::uint32_t>(w);
            isBit = true;
          }
          if (isBit) {
            const std::uint32_t unitSize = typeSize(t);
            const std::uint32_t unitBits = unitSize * 8;
            if (width > unitBits) {
              fail("bitfield width exceeds its type", p - 1);
              return;
            }
            if (width == 0 && named) {
              fail("zero-width named bitfield", p - 1);
              return;
            }
            maxAlign = std::max(maxAlign, tAlign);
            if (info.isUnion) {
              if (named && width > 0) {
                FieldInfo field;
                field.name = fieldName;
                field.type = t;
                field.offset = 0;
                field.access = currentAccess;
                field.isBitfield = true;
                field.bitOffset = 0;
                field.bitWidth = static_cast<std::uint8_t>(width);
                info.fields.push_back(field);
              }
              size = std::max(size, unitSize);
            } else if (width == 0) {

              flushBitfield();
              size = alignUp(size, tAlign);
            } else if (bfUnitSize == unitSize && bfUsed + width <= unitBits) {
              if (named) {
                FieldInfo field;
                field.name = fieldName;
                field.type = t;
                field.offset = bfUnitBase;
                field.access = currentAccess;
                field.isBitfield = true;
                field.bitOffset = static_cast<std::uint8_t>(bfUsed);
                field.bitWidth = static_cast<std::uint8_t>(width);
                info.fields.push_back(field);
              }
              bfUsed += width;
            } else {

              flushBitfield();
              const std::uint32_t base = alignUp(size, tAlign);
              bfUnitBase = base;
              bfUnitSize = unitSize;
              bfUsed = width;
              if (named) {
                FieldInfo field;
                field.name = fieldName;
                field.type = t;
                field.offset = base;
                field.access = currentAccess;
                field.isBitfield = true;
                field.bitOffset = 0;
                field.bitWidth = static_cast<std::uint8_t>(width);
                info.fields.push_back(field);
              }
              size = base + unitSize;
            }
          } else {
            flushBitfield();
            FieldInfo field;
            field.name = fieldName;
            field.type = t;
            field.offset = info.isUnion ? 0 : alignUp(size, tAlign);
            field.access = currentAccess;
            if (!parseFieldDefault(p, field)) {
              return;
            }
            info.fields.push_back(field);
            if (info.isUnion) {
              size = std::max(size, tSize);
            } else {
              size = field.offset + tSize;
            }
            maxAlign = std::max(maxAlign, tAlign);
          }
          if (at(",", p)) {
            ++p;
            continue;
          }
          break;
        }
        expect(";", p);
        if (fatal_) {
          return;
        }
      } else if (at("{", p)) {
        std::size_t close = matchBrace(p);
        if (fatal_) {
          return;
        }
        p = close + 1;
      } else {
        ++p;
      }
    }
    if (fatal_) {
      return;
    }
    flushBitfield();
    info.size = alignUp(size, maxAlign);
  }

  void buildVTables() {
    std::vector<bool> built(program_.structs.size(), false);
    std::function<void(std::int32_t)> buildOne = [&](std::int32_t id) {
      if (id < 0 || built[static_cast<std::size_t>(id)]) {
        return;
      }
      built[static_cast<std::size_t>(id)] = true;
      StructInfo &info = program_.structs[static_cast<std::size_t>(id)];
      if (info.baseId >= 0) {
        buildOne(info.baseId);
        const StructInfo &base =
            program_.structs[static_cast<std::size_t>(info.baseId)];
        info.vtable = base.vtable;
        info.virtualSlots = base.virtualSlots;
      }
      const std::string prefix = info.name + ".";
      for (std::size_t fi = 0; fi < program_.functions.size(); ++fi) {
        const FunctionInfo &f = program_.functions[fi];
        if (f.structId != id) {
          continue;
        }
        std::string methodName = f.name;
        if (methodName.rfind(prefix, 0) == 0) {
          methodName = methodName.substr(prefix.size());
        }

        if (f.isDtor) {
          methodName = "~dtor";
        } else if (!f.isVirtual && !f.isOverride) {
          continue;
        }
        auto it = info.virtualSlots.find(methodName);
        if (it != info.virtualSlots.end()) {
          info.vtable[static_cast<std::size_t>(it->second)] =
              static_cast<std::int32_t>(fi);
        } else {
          info.virtualSlots[methodName] =
              static_cast<std::int32_t>(info.vtable.size());
          info.vtable.push_back(static_cast<std::int32_t>(fi));
        }
      }
    };
    for (std::size_t i = 0; i < program_.structs.size(); ++i) {
      buildOne(static_cast<std::int32_t>(i));
    }
  }

  std::int32_t addConstant(const Constant &c) {
    program_.constants.push_back(c);
    return static_cast<std::int32_t>(program_.constants.size() - 1);
  }

  std::int32_t addIntConstant(std::int64_t v) {
    Constant c;
    c.kind = ValueKind::Int;
    c.i = v;
    return addConstant(c);
  }

  std::int32_t addPtrConstant(std::int64_t v) {
    Constant c;
    c.kind = ValueKind::Ptr;
    c.i = v;
    return addConstant(c);
  }

  std::int32_t addByteConstant(std::int64_t v) {
    Constant c;
    c.kind = ValueKind::Byte;
    c.i = v;
    return addConstant(c);
  }

  std::int32_t addShortConstant(std::int64_t v) {
    Constant c;
    c.kind = ValueKind::Short;
    c.i = v;
    return addConstant(c);
  }

  std::int32_t addLongConstant(std::int64_t v) {
    Constant c;
    c.kind = ValueKind::Long;
    c.i = v;
    return addConstant(c);
  }

  std::int32_t addDoubleConstant(double v) {
    Constant c;
    c.kind = ValueKind::Double;
    c.d = v;
    return addConstant(c);
  }

  std::int32_t addStringConstant(const std::string &v) {
    Constant c;
    c.kind = ValueKind::String;
    c.s = v;
    return addConstant(c);
  }

  std::int32_t addWideStringConstant(const std::string &utf8) {
    Constant c;
    c.kind = ValueKind::WideString;
    c.s = utf8ToUtf16Le(utf8);
    return addConstant(c);
  }

  std::int32_t addConstantOfKind(ValueKind kind, std::int64_t i = 0,
                                 double d = 0.0) {
    Constant c;
    c.kind = runtimeKind(kind);
    c.i = i;
    c.d = d;
    return addConstant(c);
  }

  void op(Op o) { code_->push_back(static_cast<std::uint8_t>(o)); }
  void u8(std::uint8_t v) { code_->push_back(v); }
  void i32(std::int32_t v) {
    std::uint8_t buf[4];
    std::memcpy(buf, &v, 4);
    code_->insert(code_->end(), buf, buf + 4);
  }
  void u32(std::uint32_t v) {
    std::uint8_t buf[4];
    std::memcpy(buf, &v, 4);
    code_->insert(code_->end(), buf, buf + 4);
  }
  void i64(std::int64_t v) {
    std::uint8_t buf[8];
    std::memcpy(buf, &v, 8);
    code_->insert(code_->end(), buf, buf + 8);
  }
  void str(const std::string &s) {
    u32(static_cast<std::uint32_t>(s.size()));
    code_->insert(code_->end(), s.begin(), s.end());
  }
  void typeOperand(const TypeRef &t) {
    u8(static_cast<std::uint8_t>(runtimeKind(t.kind)));
    i32(t.structId);
    i64(t.arrayLength);
    u8(t.reference ? 1 : 0);
    if (t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) {
      u8(t.element != nullptr ? 1 : 0);
      if (t.element) {
        typeOperand(*t.element);
      }
    }
  }

  std::size_t markJump(Op o) {
    op(o);
    std::size_t pos = code_->size();
    i32(0);
    return pos;
  }

  void patchJump(std::size_t operandPos, std::size_t target) {

    std::int32_t rel = static_cast<std::int32_t>(target) -
                       static_cast<std::int32_t>(operandPos + 4);
    std::memcpy(code_->data() + operandPos, &rel, 4);
  }

  void enterScope() {
    scopes_.push_back({});
    scopeLocals_.push_back({});
  }

  void emitLocalDestructor(std::int32_t index) {
    if (index < 0 || static_cast<std::size_t>(index) >= locals_.size()) {
      return;
    }
    if (isStaticLocal(index)) {
      return;
    }
    const TypeRef &type = locals_[static_cast<std::size_t>(index)];
    if (type.kind != ValueKind::Struct || type.structId < 0 ||
        static_cast<std::size_t>(type.structId) >= program_.structs.size()) {
      return;
    }
    std::int32_t dtor =
        program_.structs[static_cast<std::size_t>(type.structId)].dtorFunc;
    if (dtor < 0) {
      return;
    }
    op(Op::PushLocal);
    i32(index);
    emitCall(dtor, 1);
  }

  std::int32_t resolveCtorOverload(std::int32_t structId,
                                   const std::vector<ExprResult> &args) const {
    if (structId < 0 ||
        static_cast<std::size_t>(structId) >= program_.structs.size()) {
      return -1;
    }
    const auto &ctors =
        program_.structs[static_cast<std::size_t>(structId)].ctorFuncs;
    std::int32_t best = -1;
    int bestScore = -1000000;
    for (std::int32_t id : ctors) {
      const FunctionInfo &f = program_.functions[static_cast<std::size_t>(id)];
      int score = scoreSignature(f, args);
      if (score > bestScore) {
        bestScore = score;
        best = id;
      }
    }
    return bestScore < 0 ? -1 : best;
  }

  void emitCtorCall(std::int32_t local, const TypeRef &type,
                    const std::vector<ExprResult> &init,
                    std::int32_t ctor = -1) {
    LValue lv;
    lv.kind = LValue::Kind::Local;
    lv.index = local;
    lv.type = type;
    emitCtorCall(lv, type, init, ctor);
  }

  void emitCtorCall(const LValue &lv, const TypeRef &type,
                    const std::vector<ExprResult> &init,
                    std::int32_t ctor = -1) {
    if (type.kind != ValueKind::Struct || type.structId < 0 ||
        static_cast<std::size_t>(type.structId) >= program_.structs.size()) {
      return;
    }
    if (ctor < 0) {
      ctor = resolveCtorOverload(type.structId, init);
    }
    if (ctor < 0) {
      return;
    }
    if (std::getenv("LUMEN_DEBUG_CTOR") != nullptr) {
      std::fprintf(stderr, "emitCtorCall target=%d ctor=%d init=%zu\n",
                   lv.index, ctor, init.size());
    }
    const FunctionInfo &fn = program_.functions[static_cast<std::size_t>(ctor)];
    if (init.size() > fn.sig.params.size() || init.size() < minCallArgs(fn)) {
      fail("no matching constructor for '" + typeName(type) + "'", pos_);
      return;
    }
    emitLoad(lv);
    for (std::size_t i = 0; i < init.size(); ++i) {
      emitArgument(init[i], &fn.sig.params[i]);
    }
    for (std::size_t i = init.size(); i < fn.sig.params.size(); ++i) {
      emitDefaultArgument(fn, i);
    }
    emitCall(ctor, fn.sig.params.size() + 1);
    if (fn.sig.ret.kind != ValueKind::Void) {
      op(Op::Pop);
    }
  }

  void leaveScope() {
    if (scopeLocals_.empty()) {
      return;
    }
    const std::vector<std::int32_t> indices = scopeLocals_.back();
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
      emitLocalDestructor(*it);
    }
    scopes_.pop_back();
    scopeLocals_.pop_back();
  }

  void emitAllLocalDestructors(std::int32_t skipLocal = -1) {
    for (auto sit = scopeLocals_.rbegin(); sit != scopeLocals_.rend(); ++sit) {
      for (auto it = sit->rbegin(); it != sit->rend(); ++it) {
        if (*it == skipLocal) {
          continue;
        }
        emitLocalDestructor(*it);
      }
    }
  }

  std::int32_t declareLocal(const std::string &name, const TypeRef &type) {
    std::int32_t index = static_cast<std::int32_t>(locals_.size());
    locals_.push_back(type);
    staticLocalGlobal_.push_back(-1);
    staticLocalGuard_.push_back(-1);
    if (scopes_.empty()) {
      enterScope();
    }
    scopes_.back()[name] = index;
    scopeLocals_.back().push_back(index);
    return index;
  }

  std::int32_t findLocal(const std::string &name) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
      auto found = it->find(name);
      if (found != it->end()) {
        return found->second;
      }
    }
    return -1;
  }

  bool isStaticLocal(std::int32_t index) const {
    return index >= 0 &&
           static_cast<std::size_t>(index) < staticLocalGlobal_.size() &&
           staticLocalGlobal_[static_cast<std::size_t>(index)] >= 0;
  }

  LValue localLValue(std::int32_t index, const TypeRef &type) const {
    LValue lv;
    if (isStaticLocal(index)) {
      lv.kind = LValue::Kind::Global;
      lv.index = staticLocalGlobal_[static_cast<std::size_t>(index)];
    } else {
      lv.kind = LValue::Kind::Local;
      lv.index = index;
    }
    lv.type = type;
    return lv;
  }

  std::int32_t addHiddenGlobal(const std::string &name, const TypeRef &type) {
    std::int32_t index = static_cast<std::int32_t>(program_.globals.size());
    GlobalInfo g;
    g.name = name;
    g.type = type;
    g.isStatic = true;
    program_.globals.push_back(std::move(g));
    return index;
  }

  std::size_t beginStaticInit(std::int32_t guardIndex) {
    op(Op::PushGlobal);
    i32(guardIndex);
    return markJump(Op::Jnz);
  }

  void finishStaticInit(std::size_t skipPatch, std::int32_t guardIndex) {
    emitPushConstIndex(addIntConstant(1));
    op(Op::StoreGlobal);
    i32(guardIndex);
    patchJump(skipPatch, code_->size());
  }

  ExprResult makeValue(const TypeRef &type) const {
    ExprResult r;
    r.type = type;
    r.producesValue = type.kind != ValueKind::Void;
    return r;
  }

  ExprResult makeLValue(const TypeRef &type, LValue lv) const {
    ExprResult r;
    r.type = type;
    r.lvalue = true;
    r.lv = lv;
    return r;
  }

  void emitPrefix(const LValue &lv) {
    code_->insert(code_->end(), lv.prefix.begin(), lv.prefix.end());
  }

  std::vector<std::uint8_t> takePrefix(std::size_t start) {
    std::vector<std::uint8_t> prefix(
        code_->begin() + static_cast<std::ptrdiff_t>(start), code_->end());
    code_->resize(start);
    return prefix;
  }

  std::vector<std::uint8_t> takeSuffix(std::size_t start) {
    return takePrefix(start);
  }

  void emitLoad(const LValue &lv) {
    switch (lv.kind) {
    case LValue::Kind::Local:
      op(Op::PushLocal);
      i32(lv.index);
      break;
    case LValue::Kind::Global:
      op(Op::PushGlobal);
      i32(lv.index);
      break;
    case LValue::Kind::ModuleGlobal:
      emitModuleGlobal(Op::PushModuleGlobal, lv.moduleName, lv.moduleSymbol,
                       lv.type);
      break;
    case LValue::Kind::Deref:
      emitPrefix(lv);
      op(Op::Deref);
      typeOperand(lv.type);
      break;
    case LValue::Kind::Field:
      emitPrefix(lv);
      if (lv.isBitfield) {
        op(Op::BitFieldLoad);
        typeOperand(lv.type);
        u32(lv.offset);
        u8(lv.bitOffset);
        u8(lv.bitWidth);
      } else {
        op(Op::FieldLoad);
        typeOperand(lv.type);
        u32(lv.offset);
      }
      break;
    case LValue::Kind::Index:
      emitPrefix(lv);
      op(Op::IndexLoad);
      typeOperand(lv.type);
      break;
    default:
      break;
    }
  }

  void emitStore(const LValue &lv) {
    if (!suppressConstCheck_) {
      if (lv.kind == LValue::Kind::Local && constLocals_.count(lv.index) != 0) {
        fail("cannot modify const variable");
        return;
      }
      if (lv.kind == LValue::Kind::Global &&
          constGlobals_.count(lv.index) != 0) {
        fail("cannot modify const variable");
        return;
      }
      if (lv.kind == LValue::Kind::ModuleGlobal && lv.libraryData) {
        fail("cannot modify library data '" + lv.moduleName +
             "::" + lv.moduleSymbol + "' (read-only)");
        return;
      }
    }
    switch (lv.kind) {
    case LValue::Kind::Local:
      op(Op::StoreLocal);
      i32(lv.index);
      break;
    case LValue::Kind::Global:
      op(Op::StoreGlobal);
      i32(lv.index);
      break;
    case LValue::Kind::ModuleGlobal:
      emitModuleGlobal(Op::StoreModuleGlobal, lv.moduleName, lv.moduleSymbol,
                       lv.type);
      break;
    case LValue::Kind::Deref:
      op(Op::StoreDeref);
      typeOperand(lv.type);
      break;
    case LValue::Kind::Field:
      if (lv.isBitfield) {
        op(Op::BitFieldStore);
        typeOperand(lv.type);
        u32(lv.offset);
        u8(lv.bitOffset);
        u8(lv.bitWidth);
      } else {
        op(Op::FieldStore);
        typeOperand(lv.type);
        u32(lv.offset);
      }
      break;
    case LValue::Kind::Index:
      op(Op::IndexStore);
      typeOperand(lv.type);
      break;
    default:
      break;
    }
  }

  void emitStorePrefix(const LValue &lv) {
    if (lv.kind == LValue::Kind::Deref || lv.kind == LValue::Kind::Field ||
        lv.kind == LValue::Kind::Index) {
      emitPrefix(lv);
    }
  }

  void emitAddressOf(const LValue &lv) {
    if (lv.kind == LValue::Kind::Local) {

      if (lv.type.kind == ValueKind::Struct ||
          lv.type.kind == ValueKind::Array ||
          lv.type.kind == ValueKind::String) {
        op(Op::AddressOfData);
        i32(lv.index);
      } else {
        op(Op::AddressOfLocal);
        i32(lv.index);
      }
      return;
    }
    if (lv.kind == LValue::Kind::Index) {

      emitPrefix(lv);
      op(Op::IndexAddress);
      typeOperand(lv.type);
      return;
    }
    if (lv.kind == LValue::Kind::Field) {
      if (lv.isBitfield) {
        fail("cannot take address of a bitfield");
        return;
      }

      emitPrefix(lv);
      op(Op::FieldAddress);
      u32(lv.offset);
      return;
    }
    if (lv.kind == LValue::Kind::Deref) {
      emitPrefix(lv);
      return;
    }
    if (lv.kind == LValue::Kind::Global) {
      if (lv.type.kind == ValueKind::Struct ||
          lv.type.kind == ValueKind::Array ||
          lv.type.kind == ValueKind::String) {

        emitLoad(lv);
      } else {

        op(Op::AddressOfLocal);
        i32(-(lv.index + 1));
      }
      return;
    }
    if (lv.kind == LValue::Kind::ModuleGlobal) {
      emitLoad(lv);
      return;
    }
    fail("address-of is not supported for this lvalue");
  }

  ExprResult failExpr(const std::string &message, std::size_t where) {
    fail(message, where);
    return ExprResult{};
  }

  ExprResult recoverMemberError(const std::string &member,
                                const TypeRef &baseType, std::size_t where,
                                std::size_t baseStart) {
    const std::string message = appendDidYouMean(
        "no member named '" + member + "' in '" + typeName(baseType) + "'",
        member, memberCandidates(baseType));
    reportError(message, where);
    (void)takePrefix(baseStart);
    emitPushConstIndex(addIntConstant(0));
    return makeValue(TypeRef(ValueKind::Int));
  }

  bool rewriteSelfStringAppend(
      const std::vector<std::uint8_t> &code, std::int32_t local,
      std::vector<std::vector<std::uint8_t>> &operands) const {
    operands.clear();
    if (code.empty()) {
      return false;
    }
    std::size_t pos = 0;
    std::size_t len = instructionLength(code, pos);
    if (len != 5) {
      return false;
    }
    Op first = static_cast<Op>(code[pos]);
    if (first != Op::PushLocal && first != Op::PushLocalRaw) {
      return false;
    }
    std::int32_t index = 0;
    std::memcpy(&index, code.data() + pos + 1, sizeof(index));
    if (index != local) {
      return false;
    }
    pos += len;

    std::size_t operandStart = pos;
    while (pos < code.size()) {
      Op op = static_cast<Op>(code[pos]);
      if (op == Op::Jmp || op == Op::Jz || op == Op::Jnz || op == Op::JmpS ||
          op == Op::JzS || op == Op::JnzS || op == Op::Return ||
          op == Op::Halt) {
        return false;
      }
      len = instructionLength(code, pos);
      if (len == 0 || pos + len > code.size()) {
        return false;
      }
      if (op == Op::Bin && pos + 1 < code.size() &&
          static_cast<BinOp>(code[pos + 1]) == BinOp::Add) {
        if (operandStart == pos) {
          return false;
        }
        std::vector<std::uint8_t> operand(
            code.begin() + static_cast<std::ptrdiff_t>(operandStart),
            code.begin() + static_cast<std::ptrdiff_t>(pos));

        if (!operandIsStringLike(operand)) {
          return false;
        }
        operands.push_back(std::move(operand));
        pos += len;
        operandStart = pos;
      } else {
        pos += len;
      }
    }
    return !operands.empty() && operandStart == code.size();
  }

  bool operandIsStringLike(const std::vector<std::uint8_t> &code) const {
    if (code.empty()) {
      return false;
    }
    auto isCharPtr = [](ValueKind k, const TypeRef *elem) {
      return k == ValueKind::String ||
             (k == ValueKind::Ptr && elem && elem->kind == ValueKind::Byte);
    };
    static const TypeRef charPtrElem(ValueKind::Byte);
    ValueKind top = ValueKind::Void;
    const TypeRef *topElem = nullptr;
    bool topKnown = false;
    for (std::size_t pos = 0; pos < code.size();) {
      const Op op = static_cast<Op>(code[pos]);
      const std::size_t len = instructionLength(code, pos);
      if (len == 0 || pos + len > code.size()) {
        return true;
      }
      switch (op) {
      case Op::PushConst: {
        std::int32_t idx = 0;
        std::memcpy(&idx, code.data() + pos + 1, sizeof(idx));
        if (idx >= 0 &&
            static_cast<std::size_t>(idx) < program_.constants.size()) {
          const Constant &c = program_.constants[static_cast<std::size_t>(idx)];
          top = c.kind;
          topKnown = true;

          topElem = (top == ValueKind::Ptr) ? &charPtrElem : nullptr;
        }
        break;
      }
      case Op::PushLocal:
      case Op::PushLocalRaw: {
        std::int32_t idx = 0;
        std::memcpy(&idx, code.data() + pos + 1, sizeof(idx));
        if (idx >= 0 && static_cast<std::size_t>(idx) < locals_.size()) {
          const TypeRef &t = locals_[static_cast<std::size_t>(idx)];
          top = t.kind;
          topElem = t.element.get();
          topKnown = true;
        }
        break;
      }
      case Op::NumCast:
      case Op::Cast: {

        if (pos + 1 < code.size()) {
          top = static_cast<ValueKind>(code[pos + 1]);
          topElem = nullptr;
          topKnown = true;
        }
        break;
      }
      case Op::Bin:
      case Op::AddInt:
      case Op::AddFloat:
      case Op::Call:
      case Op::CallExt:
      case Op::CallModule:
        topKnown = false;
        break;
      default:
        break;
      }
      pos += len;
    }
    if (!topKnown) {
      return false;
    }
    return isCharPtr(top, topElem);
  }

  ExprResult asValue(ExprResult r) {
    if (r.lvalue) {
      emitLoad(r.lv);
      r.lvalue = false;
      r.lv = LValue{};
    }
    return r;
  }

  ExprResult materialize(ExprResult r) {
    if (r.lvalue && r.lv.kind == LValue::Kind::Local) {
      std::size_t start = code_->size();
      op(Op::AddressOfLocal);
      i32(r.lv.index);
      r.deferredCode = takeSuffix(start);
      r.pushedRef = true;
    } else if (r.lvalue) {
      std::size_t start = code_->size();
      emitLoad(r.lv);
      r.deferredCode = takeSuffix(start);
      r.pushedRef = false;
    }

    return r;
  }

  bool coerceConstant(Constant &c, const TypeRef &target) {
    if (!isNumericKind(c.kind) || !isNumericKind(target.kind)) {
      return false;
    }
    if (target.kind == ValueKind::Float || target.kind == ValueKind::Double) {
      if (c.kind != ValueKind::Float && c.kind != ValueKind::Double) {
        c.d = static_cast<double>(c.i);
      }
      c.i = 0;
    } else if (c.kind == ValueKind::Float || c.kind == ValueKind::Double) {
      c.i = static_cast<std::int64_t>(c.d);
      c.d = 0.0;
    }
    switch (target.kind) {
    case ValueKind::Bool:
      c.i = (c.i != 0) ? 1 : 0;
      break;
    case ValueKind::Byte:
      c.i = static_cast<std::uint8_t>(c.i);
      break;
    case ValueKind::Short:
      c.i = static_cast<std::int16_t>(c.i);
      break;
    default:
      break;
    }
    c.kind = target.kind;
    return true;
  }

  bool rewriteStreamedConstant(std::size_t pos, const TypeRef &target) {
    if (pos == static_cast<std::size_t>(-1) ||
        pos + 1 + sizeof(std::int32_t) > code_->size()) {
      return false;
    }
    if ((*code_)[pos] != static_cast<std::uint8_t>(Op::PushConst)) {
      return false;
    }
    std::int32_t idx = 0;
    std::memcpy(&idx, code_->data() + pos + 1, sizeof(idx));
    if (idx < 0 || static_cast<std::size_t>(idx) >= program_.constants.size()) {
      return false;
    }
    Constant c = program_.constants[static_cast<std::size_t>(idx)];
    if (!coerceConstant(c, target)) {
      return false;
    }
    std::int32_t newIdx = addConstant(c);
    std::memcpy(code_->data() + pos + 1, &newIdx, sizeof(newIdx));
    return true;
  }

  bool adaptLiteralTo(ExprResult &a, const TypeRef &target) {
    if (a.pushedRef || a.lvalue) {
      return false;
    }
    if (a.deferredCode.size() != 1 + sizeof(std::int32_t) ||
        a.deferredCode[0] != static_cast<std::uint8_t>(Op::PushConst)) {
      return false;
    }
    std::int32_t idx;
    std::memcpy(&idx, a.deferredCode.data() + 1, sizeof(idx));
    if (idx < 0 || static_cast<std::size_t>(idx) >= program_.constants.size()) {
      return false;
    }
    Constant c = program_.constants[static_cast<std::size_t>(idx)];
    if (!isNumericKind(c.kind) || !isNumericKind(target.kind)) {
      return false;
    }
    if (target.kind == ValueKind::Float || target.kind == ValueKind::Double) {
      if (c.kind != ValueKind::Float && c.kind != ValueKind::Double) {
        c.d = static_cast<double>(c.i);
      }
      c.i = 0;
    } else if (c.kind == ValueKind::Float || c.kind == ValueKind::Double) {
      c.i = static_cast<std::int64_t>(c.d);
      c.d = 0.0;
    }
    switch (target.kind) {
    case ValueKind::Bool:
      c.i = (c.i != 0) ? 1 : 0;
      break;
    case ValueKind::Byte:
      c.i = static_cast<std::uint8_t>(c.i);
      break;
    case ValueKind::Short:
      c.i = static_cast<std::int16_t>(c.i);
      break;
    default:
      break;
    }
    c.kind = target.kind;
    std::int32_t newIdx = addConstant(c);
    a.deferredCode.assign(1, static_cast<std::uint8_t>(Op::PushConst));
    std::uint8_t buf[sizeof(newIdx)];
    std::memcpy(buf, &newIdx, sizeof(buf));
    a.deferredCode.insert(a.deferredCode.end(), buf, buf + sizeof(buf));
    a.type = target;
    return true;
  }

  void convertStreamedValue(const ExprResult &value, const TypeRef &target) {
    TypeRef effectiveTarget = target;
    effectiveTarget.reference = false;
    const TypeRef &from = value.type;
    if (from == effectiveTarget) {
      return;
    }

    if (from.kind == ValueKind::Array &&
        effectiveTarget.kind == ValueKind::Array && from.element &&
        effectiveTarget.element && isNumericKind(from.element->kind) &&
        isNumericKind(effectiveTarget.element->kind) &&
        from.element->kind != effectiveTarget.element->kind) {
      std::size_t n = code_->size();
      if (n >= 16) {
        std::size_t opPos = n - 16;
        std::uint8_t o = (*code_)[opPos];
        if (o == static_cast<std::uint8_t>(Op::MakeArray) ||
            o == static_cast<std::uint8_t>(Op::MakeFixedArray)) {

          for (std::size_t pos = value.codeStart; pos < opPos;) {
            std::uint8_t o = (*code_)[pos];
            if (o == static_cast<std::uint8_t>(Op::PushConst)) {
              rewriteStreamedConstant(pos, *effectiveTarget.element);
            }
            std::size_t len = instructionLength(*code_, pos);
            if (len == 0) {
              break;
            }
            pos += len;
          }
          (*code_)[n - 14] = static_cast<std::uint8_t>(
              runtimeKind(effectiveTarget.element->kind));
        }
      }
      return;
    }
    if (from.kind == ValueKind::Ptr &&
        effectiveTarget.kind == ValueKind::String) {

      op(Op::Cast);
      typeOperand(effectiveTarget);
      return;
    }
    if (!isNumericKind(from.kind) || !isNumericKind(effectiveTarget.kind)) {
      return;
    }

    if (rewriteStreamedConstant(value.codeStart, effectiveTarget)) {
      return;
    }
    op(Op::NumCast);
    typeOperand(effectiveTarget);
  }

  void emitCloneValue(const TypeRef &type) {
    if (type.kind != ValueKind::Struct && type.kind != ValueKind::Array) {
      return;
    }
    TypeRef valueType = type;
    valueType.reference = false;
    op(Op::CloneValue);
    typeOperand(valueType);
  }

  void emitArgument(const ExprResult &arg, const TypeRef *param,
                    bool copyArray = false) {
    ExprResult a = arg;
    bool runtimeConvert = false;

    if (param != nullptr && !param->reference && isNumericKind(param->kind) &&
        isNumericKind(a.type.kind) && a.type.kind != param->kind) {
      if (!adaptLiteralTo(a, *param)) {
        runtimeConvert = true;
      }
      a.type = *param;
    }
    code_->insert(code_->end(), a.deferredCode.begin(), a.deferredCode.end());
    if (param != nullptr && param->reference && a.lvalue) {
      return;
    }
    if (a.pushedRef) {
      op(Op::ResolveLocal);
    }

    if (param != nullptr && !param->reference && !a.type.reference &&
        a.type.kind == ValueKind::Struct && param->kind == ValueKind::Struct) {
      emitCloneValue(*param);
    }

    if (param != nullptr && !param->reference &&
        param->kind == ValueKind::Ptr &&
        (isNumericKind(a.type.kind) ||
         (a.type.kind == ValueKind::String && param->element &&
          param->element->kind == ValueKind::Byte))) {
      op(Op::Cast);
      typeOperand(*param);
      a.type = *param;
    }
    if (copyArray && param != nullptr && !param->reference &&
        param->kind == ValueKind::Array) {
      emitCloneValue(*param);
    }
    if (runtimeConvert) {
      op(Op::NumCast);
      typeOperand(*param);
    }
  }

  void emitPushConstIndex(std::int32_t index) {
    op(Op::PushConst);
    i32(index);
  }

  void emitDefault(const TypeRef &t) {
    if (t.kind == ValueKind::String) {
      emitPushConstIndex(addStringConstant(""));
    } else if (t.kind == ValueKind::Double || t.kind == ValueKind::Float) {
      emitPushConstIndex(addDoubleConstant(0.0));
    } else if (t.kind == ValueKind::Ptr || t.kind == ValueKind::WideString) {

      emitPushConstIndex(addPtrConstant(0));
    } else {
      emitPushConstIndex(addIntConstant(0));
    }
  }

  void emitParamDefaultValue(const TypeRef &paramType, std::int64_t def) {
    if (def == kNoParamDefault) {
      emitPushConstIndex(addIntConstant(0));
      return;
    }
    if (paramType.kind == ValueKind::String) {
      emitPushConstIndex(static_cast<std::int32_t>(def));
      return;
    }
    if (paramType.kind == ValueKind::Float ||
        paramType.kind == ValueKind::Double) {
      double d = 0.0;
      std::memcpy(&d, &def, sizeof(d));
      emitPushConstIndex(addDoubleConstant(d));
      return;
    }
    emitPushConstIndex(addIntConstant(def));
  }

  void emitDefaultArgument(const FunctionInfo &fn, std::size_t index) {
    const TypeRef &paramType = fn.sig.params[index];
    if (index < fn.paramDefaultExprs.size() &&
        fn.paramDefaultExprs[index].hasExpr) {
      const auto &ex = fn.paramDefaultExprs[index];
      std::size_t cursor = ex.begin;
      const std::size_t start = code_->size();
      ExprResult r = parseArgumentByExpected(paramType, cursor);
      if (fatal_) {
        return;
      }
      if (!r.lvalue) {
        r.deferredCode = takeSuffix(start);
      }
      emitArgument(r, &paramType);
      return;
    }
    std::int64_t def = index < fn.paramDefaults.size() ? fn.paramDefaults[index]
                                                       : kNoParamDefault;
    emitParamDefaultValue(paramType, def);
  }

  void emitBin(BinOp b) {
    op(Op::Bin);
    u8(static_cast<std::uint8_t>(b));
  }

  static bool isWideStringType(const TypeRef &t) {
    return t.kind == ValueKind::Ptr && t.element &&
           t.element->kind == ValueKind::WChar;
  }

  void emitTypedBin(BinOp b, const TypeRef &left, const TypeRef &right) {

    const bool wideCmp = b == BinOp::Eq || b == BinOp::Ne || b == BinOp::Lt ||
                         b == BinOp::Le || b == BinOp::Gt || b == BinOp::Ge;
    if (wideCmp && isWideStringType(left) && isWideStringType(right)) {
      emitCallExt("wstring_compare", 2, TypeRef(ValueKind::Int));
      emitPushConstIndex(addIntConstant(0));
      emitBin(b);
      return;
    }
    if ((left.kind == ValueKind::String || right.kind == ValueKind::String) ||
        !isNumericKind(left.kind) || !isNumericKind(right.kind)) {
      emitBin(b);
      return;
    }
    bool leftFloat = isFloatKindOf(left.kind);
    bool rightFloat = isFloatKindOf(right.kind);
    bool floating = leftFloat || rightFloat;

    if (floating && leftFloat != rightFloat) {
      emitBin(b);
      return;
    }
    if (floating && (b == BinOp::Mod || b == BinOp::BitOr ||
                     b == BinOp::BitAnd || b == BinOp::BitXor)) {
      emitBin(b);
      return;
    }
    Op spec = Op::Bin;
    switch (b) {
    case BinOp::Add:
      spec = floating ? Op::AddFloat : Op::AddInt;
      break;
    case BinOp::Sub:
      spec = floating ? Op::SubFloat : Op::SubInt;
      break;
    case BinOp::Mul:
      spec = floating ? Op::MulFloat : Op::MulInt;
      break;
    case BinOp::Div:
      spec = floating ? Op::DivFloat : Op::DivInt;
      break;
    case BinOp::Eq:
      spec = floating ? Op::EqFloat : Op::EqInt;
      break;
    case BinOp::Ne:
      spec = floating ? Op::NeFloat : Op::NeInt;
      break;
    case BinOp::Lt:
      spec = floating ? Op::LtFloat : Op::LtInt;
      break;
    case BinOp::Le:
      spec = floating ? Op::LeFloat : Op::LeInt;
      break;
    case BinOp::Gt:
      spec = floating ? Op::GtFloat : Op::GtInt;
      break;
    case BinOp::Ge:
      spec = floating ? Op::GeFloat : Op::GeInt;
      break;
    default:
      break;
    }
    if (spec == Op::Bin) {
      emitBin(b);
    } else {
      op(spec);
    }
  }

  void emitUn(UnOp u) {
    op(Op::Un);
    u8(static_cast<std::uint8_t>(u));
  }

  bool isComparison(const std::string &s) const {
    return s == "==" || s == "!=" || s == "<" || s == "<=" || s == ">" ||
           s == ">=" || s == "&&" || s == "||";
  }

  std::int64_t valueByteSize(const TypeRef &t) {
    if (t.kind == ValueKind::Array) {
      if (t.arrayLength > 0 && t.element) {
        return t.arrayLength * valueByteSize(*t.element);
      }
      return static_cast<std::int64_t>(sizeof(void *));
    }
    if (t.kind == ValueKind::Struct) {
      ensureStructLayout(t.structId);
      if (fatal_ || t.structId < 0) {
        return 1;
      }
      return program_.structs[static_cast<std::size_t>(t.structId)].size;
    }
    return typeSize(t);
  }

  std::int64_t pointerStride(const TypeRef &ptr) {
    if (ptr.kind == ValueKind::Ptr && ptr.element) {
      std::int64_t stride = valueByteSize(*ptr.element);
      return stride > 0 ? stride : 1;
    }
    return 1;
  }

  static int integerRank(ValueKind k) {
    switch (k) {
    case ValueKind::Bool:
    case ValueKind::Byte:
    case ValueKind::UByte:
      return 1;
    case ValueKind::Short:
    case ValueKind::UShort:
    case ValueKind::WChar:
      return 2;
    case ValueKind::Int:
    case ValueKind::UInt:
      return 3;
    case ValueKind::Long:
    case ValueKind::ULong:
      return 4;
    case ValueKind::LongLong:
    case ValueKind::ULongLong:
      return 5;
    default:
      return 0;
    }
  }
  static ValueKind toUnsignedKind(ValueKind k) {
    switch (k) {
    case ValueKind::Byte:
    case ValueKind::UByte:
      return ValueKind::UByte;
    case ValueKind::Short:
    case ValueKind::UShort:
    case ValueKind::WChar:
      return ValueKind::UShort;
    case ValueKind::Int:
    case ValueKind::UInt:
      return ValueKind::UInt;
    case ValueKind::Long:
    case ValueKind::ULong:
      return ValueKind::ULong;
    case ValueKind::LongLong:
    case ValueKind::ULongLong:
      return ValueKind::ULongLong;
    default:
      return k;
    }
  }
  static ValueKind promoteInteger(ValueKind k) {

    return integerRank(k) < 3 ? ValueKind::Int : k;
  }
  static ValueKind commonArithmeticKind(ValueKind a, ValueKind b) {
    if (isFloatKind(a) || isFloatKind(b)) {
      if (a == ValueKind::LongDouble || b == ValueKind::LongDouble)
        return ValueKind::LongDouble;
      if (a == ValueKind::Double || b == ValueKind::Double)
        return ValueKind::Double;
      return ValueKind::Float;
    }
    a = promoteInteger(a);
    b = promoteInteger(b);
    if (a == b) {
      return a;
    }
    bool au = isUnsignedKind(a), bu = isUnsignedKind(b);
    int ar = integerRank(a), br = integerRank(b);
    if (au == bu) {
      return ar >= br ? a : b;
    }
    ValueKind u = au ? a : b, s = au ? b : a;
    int ur = au ? ar : br, sr = au ? br : ar;

    if (ur >= sr) {
      return u;
    }
    return s;
  }

  bool wideStringMix(const TypeRef &a, const TypeRef &b, std::size_t p) {
    auto isNarrowStr = [](const TypeRef &t) {
      return t.kind == ValueKind::String ||
             (t.kind == ValueKind::Ptr && t.element &&
              t.element->kind == ValueKind::Byte);
    };
    if ((isWideStringType(a) && isNarrowStr(b)) ||
        (isWideStringType(b) && isNarrowStr(a))) {
      fail("wstring and narrow string (string/char*) cannot be concatenated",
           p);
      return true;
    }
    return false;
  }

  TypeRef resultType(const TypeRef &a, const TypeRef &b,
                     const std::string &s) const {
    if (isComparison(s)) {
      return TypeRef(ValueKind::Bool);
    }
    if ((s == "+" || s == "+=") &&
        (a.kind == ValueKind::String || b.kind == ValueKind::String)) {

      return TypeRef(ValueKind::String);
    }
    if (s == "+" && a.kind == ValueKind::Ptr && b.kind == ValueKind::Ptr) {

      if (isWideStringType(a) || isWideStringType(b)) {
        return isWideStringType(a) ? a : b;
      }
      return a;
    }
    if (s == "+" && isWideStringType(a) &&
        (b.kind == ValueKind::WChar || b.kind == ValueKind::UShort)) {

      return a;
    }
    if (s == "+" && isWideStringType(b) &&
        (a.kind == ValueKind::WChar || a.kind == ValueKind::UShort)) {

      return b;
    }
    if ((s == "+" || s == "-") && a.kind == ValueKind::Ptr &&
        isNumericKind(b.kind)) {
      return a;
    }
    if (s == "-" && a.kind == ValueKind::Ptr && b.kind == ValueKind::Ptr) {
      return TypeRef(ValueKind::Int);
    }
    if (!isNumericKind(a.kind) || !isNumericKind(b.kind)) {
      return TypeRef(ValueKind::Int);
    }
    return TypeRef(commonArithmeticKind(a.kind, b.kind));
  }

  BinOp binOpFor(const std::string &s) const {
    if (s == "+" || s == "+=")
      return BinOp::Add;
    if (s == "-" || s == "-=")
      return BinOp::Sub;
    if (s == "*" || s == "*=")
      return BinOp::Mul;
    if (s == "/" || s == "/=")
      return BinOp::Div;
    if (s == "%" || s == "%=")
      return BinOp::Mod;
    if (s == "==")
      return BinOp::Eq;
    if (s == "!=")
      return BinOp::Ne;
    if (s == "<")
      return BinOp::Lt;
    if (s == "<=")
      return BinOp::Le;
    if (s == ">")
      return BinOp::Gt;
    if (s == ">=")
      return BinOp::Ge;
    if (s == "&&")
      return BinOp::And;
    if (s == "||")
      return BinOp::Or;
    if (s == "|" || s == "|=")
      return BinOp::BitOr;
    if (s == "^" || s == "^=")
      return BinOp::BitXor;
    if (s == "&" || s == "&=")
      return BinOp::BitAnd;
    if (s == "<<" || s == "<<=")
      return BinOp::Shl;
    if (s == ">>" || s == ">>=")
      return BinOp::Shr;
    const_cast<Parser *>(this)->fail(
        "invalid operands to binary expression ('" + s + "')");
    return BinOp::Add;
  }

  bool isAccessible(AccessLevel access, std::int32_t ownerId) const {
    if (access == AccessLevel::Public) {
      return true;
    }
    if (currentStructId_ < 0) {
      return false;
    }
    if (currentStructId_ == ownerId) {
      return true;
    }
    if (access == AccessLevel::Protected) {
      std::int32_t id = currentStructId_;
      while (id >= 0) {
        if (id == ownerId) {
          return true;
        }
        id = program_.structs[static_cast<std::size_t>(id)].baseId;
      }
    }
    return false;
  }

  const FieldInfo *findField(const TypeRef &type,
                             const std::string &name) const {
    std::int32_t id = structIdOf(type);
    while (id >= 0) {
      const StructInfo &s = program_.structs[static_cast<std::size_t>(id)];
      auto it =
          std::find_if(s.fields.begin(), s.fields.end(),
                       [&](const FieldInfo &f) { return f.name == name; });
      if (it != s.fields.end()) {
        if (!isAccessible(it->access, id)) {
          return nullptr;
        }
        return &*it;
      }
      id = s.baseId;
    }
    return nullptr;
  }

  std::int32_t findMethod(const TypeRef &type, const std::string &name) const {
    std::int32_t id = structIdOf(type);
    while (id >= 0) {
      const StructInfo &s = program_.structs[static_cast<std::size_t>(id)];
      auto it = s.methods.find(name);
      if (it != s.methods.end()) {
        auto accessIt = s.methodAccess.find(name);
        AccessLevel access = accessIt != s.methodAccess.end()
                                 ? accessIt->second
                                 : AccessLevel::Public;
        if (!isAccessible(access, id)) {
          return -1;
        }
        return it->second;
      }
      id = s.baseId;
    }
    return -1;
  }

  static std::size_t editDistance(const std::string &a, const std::string &b) {
    const std::size_t n = a.size();
    const std::size_t m = b.size();
    std::vector<std::size_t> prev(m + 1), cur(m + 1);
    for (std::size_t j = 0; j <= m; ++j) {
      prev[j] = j;
    }
    for (std::size_t i = 1; i <= n; ++i) {
      cur[0] = i;
      for (std::size_t j = 1; j <= m; ++j) {
        const std::size_t cost = a[i - 1] == b[j - 1] ? 0 : 1;
        cur[j] =
            std::min(std::min(cur[j - 1] + 1, prev[j] + 1), prev[j - 1] + cost);
      }
      prev.swap(cur);
    }
    return prev[m];
  }

  std::string bestSuggestion(const std::string &wrong,
                             const std::vector<std::string> &candidates) const {
    const std::size_t threshold =
        wrong.size() <= 3 ? 2 : (wrong.size() <= 6 ? 3 : 4);
    std::size_t best = static_cast<std::size_t>(-1);
    std::string bestName;
    for (const std::string &candidate : candidates) {
      if (candidate == wrong || candidate.empty()) {
        continue;
      }
      const std::size_t distance = editDistance(wrong, candidate);
      if (distance < best || (distance == best && candidate < bestName)) {
        best = distance;
        bestName = candidate;
      }
    }
    return best <= threshold ? bestName : std::string();
  }

  std::string
  appendDidYouMean(const std::string &message, const std::string &wrong,
                   const std::vector<std::string> &candidates) const {
    const std::string suggestion = bestSuggestion(wrong, candidates);
    if (suggestion.empty()) {
      return message;
    }
    return message + "; did you mean '" + suggestion + "'?";
  }

  std::vector<std::string> memberCandidates(const TypeRef &type) const {
    std::vector<std::string> result;
    auto add = [&](const std::string &name) {
      if (std::find(result.begin(), result.end(), name) == result.end()) {
        result.push_back(name);
      }
    };
    if (type.kind == ValueKind::Array) {
      for (const char *name :
           {"size", "length", "push", "push_back", "clear", "empty", "back",
            "front", "at", "pop", "pop_back", "insert", "erase", "capacity",
            "reserve", "resize", "shrink_to_fit"}) {
        add(name);
      }
      return result;
    }
    if (type.kind == ValueKind::String ||
        (type.kind == ValueKind::Ptr && type.element &&
         type.element->kind == ValueKind::WChar)) {
      add("size");
      add("length");
      add("empty");
      return result;
    }
    std::int32_t id = structIdOf(type);
    while (id >= 0) {
      const StructInfo &s = program_.structs[static_cast<std::size_t>(id)];
      for (const FieldInfo &field : s.fields) {
        add(field.name);
      }
      for (const auto &method : s.methods) {
        add(method.first);
      }
      id = s.baseId;
    }
    return result;
  }

  std::vector<std::string> identifierCandidates() const {
    std::vector<std::string> result;
    auto add = [&](const std::string &name) {
      if (!name.empty() &&
          std::find(result.begin(), result.end(), name) == result.end()) {
        result.push_back(name);
      }
    };
    for (const auto &scope : scopes_) {
      for (const auto &entry : scope) {
        add(entry.first);
      }
    }
    for (const auto &entry : globalsByName_) {
      add(entry.first);
    }
    for (const auto &entry : funcsByName_) {
      add(entry.first);
    }
    for (const auto &entry : enumValues_) {
      add(entry.first);
    }
    for (const auto &entry : aliasByName_) {
      add(entry.first);
    }
    for (const auto &entry : structByName_) {
      add(entry.first);
    }
    for (const auto &entry : externals_) {
      add(entry.first);
    }
    for (const auto &entry : usingCallables_) {
      add(entry.first);
    }
    for (const auto &entry : moduleSymbols_) {
      add(entry.first);
      const std::size_t sep = entry.first.rfind("::");
      if (sep != std::string::npos) {
        add(entry.first.substr(sep + 2));
      }
    }
    return result;
  }

  std::vector<std::string> typeCandidates() const {
    std::vector<std::string> result;
    auto add = [&](const std::string &name) {
      if (!name.empty() &&
          std::find(result.begin(), result.end(), name) == result.end()) {
        result.push_back(name);
      }
    };
    for (const char *name :
         {"void", "bool", "char", "wchar_t", "short", "int", "long", "float",
          "double", "string", "uchar", "ushort", "uint", "ulong", "longlong",
          "ulonglong"}) {
      add(name);
    }
    for (const auto &entry : aliasByName_) {
      add(entry.first);
    }
    for (const auto &entry : structByName_) {
      add(entry.first);
    }
    return result;
  }

  TypeRef elementType(const TypeRef &type) const {
    if ((type.kind == ValueKind::Array || type.kind == ValueKind::Ptr) &&
        type.element) {
      return *type.element;
    }
    if (type.kind == ValueKind::String) {
      return TypeRef(ValueKind::Byte);
    }
    if (type.kind == ValueKind::Ptr) {
      return type.structId >= 0 ? TypeRef(ValueKind::Struct, type.structId)
                                : TypeRef(ValueKind::Byte);
    }
    return TypeRef(ValueKind::Byte);
  }

  std::size_t countCallArgs(std::size_t p) const {
    if (p >= tokens_.size() || tokens_[p] != "(") {
      return 0;
    }
    int depth = 0;
    std::size_t count = 0;
    bool hasValue = false;
    for (std::size_t i = p; i < tokens_.size(); ++i) {
      const std::string &t = tokens_[i];
      if (t == "(" || t == "[" || t == "{") {
        if (t == "(") {
          ++depth;
        }
        if (depth == 1) {
          hasValue = true;
        }
        continue;
      }
      if (t == ")" || t == "]" || t == "}") {
        if (t == ")" && --depth == 0) {
          return count + (hasValue ? 1u : 0u);
        }
        continue;
      }
      if (depth == 1 && t == ",") {
        if (hasValue) {
          ++count;
        }
        hasValue = false;
      } else if (depth == 1) {
        hasValue = true;
      }
    }
    return count;
  }

  ExprResult parseArgumentByExpected(const TypeRef &expected, std::size_t &p) {
    if (expected.kind == ValueKind::Array && at("{", p)) {
      return parseArrayLiteral(p, &expected);
    }
    if (expected.kind == ValueKind::Struct && at("{", p)) {
      std::int32_t local = declareLocal("$arg.aggregate", expected);
      LValue lv;
      lv.kind = LValue::Kind::Local;
      lv.index = local;
      lv.type = expected;
      const bool oldSuppress = suppressConstCheck_;
      suppressConstCheck_ = true;
      emitDefaultValue(expected);
      emitStore(lv);
      parseAggregateInit(lv, expected, p);
      suppressConstCheck_ = oldSuppress;
      if (fatal_) {
        return ExprResult{};
      }
      emitLoad(lv);
      return makeValue(expected);
    }
    return materialize(parseExpression(p));
  }

  std::vector<ExprResult>
  parseArgs(std::size_t &p, const std::vector<TypeRef> *params = nullptr) {
    expect("(", p);
    std::vector<ExprResult> args;
    if (fatal_) {
      return args;
    }
    if (!at(")", p)) {
      std::size_t start = code_->size();
      const TypeRef *expected =
          (params != nullptr && !params->empty()) ? &params->front() : nullptr;
      ExprResult r = expected != nullptr ? parseArgumentByExpected(*expected, p)
                                         : materialize(parseExpression(p));
      if (!r.lvalue) {
        r.deferredCode = takeSuffix(start);
      }
      args.push_back(std::move(r));
      std::size_t index = 1;
      while (at(",", p) && !fatal_) {
        ++p;
        start = code_->size();
        expected = (params != nullptr && index < params->size())
                       ? &(*params)[index]
                       : nullptr;
        ++index;
        r = expected != nullptr ? parseArgumentByExpected(*expected, p)
                                : materialize(parseExpression(p));
        if (fatal_) {
          break;
        }
        if (!r.lvalue) {
          r.deferredCode = takeSuffix(start);
        }
        args.push_back(std::move(r));
      }
    }
    if (!fatal_) {
      expect(")", p);
    }
    return args;
  }

  bool isNumericKind(ValueKind k) const { return lumen::isNumericKind(k); }

  bool valueCompatible(const TypeRef &target, const TypeRef &value) const {
    if (target == value) {
      return true;
    }
    if (isNumericKind(target.kind) && isNumericKind(value.kind)) {
      return true;
    }
    if (target.kind == ValueKind::Ptr && value.kind == ValueKind::Ptr) {
      return true;
    }
    if (target.kind == ValueKind::Ptr && value.kind == ValueKind::Struct) {
      return true;
    }

    if (target.kind == ValueKind::Ptr && isNumericKind(value.kind)) {
      return true;
    }

    if (target.kind == ValueKind::String && value.kind == ValueKind::Ptr &&
        value.element && value.element->kind == ValueKind::Byte) {
      return true;
    }
    if (target.kind == ValueKind::Struct && value.kind == ValueKind::Ptr) {
      return true;
    }
    if (target.kind == ValueKind::Array && value.kind == ValueKind::Array) {
      if (!target.element || !value.element) {
        return true;
      }
      return valueCompatible(*target.element, *value.element);
    }
    return false;
  }

  TypeRef typeFromArgTypename(const std::string &s) const {
    return resolveArgType(s);
  }

  bool externCompatible(const TypeRef &param, const ExprResult &arg) const {
    if (paramCompatible(param, arg)) {
      return true;
    }
    if (param.kind == ValueKind::Ptr) {
      return arg.type.kind == ValueKind::Ptr ||
             arg.type.kind == ValueKind::Struct ||
             arg.type.kind == ValueKind::String ||
             arg.type.kind == ValueKind::Array;
    }
    return false;
  }

  bool paramCompatible(const TypeRef &param, const ExprResult &arg) const {
    if (param.reference) {
      TypeRef underlying = param;
      underlying.reference = false;
      return arg.lvalue || arg.type.kind == ValueKind::Ptr ||
             underlying == arg.type;
    }
    if (param == arg.type) {
      return true;
    }
    if (isNumericKind(param.kind) && isNumericKind(arg.type.kind)) {
      return true;
    }
    if (param.kind == ValueKind::Ptr && arg.type.kind == ValueKind::Ptr) {
      return true;
    }
    if (param.kind == ValueKind::Ptr && arg.type.kind == ValueKind::Struct) {
      return true;
    }

    if (param.kind == ValueKind::Ptr && isNumericKind(arg.type.kind)) {
      return true;
    }
    if (param.kind == ValueKind::String && arg.type.kind == ValueKind::String) {
      return true;
    }

    if (param.kind == ValueKind::String && arg.type.kind == ValueKind::Ptr &&
        arg.type.element && arg.type.element->kind == ValueKind::Byte) {
      return true;
    }
    if (param.kind == ValueKind::Array && arg.type.kind == ValueKind::Array) {
      if (!param.element || !arg.type.element) {
        return true;
      }
      return valueCompatible(*param.element, *arg.type.element);
    }
    if (param.kind == ValueKind::Struct && arg.type.kind == ValueKind::Struct) {
      return param.structId == arg.type.structId;
    }
    return false;
  }

  std::size_t minCallArgs(const FunctionInfo &f) const {
    for (std::size_t i = 0; i < f.paramDefaults.size(); ++i) {
      if (f.paramDefaults[i] != kNoParamDefault) {
        return i;
      }
    }
    return f.paramDefaults.size();
  }

  bool isIntegralLiteral(const ExprResult &a) const {
    if (a.pushedRef || a.lvalue) {
      return false;
    }
    if (a.deferredCode.size() != 1 + sizeof(std::int32_t) ||
        a.deferredCode[0] != static_cast<std::uint8_t>(Op::PushConst)) {
      return false;
    }
    std::int32_t idx;
    std::memcpy(&idx, a.deferredCode.data() + 1, sizeof(idx));
    if (idx < 0 || static_cast<std::size_t>(idx) >= program_.constants.size()) {
      return false;
    }
    ValueKind k = program_.constants[static_cast<std::size_t>(idx)].kind;
    return k == ValueKind::Byte || k == ValueKind::Bool ||
           k == ValueKind::Short || k == ValueKind::Int || k == ValueKind::Long;
  }

  int scoreSignature(const FunctionInfo &f,
                     const std::vector<ExprResult> &args) const {
    const auto &params = f.sig.params;
    if (params.size() < args.size() ||
        (params.size() > args.size() &&
         (f.paramDefaults.size() != params.size() ||
          args.size() < minCallArgs(f)))) {
      return -1000 - static_cast<int>(params.size() + args.size());
    }
    int score = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (!paramCompatible(params[i], args[i])) {
        return -1000 - static_cast<int>(i + 1);
      }
      if (params[i].reference) {
        TypeRef underlying = params[i];
        underlying.reference = false;
        if (args[i].lvalue) {
          score += 3;
        } else if (args[i].type.kind == ValueKind::Ptr) {
          score += 2;
        } else if (underlying == args[i].type) {
          score += 1;
        }

        continue;
      }
      if (params[i] == args[i].type ||
          (isNumericKind(params[i].kind) && isIntegralLiteral(args[i]))) {
        score += 2;
      } else if ((params[i].kind == ValueKind::Double ||
                  params[i].kind == ValueKind::Long) &&
                 (args[i].type.kind == ValueKind::Int ||
                  args[i].type.kind == ValueKind::Bool ||
                  args[i].type.kind == ValueKind::Byte ||
                  args[i].type.kind == ValueKind::Short)) {
        score += 1;
      }
    }
    return score;
  }

  std::int32_t resolveFunction(const std::string &name, bool hasHint,
                               const TypeRef &hint,
                               const std::vector<ExprResult> &args) const {
    auto it = funcsByName_.find(name);
    if (it == funcsByName_.end()) {
      const_cast<Parser *>(this)->fail(
          appendDidYouMean("use of undeclared identifier '" + name + "'", name,
                           identifierCandidates()));
      return -1;
    }
    std::int32_t best = -1;
    int bestScore = -1000000;
    for (std::int32_t id : it->second) {
      const FunctionInfo &f = program_.functions[static_cast<std::size_t>(id)];
      if (hasHint && f.sig.ret != hint) {
        continue;
      }
      int score = scoreSignature(f, args);
      if (score > bestScore) {
        bestScore = score;
        best = id;
      }
    }
    if (bestScore < 0) {
      best = -1;
    }
    if (best < 0) {
      const_cast<Parser *>(this)->fail("no matching function for call to '" +
                                       name + "'");
    }
    return best;
  }

  void emitCall(std::int32_t funcId, std::size_t argCount) {
    op(Op::Call);
    i32(funcId);
    u8(static_cast<std::uint8_t>(argCount));
  }

  void emitCallExt(const std::string &name, std::size_t argCount,
                   const TypeRef &ret) {
    op(Op::CallExt);
    str(name);
    u8(static_cast<std::uint8_t>(argCount));
    typeOperand(ret);
  }

  void emitCallModule(const std::string &module, const std::string &symbol,
                      std::size_t argCount, const TypeRef &ret) {
    op(Op::CallModule);
    str(module);
    str(symbol);
    u8(static_cast<std::uint8_t>(argCount));
    typeOperand(ret);
  }

  void emitModuleGlobal(Op o, const std::string &module,
                        const std::string &symbol, const TypeRef &type) {
    op(o);
    str(module);
    str(symbol);
    typeOperand(type);
  }

  ExprResult parseArrayLiteral(std::size_t &p,
                               const TypeRef *expected = nullptr) {
    expect("{", p);
    std::size_t start = code_->size();
    std::vector<ExprResult> items;
    while (!at("}", p) && !fatal_) {
      items.push_back(asValue(parseExpression(p)));
      if (fatal_) {
        return ExprResult{};
      }
      if (!at(",", p)) {
        break;
      }
      ++p;
    }
    if (!fatal_) {
      expect("}", p);
    }
    if (fatal_) {
      return ExprResult{};
    }
    TypeRef element =
        items.empty() ? TypeRef(ValueKind::Void) : items.front().type;
    if (expected != nullptr && expected->kind == ValueKind::Array &&
        expected->element != nullptr) {
      element = *expected->element;
    }
    if (items.empty() && element.kind == ValueKind::Void) {
      fail("cannot infer element type of empty array '{}'");
      return ExprResult{};
    }
    for (const ExprResult &item : items) {
      if (!valueCompatible(element, item.type)) {
        fail("array element type mismatch");
        return ExprResult{};
      }
    }

    if (expected != nullptr && expected->kind == ValueKind::Array &&
        expected->arrayLength >= 0 &&
        items.size() > static_cast<std::size_t>(expected->arrayLength)) {
      fail("too many initializers for '" + typeName(*expected) + "'");
      return ExprResult{};
    }
    if (expected != nullptr && expected->kind == ValueKind::Array &&
        expected->arrayLength >= 0 && expected->element != nullptr) {
      while (items.size() < static_cast<std::size_t>(expected->arrayLength)) {
        emitDefault(*expected->element);
        items.push_back(makeValue(*expected->element));
      }
    }
    op(Op::MakeArray);
    u8(static_cast<std::uint8_t>(items.size()));
    typeOperand(element);
    ExprResult r = makeValue(TypeRef::arrayOf(element));
    r.codeStart = start;
    return r;
  }

  ExprResult parseNumber(const std::string &s) {
    std::size_t start = code_->size();
    ParsedNumber number = parseNumberLiteral(s);
    if (!number.valid) {
      return failExpr("invalid numeric literal '" + s + "'", pos_);
    }
    ExprResult r;
    if (number.floating) {
      emitPushConstIndex(addConstantOfKind(number.kind, 0, number.floatValue));
    } else {
      emitPushConstIndex(addConstantOfKind(number.kind, number.intValue, 0.0));
    }
    r = makeValue(TypeRef(number.kind));
    r.codeStart = start;
    return r;
  }

  ExprResult parsePrimary(std::size_t &p) {
    if (fatal_) {
      return ExprResult{};
    }
    std::string s = tok(p);
    if (fatal_) {
      return ExprResult{};
    }
    if (p + 2 < end_ && at("::", p + 1)) {

      std::string macroText = tok(p + 2);
      bool negative =
          macroText == "-" && p + 3 < end_ && isNumberToken(tok(p + 3));
      if (isNumberToken(macroText) || negative) {
        if (negative) {
          macroText = "-" + tok(p + 3);
          p += 1;
        }
        p += 3;
        ParsedNumber number = parseNumberLiteral(macroText);
        if (!number.valid) {
          return failExpr("invalid numeric literal '" + macroText + "'", pos_);
        }
        if (number.floating) {
          emitPushConstIndex(
              addConstantOfKind(number.kind, 0, number.floatValue));
        } else {
          emitPushConstIndex(
              addConstantOfKind(number.kind, number.intValue, 0.0));
        }
        return makeValue(TypeRef(number.kind));
      }
      s = s + "::" + tok(p + 2);
      p += 2;
    }
    if (fatal_) {
      return ExprResult{};
    }

    auto staticMember = staticMemberGlobals_.find(s);
    if (staticMember != staticMemberGlobals_.end()) {
      ++p;
      LValue lv;
      lv.kind = LValue::Kind::Global;
      lv.index = staticMember->second;
      lv.type = program_.globals[static_cast<std::size_t>(lv.index)].type;
      return makeLValue(lv.type, lv);
    }

    auto moduleSym = moduleSymbols_.find(s);
    if (moduleSym != moduleSymbols_.end()) {
      ++p;
      const ModuleSymbol &ms = moduleSym->second;
      if (ms.isFunction) {

        auto sit = structByName_.find(s);
        if (sit != structByName_.end() && at("(", p)) {
          std::int32_t sid = sit->second;
          TypeRef type(ValueKind::Struct, sid);
          const std::vector<TypeRef> *ctorParams = nullptr;
          std::int32_t hintCtor =
              static_cast<std::size_t>(sid) < program_.structs.size()
                  ? program_.structs[static_cast<std::size_t>(sid)].ctorFunc
                  : -1;
          if (hintCtor >= 0) {
            ctorParams = &program_.functions[static_cast<std::size_t>(hintCtor)]
                              .sig.params;
          }
          std::vector<ExprResult> init = parseArgs(p, ctorParams);
          if (fatal_) {
            return ExprResult{};
          }
          std::int32_t tmp = declareLocal("$temp." + s, type);
          LValue lv;
          lv.kind = LValue::Kind::Local;
          lv.index = tmp;
          lv.type = type;
          emitDefaultValue(type);
          emitStore(lv);
          std::int32_t ctor = resolveCtorOverload(sid, init);
          if (ctor >= 0) {
            emitCtorCall(tmp, type, init, ctor);
          } else if (!init.empty() ||
                     (static_cast<std::size_t>(sid) < program_.structs.size() &&
                      !program_.structs[static_cast<std::size_t>(sid)]
                           .ctorFuncs.empty())) {
            return failExpr(
                "no matching constructor for '" + typeName(type) + "'", p);
          }
          emitLoad(lv);
          return makeValue(type);
        }
        ExprResult r;
        r.funcRef = true;
        r.moduleRef = true;
        r.moduleName = ms.moduleName;
        r.moduleSymbol = ms.symbolName;
        r.funcName = s;
        r.hasRetHint = true;
        r.funcRetHint = typeFromArgTypename(ms.signature.reType);
        return r;
      }
      LValue lv;
      lv.kind = LValue::Kind::ModuleGlobal;
      lv.moduleName = ms.moduleName;
      lv.moduleSymbol = ms.symbolName;
      lv.libraryData = ms.libraryData;
      lv.index = -1;
      lv.type = ms.globalType;
      return makeLValue(ms.globalType, lv);
    }
    if (s.size() > 2 && s[0] == '#' && s[1] == 'b') {
      ++p;
      emitPushConstIndex(addByteConstant(parseInt64(s.substr(2))));
      return makeValue(TypeRef(ValueKind::Byte));
    }
    if (s.size() > 3 && s[0] == '#' && s[1] == 'w' && s[2] == 'c' &&
        std::isdigit(static_cast<unsigned char>(s[3]))) {

      ++p;
      std::int64_t cp = parseInt64(s.substr(3));
      if (cp < 0 || cp > 0xFFFF) {
        return failExpr("invalid wide character literal", p - 1);
      }
      emitPushConstIndex(addConstantOfKind(ValueKind::WChar, cp, 0.0));
      return makeValue(TypeRef(ValueKind::WChar));
    }
    if (s.size() > 2 && s[0] == '#' && s[1] == 'w' &&
        std::isdigit(static_cast<unsigned char>(s[2]))) {
      int index = parseIndex(s.substr(2));
      if (index < 1 || static_cast<std::size_t>(index) > strings_.size()) {
        return failExpr("invalid wide string literal index", p);
      }
      ++p;
      emitPushConstIndex(
          addWideStringConstant(strings_[static_cast<std::size_t>(index - 1)]));
      TypeRef widePtr(ValueKind::Ptr);
      widePtr.element = std::make_shared<TypeRef>(ValueKind::WChar);
      return makeValue(widePtr);
    }
    if (!s.empty() && s[0] == '#' && s.size() > 1 &&
        std::isdigit(static_cast<unsigned char>(s[1]))) {
      int index = parseIndex(s.substr(1));
      if (index < 1 || static_cast<std::size_t>(index) > strings_.size()) {
        return failExpr("invalid string literal index", p);
      }
      ++p;
      emitPushConstIndex(
          addStringConstant(strings_[static_cast<std::size_t>(index - 1)]));

      TypeRef charPtr(ValueKind::Ptr);
      charPtr.element = std::make_shared<TypeRef>(ValueKind::Byte);
      ExprResult lit = makeValue(charPtr);
      lit.stringLiteral = true;
      return lit;
    }
    if (isNumberToken(s)) {
      ++p;
      return parseNumber(s);
    }
    if (s == "null") {
      ++p;
      emitPushConstIndex(addPtrConstant(0));
      return makeValue(TypeRef(ValueKind::Ptr));
    }
    if (s == "true" || s == "false") {
      ++p;
      emitPushConstIndex(addIntConstant(s == "true" ? 1 : 0));
      return makeValue(TypeRef(ValueKind::Bool));
    }
    if (s == "this") {
      ++p;
      if (currentStructId_ < 0) {
        return failExpr("'this' cannot be used outside of a method", p - 1);
      }
      LValue lv;
      lv.kind = LValue::Kind::Local;
      lv.index = 0;
      return makeLValue(TypeRef(ValueKind::Struct, currentStructId_), lv);
    }
    if (s == "sizeof") {
      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      TypeRef t;
      bool parsedType = false;
      if (isTypeStart(tok(p))) {

        std::size_t tryP = p;
        const bool savedFatal = fatal_;
        const bool savedHadError = hadError_;
        const std::string savedErr = errStream_.str();
        const auto savedAngles = pendingCloseAngles_;
        errStream_.str("");
        errStream_.clear();
        fatal_ = false;
        TypeRef tryType = parseType(tryP);
        if (!fatal_ && at(")", tryP)) {
          t = tryType;
          p = tryP;
          parsedType = true;
        }
        fatal_ = savedFatal;
        hadError_ = savedHadError;
        errStream_.str(savedErr);
        errStream_.clear();
        pendingCloseAngles_ = savedAngles;
      }
      if (!parsedType) {
        ExprResult r = asValue(parseExpression(p));
        t = r.type;
        if (r.producesValue) {
          op(Op::Pop);
        }
      }
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      std::function<void(const TypeRef &)> ensureLayout =
          [&](const TypeRef &ty) {
            if (ty.kind == ValueKind::Struct && ty.structId >= 0 &&
                static_cast<std::size_t>(ty.structId) <
                    program_.structs.size()) {
              ensureStructLayout(ty.structId);
            } else if (ty.element) {
              ensureLayout(*ty.element);
            }
          };
      ensureLayout(t);
      std::int64_t size = cSizeOf(t, &program_);
      emitPushConstIndex(addIntConstant(size));
      return makeValue(TypeRef(ValueKind::Int));
    }
    if (s == "malloc" || s == "free" || s == "memcpy") {
      ++p;
      std::vector<ExprResult> args = parseArgs(p);
      if (fatal_) {
        return ExprResult{};
      }
      for (const ExprResult &arg : args) {
        emitArgument(arg, nullptr);
      }
      TypeRef ret =
          s == "free" ? TypeRef(ValueKind::Void) : TypeRef(ValueKind::Ptr);
      emitCallExt(s, args.size(), ret);
      return makeValue(ret);
    }
    if (s == "max" || s == "min") {

      ++p;
      std::vector<ExprResult> args = parseArgs(p);
      if (fatal_) {
        return ExprResult{};
      }
      if (args.size() != 2) {
        fail("max/min requires exactly 2 arguments");
        return ExprResult{};
      }
      ValueKind ret =
          (isFloatKindOf(args[0].type.kind) || isFloatKindOf(args[1].type.kind))
              ? ValueKind::Double
              : ValueKind::Long;
      for (const ExprResult &arg : args) {
        emitArgument(arg, nullptr);
      }
      emitCallExt(s, 2, TypeRef(ret));
      return makeValue(TypeRef(ret));
    }
    if (s == "print" || s == "println") {
      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      std::uint8_t count = 0;
      std::vector<std::uint8_t> printKinds;
      auto emitPrintArg = [&]() {
        ExprResult arg = asValue(parseExpression(p));
        std::uint8_t code = 0;
        const TypeRef &at = arg.type;
        if (at.kind == ValueKind::String || at.kind == ValueKind::WideString) {
          code = at.kind == ValueKind::WideString ? 2 : 3;
        } else if (at.kind == ValueKind::Ptr) {
          if (at.element && at.element->kind == ValueKind::Byte) {
            code = 1;
          } else if (at.element && at.element->kind == ValueKind::WChar) {
            code = 2;
          } else {
            code = 4;
          }
        } else if (at.kind == ValueKind::WideString) {
          code = 2;
        }
        printKinds.push_back(code);
        ++count;
      };
      if (!at(")", p)) {
        emitPrintArg();
        while (at(",", p) && !fatal_) {
          ++p;
          emitPrintArg();
        }
      }
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      op(Op::Print);
      u8(count);
      u8(s == "println" ? 1 : 0);
      for (std::uint8_t code : printKinds) {
        u8(code);
      }
      return makeValue(TypeRef(ValueKind::Void));
    }
    if (s == "input") {
      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      std::uint8_t hasPrompt = 0;
      if (!at(")", p)) {
        asValue(parseExpression(p));
        hasPrompt = 1;
      }
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      op(Op::Input);
      u8(hasPrompt);
      return makeValue(TypeRef(ValueKind::String));
    }
    if (s == "wstring" && at("(", p + 1)) {

      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      ExprResult source = asValue(parseExpression(p));
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      TypeRef wide(ValueKind::Ptr);
      wide.element = std::make_shared<TypeRef>(ValueKind::WChar);

      wide.structId = -77;
      if (source.type.kind == ValueKind::Ptr && source.type.element &&
          source.type.element->kind == ValueKind::WChar) {
        return source;
      }
      emitPushConstIndex(addStringConstant(typeName(source.type)));
      emitCallExt("wstring", 2, wide);
      return makeValue(wide);
    }
    if ((s == "move" || s == "copy") && at("(", p + 1) &&
        funcsByName_.count(s) == 0 && usingCallables_.count(s) == 0) {

      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      ExprResult source = asValue(parseExpression(p));
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      if (source.type.kind == ValueKind::WideString) {
        return source;
      }
      std::string desc = typeName(source.type);
      if (source.type.kind == ValueKind::Ptr &&
          source.type.element != nullptr &&
          source.type.element->kind == ValueKind::WChar) {
        desc = "wchar_t*";
      }
      emitPushConstIndex(addStringConstant(desc));
      emitCallExt(s, 2, source.type);
      return makeValue(source.type);
    }
    if (s == "vector" && at("<", p + 1)) {

      std::size_t q = p;
      TypeRef vecType = parseType(q);
      if (fatal_) {
        return ExprResult{};
      }
      if (vecType.kind == ValueKind::Array && at("(", q)) {
        p = q;
        std::vector<ExprResult> init = parseArgs(p, nullptr);
        if (fatal_) {
          return ExprResult{};
        }
        ExprResult ctorValue;
        if (!emitCtorInit(init, vecType, p, ctorValue)) {
          return ExprResult{};
        }
        return ctorValue;
      }
    }
    ValueKind castTarget;
    if (isCastBuiltin(s, castTarget)) {
      ++p;
      expect("(", p);
      if (fatal_) {
        return ExprResult{};
      }
      ExprResult source = asValue(parseExpression(p));
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      TypeRef ret(castTarget);
      if (isNumericKind(source.type.kind) && isNumericKind(castTarget)) {

        op(Op::NumCast);
        typeOperand(ret);
      } else {
        emitPushConstIndex(addStringConstant(typeName(source.type)));
        emitCallExt(s, 2, ret);
      }
      return makeValue(ret);
    }
    if (s == "{") {
      return parseArrayLiteral(p);
    }
    if (s == "(") {
      ++p;
      ExprResult r = parseExpression(p);
      expect(")", p);
      if (fatal_) {
        return ExprResult{};
      }
      return r;
    }

    if (p + 2 < end_ && at("::", p + 1) && isIdentifierToken(tokens_[p + 2])) {
      std::string qualified = s + "::" + tokens_[p + 2];
      auto qit = enumValues_.find(qualified);
      if (qit != enumValues_.end()) {
        p += 3;
        emitPushConstIndex(addIntConstant(qit->second));
        return makeValue(TypeRef(ValueKind::Int));
      }
    }
    auto enumValue = enumValues_.find(s);
    if (enumValue != enumValues_.end()) {
      ++p;
      emitPushConstIndex(addIntConstant(enumValue->second));
      return makeValue(TypeRef(ValueKind::Int));
    }

    if (usingCallables_.count(s) != 0 && at("(", p + 1)) {
      ++p;
      ExprResult r;
      r.usingRef = true;
      r.usingName = s;
      return r;
    }

    {
      auto sit = structByName_.find(s);
      if (sit != structByName_.end() && findLocal(s) < 0 &&
          globalsByName_.count(s) == 0 && funcsByName_.count(s) == 0 &&
          at("(", p + 1)) {
        std::int32_t sid = sit->second;
        TypeRef type(ValueKind::Struct, sid);
        ++p;
        std::vector<ExprResult> init;
        const std::vector<TypeRef> *ctorParams = nullptr;
        std::int32_t hintCtor =
            static_cast<std::size_t>(sid) < program_.structs.size()
                ? program_.structs[static_cast<std::size_t>(sid)].ctorFunc
                : -1;
        if (hintCtor >= 0) {
          ctorParams = &program_.functions[static_cast<std::size_t>(hintCtor)]
                            .sig.params;
        }
        init = parseArgs(p, ctorParams);
        if (fatal_) {
          return ExprResult{};
        }
        std::int32_t tmp = declareLocal("$temp." + s, type);
        LValue lv;
        lv.kind = LValue::Kind::Local;
        lv.index = tmp;
        lv.type = type;
        emitDefaultValue(type);
        emitStore(lv);
        std::int32_t ctor = resolveCtorOverload(sid, init);
        if (ctor >= 0) {
          emitCtorCall(tmp, type, init, ctor);
        } else if (!init.empty() ||
                   (static_cast<std::size_t>(sid) < program_.structs.size() &&
                    !program_.structs[static_cast<std::size_t>(sid)]
                         .ctorFuncs.empty())) {
          return failExpr(
              "no matching constructor for '" + typeName(type) + "'", p);
        }
        emitLoad(lv);
        return makeValue(type);
      }
    }
    std::int32_t local = findLocal(s);
    if (local >= 0) {
      ++p;
      auto ref = refLocals_.find(local);
      if (ref != refLocals_.end()) {
        std::size_t start = code_->size();
        op(Op::PushLocal);
        i32(local);
        LValue lv;
        lv.kind = LValue::Kind::Deref;
        lv.type = ref->second;
        lv.prefix = takePrefix(start);
        return makeLValue(ref->second, lv);
      }
      LValue lv = localLValue(local, locals_[static_cast<std::size_t>(local)]);
      return makeLValue(lv.type, lv);
    }
    auto global = globalsByName_.find(s);
    if (global != globalsByName_.end()) {
      ++p;
      LValue lv;
      lv.kind = LValue::Kind::Global;
      lv.index = global->second;
      lv.type = program_.globals[static_cast<std::size_t>(lv.index)].type;
      return makeLValue(lv.type, lv);
    }
    if (funcsByName_.count(s) != 0) {
      ++p;
      ExprResult r;
      r.funcRef = true;
      r.funcName = s;
      if (at("<", p)) {
        std::size_t q = p + 1;
        if (isTypeStart(tok(q))) {
          TypeRef hint = parseType(q);
          if (at(">", q) && at("(", q + 1)) {
            r.hasRetHint = true;
            r.funcRetHint = hint;
            p = q + 1;
          }
        }
      }
      return r;
    }
    if (externals_.count(s) != 0) {
      ++p;
      ExprResult r;
      r.externalRef = true;
      r.externalName = s;
      if (at("<", p)) {
        std::size_t q = p + 1;
        if (isTypeStart(tok(q))) {
          TypeRef hint = parseType(q);
          if (at(">", q) && at("(", q + 1)) {
            r.hasRetHint = true;
            r.funcRetHint = hint;
            p = q + 1;
          }
        }
      }
      return r;
    }
    return failExpr(appendDidYouMean("use of undeclared identifier '" + s + "'",
                                     s, identifierCandidates()),
                    p);
  }

  ExprResult parsePostfix(std::size_t &p) {
    ExprResult e = parsePrimary(p);
    while (p < end_ && !fatal_) {
      if (at("++", p) || at("--", p)) {
        if (!e.lvalue) {
          return failExpr("expression is not assignable", p);
        }
        const std::string inc = tok(p++);
        if (fatal_) {
          return ExprResult{};
        }
        emitStorePrefix(e.lv);
        emitLoad(e.lv);
        emitStorePrefix(e.lv);
        emitLoad(e.lv);
        emitPushConstIndex(addIntConstant(1));
        emitBin(inc == "++" ? BinOp::Add : BinOp::Sub);
        emitStore(e.lv);
        e = makeValue(e.type);
      } else if (at(".", p) || at("->", p)) {
        const bool pointerMember = at("->", p);
        ++p;
        if (pointerMember) {

          if (e.type.kind == ValueKind::Ptr && e.type.structId >= 0) {

          } else if (e.type.kind == ValueKind::Struct && e.type.structId >= 0) {

          } else {
            return failExpr("'->' requires a struct pointer", p);
          }
        } else if (e.type.kind == ValueKind::Ptr && e.type.structId >= 0) {
          return failExpr("struct pointer member access requires '->'", p);
        }
        std::string member = tok(p++);
        if (fatal_) {
          return ExprResult{};
        }
        const std::size_t memberWhere = p - 1;
        std::size_t baseStart = code_->size();
        ExprResult receiver = e;
        ExprResult base = asValue(e);
        if (at("(", p)) {
          std::int32_t memberMethodId = -1;
          const std::vector<TypeRef> *expectedParams = nullptr;
          const bool baseIsWideString =
              base.type.kind == ValueKind::Ptr && base.type.element &&
              base.type.element->kind == ValueKind::WChar;
          auto stringBuiltinFor = [&](const std::string &m, std::string &out,
                                      TypeRef &ret,
                                      std::vector<TypeRef> &params) -> bool {
            if (base.type.kind != ValueKind::String && !baseIsWideString) {
              return false;
            }
            auto addP = [&](ValueKind k) { params.push_back(TypeRef(k)); };
            if (baseIsWideString) {
              if (m == "size" || m == "length") {
                out = "wstring_size";
                ret = TypeRef(ValueKind::Int);
                return true;
              }
              if (m == "c_str" || m == "data") {
                ret = TypeRef(ValueKind::Ptr);
                ret.element = std::make_shared<TypeRef>(ValueKind::WChar);
                return true;
              }
              if (m == "push_back" || m == "append") {
                out = m == "push_back" ? "__wstr_push_back" : "__wstr_append";
                ret = TypeRef(ValueKind::Ptr);
                ret.structId = -77;
                ret.element = std::make_shared<TypeRef>(ValueKind::WChar);
                addP(m == "push_back" ? ValueKind::WChar
                                      : ValueKind::WideString);
                return true;
              }
              if (m == "pop_back") {
                out = "__wstr_pop_back";
                ret = TypeRef(ValueKind::Ptr);
                ret.structId = -77;
                ret.element = std::make_shared<TypeRef>(ValueKind::WChar);
                return true;
              }
              if (m == "clear") {
                out = "__wstr_clear";
                ret = TypeRef(ValueKind::Ptr);
                ret.structId = -77;
                ret.element = std::make_shared<TypeRef>(ValueKind::WChar);
                return true;
              }
              if (m == "compare") {
                out = "wstring_compare";
                ret = TypeRef(ValueKind::Int);
                addP(ValueKind::Ptr);
                return true;
              }
              if (m == "find" || m == "rfind") {
                out = m == "find" ? "__wstr_find" : "__wstr_rfind";
                ret = TypeRef(ValueKind::Int);
                addP(ValueKind::Ptr);
                addP(ValueKind::Int);
                return true;
              }
              if (m == "substr") {
                out = "__wstr_substr";
                ret = TypeRef(ValueKind::Ptr);
                ret.structId = -77;
                ret.element = std::make_shared<TypeRef>(ValueKind::WChar);
                addP(ValueKind::Int);
                addP(ValueKind::Int);
                return true;
              }
              if (m == "starts_with") {
                out = "__wstr_starts";
                ret = TypeRef(ValueKind::Bool);
                addP(ValueKind::Ptr);
                return true;
              }
              if (m == "ends_with") {
                out = "__wstr_ends";
                ret = TypeRef(ValueKind::Bool);
                addP(ValueKind::Ptr);
                return true;
              }
              return false;
            }
            if (m == "c_str" || m == "data") {
              ret = TypeRef(ValueKind::Ptr);
              ret.element = std::make_shared<TypeRef>(ValueKind::Byte);
              return true;
            }
            if (m == "push_back" || m == "append") {
              out = m == "push_back" ? "__str_push_back" : "__str_append";
              ret = TypeRef(ValueKind::String);
              addP(m == "push_back" ? ValueKind::Byte : ValueKind::String);
              return true;
            }
            if (m == "pop_back") {
              out = "__str_pop_back";
              ret = TypeRef(ValueKind::String);
              return true;
            }
            if (m == "clear") {
              out = "__str_clear";
              ret = TypeRef(ValueKind::String);
              return true;
            }
            if (m == "size" || m == "length") {
              return false;
            }
            if (m == "empty") {
              return false;
            }
            if (m == "find" || m == "rfind") {
              out = m == "find" ? "__str_find" : "__str_rfind";
              ret = TypeRef(ValueKind::Int);
              addP(ValueKind::String);
              addP(ValueKind::Int);
              return true;
            }
            if (m == "substr") {
              out = "__str_substr";
              ret = TypeRef(ValueKind::String);
              addP(ValueKind::Int);
              addP(ValueKind::Int);
              return true;
            }
            if (m == "compare") {
              out = "__str_compare";
              ret = TypeRef(ValueKind::Int);
              addP(ValueKind::String);
              return true;
            }
            if (m == "replace") {
              out = "__str_replace";
              ret = TypeRef(ValueKind::String);
              addP(ValueKind::Int);
              addP(ValueKind::Int);
              addP(ValueKind::String);
              return true;
            }
            if (m == "erase") {
              out = "__str_erase";
              ret = TypeRef(ValueKind::String);
              addP(ValueKind::Int);
              addP(ValueKind::Int);
              return true;
            }
            if (m == "insert") {
              out = "__str_insert";
              ret = TypeRef(ValueKind::String);
              addP(ValueKind::Int);
              addP(ValueKind::String);
              return true;
            }
            if (m == "resize") {
              out = "__str_resize";
              ret = TypeRef(ValueKind::String);
              addP(ValueKind::Int);
              addP(ValueKind::Int);
              return true;
            }
            if (m == "starts_with") {
              out = "__str_starts";
              ret = TypeRef(ValueKind::Bool);
              addP(ValueKind::String);
              return true;
            }
            if (m == "ends_with") {
              out = "__str_ends";
              ret = TypeRef(ValueKind::Bool);
              addP(ValueKind::String);
              return true;
            }
            return false;
          };
          std::string stringBuiltinName;
          TypeRef stringBuiltinRet;
          std::vector<TypeRef> stringBuiltinParams;
          const bool stringBuiltinCall = stringBuiltinFor(
              member, stringBuiltinName, stringBuiltinRet, stringBuiltinParams);
          const bool stringLengthCall =
              (base.type.kind == ValueKind::String || baseIsWideString) &&
              (member == "size" || member == "length" || member == "empty");
          if (base.type.kind != ValueKind::Array && !baseIsWideString &&
              !stringLengthCall && !stringBuiltinCall) {
            memberMethodId = findMethod(base.type, member);
            if (fatal_) {
              return ExprResult{};
            }
            if (memberMethodId < 0) {

              (void)parseArgs(p, nullptr);
              if (fatal_) {
                return ExprResult{};
              }
              return recoverMemberError(member, base.type, memberWhere,
                                        baseStart);
            }
            expectedParams =
                &program_.functions[static_cast<std::size_t>(memberMethodId)]
                     .sig.params;
          }
          if (stringBuiltinCall && !stringBuiltinParams.empty()) {
            expectedParams = &stringBuiltinParams;
          }
          std::vector<ExprResult> args = parseArgs(p, expectedParams);
          if (fatal_) {
            return ExprResult{};
          }

          if (base.type.kind == ValueKind::Array &&
              base.type.arrayLength >= 0 &&
              (member == "push" || member == "push_back" || member == "clear" ||
               member == "pop" || member == "pop_back" || member == "reserve" ||
               member == "resize" || member == "shrink_to_fit" ||
               member == "insert" || member == "erase")) {
            return failExpr("'" + member +
                                "' is not allowed on fixed-size array '" +
                                typeName(base.type) + "'",
                            p);
          }
          if (stringBuiltinCall) {

            if (!stringBuiltinName.empty()) {
              for (std::size_t i = 0; i < args.size(); ++i) {
                const TypeRef *param = i < stringBuiltinParams.size()
                                           ? &stringBuiltinParams[i]
                                           : nullptr;
                emitArgument(args[i], param);
              }
              emitCallExt(stringBuiltinName, 1 + args.size(), stringBuiltinRet);
              const bool mutatingString =
                  member == "push_back" || member == "pop_back" ||
                  member == "clear" || member == "append";
              if (mutatingString && receiver.lvalue &&
                  (receiver.type.kind == ValueKind::String ||
                   baseIsWideString) &&
                  (receiver.lv.kind == LValue::Kind::Local ||
                   receiver.lv.kind == LValue::Kind::Global ||
                   receiver.lv.kind == LValue::Kind::ModuleGlobal)) {
                emitStore(receiver.lv);
                emitLoad(receiver.lv);
              }
            }
            e = makeValue(stringBuiltinRet);
          } else {
            const bool wideStringType =
                base.type.kind == ValueKind::Ptr && base.type.element &&
                base.type.element->kind == ValueKind::WChar;
            if (wideStringType && (member == "size" || member == "length") &&
                args.empty()) {

              emitCallExt("wstring_size", 1, TypeRef(ValueKind::Int));
              e = makeValue(TypeRef(ValueKind::Int));
            } else if (wideStringType && member == "empty" && args.empty()) {
              emitCallExt("wstring_size", 1, TypeRef(ValueKind::Int));
              emitPushConstIndex(addIntConstant(0));
              emitBin(BinOp::Eq);
              e = makeValue(TypeRef(ValueKind::Bool));
            } else if (base.type.kind == ValueKind::String &&
                       (member == "size" || member == "length") &&
                       args.empty()) {
              op(Op::ArraySize);
              e = makeValue(TypeRef(ValueKind::Int));
            } else if (base.type.kind == ValueKind::String &&
                       member == "empty" && args.empty()) {
              op(Op::ArraySize);
              emitPushConstIndex(addIntConstant(0));
              emitBin(BinOp::Eq);
              e = makeValue(TypeRef(ValueKind::Bool));
            } else if (base.type.kind == ValueKind::Array) {
              if ((member == "size" || member == "length") && args.empty()) {
                op(Op::ArraySize);
                e = makeValue(TypeRef(ValueKind::Int));
              } else if ((member == "push" || member == "push_back") &&
                         args.size() == 1 && base.type.element) {
                if (!valueCompatible(*base.type.element, args[0].type)) {
                  return failExpr("no viable conversion from '" +
                                      typeName(args[0].type) + "' to '" +
                                      typeName(*base.type.element) + "'",
                                  p);
                }
                emitArgument(args[0], &*base.type.element);
                op(Op::ArrayPush);
                typeOperand(*base.type.element);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "pop_back" && args.empty()) {
                op(Op::ArrayPop);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "front" && args.empty() &&
                         base.type.element) {
                emitPushConstIndex(addIntConstant(0));
                LValue lv;
                lv.kind = LValue::Kind::Index;
                lv.type = *base.type.element;
                lv.prefix = takePrefix(baseStart);
                e = makeLValue(lv.type, lv);
              } else if (member == "at" && args.size() == 1 &&
                         base.type.element) {
                emitArgument(args[0], nullptr);
                LValue lv;
                lv.kind = LValue::Kind::Index;
                lv.type = *base.type.element;
                lv.prefix = takePrefix(baseStart);
                e = makeLValue(lv.type, lv);
              } else if (member == "clear" && args.empty()) {
                op(Op::ArrayClear);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "capacity" && args.empty()) {
                op(Op::ArrayCapacity);
                e = makeValue(TypeRef(ValueKind::Int));
              } else if (member == "reserve" && args.size() == 1) {
                emitArgument(args[0], nullptr);
                op(Op::ArrayReserve);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "resize" && args.size() == 1) {
                emitArgument(args[0], nullptr);
                op(Op::ArrayResize);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "shrink_to_fit" && args.empty()) {
                op(Op::Dup);
                op(Op::ArraySize);
                op(Op::ArrayReserve);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "empty" && args.empty()) {
                op(Op::ArraySize);
                emitPushConstIndex(addIntConstant(0));
                emitBin(BinOp::Eq);
                e = makeValue(TypeRef(ValueKind::Bool));
              } else if (member == "back" && args.empty() &&
                         base.type.element) {
                op(Op::Dup);
                op(Op::ArraySize);
                emitPushConstIndex(addIntConstant(1));
                emitBin(BinOp::Sub);
                LValue lv;
                lv.kind = LValue::Kind::Index;
                lv.type = *base.type.element;
                lv.prefix = takePrefix(baseStart);
                e = makeLValue(lv.type, lv);
              } else if (member == "pop" && args.empty()) {
                op(Op::ArrayPop);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "insert" && args.size() == 2 &&
                         base.type.element) {
                if (!valueCompatible(*base.type.element, args[1].type)) {
                  return failExpr("no viable conversion from '" +
                                      typeName(args[1].type) + "' to '" +
                                      typeName(*base.type.element) + "'",
                                  p);
                }
                emitArgument(args[0], nullptr);
                emitArgument(args[1], &*base.type.element);
                op(Op::ArrayInsert);
                typeOperand(*base.type.element);
                e = makeValue(TypeRef(ValueKind::Void));
              } else if (member == "erase" &&
                         (args.size() == 1 || args.size() == 2)) {
                emitArgument(args[0], nullptr);
                if (args.size() == 2) {
                  emitArgument(args[1], nullptr);
                } else {
                  emitPushConstIndex(addIntConstant(1));
                }
                op(Op::ArrayErase);
                e = makeValue(TypeRef(ValueKind::Void));
              } else {
                return recoverMemberError(member, base.type, memberWhere,
                                          baseStart);
              }
            } else {
              std::int32_t mid = memberMethodId;
              const FunctionInfo &callee =
                  program_.functions[static_cast<std::size_t>(mid)];
              if (args.size() > callee.sig.params.size() ||
                  (args.size() < callee.sig.params.size() &&
                   (callee.paramDefaults.size() != callee.sig.params.size() ||
                    args.size() < minCallArgs(callee)))) {
                return failExpr("no matching member function '" + member +
                                    "' with " + std::to_string(args.size()) +
                                    " argument(s)",
                                p - 1);
              }
              for (std::size_t i = 0; i < args.size(); ++i) {
                const TypeRef *param = i < callee.sig.params.size()
                                           ? &callee.sig.params[i]
                                           : nullptr;
                emitArgument(args[i], param);
              }
              for (std::size_t i = args.size(); i < callee.sig.params.size();
                   ++i) {
                emitDefaultArgument(callee, i);
              }

              std::int32_t vslot = -1;
              if (callee.isVirtual || callee.isOverride) {
                std::int32_t sid = structIdOf(base.type);
                while (sid >= 0) {
                  const StructInfo &si =
                      program_.structs[static_cast<std::size_t>(sid)];
                  auto vit = si.virtualSlots.find(member);
                  if (vit != si.virtualSlots.end()) {
                    vslot = vit->second;
                    break;
                  }
                  sid = si.baseId;
                }
              }
              if (vslot >= 0) {
                op(Op::CallVirt);
                i32(vslot);
                u8(static_cast<std::uint8_t>(callee.sig.params.size() + 1));
              } else {
                emitCall(mid, callee.sig.params.size() + 1);
              }
              e = makeValue(callee.sig.ret);
            }
          }
        } else {

          bool staticField = false;
          std::int32_t ownerId = structIdOf(base.type);
          if (ownerId >= 0 &&
              static_cast<std::size_t>(ownerId) < program_.structs.size()) {
            const std::string key =
                program_.structs[static_cast<std::size_t>(ownerId)].name +
                "::" + member;
            auto sm = staticMemberGlobals_.find(key);
            if (sm != staticMemberGlobals_.end()) {
              (void)takePrefix(baseStart);
              LValue lv;
              lv.kind = LValue::Kind::Global;
              lv.index = sm->second;
              lv.type =
                  program_.globals[static_cast<std::size_t>(lv.index)].type;
              e = makeLValue(lv.type, lv);
              staticField = true;
            }
          }
          if (!staticField) {
            const FieldInfo *field = findField(base.type, member);
            if (!field) {
              return recoverMemberError(member, base.type, memberWhere,
                                        baseStart);
            }
            LValue lv;
            lv.kind = LValue::Kind::Field;
            lv.type = field->type;
            lv.offset = field->offset;
            lv.isBitfield = field->isBitfield;
            lv.bitOffset = field->bitOffset;
            lv.bitWidth = field->bitWidth;
            lv.prefix = takePrefix(baseStart);
            e = makeLValue(field->type, lv);
          }
        }
      } else if (at("(", p)) {
        std::vector<TypeRef> expectedTypes;
        const std::size_t callArity = countCallArgs(p);
        if (e.usingRef) {
          auto ucIt = usingCallables_.find(e.usingName);
          if (ucIt != usingCallables_.end() && ucIt->second.sigIdx >= 0 &&
              static_cast<std::size_t>(ucIt->second.sigIdx) <
                  program_.nativeSigs.size()) {
            expectedTypes =
                program_
                    .nativeSigs[static_cast<std::size_t>(ucIt->second.sigIdx)]
                    .params;
          }
        } else if (e.externalRef) {
          auto exIt = externals_.find(e.externalName);
          if (exIt != externals_.end()) {
            for (const std::string &arg : exIt->second.argTypes) {
              expectedTypes.push_back(typeFromArgTypename(arg));
            }
          }
        } else if (e.moduleRef) {
          auto msIt = moduleSymbols_.find(e.funcName);
          if (msIt != moduleSymbols_.end() && msIt->second.isFunction) {
            for (const std::string &arg : msIt->second.signature.argTypes) {
              expectedTypes.push_back(typeFromArgTypename(arg));
            }
          }
        } else if (e.funcRef) {
          auto fnIt = funcsByName_.find(e.funcName);
          if (fnIt != funcsByName_.end()) {
            for (std::int32_t fid : fnIt->second) {
              const FunctionInfo &candidate =
                  program_.functions[static_cast<std::size_t>(fid)];
              if (candidate.sig.params.size() == callArity) {
                expectedTypes = candidate.sig.params;
                break;
              }
            }
          }
        }
        std::vector<ExprResult> args =
            parseArgs(p, expectedTypes.empty() ? nullptr : &expectedTypes);
        if (fatal_) {
          return ExprResult{};
        }
        if (e.usingRef) {
          auto ucIt = usingCallables_.find(e.usingName);
          if (ucIt == usingCallables_.end()) {
            return failExpr(
                appendDidYouMean("unknown using callable '" + e.usingName + "'",
                                 e.usingName, identifierCandidates()),
                p);
          }
          const UsingCallable &uc = ucIt->second;
          NativeSig sig =
              program_.nativeSigs[static_cast<std::size_t>(uc.sigIdx)];

          bool allowVariadic = sig.variadic && uc.kind == UsingCallable::Native;
          if (args.size() < sig.params.size() ||
              (!allowVariadic && args.size() != sig.params.size())) {
            return failExpr("no matching function '" + e.usingName + "' with " +
                                std::to_string(args.size()) + " argument(s)",
                            p);
          }
          if (uc.kind == UsingCallable::External) {

            for (std::size_t i = 0; i < args.size(); ++i) {
              const TypeRef *param = &sig.params[i];
              if (!paramCompatible(*param, args[i]) &&
                  !externCompatible(*param, args[i])) {
                return failExpr("no viable conversion for argument " +
                                    std::to_string(i + 1) + " of '" +
                                    e.usingName + "'",
                                p);
              }
              emitArgument(args[i], param);
            }
            emitCallExt(uc.targetName, args.size(), sig.ret);
            e = makeValue(sig.ret);
          } else if (uc.kind == UsingCallable::Module) {

            const ModuleSymbol &ms = moduleSymbols_[uc.targetName];
            for (std::size_t i = 0; i < args.size(); ++i) {
              const TypeRef *param = &sig.params[i];
              if (!paramCompatible(*param, args[i]) &&
                  !externCompatible(*param, args[i])) {
                return failExpr("no viable conversion for argument " +
                                    std::to_string(i + 1) + " of '" +
                                    e.usingName + "'",
                                p);
              }
              emitArgument(args[i], param);
            }
            emitCallModule(ms.moduleName, ms.symbolName,
                           static_cast<std::size_t>(sig.params.size()),
                           sig.ret);
            e = makeValue(sig.ret);
          } else {

            if (uc.varIdx < 0) {
              return failExpr("using callable '" + e.usingName +
                                  "' has no address variable",
                              p);
            }
            std::int32_t callSigIdx = uc.sigIdx;
            std::vector<TypeRef> extParams;
            if (allowVariadic && args.size() > sig.params.size()) {

              extParams = sig.params;
              for (std::size_t i = sig.params.size(); i < args.size(); ++i) {
                TypeRef t = args[i].type;
                if (t.kind == ValueKind::Float) {
                  t = TypeRef(ValueKind::Double);
                }
                extParams.push_back(t);
              }
              callSigIdx = findOrAddNativeSig(sig.ret, extParams, sig.conv,
                                              sig.namedParams);
            }
            LValue addrLv;
            addrLv.kind = LValue::Kind::Global;
            addrLv.index = uc.varIdx;
            emitLoad(addrLv);
            for (std::size_t i = 0; i < args.size(); ++i) {
              TypeRef promoted;
              const TypeRef *param = nullptr;
              if (i < sig.params.size()) {
                param = &sig.params[i];
                if (!paramCompatible(*param, args[i])) {
                  return failExpr("no viable conversion for argument " +
                                      std::to_string(i + 1) + " of '" +
                                      e.usingName + "'",
                                  p);
                }
              } else {
                promoted = extParams[i];
                param = &promoted;
              }
              emitArgument(args[i], param);
            }
            op(Op::CallNative);
            i32(callSigIdx);
            e = makeValue(sig.ret);
          }
        } else if (e.externalRef) {

          TypeRef ret;
          auto it = externals_.find(e.externalName);
          if (it != externals_.end()) {
            ret = typeFromArgTypename(it->second.reType);
          } else if (e.hasRetHint) {
            ret = e.funcRetHint;
          } else {
            ret = TypeRef(ValueKind::Void);
          }
          for (std::size_t i = 0; i < args.size(); ++i) {
            const TypeRef *param = nullptr;
            if (it != externals_.end() && i < it->second.argTypes.size()) {

              TypeRef declared = typeFromArgTypename(it->second.argTypes[i]);
              param = &declared;
              if (declared.kind != ValueKind::Void &&
                  !externCompatible(declared, args[i])) {
                return failExpr(
                    "no viable conversion from '" + typeName(args[i].type) +
                        "' to '" + it->second.argTypes[i] + "' for argument " +
                        std::to_string(i + 1) + " of '" + e.externalName + "'",
                    p);
              }
            }

            emitArgument(args[i], param, false);
          }
          emitCallExt(e.externalName, args.size(), ret);
          e = makeValue(ret);
        } else if (e.moduleRef) {

          auto msIt = moduleSymbols_.find(e.funcName);
          if (msIt == moduleSymbols_.end() || !msIt->second.isFunction) {
            return failExpr(
                "module function '" + e.funcName + "' is not visible", p);
          }
          const funcInfo &sig = msIt->second.signature;
          if (args.size() > sig.argTypes.size()) {
            return failExpr("too many arguments to module function '" +
                                e.funcName + "'",
                            p);
          }
          for (std::size_t i = 0; i < args.size(); ++i) {
            TypeRef declared = typeFromArgTypename(sig.argTypes[i]);
            if (declared.kind != ValueKind::Void &&
                !externCompatible(declared, args[i])) {
              return failExpr(
                  "no viable conversion from '" + typeName(args[i].type) +
                      "' to '" + sig.argTypes[i] + "' for argument " +
                      std::to_string(i + 1) + " of '" + e.funcName + "'",
                  p);
            }
            emitArgument(args[i], &declared);
          }

          for (std::size_t i = args.size(); i < sig.argTypes.size(); ++i) {
            std::int64_t def = i < sig.paramDefaults.size()
                                   ? sig.paramDefaults[i]
                                   : kNoParamDefault;
            emitPushConstIndex(
                addIntConstant(def == kNoParamDefault ? 0 : def));
          }
          TypeRef ret = typeFromArgTypename(sig.reType);
          emitCallModule(msIt->second.moduleName, msIt->second.symbolName,
                         sig.argTypes.size(), ret);
          e = makeValue(ret);
        } else {
          if (!e.funcRef) {
            return failExpr("called object is not a function", p);
          }
          std::int32_t fid =
              resolveFunction(e.funcName, e.hasRetHint, e.funcRetHint, args);
          if (fatal_) {
            return ExprResult{};
          }
          const FunctionInfo &callee =
              program_.functions[static_cast<std::size_t>(fid)];
          for (std::size_t i = 0; i < args.size(); ++i) {
            const TypeRef *param =
                i < callee.sig.params.size() ? &callee.sig.params[i] : nullptr;
            emitArgument(args[i], param);
          }
          for (std::size_t i = args.size(); i < callee.sig.params.size(); ++i) {
            emitDefaultArgument(callee, i);
          }
          emitCall(fid, callee.sig.params.size());
          e = makeValue(callee.sig.ret);
        }
      } else if (at("[", p)) {
        if (e.type.kind != ValueKind::Array &&
            e.type.kind != ValueKind::String && e.type.kind != ValueKind::Ptr) {
          return failExpr(
              "subscripted value is not an array, string or pointer", p);
        }
        ++p;
        if (e.type.kind == ValueKind::Array && e.type.arrayLength >= 0 &&
            isNumberToken(tok(p))) {
          std::int64_t index = parseInt64(tok(p));
          if (index < 0 || index >= e.type.arrayLength) {
            return failExpr("array index " + std::to_string(index) +
                                " is out of bounds for fixed array of length " +
                                std::to_string(e.type.arrayLength),
                            p);
          }
        }
        std::size_t baseStart = code_->size();
        asValue(e);
        ExprResult key = asValue(parseExpression(p));
        expect("]", p);
        if (fatal_) {
          return ExprResult{};
        }
        TypeRef elem = elementType(e.type);
        LValue lv;
        lv.kind = LValue::Kind::Index;
        lv.type = elem;
        lv.prefix = takePrefix(baseStart);
        e = makeLValue(elem, lv);
      } else if (at("<", p) && p + 1 < tokens_.size() &&
                 isTypeStart(tokens_[p + 1])) {
        std::size_t q = p + 1;
        TypeRef inner = parseType(q);
        if (fatal_) {
          return ExprResult{};
        }
        if (at(">", q) && !at("(", q + 1)) {
          p = q + 1;
          if (e.type.kind == ValueKind::String) {

            asValue(e);
            emitPushConstIndex(
                addStringConstant(typeName(TypeRef(ValueKind::String))));
            emitCallExt(castFuncNameFor(inner), 2, inner);
            e = makeValue(inner);
            continue;
          }
          std::size_t baseStart = code_->size();
          asValue(e);
          LValue lv;
          lv.kind = LValue::Kind::Deref;
          lv.type = inner;
          lv.prefix = takePrefix(baseStart);
          e = makeLValue(inner, lv);
        } else {
          break;
        }
      } else {
        break;
      }
    }
    return e;
  }

  bool canStartUnaryToken(const std::string &s) const {
    if (s.empty()) {
      return false;
    }
    if (isNumberToken(s) || s[0] == '#' || s == "*" || s == "&" || s == "!" ||
        s == "-" || s == "+" || s == "~" || s == "++" || s == "--" ||
        s == "(" || s == "new" || s == "sizeof" || s == "this" || s == "null" ||
        s == "true" || s == "false") {
      return true;
    }
    return std::isalpha(static_cast<unsigned char>(s[0])) != 0 || s[0] == '_';
  }

  bool looksLikeCTypeCast(std::size_t p) const {
    if (p >= end_ || tokens_[p] != "(" || p + 1 >= end_) {
      return false;
    }
    std::size_t q = p + 1;
    if (hasQualifiedType(q)) {
      q += 3;
    } else if (isTypeStart(tokens_[q])) {
      ++q;
    } else {
      return false;
    }
    int guard = 0;
    while (q < end_ && guard++ < 24) {
      if (hasQualifiedType(q)) {
        q += 3;
        continue;
      }
      const std::string &t = tokens_[q];
      if (t == "*" || t == "&" || t == "const" || t == "char" ||
          isPrimitiveKeyword(t) || structByName_.count(t) != 0 ||
          aliasByName_.count(t) != 0) {
        ++q;
        continue;
      }
      break;
    }
    return q < end_ && tokens_[q] == ")" && q + 1 < end_ &&
           canStartUnaryToken(tokens_[q + 1]);
  }

  ExprResult parseUnary(std::size_t &p) {
    if (fatal_) {
      return ExprResult{};
    }
    if (looksLikeCTypeCast(p)) {
      std::size_t q = p + 1;
      TypeRef target = parseType(q);
      expect(")", q);
      if (fatal_) {
        return ExprResult{};
      }
      p = q;
      ExprResult source = asValue(parseUnary(p));
      if (fatal_) {
        return ExprResult{};
      }
      std::size_t start = source.codeStart;
      if (isNumericKind(source.type.kind) && isNumericKind(target.kind)) {
        op(Op::NumCast);
      } else {
        op(Op::Cast);
      }
      typeOperand(target);
      ExprResult r = makeValue(target);
      r.codeStart = start;
      return r;
    }
    const std::string s = tok(p);
    if (fatal_) {
      return ExprResult{};
    }

    auto resolveCtor =
        [&](std::int32_t structId,
            const std::vector<ExprResult> &args) -> std::int32_t {
      if (structId < 0 ||
          static_cast<std::size_t>(structId) >= program_.structs.size()) {
        return -1;
      }
      const auto &ctors =
          program_.structs[static_cast<std::size_t>(structId)].ctorFuncs;
      std::int32_t best = -1;
      int bestScore = -1000000;
      for (std::int32_t id : ctors) {
        const FunctionInfo &fn =
            program_.functions[static_cast<std::size_t>(id)];
        if (args.size() > fn.sig.params.size() ||
            args.size() < static_cast<std::size_t>(minCallArgs(fn))) {
          continue;
        }
        int score = 0;
        bool ok = true;
        for (std::size_t i = 0; i < args.size(); ++i) {
          if (!valueCompatible(fn.sig.params[i], args[i].type)) {
            ok = false;
            break;
          }
          if (fn.sig.params[i] == args[i].type) {
            score += 2;
          }
        }
        if (ok && score > bestScore) {
          bestScore = score;
          best = id;
        }
      }
      return best;
    };

    if (s == "new") {

      ++p;
      if (!isTypeStart(tok(p))) {
        return failExpr("expected type after 'new'", p);
      }
      TypeRef t = parseType(p);
      if (fatal_) {
        return ExprResult{};
      }
      std::vector<ExprResult> init;
      std::int32_t ctorForArgs = -1;
      if (t.kind == ValueKind::Struct && t.structId >= 0) {

        ctorForArgs =
            program_.structs[static_cast<std::size_t>(t.structId)].ctorFunc;
      }
      if (at("(", p)) {
        const std::vector<TypeRef> *ctorParams = nullptr;
        if (ctorForArgs >= 0) {
          ctorParams =
              &program_.functions[static_cast<std::size_t>(ctorForArgs)]
                   .sig.params;
        }
        init = parseArgs(p, ctorParams);
      }
      if (fatal_) {
        return ExprResult{};
      }
      TypeRef ptrType(ValueKind::Ptr);
      ptrType.element = std::make_shared<TypeRef>(t);
      ptrType.structId = t.structId;

      if (t.kind == ValueKind::Struct && t.structId >= 0) {

        op(Op::NewStruct);
        i32(t.structId);
      } else {
        emitPushConstIndex(
            addIntConstant(static_cast<std::int64_t>(typeSize(t))));
        emitCallExt("__new", 1, TypeRef(ValueKind::Ptr));
      }

      std::int32_t ctor = -1;
      if (t.kind == ValueKind::Struct && t.structId >= 0) {
        ctor = resolveCtor(t.structId, init);
      }
      if (ctor >= 0) {
        const FunctionInfo &fn =
            program_.functions[static_cast<std::size_t>(ctor)];
        if (init.size() > fn.sig.params.size() ||
            init.size() < minCallArgs(fn)) {
          return failExpr("no matching constructor for '" + typeName(t) + "'",
                          p);
        }
        std::int32_t tmp = declareLocal("$new.ptr", ptrType);
        LValue ptrLv;
        ptrLv.kind = LValue::Kind::Local;
        ptrLv.index = tmp;
        ptrLv.type = ptrType;
        emitStore(ptrLv);
        emitLoad(ptrLv);
        for (std::size_t i = 0; i < init.size(); ++i) {
          emitArgument(init[i], &fn.sig.params[i]);
        }
        for (std::size_t i = init.size(); i < fn.sig.params.size(); ++i) {
          emitDefaultArgument(fn, i);
        }
        emitCall(ctor, fn.sig.params.size() + 1);
        if (fn.sig.ret.kind != ValueKind::Void) {
          op(Op::Pop);
        }
        emitLoad(ptrLv);
        return makeValue(ptrType);
      }
      if (init.empty()) {
        return makeValue(ptrType);
      }
      if (init.size() != 1) {
        return failExpr("new supports at most one initializer value", p);
      }

      std::int32_t tmp = declareLocal("$new.ptr", ptrType);
      LValue ptrLv;
      ptrLv.kind = LValue::Kind::Local;
      ptrLv.index = tmp;
      ptrLv.type = ptrType;
      emitStore(ptrLv);
      emitLoad(ptrLv);
      emitArgument(init[0], &t);
      op(Op::StoreDeref);
      typeOperand(t);
      emitLoad(ptrLv);
      return makeValue(ptrType);
    }
    if (s == "*") {

      ++p;
      std::size_t baseStart = code_->size();
      ExprResult target = parseUnary(p);
      if (fatal_) {
        return ExprResult{};
      }
      if (target.type.kind != ValueKind::Ptr ||
          target.type.element == nullptr) {
        return failExpr("cannot dereference non-pointer value", p);
      }

      if (target.lvalue && target.lv.kind == LValue::Kind::Local) {
        op(Op::PushLocalRaw);
        i32(target.lv.index);
      } else if (target.lvalue) {

        emitLoad(target.lv);
      } else {
        asValue(target);
      }
      TypeRef pointee = *target.type.element;
      LValue lv;
      lv.kind = LValue::Kind::Deref;
      lv.type = pointee;
      lv.prefix = takePrefix(baseStart);
      return makeLValue(pointee, lv);
    }
    if (s == "&") {
      ++p;

      if (!fatal_ && p < end_ && !at("(", p + 1)) {
        std::string fn = tok(p);
        if (p + 2 < end_ && at("::", p + 1)) {
          std::string qualified = fn + "::" + tok(p + 2);
          auto mit = moduleSymbols_.find(qualified);
          if (mit != moduleSymbols_.end() && mit->second.isFunction) {
            p += 2;
            op(Op::ModuleFunctionAddress);
            str(mit->second.moduleName);
            str(mit->second.symbolName);
            u8(mit->second.signature.callConv);
            return makeValue(TypeRef(ValueKind::Ptr));
          }
        }
        auto fit = funcsByName_.find(fn);
        if (fit != funcsByName_.end() && fit->second.size() == 1) {
          ++p;
          std::int32_t fid = fit->second[0];
          std::uint8_t conv =
              program_.functions[static_cast<std::size_t>(fid)].callConv;
          op(Op::FunctionAddress);
          i32(fid);
          u8(conv);
          return makeValue(TypeRef(ValueKind::Ptr));
        }
      }
      ExprResult target = parseUnary(p);
      if (fatal_) {
        return ExprResult{};
      }
      if (!target.lvalue) {
        return failExpr("cannot take the address of an rvalue", p);
      }
      emitAddressOf(target.lv);
      TypeRef ptrType(ValueKind::Ptr);
      ptrType.element = std::make_shared<TypeRef>(target.type);
      ptrType.structId = target.type.structId;
      return makeValue(ptrType);
    }
    if (s == "!" || s == "-" || s == "~" || s == "++" || s == "--") {
      ++p;
      if (s == "++" || s == "--") {
        ExprResult target = parseUnary(p);
        if (fatal_) {
          return ExprResult{};
        }
        if (!target.lvalue) {
          return failExpr("expression is not assignable", p);
        }
        emitStorePrefix(target.lv);
        emitLoad(target.lv);
        emitPushConstIndex(addIntConstant(1));
        emitTypedBin(s == "++" ? BinOp::Add : BinOp::Sub, target.type,
                     target.type);
        emitStore(target.lv);
        emitLoad(target.lv);
        return makeValue(target.type);
      }
      ExprResult r = asValue(parseUnary(p));
      if (fatal_) {
        return ExprResult{};
      }
      emitUn(s == "!" ? UnOp::Not : (s == "~" ? UnOp::BitNot : UnOp::Neg));
      return makeValue(s == "!" ? TypeRef(ValueKind::Bool) : r.type);
    }
    return parsePostfix(p);
  }

  bool tryOperatorOverload(const std::string &op, const TypeRef &lt,
                           const TypeRef &rt, ExprResult &out) {
    std::int32_t sid = -1;
    if (lt.kind == ValueKind::Struct && lt.structId >= 0) {
      sid = lt.structId;
    } else if (rt.kind == ValueKind::Struct && rt.structId >= 0) {
      sid = rt.structId;
    }
    if (sid < 0 || static_cast<std::size_t>(sid) >= program_.structs.size()) {
      return false;
    }
    const auto &ops = program_.structs[static_cast<std::size_t>(sid)].operators;
    auto it = ops.find("operator" + op);
    if (it == ops.end()) {
      return false;
    }
    const FunctionInfo &fn =
        program_.functions[static_cast<std::size_t>(it->second)];
    emitCall(it->second, 2);
    out = makeValue(fn.sig.ret);
    return true;
  }

  ExprResult parseMultiplicative(std::size_t &p) {
    ExprResult left = parseUnary(p);
    while (!fatal_ && (at("*", p) || at("/", p) || at("%", p))) {
      std::string s = tok(p++);
      TypeRef lt = asValue(left).type;
      ExprResult right = asValue(parseUnary(p));
      if (fatal_) {
        return ExprResult{};
      }
      ExprResult overloaded;
      if (tryOperatorOverload(s, lt, right.type, overloaded)) {
        left = overloaded;
        continue;
      }
      emitTypedBin(binOpFor(s), lt, right.type);
      left = makeValue(resultType(lt, right.type, s));
    }
    return left;
  }

  ExprResult parseAdditive(std::size_t &p) {
    ExprResult left = parseMultiplicative(p);
    while (!fatal_ && (at("+", p) || at("-", p))) {
      std::string s = tok(p++);
      TypeRef lt = asValue(left).type;
      ExprResult right = asValue(parseMultiplicative(p));
      if (fatal_) {
        return ExprResult{};
      }
      const TypeRef rt = right.type;
      ExprResult overloaded;
      if (tryOperatorOverload(s, lt, rt, overloaded)) {
        left = overloaded;
        continue;
      }
      if (s == "+" && wideStringMix(lt, rt, p)) {
        return ExprResult{};
      }

      if (s == "+" && lt.kind == ValueKind::Ptr && isNumericKind(rt.kind) &&
          left.stringLiteral) {
        emitBin(BinOp::Add);
        left = makeValue(TypeRef(ValueKind::String));
        continue;
      }
      if (s == "+" && lt.kind == ValueKind::Ptr && isWideStringType(lt) &&
          (rt.kind == ValueKind::WChar || rt.kind == ValueKind::UShort)) {

        emitTypedBin(binOpFor(s), lt, rt);
        left = makeValue(lt);
      } else if (lt.kind == ValueKind::Ptr && isNumericKind(rt.kind) &&
                 (s == "+" || s == "-")) {

        std::int64_t stride = pointerStride(lt);
        if (stride != 1) {
          emitPushConstIndex(addIntConstant(stride));
          emitTypedBin(BinOp::Mul, TypeRef(ValueKind::Int), rt);
        }
        emitTypedBin(s == "+" ? BinOp::Add : BinOp::Sub,
                     TypeRef(ValueKind::Int), TypeRef(ValueKind::Int));
        left = makeValue(lt);
      } else if (s == "-" && lt.kind == ValueKind::Ptr &&
                 rt.kind == ValueKind::Ptr) {

        std::int64_t stride = pointerStride(lt);
        emitTypedBin(BinOp::Sub, TypeRef(ValueKind::Int),
                     TypeRef(ValueKind::Int));
        if (stride != 1) {
          emitPushConstIndex(addIntConstant(stride));
          emitTypedBin(BinOp::Div, TypeRef(ValueKind::Int),
                       TypeRef(ValueKind::Int));
        }
        left = makeValue(TypeRef(ValueKind::Int));
      } else {
        emitTypedBin(binOpFor(s), lt, rt);
        left = makeValue(resultType(lt, rt, s));
      }
    }
    return left;
  }

  ExprResult parseRelational(std::size_t &p) {
    ExprResult left = parseAdditive(p);
    while (!fatal_ &&
           (at("<", p) || at("<=", p) || at(">", p) || at(">=", p))) {
      std::string s = tok(p++);
      TypeRef lt = asValue(left).type;
      TypeRef rt = asValue(parseAdditive(p)).type;
      if (fatal_) {
        return ExprResult{};
      }
      emitTypedBin(binOpFor(s), lt, rt);
      left = makeValue(TypeRef(ValueKind::Bool));
    }
    return left;
  }

  ExprResult parseEquality(std::size_t &p) {
    ExprResult left = parseRelational(p);
    while (!fatal_ && (at("==", p) || at("!=", p))) {
      std::string s = tok(p++);
      TypeRef lt = asValue(left).type;
      TypeRef rt = asValue(parseRelational(p)).type;
      if (fatal_) {
        return ExprResult{};
      }
      emitTypedBin(binOpFor(s), lt, rt);
      left = makeValue(TypeRef(ValueKind::Bool));
    }
    return left;
  }

  ExprResult parseBitwise(std::size_t &p) {
    ExprResult left = parseEquality(p);
    while (!fatal_ && (at("&", p) || at("|", p) || at("^", p) || at("<<", p) ||
                       at(">>", p))) {
      std::string s = tok(p++);
      TypeRef lt = asValue(left).type;
      ExprResult right = asValue(parseEquality(p));
      if (fatal_) {
        return ExprResult{};
      }
      emitBin(binOpFor(s));
      left = makeValue(resultType(lt, right.type, s));
    }
    return left;
  }

  ExprResult parseLogicalAnd(std::size_t &p) {
    ExprResult left = parseBitwise(p);
    while (!fatal_ && at("&&", p)) {
      ++p;
      asValue(left);
      op(Op::Dup);
      std::size_t toFalse = markJump(Op::Jz);
      ExprResult right = asValue(parseBitwise(p));
      if (fatal_) {
        return ExprResult{};
      }
      emitBin(BinOp::And);
      std::size_t toEnd = markJump(Op::Jmp);
      patchJump(toFalse, code_->size());
      op(Op::Pop);
      emitPushConstIndex(addIntConstant(0));
      patchJump(toEnd, code_->size());
      left = makeValue(TypeRef(ValueKind::Bool));
    }
    return left;
  }

  ExprResult parseLogicalOr(std::size_t &p) {
    ExprResult left = parseLogicalAnd(p);
    while (!fatal_ && at("||", p)) {
      ++p;
      asValue(left);
      op(Op::Dup);
      std::size_t toTrue = markJump(Op::Jnz);
      ExprResult right = asValue(parseLogicalAnd(p));
      if (fatal_) {
        return ExprResult{};
      }
      emitBin(BinOp::Or);
      std::size_t toEnd = markJump(Op::Jmp);
      patchJump(toTrue, code_->size());
      op(Op::Pop);
      emitPushConstIndex(addIntConstant(1));
      patchJump(toEnd, code_->size());
      left = makeValue(TypeRef(ValueKind::Bool));
    }
    return left;
  }

  ExprResult parseTernary(std::size_t &p) {
    ExprResult cond = parseLogicalOr(p);
    if (fatal_ || !at("?", p)) {
      return cond;
    }
    ++p;
    asValue(cond);
    std::size_t elseJump = markJump(Op::Jz);
    ExprResult tv = asValue(parseAssignment(p));
    if (fatal_) {
      return ExprResult{};
    }
    expect(":", p);
    if (fatal_) {
      return ExprResult{};
    }
    std::size_t endJump = markJump(Op::Jmp);
    std::size_t falseStart = code_->size();
    ExprResult fv = asValue(parseAssignment(p));
    if (fatal_) {
      return ExprResult{};
    }
    std::vector<std::uint8_t> falseCode = takePrefix(falseStart);
    patchJump(endJump, code_->size() + falseCode.size());
    patchJump(elseJump, code_->size());
    code_->insert(code_->end(), falseCode.begin(), falseCode.end());
    TypeRef result = tv.type;
    if (!(result == fv.type)) {
      if (isNumericKind(tv.type.kind) && isNumericKind(fv.type.kind)) {
        result = resultType(tv.type, fv.type, "+");
      } else if (tv.type.kind == ValueKind::Ptr &&
                 fv.type.kind == ValueKind::Ptr) {
        result = TypeRef(ValueKind::Ptr);
      } else {
        return failExpr(
            "incompatible operand types in conditional expression ('" +
                typeName(tv.type) + "' and '" + typeName(fv.type) + "')",
            p);
      }
    }
    return makeValue(result);
  }

  bool parseAggregateInit(const LValue &lv, const TypeRef &type,
                          std::size_t &p) {
    if (type.kind == ValueKind::Struct && at("{", p)) {
      ensureStructLayout(type.structId);
      if (fatal_) {
        return true;
      }
      expect("{", p);
      emitAddressOf(lv);
      const StructInfo &info =
          program_.structs[static_cast<std::size_t>(type.structId)];
      std::size_t index = 0;
      while (!at("}", p) && !fatal_) {
        if (index >= info.fields.size()) {
          fail("too many initializers for '" + typeName(type) + "'", p);
          return true;
        }
        const FieldInfo &fi = info.fields[index];
        if (isInlineAggregate(fi.type) && !fi.isBitfield && at("{", p)) {

          std::size_t addrStart = code_->size();
          op(Op::Dup);
          op(Op::FieldAddress);
          u32(fi.offset);
          LValue sub;
          sub.kind = LValue::Kind::Deref;
          sub.type = fi.type;
          sub.prefix = takePrefix(addrStart);
          parseAggregateInit(sub, fi.type, p);
          if (fatal_) {
            return true;
          }
        } else {
          op(Op::Dup);
          ExprResult value = asValue(parseExpression(p));
          if (fatal_) {
            return true;
          }
          if (!valueCompatible(fi.type, value.type)) {
            fail("cannot initialize field '" + fi.name + "' with '" +
                     typeName(value.type) + "'",
                 p);
            return true;
          }
          convertStreamedValue(value, fi.type);
          op(Op::FieldStore);
          typeOperand(fi.type);
          u32(fi.offset);
        }
        ++index;
        if (!at(",", p)) {
          break;
        }
        ++p;
      }
      expect("}", p);
      op(Op::Pop);
      return true;
    }
    if (type.kind == ValueKind::Array && type.arrayLength < 0 && at("{", p)) {
      ExprResult value = parseArrayLiteral(p, &type);
      if (fatal_) {
        return true;
      }
      convertStreamedValue(value, type);
      emitCloneValue(type);
      emitStore(lv);
      return true;
    }
    if (type.kind == ValueKind::Array && type.arrayLength >= 0 && at("{", p)) {

      expect("{", p);
      emitAddressOf(lv);
      if (!type.element) {
        return true;
      }
      const TypeRef &elem = *type.element;
      std::int64_t index = 0;
      while (!at("}", p) && !fatal_) {
        if (index >= type.arrayLength) {
          fail("too many initializers for '" + typeName(type) + "'", p);
          return true;
        }
        if (isInlineAggregate(elem) && at("{", p)) {

          std::size_t addrStart = code_->size();
          op(Op::Dup);
          emitPushConstIndex(addIntConstant(index));
          op(Op::IndexAddress);
          typeOperand(elem);
          LValue sub;
          sub.kind = LValue::Kind::Deref;
          sub.type = elem;
          sub.prefix = takePrefix(addrStart);
          parseAggregateInit(sub, elem, p);
          if (fatal_) {
            return true;
          }
        } else {
          op(Op::Dup);
          emitPushConstIndex(addIntConstant(index));
          ExprResult value = asValue(parseExpression(p));
          if (fatal_) {
            return true;
          }
          if (!valueCompatible(elem, value.type)) {
            fail("cannot initialize element " + std::to_string(index) +
                     " of '" + typeName(type) + "' with '" +
                     typeName(value.type) + "'",
                 p);
            return true;
          }
          convertStreamedValue(value, elem);
          op(Op::IndexStore);
          typeOperand(elem);
        }
        ++index;
        if (!at(",", p)) {
          break;
        }
        ++p;
      }
      expect("}", p);
      op(Op::Pop);
      return true;
    }
    return false;
  }

  ExprResult parseAssignment(std::size_t &p) {
    ExprResult left = parseTernary(p);
    if (fatal_) {
      return left;
    }
    const std::string s = tok(p);
    if (fatal_) {
      return ExprResult{};
    }
    if (s == "=" || s == "+=" || s == "-=" || s == "*=" || s == "/=" ||
        s == "%=" || s == "&=" || s == "|=" || s == "^=" || s == "<<=" ||
        s == ">>=") {
      ++p;
      if (!left.lvalue) {
        return failExpr("expression is not assignable", p - 1);
      }
      if (s == "=" && at("{", p) &&
          (left.type.kind == ValueKind::Struct ||
           left.type.kind == ValueKind::Array)) {
        parseAggregateInit(left.lv, left.type, p);
        if (fatal_) {
          return ExprResult{};
        }
        emitLoad(left.lv);
        return makeValue(left.type);
      }

      if (s == "=" && left.type.kind == ValueKind::Array &&
          left.type.arrayLength >= 0) {
        return failExpr("cannot assign to fixed-size array '" +
                            typeName(left.type) + "'",
                        p - 1);
      }
      if (s == "=") {
        const std::size_t rhsStart = code_->size();
        emitStorePrefix(left.lv);
        ExprResult rhs = asValue(parseAssignment(p));
        if (fatal_) {
          return ExprResult{};
        }
        if (!valueCompatible(left.type, rhs.type)) {
          return failExpr("cannot assign '" + typeName(rhs.type) + "' to '" +
                              typeName(left.type) + "'",
                          p);
        }
        convertStreamedValue(rhs, left.type);
        if (left.type.kind == ValueKind::String &&
            left.lv.kind == LValue::Kind::Local) {
          std::vector<std::uint8_t> rhsCode = takePrefix(rhsStart);
          std::vector<std::vector<std::uint8_t>> operands;
          if (rewriteSelfStringAppend(rhsCode, left.lv.index, operands)) {

            for (const auto &operand : operands) {
              code_->insert(code_->end(), operand.begin(), operand.end());
              op(Op::StringAppend);
              i32(left.lv.index);
            }
            emitLoad(left.lv);
            return makeValue(left.type);
          }
          code_->insert(code_->end(), rhsCode.begin(), rhsCode.end());
        }
        if (left.type.kind == ValueKind::Array ||
            left.type.kind == ValueKind::Struct) {
          emitCloneValue(left.type);
        }
        emitStore(left.lv);
        emitLoad(left.lv);
        return makeValue(left.type);
      }

      if (s == "+=" && left.type.kind == ValueKind::String &&
          left.lv.kind == LValue::Kind::Local) {
        ExprResult rhs = asValue(parseAssignment(p));
        if (fatal_) {
          return ExprResult{};
        }
        if (!valueCompatible(left.type, rhs.type)) {
          return failExpr("cannot assign '" + typeName(rhs.type) + "' to '" +
                              typeName(left.type) + "'",
                          p);
        }
        convertStreamedValue(rhs, left.type);
        op(Op::StringAppend);
        i32(left.lv.index);
        emitLoad(left.lv);
        return makeValue(left.type);
      }
      emitStorePrefix(left.lv);
      emitLoad(left.lv);
      ExprResult rhs = asValue(parseAssignment(p));
      if (fatal_) {
        return ExprResult{};
      }
      if (!valueCompatible(left.type, rhs.type)) {
        return failExpr("cannot assign '" + typeName(rhs.type) + "' to '" +
                            typeName(left.type) + "'",
                        p);
      }
      if (binOpFor(s) == BinOp::Add && wideStringMix(left.type, rhs.type, p)) {
        return ExprResult{};
      }
      emitTypedBin(binOpFor(s), left.type, rhs.type);
      if (isNumericKind(left.type.kind) && isNumericKind(rhs.type.kind)) {

        ExprResult result = rhs;
        result.type = TypeRef(ValueKind::Int);
        result.codeStart = code_->size();
        convertStreamedValue(result, left.type);
      }
      emitStore(left.lv);
      emitLoad(left.lv);
      return makeValue(left.type);
    }
    return left;
  }

  ExprResult parseExpression(std::size_t &p) { return parseAssignment(p); }

  void emitDefaultValue(const TypeRef &t) {
    if (t.kind == ValueKind::Struct) {
      op(Op::AllocStruct);
      i32(t.structId);
    } else if (t.kind == ValueKind::Array) {
      TypeRef element =
          t.element != nullptr ? *t.element : TypeRef(ValueKind::Void);
      std::uint8_t count =
          t.arrayLength >= 0 ? static_cast<std::uint8_t>(t.arrayLength) : 0;
      op(t.arrayLength >= 0 ? Op::MakeFixedArray : Op::MakeArray);
      u8(count);
      typeOperand(element);
    } else {
      emitDefault(t);
    }
  }

  void parseLet(std::size_t &p) {
    ++p;
    expect("<", p);
    TypeRef t = parseType(p);
    expect(">", p);
    if (fatal_) {
      return;
    }
    while (!fatal_) {
      std::string name = tok(p++);
      if (fatal_) {
        return;
      }
      std::int32_t local = declareLocal(name, t);
      LValue lv;
      lv.kind = LValue::Kind::Local;
      lv.index = local;
      lv.type = t;
      if (at("(", p) && t.kind == ValueKind::Struct) {
        std::int32_t ctor =
            t.structId >= 0 && static_cast<std::size_t>(t.structId) <
                                   program_.structs.size()
                ? program_.structs[static_cast<std::size_t>(t.structId)]
                      .ctorFunc
                : -1;
        if (ctor < 0) {
          fail("no matching constructor for '" + typeName(t) + "'", p);
          return;
        }
        const FunctionInfo &fn =
            program_.functions[static_cast<std::size_t>(ctor)];
        std::vector<ExprResult> init = parseArgs(p, &fn.sig.params);
        if (fatal_) {
          return;
        }
        emitDefaultValue(t);
        emitStore(lv);
        emitCtorCall(local, t, init);
      } else if (at("=", p)) {
        ++p;
        if (at("{", p) &&
            (t.kind == ValueKind::Struct || t.kind == ValueKind::Array)) {
          emitDefaultValue(t);
          emitStore(lv);
          parseAggregateInit(lv, t, p);
        } else {
          ExprResult value = asValue(parseExpression(p));
          if (fatal_) {
            return;
          }
          if (!valueCompatible(t, value.type)) {
            fail("cannot initialize variable of type '" + typeName(t) +
                     "' with value of type '" + typeName(value.type) + "'",
                 p);
            return;
          }
          convertStreamedValue(value, t);
          if (t.kind == ValueKind::Array || t.kind == ValueKind::Struct) {
            emitCloneValue(t);
          }
          emitStore(lv);
        }
      } else {
        emitDefaultValue(t);
        emitStore(lv);
        if (t.kind == ValueKind::Struct && t.structId >= 0 &&
            static_cast<std::size_t>(t.structId) < program_.structs.size()) {
          std::int32_t ctor =
              program_.structs[static_cast<std::size_t>(t.structId)].ctorFunc;
          if (ctor >= 0) {
            const FunctionInfo &fn =
                program_.functions[static_cast<std::size_t>(ctor)];
            if (minCallArgs(fn) != 0) {
              fail("no matching constructor for '" + typeName(t) + "'", p);
              return;
            }
            emitCtorCall(local, t, {});
          }
        }
      }
      if (fatal_) {
        return;
      }
      if (at(",", p)) {
        ++p;
        continue;
      }
      break;
    }
    expect(";", p);
  }

  void parseReturn(std::size_t &p) {
    ++p;
    if (at(";", p)) {
      ++p;
      if (currentReturnType_.kind != ValueKind::Void) {
        fail("non-void function must return a value", p);
        return;
      }
      emitAllLocalDestructors();
      op(Op::Return);
      u8(0);
      return;
    }
    std::size_t nrvoStart = code_->size();
    ExprResult r = asValue(parseExpression(p));
    expect(";", p);
    if (fatal_) {
      return;
    }
    if (currentReturnType_.kind == ValueKind::Void) {
      fail("void function cannot return a value", p);
      return;
    }
    if (!valueCompatible(currentReturnType_, r.type)) {
      fail("return value type '" + typeName(r.type) +
               "' does not match function return type '" +
               typeName(currentReturnType_) + "'",
           p);
      return;
    }
    convertStreamedValue(r, currentReturnType_);

    std::int32_t nrvoLocal = -1;
    if (r.type.kind == ValueKind::Struct && r.type.structId >= 0) {
      std::vector<std::uint8_t> slice(
          code_->begin() + static_cast<std::ptrdiff_t>(nrvoStart),
          code_->end());
      std::vector<OptInsn> emitted = decodeInsns(slice);
      if (emitted.size() == 1 && (emitted[0].op == Op::PushLocal ||
                                  emitted[0].op == Op::PushLocalRaw)) {
        std::int32_t idx = readI32(slice, emitted[0].pos + 1);
        if (idx >= 0 && static_cast<std::size_t>(idx) < locals_.size() &&
            locals_[static_cast<std::size_t>(idx)].kind == ValueKind::Struct &&
            locals_[static_cast<std::size_t>(idx)].structId ==
                r.type.structId) {
          nrvoLocal = idx;
        }
      }
    }

    if ((currentReturnType_.kind == ValueKind::Struct ||
         currentReturnType_.kind == ValueKind::Array) &&
        nrvoLocal < 0) {
      emitCloneValue(currentReturnType_);
    }
    emitAllLocalDestructors(nrvoLocal);
    op(Op::Return);
    u8(r.producesValue ? 1 : 0);
  }

  void parseIf(std::size_t &p) {
    ++p;
    enterScope();
    expect("(", p);
    asValue(parseExpression(p));
    expect(")", p);
    if (fatal_) {
      leaveScope();
      return;
    }
    std::size_t jumpElse = markJump(Op::Jz);
    parseStatement(p);
    if (at("else", p)) {
      ++p;
      std::size_t jumpEnd = markJump(Op::Jmp);
      patchJump(jumpElse, code_->size());
      parseStatement(p);
      patchJump(jumpEnd, code_->size());
    } else {
      patchJump(jumpElse, code_->size());
    }
    leaveScope();
  }

  void parseWhile(std::size_t &p) {
    ++p;
    enterScope();
    loops_.push_back({});
    std::size_t condStart = code_->size();
    expect("(", p);
    asValue(parseExpression(p));
    expect(")", p);
    if (fatal_) {
      loops_.pop_back();
      leaveScope();
      return;
    }
    std::size_t exitJump = markJump(Op::Jz);
    parseStatement(p);
    std::size_t stepStart = code_->size();
    std::size_t backJump = markJump(Op::Jmp);
    patchJump(backJump, condStart);
    patchJump(exitJump, code_->size());
    LoopContext ctx = loops_.back();
    loops_.pop_back();
    for (std::size_t patch : ctx.breaks) {
      patchJump(patch, code_->size());
    }
    for (std::size_t patch : ctx.continues) {
      patchJump(patch, stepStart);
    }
    leaveScope();
  }

  TypeRef parseArraySuffix(TypeRef base, std::size_t &p) {
    while (at("[", p) && !fatal_) {
      std::int64_t length = -1;
      if (at("]", p + 1)) {
        ++p;
        if (at("]", p)) {
          ++p;
        }
      } else {
        std::size_t q = p + 1;
        std::string lengthText = tok(q);
        if (!isNumberToken(lengthText)) {
          fail("expected integer constant in array type", q);
          return TypeRef{};
        }
        length = parseInt64(lengthText);
        ++q;
        expect("]", q);
        p = q;
      }
      TypeRef arr = TypeRef::arrayOf(base);
      arr.arrayLength = length;
      base = arr;
    }
    return base;
  }

  bool isCtorInitType(const TypeRef &t) const {
    if (t.kind == ValueKind::String) {
      return true;
    }
    if (t.kind == ValueKind::Array) {
      return t.arrayLength < 0;
    }
    if (t.kind == ValueKind::Ptr) {
      return t.element != nullptr && t.element->kind == ValueKind::WChar;
    }
    return false;
  }

  bool emitCtorInit(const std::vector<ExprResult> &init, const TypeRef &type,
                    std::size_t where, ExprResult &value) {
    const bool wideStr = type.kind == ValueKind::Ptr &&
                         type.element != nullptr &&
                         type.element->kind == ValueKind::WChar;
    const std::string tn = wideStr ? std::string("wstring") : typeName(type);
    if (type.kind == ValueKind::String) {
      if (init.empty()) {
        emitDefaultValue(type);
      } else if (init.size() == 1 && init[0].type.kind == ValueKind::String) {

        emitArgument(init[0], nullptr);
        emitCallExt("string", 1, type);
      } else if (init.size() == 1 && init[0].type.kind == ValueKind::Ptr &&
                 (init[0].type.element == nullptr ||
                  init[0].type.element->kind == ValueKind::Byte ||
                  init[0].type.element->kind == ValueKind::UByte ||
                  init[0].type.element->kind == ValueKind::Void)) {

        emitArgument(init[0], nullptr);
        emitCallExt("string", 1, type);
      } else if (init.size() == 1 && init[0].type.kind == ValueKind::Array &&
                 init[0].type.arrayLength >= 0 &&
                 init[0].type.element != nullptr &&
                 (init[0].type.element->kind == ValueKind::Byte ||
                  init[0].type.element->kind == ValueKind::UByte)) {

        emitArgument(init[0], nullptr);
        emitCallExt("string", 1, type);
      } else if (init.size() == 2 && isNumericKind(init[0].type.kind) &&
                 isNumericKind(init[1].type.kind)) {

        emitArgument(init[0], nullptr);
        emitArgument(init[1], nullptr);
        emitCallExt("string", 2, type);
      } else {
        fail("no matching constructor for '" + tn + "'", where);
        return false;
      }
    } else if (wideStr) {
      if (init.empty()) {
        emitDefaultValue(type);
      } else if (init.size() == 1 &&
                 ((init[0].type.kind == ValueKind::Ptr &&
                   init[0].type.element != nullptr &&
                   init[0].type.element->kind == ValueKind::WChar) ||
                  init[0].type.kind == ValueKind::WideString)) {

        emitArgument(init[0], nullptr);
        emitPushConstIndex(addStringConstant("wchar_t*"));
        emitCallExt("__wstr_copy", 2, type);
      } else {
        fail("no matching constructor for '" + tn + "'", where);
        return false;
      }
    } else if (type.kind == ValueKind::Array) {
      if (init.empty()) {
        emitDefaultValue(type);
      } else if (init.size() == 1 && init[0].type.kind == ValueKind::Array &&
                 type.element != nullptr && init[0].type.element != nullptr &&
                 valueCompatible(*type.element, *init[0].type.element)) {

        emitArgument(init[0], nullptr);
      } else if (init.size() == 2 && init[0].type.kind == ValueKind::Ptr &&
                 isNumericKind(init[1].type.kind)) {

        emitArgument(init[0], nullptr);
        emitArgument(init[1], nullptr);
        emitPushConstIndex(addIntConstant(
            type.element != nullptr
                ? static_cast<std::int64_t>(typeSize(*type.element))
                : 1));
        emitCallExt("__vec_from_raw", 3, type);
      } else {
        fail("no matching constructor for '" + tn + "'", where);
        return false;
      }
    } else {
      fail("no matching constructor for '" + tn + "'", where);
      return false;
    }
    value = makeValue(type);
    return true;
  }

  void parseCppDeclaration(std::size_t &p, const TypeRef &type,
                           const std::string &firstName, bool isConst = false,
                           bool isStatic = false) {
    std::string name = firstName;
    TypeRef currentType = parseArraySuffix(type, p);
    if (fatal_) {
      return;
    }
    const bool oldSuppress = suppressConstCheck_;
    while (!fatal_) {
      std::int32_t local = declareLocal(name, currentType);
      if (isConst) {
        constLocals_.insert(local);
      }
      std::size_t staticSkip = static_cast<std::size_t>(-1);
      std::int32_t guardIndex = -1;
      if (isStatic) {
        const std::string suffix =
            std::to_string(currentFunctionId_) + "." + std::to_string(local);
        std::int32_t slot = addHiddenGlobal("@static." + suffix, currentType);
        guardIndex =
            addHiddenGlobal("@static.init." + suffix, TypeRef(ValueKind::Bool));
        staticLocalGlobal_[static_cast<std::size_t>(local)] = slot;
        staticLocalGuard_[static_cast<std::size_t>(local)] = guardIndex;
        staticSkip = beginStaticInit(guardIndex);
      }
      LValue lv = localLValue(local, currentType);
      suppressConstCheck_ = true;
      if (at("(", p) && currentType.kind == ValueKind::Struct) {

        const std::vector<TypeRef> *ctorParams = nullptr;
        std::int32_t hintCtor =
            currentType.structId >= 0 &&
                    static_cast<std::size_t>(currentType.structId) <
                        program_.structs.size()
                ? program_
                      .structs[static_cast<std::size_t>(currentType.structId)]
                      .ctorFunc
                : -1;
        if (hintCtor >= 0) {
          ctorParams = &program_.functions[static_cast<std::size_t>(hintCtor)]
                            .sig.params;
        }
        std::vector<ExprResult> init = parseArgs(p, ctorParams);
        if (fatal_) {
          break;
        }
        std::int32_t ctor = resolveCtorOverload(currentType.structId, init);
        if (ctor < 0) {
          fail("no matching constructor for '" + typeName(currentType) + "'",
               p);
          break;
        }
        emitDefaultValue(currentType);
        emitStore(lv);
        emitCtorCall(lv, currentType, init, ctor);
      } else if (at("(", p) && isCtorInitType(currentType)) {

        std::vector<ExprResult> init = parseArgs(p, nullptr);
        if (fatal_) {
          break;
        }
        ExprResult ctorValue;
        if (!emitCtorInit(init, currentType, p, ctorValue)) {
          break;
        }
        if (currentType.kind == ValueKind::Array) {

          emitCloneValue(currentType);
        }
        emitStore(lv);
      } else if (at("=", p)) {
        ++p;
        if (at("{", p) && (currentType.kind == ValueKind::Struct ||
                           currentType.kind == ValueKind::Array)) {
          emitDefaultValue(currentType);
          emitStore(lv);
          parseAggregateInit(lv, currentType, p);
        } else {
          ExprResult value = asValue(parseExpression(p));
          if (fatal_) {
            break;
          }
          if (!valueCompatible(currentType, value.type)) {
            fail("cannot initialize variable of type '" +
                     typeName(currentType) + "' with value of type '" +
                     typeName(value.type) + "'",
                 p);
            break;
          }
          convertStreamedValue(value, currentType);
          if (currentType.kind == ValueKind::Array ||
              currentType.kind == ValueKind::Struct) {
            emitCloneValue(currentType);
          }
          emitStore(lv);
        }
      } else {
        emitDefaultValue(currentType);
        emitStore(lv);
        if (currentType.kind == ValueKind::Struct &&
            currentType.structId >= 0 &&
            static_cast<std::size_t>(currentType.structId) <
                program_.structs.size()) {
          const auto &ctors =
              program_.structs[static_cast<std::size_t>(currentType.structId)]
                  .ctorFuncs;
          if (!ctors.empty()) {
            std::int32_t ctor = resolveCtorOverload(currentType.structId, {});
            if (ctor < 0) {
              fail("no matching constructor for '" + typeName(currentType) +
                       "'",
                   p);
              break;
            }
            emitCtorCall(lv, currentType, {}, ctor);
          }
        }
      }
      if (isStatic) {
        finishStaticInit(staticSkip, guardIndex);
      }
      suppressConstCheck_ = oldSuppress;
      if (fatal_) {
        break;
      }
      if (at(",", p)) {
        ++p;
        name = tok(p++);
        if (fatal_) {
          break;
        }
        currentType = parseArraySuffix(type, p);
        continue;
      }
      break;
    }
    suppressConstCheck_ = oldSuppress;
    expect(";", p);
  }

  void parseFor(std::size_t &p) {
    ++p;
    expect("(", p);
    if (fatal_) {
      return;
    }
    enterScope();

    std::size_t cursor = p;
    bool isRange = false;
    std::string elementName;
    TypeRef declaredType;
    if (isTypeStart(tok(cursor))) {
      declaredType = parseType(cursor);
      if (!fatal_) {
        elementName = tok(cursor++);
        if (at(":", cursor)) {
          isRange = true;
        }
      }
    }

    if (isRange) {
      p = cursor;
      ++p;
      ExprResult range = asValue(parseExpression(p));
      expect(")", p);
      if (fatal_) {
        leaveScope();
        return;
      }
      bool isNumericRange = isNumericKind(range.type.kind);
      const bool rangeIsWideString =
          range.type.kind == ValueKind::Ptr && range.type.element &&
          range.type.element->kind == ValueKind::WChar;
      if (!isNumericRange && range.type.kind != ValueKind::Array &&
          range.type.kind != ValueKind::String && !rangeIsWideString) {
        fail("cannot build range expression of type '" + typeName(range.type) +
                 "'",
             p - 1);
        leaveScope();
        return;
      }
      bool byReference = declaredType.reference;
      TypeRef declaredValue = declaredType;
      declaredValue.reference = false;
      if (byReference && isNumericRange) {
        fail("cannot bind a reference to an integer range", p);
        leaveScope();
        return;
      }
      TypeRef elementTypeValue =
          isNumericRange ? TypeRef(ValueKind::Int) : elementType(range.type);
      if (declaredValue.kind != ValueKind::Void) {
        if (isNumericRange && !isNumericKind(declaredValue.kind)) {
          fail("range element must be numeric, got '" +
                   typeName(declaredValue) + "'",
               p);
          leaveScope();
          return;
        }
        if (!isNumericRange && byReference &&
            declaredValue != elementTypeValue) {
          fail("cannot bind '" + typeName(declaredType) + "' to element '" +
                   typeName(elementTypeValue) + "'",
               p);
          leaveScope();
          return;
        }
        if (declaredValue.kind != ValueKind::Void) {
          elementTypeValue = declaredValue;
        }
      }

      TypeRef rangeLocalType =
          isNumericRange ? TypeRef(ValueKind::Int) : range.type;
      std::int32_t rangeLocal = declareLocal("$range", rangeLocalType);

      std::int32_t lengthLocal =
          declareLocal("$length", TypeRef(ValueKind::Int));
      std::int32_t indexLocal = declareLocal("$index", TypeRef(ValueKind::Int));
      std::int32_t elementLocal = declareLocal(
          elementName, byReference ? declaredType : elementTypeValue);

      if (byReference) {
        refLocals_[elementLocal] = declaredValue;
      }

      if (isNumericRange) {
        convertStreamedValue(range, TypeRef(ValueKind::Int));
      }
      op(Op::StoreLocal);
      i32(rangeLocal);
      op(Op::PushLocal);
      i32(rangeLocal);
      if (!isNumericRange) {
        if (rangeIsWideString) {
          emitCallExt("wstring_size", 1, TypeRef(ValueKind::Int));
        } else {
          op(Op::ArraySize);
        }
      }
      op(Op::StoreLocal);
      i32(lengthLocal);
      emitPushConstIndex(addIntConstant(0));
      op(Op::StoreLocal);
      i32(indexLocal);

      loops_.push_back({});
      std::size_t condStart = code_->size();
      op(Op::PushLocal);
      i32(indexLocal);
      op(Op::PushLocal);
      i32(lengthLocal);
      emitTypedBin(BinOp::Lt, TypeRef(ValueKind::Int), TypeRef(ValueKind::Int));
      std::size_t exitJump = markJump(Op::Jz);

      if (isNumericRange) {
        op(Op::PushLocal);
        i32(indexLocal);
        if (elementTypeValue.kind != ValueKind::Int) {
          op(Op::NumCast);
          typeOperand(elementTypeValue);
        }
      } else {
        TypeRef storedElement = elementType(range.type);
        op(Op::PushLocal);
        i32(rangeLocal);
        op(Op::PushLocal);
        i32(indexLocal);
        op(byReference ? Op::IndexAddress : Op::IndexLoad);
        typeOperand(storedElement);
        if (!byReference && elementTypeValue != storedElement) {
          op(Op::NumCast);
          typeOperand(elementTypeValue);
        }
      }
      op(byReference ? Op::BindLocal : Op::StoreLocal);
      i32(elementLocal);

      parseStatement(p);

      std::size_t stepStart = code_->size();
      op(Op::PushLocal);
      i32(indexLocal);
      emitPushConstIndex(addIntConstant(1));
      emitTypedBin(BinOp::Add, TypeRef(ValueKind::Int),
                   TypeRef(ValueKind::Int));
      op(Op::StoreLocal);
      i32(indexLocal);
      std::size_t backJump = markJump(Op::Jmp);
      patchJump(backJump, condStart);

      patchJump(exitJump, code_->size());
      LoopContext ctx = loops_.back();
      loops_.pop_back();
      for (std::size_t patch : ctx.breaks) {
        patchJump(patch, code_->size());
      }
      for (std::size_t patch : ctx.continues) {
        patchJump(patch, stepStart);
      }
      leaveScope();
      return;
    }

    loops_.push_back({});
    if (!elementName.empty() && declaredType.kind != ValueKind::Void) {
      p = cursor;
      parseCppDeclaration(p, declaredType, elementName);
    } else {
      if (!at(";", p)) {
        ExprResult r = asValue(parseExpression(p));
        if (r.producesValue) {
          op(Op::Pop);
        }
      }
      expect(";", p);
    }
    if (fatal_) {
      loops_.pop_back();
      leaveScope();
      return;
    }
    std::size_t condStart = code_->size();
    std::size_t exitJump = static_cast<std::size_t>(-1);
    if (!at(";", p)) {
      asValue(parseExpression(p));
      if (fatal_) {
        loops_.pop_back();
        leaveScope();
        return;
      }
      exitJump = markJump(Op::Jz);
    }
    expect(";", p);
    std::size_t stepCodeStart = code_->size();
    if (!at(")", p)) {
      ExprResult r = asValue(parseExpression(p));
      if (r.producesValue) {
        op(Op::Pop);
      }
    }
    if (fatal_) {
      loops_.pop_back();
      leaveScope();
      return;
    }
    std::vector<std::uint8_t> stepCode = takePrefix(stepCodeStart);
    expect(")", p);
    if (fatal_) {
      loops_.pop_back();
      leaveScope();
      return;
    }
    parseStatement(p);
    std::size_t stepStart = code_->size();
    code_->insert(code_->end(), stepCode.begin(), stepCode.end());
    std::size_t backJump = markJump(Op::Jmp);
    patchJump(backJump, condStart);
    if (exitJump != static_cast<std::size_t>(-1)) {
      patchJump(exitJump, code_->size());
    }
    LoopContext ctx = loops_.back();
    loops_.pop_back();
    for (std::size_t patch : ctx.breaks) {
      patchJump(patch, code_->size());
    }
    for (std::size_t patch : ctx.continues) {
      patchJump(patch, stepStart);
    }
    leaveScope();
  }

  void parseSwitch(std::size_t &p) {
    ++p;
    enterScope();
    expect("(", p);
    ExprResult subject = asValue(parseExpression(p));
    expect(")", p);
    if (fatal_) {
      leaveScope();
      return;
    }
    std::int32_t keyLocal = declareLocal("$switch", subject.type);
    op(Op::StoreLocal);
    i32(keyLocal);

    expect("{", p);
    if (fatal_) {
      leaveScope();
      return;
    }
    std::size_t close = matchBrace(p - 1);
    if (fatal_) {
      leaveScope();
      return;
    }
    struct CaseRange {
      std::size_t exprBegin = 0;
      std::size_t bodyBegin = 0;
      std::size_t bodyEnd = 0;
      bool isDefault = false;
    };
    std::vector<CaseRange> ranges;
    std::size_t q = p;
    std::size_t bodyBegin = 0;
    auto finishBody = [&](std::size_t at) {
      if (bodyBegin != 0 && !ranges.empty()) {
        ranges.back().bodyEnd = at;
      }
    };
    while (q < close && !fatal_) {
      if (at("case", q) || at("default", q)) {
        finishBody(q);
        CaseRange range;
        range.isDefault = at("default", q);
        q += 1;
        if (range.isDefault) {
          expect(":", q);
        } else {
          range.exprBegin = q;
          while (q < close && !at(":", q) && !fatal_) {
            ++q;
          }
          expect(":", q);
        }
        if (fatal_) {
          break;
        }
        range.bodyBegin = q;
        ranges.push_back(range);
        bodyBegin = q;
      } else {
        ++q;
      }
    }
    if (fatal_) {
      leaveScope();
      return;
    }
    finishBody(close);

    switchBreaks_.push_back({});
    std::vector<std::size_t> bodyPatches(ranges.size(),
                                         static_cast<std::size_t>(-1));
    std::size_t defaultIndex = static_cast<std::size_t>(-1);
    for (std::size_t i = 0; i < ranges.size() && !fatal_; ++i) {
      if (ranges[i].isDefault) {
        defaultIndex = i;
        continue;
      }
      op(Op::PushLocal);
      i32(keyLocal);
      std::size_t exprPos = ranges[i].exprBegin;
      asValue(parseExpression(exprPos));
      if (fatal_) {
        break;
      }
      emitBin(BinOp::Eq);
      std::size_t skipBody = markJump(Op::Jz);
      bodyPatches[i] = markJump(Op::Jmp);
      patchJump(skipBody, code_->size());
    }
    if (fatal_) {
      switchBreaks_.pop_back();
      leaveScope();
      return;
    }

    std::size_t endPatch = markJump(Op::Jmp);
    std::vector<std::size_t> caseEndPatches;
    for (std::size_t i = 0; i < ranges.size() && !fatal_; ++i) {
      if (ranges[i].isDefault ||
          bodyPatches[i] == static_cast<std::size_t>(-1)) {
        continue;
      }
      patchJump(bodyPatches[i], code_->size());
      std::size_t cursor = ranges[i].bodyBegin;
      while (cursor < ranges[i].bodyEnd && !fatal_) {
        parseStatement(cursor);
      }
      caseEndPatches.push_back(markJump(Op::Jmp));
    }
    if (defaultIndex != static_cast<std::size_t>(-1)) {
      patchJump(endPatch, code_->size());
      std::size_t cursor = ranges[defaultIndex].bodyBegin;
      while (cursor < ranges[defaultIndex].bodyEnd && !fatal_) {
        parseStatement(cursor);
      }
    } else {
      patchJump(endPatch, code_->size());
    }
    for (std::size_t patch : caseEndPatches) {
      patchJump(patch, code_->size());
    }
    std::vector<std::size_t> breaks = switchBreaks_.back();
    switchBreaks_.pop_back();
    for (std::size_t patch : breaks) {
      patchJump(patch, code_->size());
    }
    leaveScope();
    p = close + 1;
  }

  void synchronizeStatement(std::size_t &p) {
    std::size_t depth = 0;
    while (p < end_ && p < tokens_.size()) {
      const std::string &t = tok(p);
      if (t == "{") {
        ++depth;
        ++p;
        continue;
      }
      if (t == "}") {
        if (depth == 0) {
          ++p;
          return;
        }
        --depth;
        ++p;
        continue;
      }
      if (t == ";" && depth == 0) {
        ++p;
        return;
      }
      ++p;
    }
  }

  void parseStatement(std::size_t &p) {
    if (fatal_ || p >= end_) {
      return;
    }
    const std::string s = tok(p);
    if (fatal_) {
      return;
    }
    if (s == "{") {
      ++p;
      enterScope();
      while (p < end_ && !at("}", p) && !fatal_) {
        parseStatement(p);
      }
      expect("}", p);
      leaveScope();
    } else if (s == "return") {
      parseReturn(p);
    } else if (s == "if") {
      parseIf(p);
    } else if (s == "while") {
      parseWhile(p);
    } else if (s == "for") {
      parseFor(p);
    } else if (s == "switch") {
      parseSwitch(p);
    } else if (s == "break" || s == "continue") {
      ++p;
      expect(";", p);
      if (fatal_) {
        return;
      }
      std::size_t patch = markJump(Op::Jmp);
      if (s == "break") {
        if (!loops_.empty()) {
          loops_.back().breaks.push_back(patch);
        } else if (!switchBreaks_.empty()) {
          switchBreaks_.back().push_back(patch);
        } else {
          fail("'break' statement not in loop or switch statement");
        }
      } else {
        if (loops_.empty()) {
          fail("'continue' statement not in loop statement");
        }
        loops_.back().continues.push_back(patch);
      }
    } else if (s == ";") {
      ++p;
    } else if (s == "delete") {

      ++p;
      ExprResult target = asValue(parseExpression(p));
      if (fatal_) {
        return;
      }
      TypeRef pointee;
      if (target.type.kind == ValueKind::Ptr && target.type.element) {
        pointee = *target.type.element;
      } else if (target.type.kind == ValueKind::Struct) {
        pointee = target.type;
      }
      if (pointee.kind == ValueKind::Struct && pointee.structId >= 0 &&
          static_cast<std::size_t>(pointee.structId) <
              program_.structs.size()) {
        std::int32_t dtor =
            program_.structs[static_cast<std::size_t>(pointee.structId)]
                .dtorFunc;
        if (dtor >= 0) {
          TypeRef ptrType(ValueKind::Ptr);
          if (target.type.element) {
            ptrType.element = target.type.element;
          }
          ptrType.structId = pointee.structId;
          std::int32_t tmp = declareLocal("$delete.ptr", ptrType);
          LValue ptrLv;
          ptrLv.kind = LValue::Kind::Local;
          ptrLv.index = tmp;
          ptrLv.type = ptrType;
          emitStore(ptrLv);
          emitLoad(ptrLv);

          const StructInfo &dinfo =
              program_.structs[static_cast<std::size_t>(pointee.structId)];
          auto dit = dinfo.virtualSlots.find("~dtor");
          if (dit != dinfo.virtualSlots.end()) {
            op(Op::CallVirt);
            i32(dit->second);
            u8(1);
          } else {
            emitCall(dtor, 1);
          }
          if (program_.functions[static_cast<std::size_t>(dtor)].sig.ret.kind !=
              ValueKind::Void) {
            op(Op::Pop);
          }
          emitLoad(ptrLv);
        }
      }
      emitCallExt("__delete", 1, TypeRef(ValueKind::Void));
      expect(";", p);
    } else if (s == "const" || s == "static") {

      bool isConst = s == "const";
      bool isStatic = s == "static";
      ++p;
      if (isConst && at("static", p)) {
        isStatic = true;
        ++p;
      } else if (isStatic && at("const", p)) {
        isConst = true;
        ++p;
      }
      if (!isTypeStart(tok(p))) {
        fail("expected type after '" + s + "'", p);
        return;
      }
      std::size_t q = p;
      TypeRef declared = parseType(q);
      if (fatal_) {
        return;
      }
      if (q < end_ && !at("{", q) && !at("(", q) &&
          (at("=", q + 1) || at(";", q + 1) || at(",", q + 1) ||
           at("[", q + 1) || (isCtorInitType(declared) && at("(", q + 1)))) {
        std::string name = tok(q++);
        p = q;
        parseCppDeclaration(p, declared, name, isConst, isStatic);
        return;
      }
      fail(s + " declaration must declare a variable", p);
    } else if (s != "*" && isTypeStart(s) && !startsQualifiedModuleSymbol(p) &&
               !(p + 2 < end_ && at("::", p + 1) &&
                 staticMemberGlobals_.count(s + "::" + tok(p + 2)) != 0)) {

      std::size_t q = p;
      TypeRef declared = parseType(q);
      if (fatal_) {
        return;
      }
      if (q < end_ && !at("{", q) && !at("(", q) &&
          (at("=", q + 1) || at(";", q + 1) || at(",", q + 1) ||
           at("[", q + 1) ||
           ((declared.kind == ValueKind::Struct || isCtorInitType(declared)) &&
            at("(", q + 1)))) {
        std::string name = tok(q++);
        p = q;
        parseCppDeclaration(p, declared, name, false);
        return;
      }
      ExprResult r = asValue(parseExpression(p));
      expect(";", p);
      if (fatal_) {
        return;
      }
      if (r.producesValue) {
        op(Op::Pop);
      }
    } else {
      ExprResult r = asValue(parseExpression(p));
      expect(";", p);
      if (fatal_) {
        return;
      }
      if (r.producesValue) {
        op(Op::Pop);
      }
    }
  }

  struct OptInsn {
    std::size_t pos = 0;
    std::size_t len = 0;
    Op op = Op::Halt;
    bool isJump = false;
    bool isCond = false;
    std::size_t target = 0;
  };

  struct EmittedInsn {
    std::vector<std::uint8_t> bytes;
    Op op = Op::Halt;
    bool isJump = false;
    bool isCond = false;
    std::size_t targetOld = 0;
    std::size_t oldPos = 0;
    std::size_t coverEnd = 0;
  };

  static std::int32_t readI32(const std::vector<std::uint8_t> &code,
                              std::size_t pos) {
    std::int32_t v = 0;
    if (pos + 4 <= code.size()) {
      std::memcpy(&v, code.data() + pos, sizeof(v));
    }
    return v;
  }

  static void writeI32(std::vector<std::uint8_t> &code, std::size_t pos,
                       std::int32_t v) {
    if (pos + 4 <= code.size()) {
      std::memcpy(code.data() + pos, &v, sizeof(v));
    }
  }

  static std::vector<OptInsn>
  decodeInsns(const std::vector<std::uint8_t> &code) {
    std::vector<OptInsn> out;
    std::size_t pos = 0;
    while (pos < code.size()) {
      OptInsn ins;
      ins.pos = pos;
      ins.op = static_cast<Op>(code[pos]);
      ins.len = instructionLength(code, pos);
      if (ins.len == 0) {
        break;
      }
      if (ins.op == Op::Jmp || ins.op == Op::Jz || ins.op == Op::Jnz) {
        ins.isJump = true;
        ins.isCond = ins.op != Op::Jmp;
        ins.target = static_cast<std::size_t>(
            static_cast<std::int64_t>(pos + ins.len) + readI32(code, pos + 1));
      } else if (ins.op == Op::JmpS || ins.op == Op::JzS ||
                 ins.op == Op::JnzS) {
        ins.isJump = true;
        ins.isCond = ins.op != Op::JmpS;
        std::int8_t rel = 0;
        if (pos + 1 < code.size()) {
          std::memcpy(&rel, code.data() + pos + 1, 1);
        }
        ins.target = static_cast<std::size_t>(
            static_cast<std::int64_t>(pos + ins.len) + rel);
      } else if (ins.op == Op::LtLocalConstJz) {
        ins.isJump = true;
        ins.isCond = true;
        ins.target = static_cast<std::size_t>(readI32(code, pos + 13));
      }
      out.push_back(ins);
      pos += ins.len;
    }
    return out;
  }

  static int pureStackEffect(Op op) {
    switch (op) {
    case Op::PushConst:
    case Op::PushLocal:
    case Op::PushGlobal:
    case Op::Dup:
      return 1;
    case Op::Bin:
    case Op::AddInt:
    case Op::SubInt:
    case Op::MulInt:
    case Op::DivInt:
    case Op::AddFloat:
    case Op::SubFloat:
    case Op::MulFloat:
    case Op::DivFloat:
    case Op::EqInt:
    case Op::NeInt:
    case Op::LtInt:
    case Op::LeInt:
    case Op::GtInt:
    case Op::GeInt:
    case Op::EqFloat:
    case Op::NeFloat:
    case Op::LtFloat:
    case Op::LeFloat:
    case Op::GtFloat:
    case Op::GeFloat:
      return -1;
    case Op::Un:
    case Op::NumCast:
    case Op::Cast:
    case Op::ResolveLocal:
      return 0;
    default:
      return 0;
    }
  }

  static bool isPureStackOp(Op op) {
    switch (op) {
    case Op::PushConst:
    case Op::PushLocal:
    case Op::PushGlobal:
    case Op::Dup:
    case Op::Bin:
    case Op::Un:
    case Op::NumCast:
    case Op::Cast:
    case Op::ResolveLocal:
    case Op::AddInt:
    case Op::SubInt:
    case Op::MulInt:
    case Op::DivInt:
    case Op::AddFloat:
    case Op::SubFloat:
    case Op::MulFloat:
    case Op::DivFloat:
    case Op::EqInt:
    case Op::NeInt:
    case Op::LtInt:
    case Op::LeInt:
    case Op::GtInt:
    case Op::GeInt:
    case Op::EqFloat:
    case Op::NeFloat:
    case Op::LtFloat:
    case Op::LeFloat:
    case Op::GtFloat:
    case Op::GeFloat:
      return true;
    default:
      return false;
    }
  }

  static bool isIntKind(ValueKind k) {
    return k == ValueKind::Byte || k == ValueKind::Bool ||
           k == ValueKind::Short || k == ValueKind::Int ||
           k == ValueKind::Long || k == ValueKind::Ptr;
  }

  static bool isFloatKindOf(ValueKind k) {
    return k == ValueKind::Float || k == ValueKind::Double;
  }

  static bool constantTruthy(const Constant &c) {
    if (c.kind == ValueKind::String) {
      return !c.s.empty();
    }
    if (c.kind == ValueKind::Float || c.kind == ValueKind::Double) {
      return c.d != 0.0;
    }
    return c.i != 0;
  }

  Constant castConstant(const Constant &c, ValueKind target) const {
    if (!isNumericKind(c.kind) || !isNumericKind(target)) {
      return c;
    }
    Constant out = c;
    if (isFloatKindOf(c.kind)) {
      if (isFloatKindOf(target)) {
        out.d = c.d;
        out.i = 0;
      } else {
        out.i = static_cast<std::int64_t>(c.d);
        out.d = 0.0;
      }
    } else {
      if (isFloatKindOf(target)) {
        out.d = static_cast<double>(c.i);
        out.i = 0;
      } else {
        out.i = c.i;
        out.d = 0.0;
      }
    }
    switch (target) {
    case ValueKind::Bool:
      out.i = out.i != 0 ? 1 : 0;
      break;
    case ValueKind::Byte:
      out.i = static_cast<std::uint8_t>(out.i);
      break;
    case ValueKind::Short:
      out.i = static_cast<std::int16_t>(out.i);
      break;
    default:
      break;
    }
    out.kind = target;
    return out;
  }

  std::int32_t addConstantTo(const Constant &c) {
    program_.constants.push_back(c);
    return static_cast<std::int32_t>(program_.constants.size() - 1);
  }

  bool foldBinary(BinOp b, const Constant &a, const Constant &c,
                  Constant &out) const {

    if (b == BinOp::Add &&
        (a.kind == ValueKind::String || a.kind == ValueKind::Ptr ||
         c.kind == ValueKind::String || c.kind == ValueKind::Ptr) &&
        !(a.kind == ValueKind::String && c.kind == ValueKind::String)) {
      return false;
    }
    bool numeric = isNumericKind(a.kind) && isNumericKind(c.kind);
    if (!numeric && !(b == BinOp::Add && a.kind == ValueKind::String &&
                      c.kind == ValueKind::String)) {
      return false;
    }
    if (b == BinOp::Add && a.kind == ValueKind::String &&
        c.kind == ValueKind::String) {
      out = Constant{};
      out.kind = ValueKind::String;
      out.s = a.s + c.s;
      return true;
    }
    bool floating = isFloatKindOf(a.kind) || isFloatKindOf(c.kind);
    double da = floating
                    ? (isFloatKindOf(a.kind) ? a.d : static_cast<double>(a.i))
                    : 0.0;
    double db = floating
                    ? (isFloatKindOf(c.kind) ? c.d : static_cast<double>(c.i))
                    : 0.0;
    std::int64_t ia = a.i, ic = c.i;
    out = Constant{};
    auto intOut = [&](std::int64_t v, ValueKind kind = ValueKind::Int) {
      out.kind = kind;
      out.i = v;
    };
    auto dblOut = [&](double v) {
      out.kind = ValueKind::Double;
      out.d = v;
    };
    switch (b) {
    case BinOp::Add:
      if (floating)
        dblOut(da + db);
      else
        intOut(ia + ic);
      break;
    case BinOp::Sub:
      if (floating)
        dblOut(da - db);
      else
        intOut(ia - ic);
      break;
    case BinOp::Mul:
      if (floating)
        dblOut(da * db);
      else
        intOut(ia * ic);
      break;
    case BinOp::Div:
      if (floating)
        dblOut(db == 0.0 ? 0.0 : da / db);
      else
        intOut(ic == 0 ? 0 : ia / ic);
      break;
    case BinOp::Mod:
      intOut(ic == 0 ? 0 : ia % ic);
      break;
    case BinOp::Eq:
    case BinOp::Ne:
    case BinOp::Lt:
    case BinOp::Le:
    case BinOp::Gt:
    case BinOp::Ge: {
      int cmp;
      if (floating) {
        cmp = da < db ? -1 : (da > db ? 1 : 0);
      } else {
        cmp = ia < ic ? -1 : (ia > ic ? 1 : 0);
      }
      bool r = b == BinOp::Eq   ? cmp == 0
               : b == BinOp::Ne ? cmp != 0
               : b == BinOp::Lt ? cmp < 0
               : b == BinOp::Le ? cmp <= 0
               : b == BinOp::Gt ? cmp > 0
                                : cmp >= 0;
      intOut(r ? 1 : 0, ValueKind::Bool);
      break;
    }
    case BinOp::BitOr:
      intOut(ia | ic);
      break;
    case BinOp::BitAnd:
      intOut(ia & ic);
      break;
    case BinOp::BitXor:
      intOut(ia ^ ic);
      break;
    case BinOp::Shl:
      intOut(static_cast<std::int64_t>(static_cast<std::uint64_t>(ia)
                                       << (static_cast<unsigned>(ic) & 63u)));
      break;
    case BinOp::Shr:
      intOut(ia >> (static_cast<unsigned>(ic) & 63u));
      break;
    case BinOp::And:
      intOut(constantTruthy(a) && constantTruthy(c) ? 1 : 0, ValueKind::Bool);
      break;
    case BinOp::Or:
      intOut(constantTruthy(a) || constantTruthy(c) ? 1 : 0, ValueKind::Bool);
      break;
    default:
      return false;
    }
    return true;
  }

  static bool specializedBinary(Op op, BinOp &out) {
    switch (op) {
    case Op::AddInt:
      out = BinOp::Add;
      return true;
    case Op::SubInt:
      out = BinOp::Sub;
      return true;
    case Op::MulInt:
      out = BinOp::Mul;
      return true;
    case Op::DivInt:
      out = BinOp::Div;
      return true;
    case Op::AddFloat:
      out = BinOp::Add;
      return true;
    case Op::SubFloat:
      out = BinOp::Sub;
      return true;
    case Op::MulFloat:
      out = BinOp::Mul;
      return true;
    case Op::DivFloat:
      out = BinOp::Div;
      return true;
    case Op::EqInt:
    case Op::EqFloat:
      out = BinOp::Eq;
      return true;
    case Op::NeInt:
    case Op::NeFloat:
      out = BinOp::Ne;
      return true;
    case Op::LtInt:
    case Op::LtFloat:
      out = BinOp::Lt;
      return true;
    case Op::LeInt:
    case Op::LeFloat:
      out = BinOp::Le;
      return true;
    case Op::GtInt:
    case Op::GtFloat:
      out = BinOp::Gt;
      return true;
    case Op::GeInt:
    case Op::GeFloat:
      out = BinOp::Ge;
      return true;
    default:
      return false;
    }
  }

  std::vector<EmittedInsn> peepholeBuild(const std::vector<std::uint8_t> &in) {
    const std::vector<OptInsn> insns = decodeInsns(in);
    std::unordered_set<std::size_t> protectedPos;
    for (const OptInsn &ins : insns) {
      if (ins.isJump) {
        protectedPos.insert(ins.target);
      }
    }
    std::vector<EmittedInsn> emitted;
    std::unordered_map<std::size_t, std::size_t> oldToNew;
    auto copyInsn = [&](const OptInsn &ins) {
      EmittedInsn e;
      e.bytes.assign(in.begin() + static_cast<std::ptrdiff_t>(ins.pos),
                     in.begin() +
                         static_cast<std::ptrdiff_t>(ins.pos + ins.len));
      e.op = ins.op;
      e.isJump = ins.isJump;
      e.isCond = ins.isCond;
      e.targetOld = ins.target;
      e.oldPos = ins.pos;
      e.coverEnd = ins.pos + ins.len;
      oldToNew[ins.pos] = emitted.size();
      emitted.push_back(std::move(e));
    };
    auto emitPushConst = [&](std::int32_t idx, std::size_t oldPos) {
      EmittedInsn e;
      e.bytes.push_back(static_cast<std::uint8_t>(Op::PushConst));
      std::uint8_t buf[4];
      std::memcpy(buf, &idx, sizeof(buf));
      e.bytes.insert(e.bytes.end(), buf, buf + 4);
      e.op = Op::PushConst;
      e.oldPos = oldPos;
      e.coverEnd = oldPos + 1;
      oldToNew[oldPos] = emitted.size();
      emitted.push_back(std::move(e));
    };
    auto emitFused = [&](Op op, const std::vector<std::uint8_t> &bytes,
                         std::size_t oldPos) {
      EmittedInsn e;
      e.bytes = bytes;
      e.op = op;
      e.oldPos = oldPos;
      e.coverEnd = oldPos + 1;
      oldToNew[oldPos] = emitted.size();
      emitted.push_back(std::move(e));
    };
    auto appendI32 = [](std::vector<std::uint8_t> &bytes, std::int32_t v) {
      std::uint8_t buf[4];
      std::memcpy(buf, &v, sizeof(buf));
      bytes.insert(bytes.end(), buf, buf + 4);
    };
    auto appendI64 = [](std::vector<std::uint8_t> &bytes, std::int64_t v) {
      std::uint8_t buf[8];
      std::memcpy(buf, &v, sizeof(buf));
      bytes.insert(bytes.end(), buf, buf + 8);
    };
    auto isProtected = [&](std::size_t from, std::size_t count) {
      for (std::size_t k = from; k < from + count && k < insns.size(); ++k) {
        if (protectedPos.count(insns[k].pos)) {
          return true;
        }
      }
      return false;
    };
    auto constAt = [&](const OptInsn &ins) -> const Constant * {
      std::int32_t idx = readI32(in, ins.pos + 1);
      if (idx < 0 ||
          static_cast<std::size_t>(idx) >= program_.constants.size()) {
        return nullptr;
      }
      return &program_.constants[static_cast<std::size_t>(idx)];
    };

    std::size_t i = 0;
    while (i < insns.size()) {
      const OptInsn &a = insns[i];
      std::size_t consumed = 0;
      if (i + 1 < insns.size() && !isProtected(i, 2)) {
        const OptInsn &b = insns[i + 1];
        if ((a.op == Op::PushConst || a.op == Op::PushLocal ||
             a.op == Op::PushGlobal) &&
            b.op == Op::Pop) {
          consumed = 2;
        } else if (a.op == Op::Dup && b.op == Op::Pop) {
          consumed = 2;
        } else if (a.op == Op::AddressOfLocal && b.op == Op::ResolveLocal) {
          std::int32_t aoIdx = readI32(in, a.pos + 1);
          if (aoIdx < 0) {

          } else {
            EmittedInsn e;
            e.bytes.push_back(static_cast<std::uint8_t>(Op::PushLocal));
            std::uint8_t buf[4];
            std::memcpy(buf, &aoIdx, sizeof(buf));
            e.bytes.insert(e.bytes.end(), buf, buf + 4);
            e.op = Op::PushLocal;
            e.oldPos = a.pos;
            oldToNew[a.pos] = emitted.size();
            emitted.push_back(std::move(e));
            consumed = 2;
          }
        } else if (a.op == Op::PushConst && b.op == Op::NumCast) {
          const Constant *c = constAt(a);
          ValueKind target = static_cast<ValueKind>(in[b.pos + 1]);
          if (c && isNumericKind(c->kind) && isNumericKind(target)) {
            emitPushConst(addConstantTo(castConstant(*c, target)), a.pos);
            consumed = 2;
          }
        } else if (a.op == Op::PushConst &&
                   (b.op == Op::Jz || b.op == Op::Jnz || b.op == Op::JzS ||
                    b.op == Op::JnzS)) {
          const Constant *c = constAt(a);
          if (c) {
            bool truth = constantTruthy(*c);
            bool take = (b.op == Op::Jz || b.op == Op::JzS) ? !truth : truth;
            if (take) {
              EmittedInsn e;
              e.bytes.push_back(static_cast<std::uint8_t>(Op::Jmp));
              std::uint8_t buf[4] = {};
              e.bytes.insert(e.bytes.end(), buf, buf + 4);
              e.op = Op::Jmp;
              e.oldPos = b.pos;
              e.targetOld = b.target;
              e.isJump = true;
              oldToNew[b.pos] = emitted.size();
              emitted.push_back(std::move(e));
            }
            consumed = 2;
          }
        }
      }
      if (!consumed && i + 3 < insns.size() && !isProtected(i + 1, 3)) {
        const OptInsn &b = insns[i + 1];
        const OptInsn &c = insns[i + 2];
        const OptInsn &d = insns[i + 3];
        if (a.op == Op::PushLocal && b.op == Op::PushConst &&
            c.op == Op::AddInt && d.op == Op::StoreLocal) {
          std::int32_t la = readI32(in, a.pos + 1);
          std::int32_t ld = readI32(in, d.pos + 1);
          const Constant *cb = constAt(b);
          if (la == ld && cb && isIntKind(cb->kind)) {
            std::vector<std::uint8_t> bytes{
                static_cast<std::uint8_t>(Op::AddLocalConst)};
            appendI32(bytes, la);
            appendI64(bytes, cb->i);
            emitFused(Op::AddLocalConst, bytes, a.pos);
            consumed = 4;
          }
        } else if (a.op == Op::PushLocal && b.op == Op::PushLocal &&
                   c.op == Op::AddInt && d.op == Op::StoreLocal) {
          std::vector<std::uint8_t> bytes{
              static_cast<std::uint8_t>(Op::AddLocalLocal)};
          appendI32(bytes, readI32(in, a.pos + 1));
          appendI32(bytes, readI32(in, b.pos + 1));
          appendI32(bytes, readI32(in, d.pos + 1));
          emitFused(Op::AddLocalLocal, bytes, a.pos);
          consumed = 4;
        } else if (a.op == Op::PushLocal && b.op == Op::PushConst &&
                   c.op == Op::LtInt && (d.op == Op::Jz || d.op == Op::JzS)) {
          const Constant *cb = constAt(b);
          if (cb && isIntKind(cb->kind)) {
            std::vector<std::uint8_t> bytes{
                static_cast<std::uint8_t>(Op::LtLocalConstJz)};
            appendI32(bytes, readI32(in, a.pos + 1));
            appendI64(bytes, cb->i);
            appendI32(bytes, 0);
            EmittedInsn e;
            e.bytes = bytes;
            e.op = Op::LtLocalConstJz;
            e.oldPos = a.pos;
            e.isJump = true;
            e.isCond = true;
            e.targetOld = d.target;
            oldToNew[a.pos] = emitted.size();
            emitted.push_back(std::move(e));
            consumed = 4;
          }
        } else if (a.op == Op::PushLocal && b.op == Op::PushLocal &&
                   c.op == Op::AddInt && d.op == Op::Return &&
                   in[d.pos + 1] != 0) {
          std::vector<std::uint8_t> bytes{
              static_cast<std::uint8_t>(Op::AddLocalsReturn)};
          appendI32(bytes, readI32(in, a.pos + 1));
          appendI32(bytes, readI32(in, b.pos + 1));
          emitFused(Op::AddLocalsReturn, bytes, a.pos);
          consumed = 4;
        }
      }
      if (!consumed && i + 1 < insns.size() && !isProtected(i + 1, 1)) {
        const OptInsn &b = insns[i + 1];
        if (a.op == Op::PushLocal && b.op == Op::Return && in[b.pos + 1] != 0) {
          std::vector<std::uint8_t> bytes{
              static_cast<std::uint8_t>(Op::ReturnLocal)};
          appendI32(bytes, readI32(in, a.pos + 1));
          emitFused(Op::ReturnLocal, bytes, a.pos);
          consumed = 2;
        } else if (a.op == Op::PushConst && b.op == Op::Return &&
                   in[b.pos + 1] != 0) {
          const Constant *ca = constAt(a);
          if (ca && isIntKind(ca->kind)) {
            std::vector<std::uint8_t> bytes{
                static_cast<std::uint8_t>(Op::ReturnConst)};
            appendI64(bytes, ca->i);
            emitFused(Op::ReturnConst, bytes, a.pos);
            consumed = 2;
          }
        }
      }
      if (!consumed && i + 2 < insns.size() && !isProtected(i, 3)) {
        const OptInsn &b = insns[i + 1];
        const OptInsn &c = insns[i + 2];
        BinOp foldedOp = BinOp::Add;
        const bool canFold =
            a.op == Op::PushConst && b.op == Op::PushConst &&
            (c.op == Op::Bin
                 ? (foldedOp = static_cast<BinOp>(in[c.pos + 1]), true)
                 : specializedBinary(c.op, foldedOp));
        if (canFold) {
          const Constant *ca = constAt(a);
          const Constant *cb = constAt(b);
          Constant result;
          if (ca && cb && foldBinary(foldedOp, *ca, *cb, result)) {
            emitPushConst(addConstantTo(result), a.pos);
            consumed = 3;
          }
        }
      }
      if (!consumed) {
        for (std::size_t count = 6; count >= 2 && !consumed; --count) {
          if (i + count >= insns.size() || insns[i + count].op != Op::Pop) {
            continue;
          }
          if (isProtected(i, count + 1)) {
            continue;
          }
          int effect = 0;
          bool pure = true;
          for (std::size_t k = 0; k < count; ++k) {
            if (!isPureStackOp(insns[i + k].op)) {
              pure = false;
              break;
            }
            effect += pureStackEffect(insns[i + k].op);
            if (effect < 0) {
              pure = false;
              break;
            }
          }
          if (pure && effect == 1) {
            consumed = count + 1;
          }
        }
      }
      if (consumed) {
        std::size_t endOld =
            (i + consumed < insns.size()) ? insns[i + consumed].pos : in.size();
        if (!emitted.empty()) {
          emitted.back().coverEnd = endOld;
        }
        i += consumed;
      } else {
        copyInsn(a);
        ++i;
      }
    }
    return emitted;
  }

  std::vector<std::uint8_t>
  assembleInsns(const std::vector<EmittedInsn> &emitted) {
    if (emitted.empty()) {
      return {};
    }
    std::unordered_map<std::size_t, std::size_t> oldToNew;
    for (std::size_t i = 0; i < emitted.size(); ++i) {
      oldToNew.emplace(emitted[i].oldPos, i);
    }
    auto targetIndex = [&](std::size_t oldTarget) {
      std::size_t mapped = emitted.size() - 1;
      for (std::size_t k = 0; k < emitted.size(); ++k) {
        const EmittedInsn &e = emitted[k];
        if (oldTarget >= e.oldPos && oldTarget < e.coverEnd) {
          mapped = k;
          break;
        }
      }
      if (mapped == emitted.size() - 1) {
        auto it = oldToNew.find(oldTarget);
        if (it != oldToNew.end()) {
          mapped = it->second;
        } else {
          for (std::size_t k = 0; k < emitted.size(); ++k) {
            if (emitted[k].oldPos >= oldTarget) {
              mapped = k;
              break;
            }
          }
        }
      }
      return mapped;
    };

    std::vector<bool> reachable(emitted.size(), false);
    std::vector<std::size_t> work{0};
    reachable[0] = true;
    while (!work.empty()) {
      std::size_t idx = work.back();
      work.pop_back();
      const EmittedInsn &e = emitted[idx];
      auto add = [&](std::size_t next) {
        if (next < emitted.size() && !reachable[next]) {
          reachable[next] = true;
          work.push_back(next);
        }
      };
      if (e.op == Op::Return || e.op == Op::Halt || e.op == Op::ReturnLocal ||
          e.op == Op::ReturnConst || e.op == Op::AddLocalsReturn) {
        continue;
      }
      if (e.isJump) {
        add(targetIndex(e.targetOld));
        if (e.isCond) {
          add(idx + 1);
        }
      } else {
        add(idx + 1);
      }
    }
    std::vector<std::size_t> live;
    for (std::size_t i = 0; i < emitted.size(); ++i) {
      if (reachable[i]) {
        live.push_back(i);
      }
    }

    std::vector<std::size_t> liveIndexOf(emitted.size(), live.size());
    for (std::size_t k = 0; k < live.size(); ++k) {
      liveIndexOf[live[k]] = k;
    }
    auto targetLive = [&](std::size_t oldTarget) {
      return liveIndexOf[targetIndex(oldTarget)];
    };

    auto longOp = [](Op op) {
      if (op == Op::JmpS) {
        return Op::Jmp;
      }
      if (op == Op::JzS) {
        return Op::Jz;
      }
      if (op == Op::JnzS) {
        return Op::Jnz;
      }
      return op;
    };
    std::vector<char> useShort(live.size(), 0);
    std::vector<std::size_t> offsets(live.size() + 1, 0);
    auto computeOffsets = [&]() {
      offsets[0] = 0;
      for (std::size_t k = 0; k < live.size(); ++k) {
        const EmittedInsn &e = emitted[live[k]];
        std::size_t size = e.bytes.size();
        if (e.isJump && e.op != Op::LtLocalConstJz) {
          size = useShort[k] ? 2u : 5u;
        }
        offsets[k + 1] = offsets[k] + size;
      }
    };
    for (int pass = 0; pass < 4; ++pass) {
      computeOffsets();
      bool changed = false;
      for (std::size_t k = 0; k < live.size(); ++k) {
        const EmittedInsn &e = emitted[live[k]];
        if (!e.isJump || e.op == Op::LtLocalConstJz) {
          continue;
        }
        std::int64_t rel =
            static_cast<std::int64_t>(offsets[targetLive(e.targetOld)]) -
            static_cast<std::int64_t>(offsets[k] + 5);
        bool fits = rel >= -120 && rel <= 120;
        if ((useShort[k] == 0 && fits) || (useShort[k] != 0 && !fits)) {
          useShort[k] = fits ? 1 : 0;
          changed = true;
        }
      }
      if (!changed) {
        break;
      }
    }
    computeOffsets();
    std::vector<std::uint8_t> out;
    for (std::size_t k = 0; k < live.size(); ++k) {
      const EmittedInsn &e = emitted[live[k]];
      if (!e.isJump) {
        out.insert(out.end(), e.bytes.begin(), e.bytes.end());
        continue;
      }
      if (e.op == Op::LtLocalConstJz) {
        std::size_t start = out.size();
        out.insert(out.end(), e.bytes.begin(), e.bytes.end());
        std::int32_t target =
            static_cast<std::int32_t>(offsets[targetLive(e.targetOld)]);
        std::memcpy(out.data() + start + e.bytes.size() - 4, &target,
                    sizeof(target));
        continue;
      }
      Op op = longOp(e.op);
      std::size_t target = offsets[targetLive(e.targetOld)];
      if (useShort[k]) {
        out.push_back(static_cast<std::uint8_t>(op == Op::Jmp  ? Op::JmpS
                                                : op == Op::Jz ? Op::JzS
                                                               : Op::JnzS));
        std::int8_t rel =
            static_cast<std::int8_t>(static_cast<std::int64_t>(target) -
                                     static_cast<std::int64_t>(offsets[k] + 2));
        std::uint8_t b = 0;
        std::memcpy(&b, &rel, 1);
        out.push_back(b);
      } else {
        out.push_back(static_cast<std::uint8_t>(op));
        std::int32_t rel = static_cast<std::int32_t>(
            static_cast<std::int64_t>(target) -
            static_cast<std::int64_t>(offsets[k] + 5));
        std::uint8_t buf[4];
        std::memcpy(buf, &rel, sizeof(buf));
        out.insert(out.end(), buf, buf + 4);
      }
    }
    return out;
  }

  std::vector<std::uint8_t>
  propagateConstants(const std::vector<std::uint8_t> &input) {
    std::vector<OptInsn> insns = decodeInsns(input);
    struct ConstLocal {
      std::int32_t local;
      std::int32_t value;
    };
    std::vector<ConstLocal> candidates;
    std::size_t firstJump = insns.size();
    for (std::size_t i = 0; i < insns.size(); ++i) {
      if (insns[i].isJump) {
        firstJump = std::min(firstJump, i);
      }
    }
    for (std::size_t i = 0; i + 1 < insns.size(); ++i) {
      if (insns[i].op != Op::PushConst || insns[i + 1].op != Op::StoreLocal) {
        continue;
      }
      if (i + 1 >= firstJump) {
        break;
      }
      std::int32_t local = readI32(input, insns[i + 1].pos + 1);
      std::int32_t value = readI32(input, insns[i].pos + 1);
      bool unique = true;
      for (const OptInsn &ins : insns) {
        if ((ins.op == Op::AddressOfLocal || ins.op == Op::AddressOfData ||
             ins.op == Op::PushLocalRaw) &&
            readI32(input, ins.pos + 1) == local) {
          unique = false;
        }
        if ((ins.op == Op::StoreLocal || ins.op == Op::PushLocal) &&
            ins.pos != insns[i + 1].pos &&
            readI32(input, ins.pos + 1) == local) {
          if (ins.pos > insns[i + 1].pos) {
            unique = false;
          }
        }
      }
      if (unique) {
        candidates.push_back({local, value});
      }
    }
    if (candidates.empty()) {
      return input;
    }
    std::vector<std::uint8_t> out = input;
    for (const OptInsn &ins : insns) {
      if (ins.op != Op::PushLocal) {
        continue;
      }
      std::int32_t local = readI32(input, ins.pos + 1);
      for (const ConstLocal &c : candidates) {
        if (c.local != local) {
          continue;
        }
        writeI32(out, ins.pos + 1, c.value);
        out[ins.pos] = static_cast<std::uint8_t>(Op::PushConst);
        break;
      }
    }
    return out;
  }

  std::vector<std::uint8_t>
  optimizeCode(const std::vector<std::uint8_t> &input) {
    std::vector<std::uint8_t> code = propagateConstants(input);
    for (int round = 0; round < 6; ++round) {
      std::vector<std::uint8_t> next = assembleInsns(peepholeBuild(code));
      if (next == code) {
        break;
      }
      code = std::move(next);
    }
    return code;
  }

  void compileFunction(std::int32_t id, std::size_t begin, std::size_t end) {
    FunctionInfo &info = program_.functions[static_cast<std::size_t>(id)];
    code_ = &info.code;
    code_->clear();
    locals_.clear();
    staticLocalGlobal_.clear();
    staticLocalGuard_.clear();
    currentFunctionId_ = id;
    scopes_.clear();
    scopeLocals_.clear();
    refLocals_.clear();
    constLocals_.clear();
    loops_.clear();
    switchBreaks_.clear();
    end_ = end;
    currentStructId_ = info.structId;
    currentReturnType_ = info.sig.ret;

    std::int32_t paramOffset = 0;
    if (info.structId >= 0) {
      locals_.push_back(TypeRef(ValueKind::Struct, info.structId));
      staticLocalGlobal_.push_back(-1);
      staticLocalGuard_.push_back(-1);
      paramOffset = 1;
    }
    for (std::size_t i = 0; i < info.sig.params.size(); ++i) {
      const TypeRef &param = info.sig.params[i];
      std::int32_t localIndex = paramOffset + static_cast<std::int32_t>(i);
      if (param.reference) {
        TypeRef storage(ValueKind::Ptr);
        storage.element = std::make_shared<TypeRef>(param);
        storage.element->reference = false;
        storage.structId = param.structId;
        locals_.push_back(storage);
        staticLocalGlobal_.push_back(-1);
        staticLocalGuard_.push_back(-1);
        refLocals_[localIndex] = *storage.element;
      } else {
        locals_.push_back(param);
        staticLocalGlobal_.push_back(-1);
        staticLocalGuard_.push_back(-1);
      }
    }
    enterScope();
    for (std::size_t i = 0; i < info.paramNames.size(); ++i) {
      scopes_.back()[info.paramNames[i]] =
          paramOffset + static_cast<std::int32_t>(i);
    }

    if (info.structId >= 0 &&
        static_cast<std::size_t>(info.structId) < program_.structs.size()) {
      const StructInfo &owner =
          program_.structs[static_cast<std::size_t>(info.structId)];
      if (owner.baseId >= 0 &&
          static_cast<std::size_t>(owner.baseId) < program_.structs.size()) {
        const StructInfo &base =
            program_.structs[static_cast<std::size_t>(owner.baseId)];
        if (info.isCtor && base.ctorFunc >= 0) {
          op(Op::PushLocal);
          i32(0);
          emitCall(base.ctorFunc, 1);
          if (program_.functions[static_cast<std::size_t>(base.ctorFunc)]
                  .sig.ret.kind != ValueKind::Void) {
            op(Op::Pop);
          }
        }
      }
    }

    std::size_t p = begin;
    while (p < end) {
      const std::size_t statementStart = p;
      pos_ = p;
      parseStatement(p);
      if (fatal_) {

        std::size_t sync = statementStart;
        synchronizeStatement(sync);
        p = sync;
        fatal_ = false;
      }
    }
    fatal_ = false;
    leaveScope();

    if (info.isDtor && info.structId >= 0 &&
        static_cast<std::size_t>(info.structId) < program_.structs.size()) {
      const StructInfo &owner =
          program_.structs[static_cast<std::size_t>(info.structId)];
      if (owner.baseId >= 0 &&
          static_cast<std::size_t>(owner.baseId) < program_.structs.size()) {
        std::int32_t baseDtor =
            program_.structs[static_cast<std::size_t>(owner.baseId)].dtorFunc;
        if (baseDtor >= 0) {
          op(Op::PushLocal);
          i32(0);
          emitCall(baseDtor, 1);
          if (program_.functions[static_cast<std::size_t>(baseDtor)]
                  .sig.ret.kind != ValueKind::Void) {
            op(Op::Pop);
          }
        }
      }
    }
    op(Op::Return);
    u8(0);
    *code_ = optimizeCode(*code_);
    info.locals = locals_;
    info.isLeaf = true;
    info.referencedLocals.clear();
    for (const OptInsn &ins : decodeInsns(*code_)) {
      if (ins.op == Op::Call || ins.op == Op::CallExt ||
          ins.op == Op::CallModule || ins.op == Op::AllocStruct ||
          ins.op == Op::Malloc || ins.op == Op::Free) {
        info.isLeaf = false;
      }
      if (ins.op == Op::AddressOfLocal || ins.op == Op::AddressOfData) {
        std::int32_t idx = readI32(*code_, ins.pos + 1);
        if (idx >= 0) {
          info.referencedLocals.push_back(idx);
        }
      }
    }
    code_ = nullptr;
  }

  void compileUsingWrapper(std::int32_t id, const UsingCallable &uc) {
    FunctionInfo &info = program_.functions[static_cast<std::size_t>(id)];
    code_ = &info.code;
    code_->clear();
    locals_.clear();
    staticLocalGlobal_.clear();
    staticLocalGuard_.clear();
    currentFunctionId_ = id;
    scopes_.clear();
    scopeLocals_.clear();
    refLocals_.clear();
    constLocals_.clear();
    constGlobals_.clear();
    loops_.clear();
    switchBreaks_.clear();
    suppressConstCheck_ = false;
    end_ = tokens_.size();
    currentStructId_ = -1;
    currentReturnType_ = info.sig.ret;
    for (const TypeRef &t : info.sig.params) {
      locals_.push_back(t);
      staticLocalGlobal_.push_back(-1);
      staticLocalGuard_.push_back(-1);
    }
    enterScope();

    const NativeSig &sig =
        program_.nativeSigs[static_cast<std::size_t>(uc.sigIdx)];
    if (uc.kind == UsingCallable::Native || uc.kind == UsingCallable::Lumen) {
      LValue addr;
      addr.kind = LValue::Kind::Global;
      addr.index = uc.varIdx;
      addr.type = TypeRef(ValueKind::Ptr);
      emitLoad(addr);
    }
    for (std::size_t i = 0; i < info.sig.params.size(); ++i) {
      LValue lv;
      lv.kind = LValue::Kind::Local;
      lv.index = static_cast<std::int32_t>(i);
      lv.type = info.sig.params[i];
      emitLoad(lv);
    }
    if (uc.kind == UsingCallable::Native || uc.kind == UsingCallable::Lumen) {
      op(Op::CallNative);
      i32(uc.sigIdx);
    } else if (uc.kind == UsingCallable::External) {
      emitCallExt(uc.targetName, info.sig.params.size(), sig.ret);
    } else {
      auto it = moduleSymbols_.find(uc.targetName);
      if (it != moduleSymbols_.end()) {
        emitCallModule(it->second.moduleName, it->second.symbolName,
                       info.sig.params.size(), sig.ret);
      }
    }
    leaveScope();
    op(Op::Return);
    u8(sig.ret.kind == ValueKind::Void ? 0 : 1);
    *code_ = optimizeCode(*code_);
    info.locals = locals_;
    info.isLeaf = false;
    info.referencedLocals.clear();
    code_ = nullptr;
  }

  void compileImportedMethod(const ImportedMethodTask &task) {
    FunctionInfo &info = program_.functions[static_cast<std::size_t>(task.id)];
    code_ = &info.code;
    code_->clear();
    locals_.clear();
    staticLocalGlobal_.clear();
    staticLocalGuard_.clear();
    currentFunctionId_ = task.id;
    scopes_.clear();
    scopeLocals_.clear();
    refLocals_.clear();
    constLocals_.clear();
    constGlobals_.clear();
    loops_.clear();
    switchBreaks_.clear();
    suppressConstCheck_ = false;
    end_ = tokens_.size();
    currentStructId_ = info.structId;
    currentReturnType_ = info.sig.ret;

    locals_.push_back(TypeRef(ValueKind::Struct, info.structId));
    staticLocalGlobal_.push_back(-1);
    staticLocalGuard_.push_back(-1);
    for (const TypeRef &t : info.sig.params) {
      locals_.push_back(t);
      staticLocalGlobal_.push_back(-1);
      staticLocalGuard_.push_back(-1);
    }
    enterScope();

    LValue self;
    self.kind = LValue::Kind::Local;
    self.index = 0;
    self.type = TypeRef(ValueKind::Struct, info.structId);
    emitLoad(self);
    for (std::size_t i = 0; i < info.sig.params.size(); ++i) {
      LValue arg;
      arg.kind = LValue::Kind::Local;
      arg.index = static_cast<std::int32_t>(i + 1);
      arg.type = info.sig.params[i];
      emitLoad(arg);
    }
    emitCallModule(task.moduleName, task.symbol, info.sig.params.size() + 1,
                   task.ret);
    leaveScope();
    op(Op::Return);
    u8(task.ret.kind == ValueKind::Void ? 0 : 1);
    info.locals = locals_;
    info.isLeaf = false;
    info.referencedLocals.clear();
    code_ = nullptr;
  }
};

namespace {
std::size_t typeOperandLength(const std::vector<std::uint8_t> &code,
                              std::size_t pos) {
  auto byte = [&](std::size_t p) -> std::uint8_t {
    return p < code.size() ? code[p] : std::uint8_t{0};
  };
  ValueKind kind = static_cast<ValueKind>(byte(pos));
  std::size_t p = pos + 1 + 4 + 8 + 1;
  if (kind == ValueKind::Array || kind == ValueKind::Ptr) {
    const std::uint8_t hasElement = byte(p);
    ++p;
    if (hasElement != 0) {
      p += typeOperandLength(code, p);
    }
  }
  return p - pos;
}
} // namespace

std::size_t instructionLength(const std::vector<std::uint8_t> &code,
                              std::size_t pos) {
  if (pos >= code.size()) {
    return 1;
  }
  Op o = static_cast<Op>(code[pos]);
  std::size_t p = pos + 1;
  switch (o) {
  case Op::PushConst:
  case Op::PushLocal:
  case Op::PushLocalRaw:
  case Op::StoreLocal:
  case Op::BindLocal:
  case Op::StringAppend:
  case Op::PushGlobal:
  case Op::StoreGlobal:
  case Op::AddressOfLocal:
  case Op::AddressOfData:
  case Op::AllocStruct:
  case Op::NewStruct:
  case Op::Jmp:
  case Op::Jz:
  case Op::Jnz:
    p += 4;
    break;
  case Op::JmpS:
  case Op::JzS:
  case Op::JnzS:
    p += 1;
    break;
  case Op::AddLocalConst:
    p += 12;
    break;
  case Op::ReturnConst:

    p += 8;
    break;
  case Op::AddLocalLocal:
    p += 12;
    break;
  case Op::AddLocalsReturn:
    p += 8;
    break;
  case Op::ReturnLocal:
    p += 4;
    break;
  case Op::LtLocalConstJz:
    p += 16;
    break;
  case Op::Bin:
  case Op::Un:
  case Op::Return:
  case Op::Input:
    p += 1;
    break;
  case Op::FieldAddress:
    p += 4;
    break;
  case Op::MakeArray:
  case Op::MakeFixedArray:
    p += 1 + typeOperandLength(code, p + 1);
    break;
  case Op::Print: {
    std::uint8_t printCount = code[p];
    p += 2 + printCount;
    break;
  }
  case Op::Call:
  case Op::CallVirt:
    p += 5;
    break;
  case Op::CallExt: {
    std::uint32_t n = 0;
    std::memcpy(&n, code.data() + (p < code.size() ? p : 0), sizeof(n));
    p += 4 + n + 1;
    p += typeOperandLength(code, p);
    break;
  }
  case Op::CallNative:
    p += 4;
    break;
  case Op::FunctionAddress:
    p += 5;
    break;
  case Op::ModuleFunctionAddress: {
    for (int i = 0; i < 2; ++i) {
      std::uint32_t n = 0;
      if (p + 4 <= code.size()) {
        std::memcpy(&n, code.data() + p, sizeof(n));
      }
      p += 4 + n;
    }
    p += 1;
    break;
  }
  case Op::CallModule: {
    for (int i = 0; i < 2; ++i) {
      std::uint32_t n = 0;
      if (p + 4 <= code.size()) {
        std::memcpy(&n, code.data() + p, sizeof(n));
      }
      p += 4 + n;
    }
    p += 1;
    p += typeOperandLength(code, p);
    break;
  }
  case Op::PushModuleGlobal:
  case Op::StoreModuleGlobal: {
    for (int i = 0; i < 2; ++i) {
      std::uint32_t n = 0;
      if (p + 4 <= code.size()) {
        std::memcpy(&n, code.data() + p, sizeof(n));
      }
      p += 4 + n;
    }
    p += typeOperandLength(code, p);
    break;
  }
  case Op::Deref:
  case Op::StoreDeref:
  case Op::IndexLoad:
  case Op::IndexStore:
  case Op::IndexAddress:
  case Op::ArrayPush:
  case Op::ArrayInsert:
  case Op::NumCast:
  case Op::Cast:
  case Op::CloneValue:
    p += typeOperandLength(code, p);
    break;
  case Op::FieldLoad:
  case Op::FieldStore:
    p += typeOperandLength(code, p) + 4;
    break;
  case Op::BitFieldLoad:
  case Op::BitFieldStore:
    p += typeOperandLength(code, p) + 4 + 2;
    break;
  default:
    break;
  }
  return p > code.size() ? 1 : p - pos;
}

void writeType(ByteWriter &w, const TypeRef &t) {
  w.u8(static_cast<std::uint8_t>(t.kind));
  w.i32(t.structId);
  w.i64(t.arrayLength);
  w.u8(t.reference ? 1 : 0);

  if (t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) {
    w.u8(t.element != nullptr ? 1 : 0);
    if (t.element) {
      writeType(w, *t.element);
    }
  }
}

TypeRef readType(ByteReader &r) {
  TypeRef t;
  t.kind = static_cast<ValueKind>(r.u8());
  t.structId = r.i32();
  t.arrayLength = r.i64();
  t.reference = r.u8() != 0;
  if ((t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) && r.u8() != 0) {
    TypeRef element = readType(r);
    t.element = std::make_shared<TypeRef>(element);
  }
  return t;
}

std::vector<std::uint8_t> serializeProgram(const Program &program) {
  std::vector<std::uint8_t> out;
  ByteWriter w(out);
  w.u8('L');
  w.u8('V');
  w.u8('M');
  w.u8('3');

  w.u32(static_cast<std::uint32_t>(program.constants.size()));
  for (const Constant &c : program.constants) {

    ValueKind stored = c.kind == ValueKind::WideString ? ValueKind::WideString
                                                       : runtimeKind(c.kind);
    w.u8(static_cast<std::uint8_t>(stored));
    w.i64(c.i);
    w.f64(c.d);
    w.str(c.s);
  }

  w.u32(static_cast<std::uint32_t>(program.globals.size()));
  for (const GlobalInfo &g : program.globals) {
    w.str(g.name);
    writeType(w, g.type);
  }
  w.u32(static_cast<std::uint32_t>(program.aliases.size()));
  for (const AliasInfo &a : program.aliases) {
    w.str(a.name);
    writeType(w, a.type);
  }
  w.i32(program.globalInitFunc);

  w.u32(static_cast<std::uint32_t>(program.structs.size()));
  for (const StructInfo &s : program.structs) {
    w.str(s.name);
    w.i32(s.baseId);
    w.u8((s.isClass ? 1 : 0) | (s.hasVptr ? 2 : 0) | (s.isUnion ? 4 : 0));
    w.u32(s.size);
    w.i32(s.ctorFunc);
    w.i32(s.dtorFunc);
    w.u32(static_cast<std::uint32_t>(s.fields.size()));
    for (const FieldInfo &f : s.fields) {
      w.str(f.name);
      writeType(w, f.type);
      w.u32(f.offset);
      w.u8(f.hasDefault ? 1 : 0);
      w.u8(static_cast<std::uint8_t>(f.defaultKind));
      w.i64(f.defaultInt);
      w.f64(f.defaultDouble);
      w.str(f.defaultString);
      w.u8(static_cast<std::uint8_t>(f.access));
      w.u8(f.isBitfield ? 1 : 0);
      if (f.isBitfield) {
        w.u8(f.bitOffset);
        w.u8(f.bitWidth);
      }
    }
    w.u32(static_cast<std::uint32_t>(s.methods.size()));
    for (const auto &m : s.methods) {
      w.str(m.first);
      w.i32(m.second);
      auto accessIt = s.methodAccess.find(m.first);
      w.u8(static_cast<std::uint8_t>(accessIt != s.methodAccess.end()
                                         ? accessIt->second
                                         : AccessLevel::Public));
    }

    w.u32(static_cast<std::uint32_t>(s.ctorFuncs.size()));
    for (std::int32_t fid : s.ctorFuncs) {
      w.i32(fid);
    }
    w.u32(static_cast<std::uint32_t>(s.operators.size()));
    for (const auto &op : s.operators) {
      w.str(op.first);
      w.i32(op.second);
    }
    w.u32(static_cast<std::uint32_t>(s.vtable.size()));
    for (std::int32_t fid : s.vtable) {
      w.i32(fid);
    }
    w.u32(static_cast<std::uint32_t>(s.virtualSlots.size()));
    for (const auto &vs : s.virtualSlots) {
      w.str(vs.first);
      w.i32(vs.second);
    }
  }

  w.u32(static_cast<std::uint32_t>(program.functions.size()));
  for (const FunctionInfo &f : program.functions) {
    w.str(f.name);
    w.str(f.callName);
    w.u32(static_cast<std::uint32_t>(f.sig.params.size()));
    for (const TypeRef &t : f.sig.params) {
      writeType(w, t);
    }
    writeType(w, f.sig.ret);
    w.u32(static_cast<std::uint32_t>(f.paramNames.size()));
    for (const std::string &n : f.paramNames) {
      w.str(n);
    }
    w.u32(static_cast<std::uint32_t>(f.locals.size()));
    for (const TypeRef &t : f.locals) {
      writeType(w, t);
    }
    w.i32(f.structId);
    w.i32(f.paramCount);
    w.u8(f.isCtor ? 1 : 0);
    w.u8(f.isDtor ? 1 : 0);
    w.u8((f.isLeaf ? 1 : 0) | (f.callConv != 0 ? 2 : 0) | (f.isConst ? 4 : 0) |
         (f.isStatic ? 8 : 0));
    w.u32(static_cast<std::uint32_t>(f.referencedLocals.size()));
    for (std::int32_t idx : f.referencedLocals) {
      w.i32(idx);
    }
    w.u32(static_cast<std::uint32_t>(f.paramDefaults.size()));
    for (std::int64_t d : f.paramDefaults) {
      w.i64(d);
    }
    w.u32(static_cast<std::uint32_t>(f.code.size()));
    w.raw(f.code);
  }
  w.i32(program.mainFunc);

  w.u32(static_cast<std::uint32_t>(program.nativeSigs.size()));
  for (const NativeSig &s : program.nativeSigs) {
    writeType(w, s.ret);
    w.u32(static_cast<std::uint32_t>(s.params.size()));
    for (const TypeRef &t : s.params) {
      writeType(w, t);
    }
    w.u8(static_cast<std::uint8_t>(s.conv));
    w.u8(s.variadic ? 1 : 0);
    w.u32(s.namedParams);
  }
  return out;
}

bool deserializeProgram(const std::vector<std::uint8_t> &data,
                        Program &program) {
  if (data.size() < 4 || data[0] != 'L' || data[1] != 'V' || data[2] != 'M' ||
      (data[3] != '2' && data[3] != '3')) {
    return false;
  }
  const bool v3 = data[3] >= '3';
  ByteReader r(data, 4);
  Program p;

  std::uint32_t constCount = r.u32();
  for (std::uint32_t i = 0; i < constCount; ++i) {
    Constant c;
    c.kind = static_cast<ValueKind>(r.u8());
    c.i = r.i64();
    c.d = r.f64();
    c.s = r.str();
    p.constants.push_back(c);
  }

  std::uint32_t globalCount = r.u32();
  for (std::uint32_t i = 0; i < globalCount; ++i) {
    GlobalInfo g;
    g.name = r.str();
    g.type = readType(r);
    p.globals.push_back(g);
  }
  std::uint32_t aliasCount = r.u32();
  for (std::uint32_t i = 0; i < aliasCount; ++i) {
    AliasInfo a;
    a.name = r.str();
    a.type = readType(r);
    p.aliases.push_back(a);
  }
  p.globalInitFunc = r.i32();

  std::uint32_t structCount = r.u32();
  for (std::uint32_t i = 0; i < structCount; ++i) {
    StructInfo s;
    s.name = r.str();
    s.baseId = r.i32();
    std::uint8_t structFlags = r.u8();
    s.isClass = (structFlags & 1) != 0;
    s.hasVptr = (structFlags & 2) != 0;
    if (v3) {
      s.isUnion = (structFlags & 4) != 0;
    }
    s.size = r.u32();
    s.ctorFunc = r.i32();
    s.dtorFunc = r.i32();
    std::uint32_t fieldCount = r.u32();
    for (std::uint32_t j = 0; j < fieldCount; ++j) {
      FieldInfo f;
      f.name = r.str();
      f.type = readType(r);
      f.offset = r.u32();
      f.hasDefault = r.u8() != 0;
      f.defaultKind = static_cast<ValueKind>(r.u8());
      f.defaultInt = r.i64();
      f.defaultDouble = r.f64();
      f.defaultString = r.str();
      f.access = static_cast<AccessLevel>(r.u8());
      if (v3) {
        f.isBitfield = r.u8() != 0;
        if (f.isBitfield) {
          f.bitOffset = r.u8();
          f.bitWidth = r.u8();
        }
      }
      s.fields.push_back(f);
    }
    std::uint32_t methodCount = r.u32();
    for (std::uint32_t j = 0; j < methodCount; ++j) {
      std::string name = r.str();
      s.methods[name] = r.i32();
      s.methodAccess[name] = static_cast<AccessLevel>(r.u8());
    }
    std::uint32_t ctorCount = r.u32();
    for (std::uint32_t j = 0; j < ctorCount; ++j) {
      s.ctorFuncs.push_back(r.i32());
    }
    std::uint32_t opCount = r.u32();
    for (std::uint32_t j = 0; j < opCount; ++j) {
      std::string name = r.str();
      s.operators[name] = r.i32();
    }
    std::uint32_t vtCount = r.u32();
    for (std::uint32_t j = 0; j < vtCount; ++j) {
      s.vtable.push_back(r.i32());
    }
    std::uint32_t vsCount = r.u32();
    for (std::uint32_t j = 0; j < vsCount; ++j) {
      std::string name = r.str();
      s.virtualSlots[name] = r.i32();
    }
    p.structs.push_back(s);
  }

  std::uint32_t funcCount = r.u32();
  for (std::uint32_t i = 0; i < funcCount; ++i) {
    FunctionInfo f;
    f.name = r.str();
    f.callName = r.str();
    std::uint32_t paramCount = r.u32();
    for (std::uint32_t j = 0; j < paramCount; ++j) {
      f.sig.params.push_back(readType(r));
    }
    f.sig.ret = readType(r);
    std::uint32_t nameCount = r.u32();
    for (std::uint32_t j = 0; j < nameCount; ++j) {
      f.paramNames.push_back(r.str());
    }
    std::uint32_t localCount = r.u32();
    for (std::uint32_t j = 0; j < localCount; ++j) {
      f.locals.push_back(readType(r));
    }
    f.structId = r.i32();
    f.paramCount = r.i32();
    f.isCtor = r.u8() != 0;
    f.isDtor = r.u8() != 0;
    std::uint8_t leafAndConv = r.u8();
    f.isLeaf = (leafAndConv & 1) != 0;
    f.callConv = (leafAndConv & 2) != 0 ? 1 : 0;
    f.isConst = (leafAndConv & 4) != 0;
    f.isStatic = (leafAndConv & 8) != 0;
    std::uint32_t refCount = r.u32();
    for (std::uint32_t j = 0; j < refCount; ++j) {
      f.referencedLocals.push_back(r.i32());
    }
    std::uint32_t defaultCount = r.u32();
    for (std::uint32_t j = 0; j < defaultCount; ++j) {
      f.paramDefaults.push_back(r.i64());
    }
    std::uint32_t codeSize = r.u32();
    r.raw(codeSize, f.code);
    p.functions.push_back(f);
  }
  p.mainFunc = r.i32();

  std::uint32_t nativeSigCount = r.u32();
  for (std::uint32_t i = 0; i < nativeSigCount; ++i) {
    NativeSig s;
    s.ret = readType(r);
    std::uint32_t pc = r.u32();
    for (std::uint32_t j = 0; j < pc; ++j) {
      s.params.push_back(readType(r));
    }
    if (r.good()) {
      s.conv = static_cast<NativeSig::CallConv>(r.u8());
    }
    if (r.good()) {
      s.variadic = r.u8() != 0;
    }
    if (r.good()) {
      s.namedParams = r.u32();
    }
    p.nativeSigs.push_back(s);
  }

  if (!r.good()) {
    return false;
  }
  for (std::size_t i = 0; i < p.functions.size(); ++i) {
    const FunctionInfo &f = p.functions[i];
    if (f.structId < 0) {
      p.globalFunctions[f.callName].push_back(static_cast<std::int32_t>(i));
    }
  }
  program = std::move(p);
  return true;
}

Program
parseProgram(const std::vector<std::string> &tokens,
             const std::vector<std::string> &strings,
             const std::unordered_map<std::string, funcInfo> &externalFunctions,
             const std::unordered_map<std::string, moduleInfo> &modules,
             const std::vector<TokenPos> &positions, const std::string &source,
             std::string &err) {
  err.clear();
  Parser parser(tokens, strings, externalFunctions, modules, positions, source,
                err);
  Program program = parser.run();
  if (!err.empty()) {
    return Program{};
  }
  return program;
}

Program parseProgram(
    const std::vector<std::string> &tokens,
    const std::vector<std::string> &strings,
    const std::unordered_map<std::string, funcInfo> &externalFunctions) {
  std::string err;
  std::vector<TokenPos> positions(tokens.size());
  for (std::size_t i = 0; i < tokens.size(); ++i) {
    positions[i] = TokenPos{1, static_cast<std::uint32_t>(i + 1)};
  }
  return parseProgram(tokens, strings, externalFunctions, positions, "", err);
}

} // namespace lumen
