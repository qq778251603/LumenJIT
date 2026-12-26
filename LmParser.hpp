#ifndef RPPARSER_HPP
#define RPPARSER_HPP

#include "LmLexer.hpp"
#include "LmTools.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lumen {

enum class ValueKind : std::uint8_t {
  Void = 0,
  Byte,
  Bool,
  Int,
  Long,
  Float,
  Double,
  String,
  Ptr,
  Struct,
  Short,
  Array,
  UByte,
  UShort,
  UInt,
  ULong,
  LongLong,
  ULongLong,
  LongDouble,
  WChar = 19,
  WideString = 20
};

enum class AccessLevel : std::uint8_t {
  Public = 0,
  Protected = 1,
  Private = 2
};

struct TypeRef {
  ValueKind kind = ValueKind::Void;
  std::int32_t structId = -1;
  std::shared_ptr<TypeRef> element;
  std::int64_t arrayLength = -1;
  bool reference = false;

  TypeRef() = default;
  TypeRef(ValueKind k, std::int32_t s = -1) : kind(k), structId(s) {}

  static TypeRef arrayOf(const TypeRef &elem) {
    TypeRef t(ValueKind::Array);
    t.element = std::make_shared<TypeRef>(elem);
    return t;
  }

  bool operator==(const TypeRef &other) const {
    if (kind != other.kind || structId != other.structId ||
        arrayLength != other.arrayLength || reference != other.reference) {
      return false;
    }
    if ((element == nullptr) != (other.element == nullptr)) {
      return false;
    }
    if (element != nullptr && !(*element == *other.element)) {
      return false;
    }
    return true;
  }
  bool operator!=(const TypeRef &other) const { return !(*this == other); }
};

inline std::string typeName(const TypeRef &t) {
  std::string name;
  switch (t.kind) {
  case ValueKind::Void:
    name = "void";
    break;
  case ValueKind::Byte:
    name = "char";
    break;
  case ValueKind::Short:
    name = "short";
    break;
  case ValueKind::Bool:
    name = "bool";
    break;
  case ValueKind::Int:
    name = "int";
    break;
  case ValueKind::Long:
    name = "long";
    break;
  case ValueKind::Float:
    name = "float";
    break;
  case ValueKind::Double:
    name = "double";
    break;
  case ValueKind::String:
    name = "string";
    break;
  case ValueKind::Ptr:
    name = "ptr";
    break;
  case ValueKind::Struct:
    name = "struct";
    break;

  case ValueKind::UByte:
    name = "unsigned char";
    break;
  case ValueKind::UShort:
    name = "unsigned short";
    break;
  case ValueKind::UInt:
    name = "unsigned int";
    break;
  case ValueKind::ULong:
    name = "unsigned long";
    break;
  case ValueKind::LongLong:
    name = "long long";
    break;
  case ValueKind::ULongLong:
    name = "unsigned long long";
    break;
  case ValueKind::LongDouble:
    name = "long double";
    break;
  case ValueKind::WChar:
    name = "wchar_t";
    break;
  case ValueKind::WideString:
    name = "const wchar_t*";
    break;
  case ValueKind::Array:
    name =
        (t.element ? typeName(*t.element) : std::string("void")) + "[" +
        (t.arrayLength >= 0 ? std::to_string(t.arrayLength) : std::string()) +
        "]";
    break;
  }
  if (t.reference) {
    name += "&";
  }
  return name;
}

inline TypeRef kindFromTypename(const std::string &s) {
  if (s == "void")
    return TypeRef(ValueKind::Void);
  if (s == "char")
    return TypeRef(ValueKind::Byte);
  if (s == "short")
    return TypeRef(ValueKind::Short);
  if (s == "bool")
    return TypeRef(ValueKind::Bool);
  if (s == "int")
    return TypeRef(ValueKind::Int);
  if (s == "long")
    return TypeRef(ValueKind::Long);
  if (s == "float")
    return TypeRef(ValueKind::Float);
  if (s == "double")
    return TypeRef(ValueKind::Double);
  if (s == "string")
    return TypeRef(ValueKind::String);
  if (s == "wchar_t")
    return TypeRef(ValueKind::WChar);
  if (s == "wstring") {
    TypeRef t(ValueKind::Ptr);
    t.element = std::make_shared<TypeRef>(ValueKind::WChar);
    return t;
  }
  if (s == "unsigned char" || s == "unsigned byte")
    return TypeRef(ValueKind::UByte);
  if (s == "unsigned short")
    return TypeRef(ValueKind::UShort);
  if (s == "unsigned" || s == "unsigned int")
    return TypeRef(ValueKind::UInt);
  if (s == "unsigned long")
    return TypeRef(ValueKind::ULong);
  if (s == "long long" || s == "long long int")
    return TypeRef(ValueKind::LongLong);
  if (s == "unsigned long long" || s == "unsigned long long int")
    return TypeRef(ValueKind::ULongLong);
  if (s == "long double")
    return TypeRef(ValueKind::LongDouble);
  if (s == "ptr" || s == "*")
    return TypeRef(ValueKind::Ptr);
  if (s == "struct")
    return TypeRef(ValueKind::Struct);
  return TypeRef(ValueKind::Void);
}

inline bool isFloatKind(ValueKind k) {
  return k == ValueKind::Float || k == ValueKind::Double ||
         k == ValueKind::LongDouble;
}

inline bool isIntegerKind(ValueKind k) {
  switch (k) {
  case ValueKind::Byte:
  case ValueKind::Bool:
  case ValueKind::Short:
  case ValueKind::Int:
  case ValueKind::Long:
  case ValueKind::UByte:
  case ValueKind::UShort:
  case ValueKind::UInt:
  case ValueKind::ULong:
  case ValueKind::LongLong:
  case ValueKind::ULongLong:
  case ValueKind::WChar:
    return true;
  default:
    return false;
  }
}

inline bool isUnsignedKind(ValueKind k) {
  return k == ValueKind::UByte || k == ValueKind::UShort ||
         k == ValueKind::UInt || k == ValueKind::ULong ||
         k == ValueKind::ULongLong || k == ValueKind::WChar;
}

inline bool isNumericKind(ValueKind k) {
  return isIntegerKind(k) || isFloatKind(k);
}

inline ValueKind runtimeKind(ValueKind k) {
  switch (k) {
  case ValueKind::LongDouble:
    return ValueKind::Double;
  case ValueKind::WChar:
    return ValueKind::UShort;
  case ValueKind::WideString:
    return ValueKind::Ptr;
  case ValueKind::UByte:
  case ValueKind::UShort:
  case ValueKind::UInt:
  case ValueKind::ULong:
  case ValueKind::LongLong:
  case ValueKind::ULongLong:
    return k;
  default:
    return k;
  }
}

enum class Op : std::uint8_t {
  PushConst,
  PushLocal,
  PushLocalRaw,
  StoreLocal,
  PushGlobal,
  StoreGlobal,
  Deref,
  StoreDeref,
  FieldLoad,
  FieldStore,
  IndexLoad,
  IndexStore,
  Bin,
  Un,
  Jmp,
  Jz,
  Jnz,
  Call,
  CallExt,
  AllocStruct,
  AddressOfLocal,
  MakeArray,
  ArraySize,
  ArrayPush,
  ArrayClear,
  CopyArray,
  ArrayPop,
  ArrayInsert,
  ArrayErase,
  ResolveLocal,
  Return,
  Pop,
  Dup,
  Malloc,
  Free,
  Print,
  Input,
  MakeFixedArray,
  Halt,
  NumCast,
  CallModule,
  PushModuleGlobal,
  StoreModuleGlobal,
  AddInt,
  SubInt,
  MulInt,
  DivInt,
  AddFloat,
  SubFloat,
  MulFloat,
  DivFloat,
  EqInt,
  NeInt,
  LtInt,
  LeInt,
  GtInt,
  GeInt,
  EqFloat,
  NeFloat,
  LtFloat,
  LeFloat,
  GtFloat,
  GeFloat,
  JmpS,
  JzS,
  JnzS,
  AddLocalConst,
  AddLocalLocal,
  AddLocalsReturn,
  ReturnLocal,
  ReturnConst,
  LtLocalConstJz,
  CallNative,
  NewStruct,
  IndexAddress,
  BindLocal,
  FunctionAddress,
  ModuleFunctionAddress,
  AddressOfData,
  StringAppend,
  Cast,
  ArrayCapacity,
  ArrayReserve,
  ArrayResize,
  CallVirt,
  FieldAddress,
  CloneValue,

  BitFieldLoad,
  BitFieldStore
};

std::size_t instructionLength(const std::vector<std::uint8_t> &code,
                              std::size_t pos);

enum class BinOp : std::uint8_t {
  Add,
  Sub,
  Mul,
  Div,
  Mod,
  Eq,
  Ne,
  Lt,
  Le,
  Gt,
  Ge,
  And,
  Or,
  BitOr,
  BitXor,
  BitAnd,
  Shl,
  Shr
};

enum class UnOp : std::uint8_t { Neg, Not, BitNot, Inc, Dec };

struct Constant {
  ValueKind kind = ValueKind::Void;
  std::int64_t i = 0;
  double d = 0.0;
  std::string s;
};

struct FieldInfo {
  std::string name;
  TypeRef type;
  std::uint32_t offset = 0;
  bool hasDefault = false;
  ValueKind defaultKind = ValueKind::Int;
  std::int64_t defaultInt = 0;
  double defaultDouble = 0.0;
  std::string defaultString;
  AccessLevel access = AccessLevel::Public;

  bool isBitfield = false;
  std::uint8_t bitOffset = 0;
  std::uint8_t bitWidth = 0;
};

struct StructInfo {
  std::string name;
  std::int32_t baseId = -1;
  std::vector<FieldInfo> fields;
  std::uint32_t size = 0;
  std::int32_t ctorFunc = -1;
  std::vector<std::int32_t> ctorFuncs;
  std::unordered_map<std::string, std::int32_t> operators;
  bool hasVptr = false;
  std::int32_t dtorFunc = -1;
  std::unordered_map<std::string, std::int32_t> methods;
  std::unordered_map<std::string, AccessLevel> methodAccess;

  std::vector<std::int32_t> vtable;
  std::unordered_map<std::string, std::int32_t> virtualSlots;
  bool isClass = false;
  bool isUnion = false;
};

struct Signature {
  std::vector<TypeRef> params;
  TypeRef ret;
};

struct FunctionInfo {

  struct DefaultArgExpr {
    bool hasExpr = false;
    std::size_t begin = 0;
    std::size_t end = 0;
  };

  std::string name;
  std::string callName;
  Signature sig;
  std::vector<std::string> paramNames;
  std::vector<TypeRef> locals;
  std::vector<std::uint8_t> code;
  std::int32_t structId = -1;
  std::int32_t paramCount = 0;
  bool isCtor = false;
  bool isDtor = false;
  bool isConst = false;
  bool isVirtual = false;
  bool isOverride = false;
  bool isLeaf = true;
  bool isStatic = false;
  std::uint8_t callConv = 0;
  std::vector<std::int32_t> referencedLocals;
  std::vector<std::int64_t> paramDefaults;
  std::vector<DefaultArgExpr> paramDefaultExprs;
};

inline bool isInlineAggregate(const TypeRef &t) {
  return t.kind == ValueKind::Struct ||
         (t.kind == ValueKind::Array && t.arrayLength >= 0);
}

inline constexpr std::int64_t kNoParamDefault =
    std::numeric_limits<std::int64_t>::min();

struct GlobalInfo {
  std::string name;
  TypeRef type;
  bool isStatic = false;
};

struct AliasInfo {
  std::string name;
  TypeRef type;
};

struct NativeSig {
  enum class CallConv : std::uint8_t { Cdecl, StdCall };
  TypeRef ret;
  std::vector<TypeRef> params;
  CallConv conv = CallConv::Cdecl;
  bool variadic = false;
  std::uint32_t namedParams = 0;
};

inline constexpr std::uint64_t kFuncHandleMagic = 0x4C4D464EULL;
inline std::int64_t makeFuncHandle(std::int32_t fid) {
  return static_cast<std::int64_t>((kFuncHandleMagic << 32) |
                                   static_cast<std::uint32_t>(fid));
}
inline bool isFuncHandle(std::int64_t v) {
  return (static_cast<std::uint64_t>(v) >> 32) == kFuncHandleMagic;
}

struct Program {
  std::vector<Constant> constants;
  std::vector<StructInfo> structs;
  std::vector<FunctionInfo> functions;
  std::vector<GlobalInfo> globals;
  std::vector<AliasInfo> aliases;
  std::vector<NativeSig> nativeSigs;
  std::int32_t globalInitFunc = -1;
  std::unordered_map<std::string, std::vector<std::int32_t>> globalFunctions;
  std::int32_t mainFunc = -1;
};

class ByteWriter {
public:
  explicit ByteWriter(std::vector<std::uint8_t> &out) : out_(out) {}

  void u8(std::uint8_t v) { out_.push_back(v); }
  void i32(std::int32_t v) { pod(v); }
  void u32(std::uint32_t v) { pod(v); }
  void i64(std::int64_t v) { pod(v); }
  void f64(double v) { pod(v); }
  void raw(const std::vector<std::uint8_t> &bytes) {
    out_.insert(out_.end(), bytes.begin(), bytes.end());
  }
  void str(const std::string &s) {
    u32(static_cast<std::uint32_t>(s.size()));
    out_.insert(out_.end(), s.begin(), s.end());
  }

private:
  template <typename T> void pod(const T &v) {
    std::uint8_t buf[sizeof(T)];
    std::memcpy(buf, &v, sizeof(T));
    out_.insert(out_.end(), buf, buf + sizeof(T));
  }
  std::vector<std::uint8_t> &out_;
};

class ByteReader {
public:
  ByteReader(const std::vector<std::uint8_t> &data, std::size_t pos = 0)
      : data_(data), pos_(pos) {}

  bool good() const { return good_ && pos_ <= data_.size(); }
  std::size_t pos() const { return pos_; }

  std::uint8_t u8() {
    if (pos_ >= data_.size()) {
      good_ = false;
      return 0;
    }
    return data_[pos_++];
  }
  std::int32_t i32() { return pod<std::int32_t>(); }
  std::uint32_t u32() { return pod<std::uint32_t>(); }
  std::int64_t i64() { return pod<std::int64_t>(); }
  double f64() { return pod<double>(); }
  void raw(std::size_t count, std::vector<std::uint8_t> &out) {
    if (!good() || pos_ > data_.size() || count > data_.size() - pos_) {
      good_ = false;
      out.clear();
      return;
    }
    out.assign(data_.begin() + static_cast<std::ptrdiff_t>(pos_),
               data_.begin() + static_cast<std::ptrdiff_t>(pos_ + count));
    pos_ += count;
  }
  std::string str() {
    std::uint32_t n = u32();
    if (!good() || pos_ > data_.size() || n > data_.size() - pos_) {
      good_ = false;
      return {};
    }
    std::string s(reinterpret_cast<const char *>(data_.data() + pos_), n);
    pos_ += n;
    return s;
  }

private:
  template <typename T> T pod() {
    if (!good() || pos_ > data_.size() || sizeof(T) > data_.size() - pos_) {
      good_ = false;
      return T{};
    }
    T v{};
    std::memcpy(&v, data_.data() + pos_, sizeof(T));
    pos_ += sizeof(T);
    return v;
  }
  const std::vector<std::uint8_t> &data_;
  std::size_t pos_ = 0;
  bool good_ = true;
};

std::vector<std::uint8_t> serializeProgram(const Program &program);
bool deserializeProgram(const std::vector<std::uint8_t> &data,
                        Program &program);

Program
parseProgram(const std::vector<std::string> &tokens,
             const std::vector<std::string> &strings,
             const std::unordered_map<std::string, funcInfo> &externalFunctions,
             const std::unordered_map<std::string, moduleInfo> &modules,
             const std::vector<TokenPos> &positions, const std::string &source,
             std::string &err);

inline Program
parseProgram(const std::vector<std::string> &tokens,
             const std::vector<std::string> &strings,
             const std::unordered_map<std::string, funcInfo> &externalFunctions,
             const std::vector<TokenPos> &positions, const std::string &source,
             std::string &err) {
  return parseProgram(tokens, strings, externalFunctions, {}, positions, source,
                      err);
}

Program parseProgram(
    const std::vector<std::string> &tokens,
    const std::vector<std::string> &strings,
    const std::unordered_map<std::string, funcInfo> &externalFunctions = {});

struct MacroDef {
  std::vector<std::string> params;
  std::string body;
  bool functionLike = false;
};

inline bool ppIsIdentChar(char c) {
  unsigned char u = static_cast<unsigned char>(c);
  return std::isalnum(u) != 0 || c == '_';
}

inline std::string ppTrim(const std::string &s) {
  std::size_t a = 0, b = s.size();
  while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r'))
    ++a;
  while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r'))
    --b;
  return s.substr(a, b - a);
}

inline std::string ppReplaceWord(const std::string &text,
                                 const std::string &word,
                                 const std::string &replacement) {
  if (word.empty()) {
    return text;
  }

  std::vector<bool> inLiteral(text.size(), false);
  bool quoted = false;
  char quote = 0;
  bool escaped = false;
  for (std::size_t k = 0; k < text.size(); ++k) {
    const char c = text[k];
    if (quoted) {
      inLiteral[k] = true;
      if (escaped) {
        escaped = false;
        continue;
      }
      if (c == '\\') {
        escaped = true;
        continue;
      }
      if (c == quote) {
        quoted = false;
      }
    } else if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      inLiteral[k] = true;
    }
  }
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    std::size_t f = text.find(word, i);
    if (f == std::string::npos) {
      out += text.substr(i);
      break;
    }
    if (inLiteral[f]) {
      std::size_t afterLiteral = f + word.size();
      out += text.substr(i, afterLiteral - i);
      i = afterLiteral;
      continue;
    }
    bool leftOk = f == 0 || !ppIsIdentChar(text[f - 1]);
    std::size_t after = f + word.size();
    bool rightOk = after >= text.size() || !ppIsIdentChar(text[after]);
    if (leftOk && rightOk) {
      out += text.substr(i, f - i);
      out += replacement;
    } else {
      out += text.substr(i, after - i);
    }
    i = after;
  }
  return out;
}

inline std::string ppExpandFunctionMacro(const std::string &text,
                                         const std::string &name,
                                         const MacroDef &macro) {
  std::vector<bool> inLiteral(text.size(), false);
  bool quoted = false;
  char quote = 0;
  bool escaped = false;
  for (std::size_t k = 0; k < text.size(); ++k) {
    const char c = text[k];
    if (quoted) {
      inLiteral[k] = true;
      if (escaped) {
        escaped = false;
        continue;
      }
      if (c == '\\') {
        escaped = true;
        continue;
      }
      if (c == quote) {
        quoted = false;
      }
    } else if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      inLiteral[k] = true;
    }
  }
  std::string out;
  out.reserve(text.size());
  std::size_t i = 0;
  while (i < text.size()) {
    std::size_t f = text.find(name, i);
    if (f == std::string::npos) {
      out += text.substr(i);
      break;
    }
    if (inLiteral[f]) {
      std::size_t afterLiteral = f + name.size();
      out += text.substr(i, afterLiteral - i);
      i = afterLiteral;
      continue;
    }
    std::size_t afterName = f + name.size();
    bool leftOk = f == 0 || !ppIsIdentChar(text[f - 1]);
    bool parenOk = afterName < text.size() && text[afterName] == '(';
    if (!leftOk || !parenOk) {
      out += text.substr(i, afterName - i);
      i = afterName;
      continue;
    }
    int depth = 0;
    std::size_t j = afterName;
    for (; j < text.size(); ++j) {
      if (text[j] == '"') {
        ++j;
        while (j < text.size() && text[j] != '"') {
          if (text[j] == '\\')
            ++j;
          ++j;
        }
      } else if (text[j] == '(') {
        ++depth;
      } else if (text[j] == ')') {
        --depth;
        if (depth == 0) {
          ++j;
          break;
        }
      }
    }
    if (depth != 0) {
      out += text.substr(i);
      break;
    }
    std::string argText = text.substr(afterName + 1, j - afterName - 2);
    std::vector<std::string> args;
    std::size_t start = 0;
    int d = 0;
    for (std::size_t k = 0; k <= argText.size(); ++k) {
      char ch = k < argText.size() ? argText[k] : ',';
      if ((ch == ',' && d == 0) || k == argText.size()) {
        args.push_back(ppTrim(argText.substr(start, k - start)));
        start = k + 1;
      } else if (ch == '(' || ch == '[' || ch == '{') {
        ++d;
      } else if (ch == ')' || ch == ']' || ch == '}') {
        --d;
      }
    }
    std::string replacement = macro.body;
    for (std::size_t p = 0; p < macro.params.size() && p < args.size(); ++p) {
      replacement = ppReplaceWord(replacement, macro.params[p], args[p]);
    }
    out += text.substr(i, f - i);
    out += replacement;
    i = j;
  }
  return out;
}

inline std::string ppExpandOnce(const std::string &text,
                                const std::map<std::string, MacroDef> &macros) {
  std::string out;
  out.reserve(text.size());
  bool quoted = false;
  char quote = 0;
  bool escaped = false;
  std::size_t i = 0;
  while (i < text.size()) {
    const char c = text[i];
    if (quoted) {
      out += c;
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == quote) {
        quoted = false;
      }
      ++i;
      continue;
    }
    if (c == '"' || c == '\'') {
      quoted = true;
      quote = c;
      out += c;
      ++i;
      continue;
    }
    if (ppIsIdentChar(c)) {
      const std::size_t start = i;
      while (i < text.size() && ppIsIdentChar(text[i])) {
        ++i;
      }
      const std::string word = text.substr(start, i - start);
      const auto it = macros.find(word);
      if (it == macros.end()) {
        out += word;
        continue;
      }
      if (!it->second.functionLike) {
        out += it->second.body;
        continue;
      }
      out += ppExpandFunctionMacro(text.substr(start), word, it->second);
      break;
    }
    out += c;
    ++i;
  }
  return out;
}

inline std::string ppExpandAll(const std::string &text,
                               const std::map<std::string, MacroDef> &macros) {
  std::string expanded = text;
  for (int round = 0; round < 16; ++round) {
    std::string next = ppExpandOnce(expanded, macros);
    if (next == expanded) {
      break;
    }
    expanded = std::move(next);
  }
  return expanded;
}

struct PpExprParser {
  const std::string &text;
  std::size_t pos = 0;

  void ws() {
    while (pos < text.size() &&
           std::isspace(static_cast<unsigned char>(text[pos]))) {
      ++pos;
    }
  }
  bool eat(const char *op) {
    ws();
    const std::size_t n = std::strlen(op);
    if (text.compare(pos, n, op) == 0) {
      pos += n;
      return true;
    }
    return false;
  }
  std::int64_t parse() { return parseOr(); }

  std::int64_t parseOr() {
    std::int64_t v = parseAnd();
    while (eat("||")) {
      v = (v != 0 || parseAnd() != 0) ? 1 : 0;
    }
    return v;
  }
  std::int64_t parseAnd() {
    std::int64_t v = parseBitOr();
    while (eat("&&")) {
      v = (v != 0 && parseBitOr() != 0) ? 1 : 0;
    }
    return v;
  }
  std::int64_t parseBitOr() {
    std::int64_t v = parseBitXor();
    while (true) {
      ws();
      if (pos < text.size() && text[pos] == '|' &&
          (pos + 1 >= text.size() || text[pos + 1] != '|') &&
          (pos + 1 >= text.size() || text[pos + 1] != '=')) {
        ++pos;
        v |= parseBitXor();
      } else {
        return v;
      }
    }
  }
  std::int64_t parseBitXor() {
    std::int64_t v = parseBitAnd();
    while (eat("^")) {
      v ^= parseBitAnd();
    }
    return v;
  }
  std::int64_t parseBitAnd() {
    std::int64_t v = parseEquality();
    while (true) {
      ws();
      if (pos < text.size() && text[pos] == '&' &&
          (pos + 1 >= text.size() || text[pos + 1] != '&') &&
          (pos + 1 >= text.size() || text[pos + 1] != '=')) {
        ++pos;
        v &= parseEquality();
      } else {
        return v;
      }
    }
  }
  std::int64_t parseEquality() {
    std::int64_t v = parseRelational();
    while (true) {
      if (eat("==")) {
        v = (v == parseRelational()) ? 1 : 0;
      } else if (eat("!=")) {
        v = (v != parseRelational()) ? 1 : 0;
      } else {
        return v;
      }
    }
  }
  std::int64_t parseRelational() {
    std::int64_t v = parseShift();
    while (true) {
      if (eat("<=")) {
        v = (v <= parseShift()) ? 1 : 0;
      } else if (eat(">=")) {
        v = (v >= parseShift()) ? 1 : 0;
      } else if (eat("<")) {
        v = (v < parseShift()) ? 1 : 0;
      } else if (eat(">")) {
        v = (v > parseShift()) ? 1 : 0;
      } else {
        return v;
      }
    }
  }
  std::int64_t parseShift() {
    std::int64_t v = parseAdditive();
    while (true) {
      if (eat("<<")) {
        v <<= parseAdditive();
      } else if (eat(">>")) {
        v >>= parseAdditive();
      } else {
        return v;
      }
    }
  }
  std::int64_t parseAdditive() {
    std::int64_t v = parseMultiplicative();
    while (true) {
      if (eat("+")) {
        v += parseMultiplicative();
      } else if (eat("-")) {
        v -= parseMultiplicative();
      } else {
        return v;
      }
    }
  }
  std::int64_t parseMultiplicative() {
    std::int64_t v = parseUnary();
    while (true) {
      if (eat("*")) {
        v *= parseUnary();
      } else if (eat("/")) {
        const std::int64_t d = parseUnary();
        v = d ? v / d : 0;
      } else if (eat("%")) {
        const std::int64_t d = parseUnary();
        v = d ? v % d : 0;
      } else {
        return v;
      }
    }
  }
  std::int64_t parseUnary() {
    if (eat("!")) {
      return parseUnary() == 0 ? 1 : 0;
    }
    if (eat("~")) {
      return ~parseUnary();
    }
    if (eat("+")) {
      return parseUnary();
    }
    if (eat("-")) {
      return -parseUnary();
    }
    return parsePrimary();
  }
  std::int64_t parsePrimary() {
    ws();
    if (pos >= text.size()) {
      return 0;
    }
    if (text[pos] == '(') {
      ++pos;
      const std::int64_t v = parse();
      ws();
      if (pos < text.size() && text[pos] == ')') {
        ++pos;
      }
      return v;
    }
    if (text[pos] == '\'') {
      ++pos;
      std::int64_t v = 0;
      if (pos < text.size()) {
        if (text[pos] == '\\' && pos + 1 < text.size()) {
          ++pos;
          const char c = text[pos++];
          v = (c == 'n') ? '\n' : (c == 't') ? '\t' : (c == '0') ? 0 : c;
        } else {
          v = static_cast<unsigned char>(text[pos++]);
        }
      }
      while (pos < text.size() && text[pos] != '\'') {
        ++pos;
      }
      if (pos < text.size()) {
        ++pos;
      }
      return v;
    }
    if (std::isdigit(static_cast<unsigned char>(text[pos]))) {
      const std::size_t start = pos;
      while (pos < text.size() &&
             (std::isalnum(static_cast<unsigned char>(text[pos])) ||
              text[pos] == 'x' || text[pos] == 'X')) {
        ++pos;
      }
      try {
        std::size_t used = 0;
        const std::uint64_t v =
            std::stoull(text.substr(start, pos - start), &used, 0);
        return static_cast<std::int64_t>(v);
      } catch (...) {
        return 0;
      }
    }
    while (pos < text.size() && ppIsIdentChar(text[pos])) {
      ++pos;
    }
    return 0;
  }
};

inline std::string
ppExpandCondition(const std::string &expression,
                  const std::map<std::string, MacroDef> &macros) {
  std::string marked;
  marked.reserve(expression.size());
  for (std::size_t i = 0; i < expression.size();) {
    const std::size_t start = i;
    if (ppIsIdentChar(expression[i])) {
      while (i < expression.size() && ppIsIdentChar(expression[i])) {
        ++i;
      }
      const std::string word = expression.substr(start, i - start);
      if (word == "defined") {
        while (i < expression.size() &&
               std::isspace(static_cast<unsigned char>(expression[i]))) {
          ++i;
        }
        bool paren = false;
        if (i < expression.size() && expression[i] == '(') {
          paren = true;
          ++i;
        }
        while (i < expression.size() &&
               std::isspace(static_cast<unsigned char>(expression[i]))) {
          ++i;
        }
        const std::size_t nameStart = i;
        while (i < expression.size() && ppIsIdentChar(expression[i])) {
          ++i;
        }
        const std::string name = expression.substr(nameStart, i - nameStart);
        if (paren && i < expression.size() && expression[i] == ')') {
          ++i;
        }
        marked += macros.count(name) ? "1" : "0";
        continue;
      }
      marked += word;
      continue;
    }
    marked += expression[i++];
  }
  return ppExpandAll(marked, macros);
}

inline bool ppEvalCondition(const std::string &expression,
                            const std::map<std::string, MacroDef> &macros) {
  const std::string expanded = ppExpandCondition(expression, macros);
  PpExprParser parser{expanded};
  return parser.parse() != 0;
}

inline std::string preprocessSource(
    const std::string &source,
    const std::unordered_map<std::string, std::string> &initialMacros = {}) {
  std::map<std::string, MacroDef> macros;
  for (const auto &kv : initialMacros) {
    MacroDef imported;
    imported.body = kv.second;
    macros[kv.first] = std::move(imported);
  }
  struct PPFrame {
    bool parentActive = true;
    bool active = true;
    bool taken = false;
    bool seenElse = false;
  };
  std::vector<PPFrame> conditions;
  std::string t;
  auto activeNow = [&]() {
    return conditions.empty() || conditions.back().active;
  };
  auto directive = [&](const char *keyword) {
    const std::size_t n = std::strlen(keyword);
    return t.rfind(keyword, 0) == 0 && (t.size() == n || !ppIsIdentChar(t[n]));
  };

  std::istringstream in(source);
  std::string line;
  std::string out;
  while (std::getline(in, line)) {
    t = ppTrim(line);
    if (directive("#ifdef") || directive("#ifndef")) {
      const bool isDef = directive("#ifdef");
      const std::string name = ppTrim(t.substr(isDef ? 6 : 7));
      const bool parent = activeNow();
      const bool value =
          parent && (isDef ? macros.count(name) != 0 : macros.count(name) == 0);
      conditions.push_back(PPFrame{parent, value, value, false});
      out += "\n";
      continue;
    }
    if (directive("#if")) {
      const bool parent = activeNow();
      const bool value = parent && ppEvalCondition(ppTrim(t.substr(3)), macros);
      conditions.push_back(PPFrame{parent, value, value, false});
      out += "\n";
      continue;
    }
    if (directive("#elif")) {
      if (!conditions.empty()) {
        PPFrame &frame = conditions.back();
        const bool canEval =
            frame.parentActive && !frame.taken && !frame.seenElse;
        frame.active = canEval && ppEvalCondition(ppTrim(t.substr(5)), macros);
        frame.taken = frame.taken || frame.active;
      }
      out += "\n";
      continue;
    }
    if (directive("#else")) {
      if (!conditions.empty()) {
        PPFrame &frame = conditions.back();
        frame.active = frame.parentActive && !frame.taken && !frame.seenElse;
        frame.taken = frame.taken || frame.active;
        frame.seenElse = true;
      }
      out += "\n";
      continue;
    }
    if (directive("#endif")) {
      if (!conditions.empty()) {
        conditions.pop_back();
      }
      out += "\n";
      continue;
    }
    if (!activeNow()) {
      out += "\n";
      continue;
    }
    if (directive("#define")) {
      std::string rest = ppTrim(t.substr(7));
      std::size_t nameEnd = 0;
      while (nameEnd < rest.size() && ppIsIdentChar(rest[nameEnd]))
        ++nameEnd;
      std::string name = rest.substr(0, nameEnd);
      MacroDef macro;
      if (nameEnd < rest.size() && rest[nameEnd] == '(') {
        macro.functionLike = true;
        std::size_t close = rest.find(')', nameEnd + 1);
        if (close != std::string::npos) {
          std::string params = rest.substr(nameEnd + 1, close - nameEnd - 1);
          std::istringstream ps(params);
          std::string p;
          while (std::getline(ps, p, ',')) {
            p = ppTrim(p);
            if (!p.empty()) {
              macro.params.push_back(p);
            }
          }
          macro.body = ppTrim(rest.substr(close + 1));
        }
      } else {
        macro.body = ppTrim(rest.substr(nameEnd));
      }
      if (!name.empty()) {
        macros[name] = macro;
      }
      out += "\n";
      continue;
    }
    if (directive("#undef")) {
      macros.erase(ppTrim(t.substr(6)));
      out += "\n";
      continue;
    }
    if (directive("#pragma") || directive("#include")) {
      out += "\n";
      continue;
    }
    out += ppExpandAll(line, macros) + "\n";
  }
  return out;
}

inline std::unordered_map<std::string, std::string>
collectObjectMacros(const std::string &source) {
  std::unordered_map<std::string, std::string> result;
  std::istringstream in(source);
  std::string line;
  while (std::getline(in, line)) {
    const std::string t = ppTrim(line);
    if (t.rfind("#define", 0) == 0) {
      const std::string rest = ppTrim(t.substr(7));
      std::size_t nameEnd = 0;
      while (nameEnd < rest.size() && ppIsIdentChar(rest[nameEnd])) {
        ++nameEnd;
      }
      if (nameEnd == 0 || (nameEnd < rest.size() && rest[nameEnd] == '(')) {
        continue;
      }
      result[rest.substr(0, nameEnd)] = ppTrim(rest.substr(nameEnd));
    } else if (t.rfind("#undef", 0) == 0) {
      result.erase(ppTrim(t.substr(6)));
    }
  }
  return result;
}

inline std::vector<SourceLineInfo>
makeLineMap(const std::string &script, const std::string &file = "<source>") {
  std::vector<SourceLineInfo> map;
  std::istringstream in(script);
  std::string line;
  std::uint32_t lineNo = 0;
  while (std::getline(in, line)) {
    map.push_back({file, ++lineNo, line});
  }
  return map;
}

inline Program compileProgram(const std::string &script, std::string &err) {
  std::string processed = preprocessSource(script);
  const auto lineMap = makeLineMap(processed);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, {}, positions, processed, err);
}

inline Program compileProgram(const std::string &script) {
  std::string err;
  Program program = compileProgram(script, err);
  (void)err;
  return program;
}

inline Program compileProgram(
    const std::string &script,
    const std::unordered_map<std::string, funcInfo> &externalFunctions,
    std::string &err) {
  std::string processed = preprocessSource(script);
  const auto lineMap = makeLineMap(processed);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, externalFunctions, positions, processed,
                      err);
}

inline Program compileProgram(
    const std::string &script,
    const std::unordered_map<std::string, funcInfo> &externalFunctions) {
  std::string err;
  Program program = compileProgram(script, externalFunctions, err);
  (void)err;
  return program;
}

inline std::unordered_map<std::string, funcInfo>
resolveImportedFunctions(const std::string &script,
                         const std::unordered_map<std::string, library> &libs) {

  std::unordered_map<std::string, funcInfo> visible;
  auto builtinLib = libs.find("rpbuiltins");
  if (builtinLib != libs.end()) {
    for (const auto &fn : builtinLib->second.functions) {
      visible[fn.name] = fn;
      visible[builtinLib->first + "::" + fn.name] = fn;
    }
  }
  std::istringstream iss(script);
  std::string line;
  while (std::getline(iss, line)) {
    std::string s;
    for (char c : line)
      if (c != '\r' && c != '\t')
        s += c;
    auto first = s.find_first_not_of(' ');
    if (first == std::string::npos)
      continue;
    s = s.substr(first);
    auto last = s.find_last_not_of(' ');
    if (last != std::string::npos)
      s = s.substr(0, last + 1);
    if (s.rfind("//", 0) == 0)
      continue;
    if (!s.empty() && s.back() == ';')
      s.pop_back();
    last = s.find_last_not_of(' ');
    if (last != std::string::npos)
      s = s.substr(0, last + 1);

    if (s.rfind("import ", 0) == 0) {
      std::string libName = s.substr(7);
      auto it = libs.find(libName);
      if (it != libs.end()) {
        for (const auto &fn : it->second.functions) {
          visible[libName + "::" + fn.name] = fn;
        }
      }
    } else if (s.rfind("from ", 0) == 0) {
      std::string rest = s.substr(5);
      auto imp = rest.find(" import ");
      if (imp != std::string::npos) {
        std::string libName = rest.substr(0, imp);
        auto first2 = libName.find_first_not_of(' ');
        if (first2 != std::string::npos)
          libName = libName.substr(first2);
        auto last2 = libName.find_last_not_of(' ');
        if (last2 != std::string::npos)
          libName = libName.substr(0, last2 + 1);
        std::string what = rest.substr(imp + 8);
        auto it = libs.find(libName);
        if (it != libs.end()) {
          if (what.find('*') != std::string::npos) {
            for (const auto &fn : it->second.functions) {
              visible[fn.name] = fn;
              visible[libName + "::" + fn.name] = fn;
            }
          } else {
            std::istringstream names(what);
            std::string name;
            while (std::getline(names, name, ',')) {
              auto fa = name.find_first_not_of(' ');
              if (fa != std::string::npos)
                name = name.substr(fa);
              auto la = name.find_last_not_of(' ');
              if (la != std::string::npos)
                name = name.substr(0, la + 1);
              auto it2 = std::find_if(
                  it->second.functions.begin(), it->second.functions.end(),
                  [&](const funcInfo &f) { return f.name == name; });
              if (it2 != it->second.functions.end()) {
                visible[name] = *it2;
                visible[libName + "::" + name] = *it2;
              }
            }
          }
        }
      }
    }
  }
  return visible;
}

inline Program
compileProgram(const std::string &script,
               const std::unordered_map<std::string, library> &externalLibs,
               std::string &err) {
  std::string processed = preprocessSource(script);
  auto visible = resolveImportedFunctions(processed, externalLibs);
  const auto lineMap = makeLineMap(processed);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, visible, positions, processed, err);
}

inline Program compileProgram(
    const std::string &script,
    const std::unordered_map<std::string, library> &externalLibs,
    const std::unordered_map<std::string, std::string> &initialMacros,
    std::string &err) {
  std::string processed = preprocessSource(script, initialMacros);
  auto visible = resolveImportedFunctions(processed, externalLibs);
  const auto lineMap = makeLineMap(processed);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, visible, positions, processed, err);
}

inline Program compileProgram(
    const std::string &script,
    const std::unordered_map<std::string, library> &externalLibs,
    const std::unordered_map<std::string, std::string> &initialMacros,
    const std::vector<SourceLineInfo> &lineMap, std::string &err) {
  std::string processed = preprocessSource(script, initialMacros);
  auto visible = resolveImportedFunctions(processed, externalLibs);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, visible, positions, processed, err);
}

inline Program
compileProgram(const std::string &script,
               const std::unordered_map<std::string, library> &externalLibs) {
  std::string err;
  Program program = compileProgram(script, externalLibs, err);
  (void)err;
  return program;
}

inline Program
compileProgram(const std::string &script,
               const std::unordered_map<std::string, library> &externalLibs,
               const std::unordered_map<std::string, moduleInfo> &modules,
               std::string &err) {
  std::unordered_map<std::string, std::string> importedMacros;
  for (const auto &entry : modules) {
    for (const auto &macro : entry.second.macros) {
      importedMacros[macro.first] = macro.second;
    }
  }
  std::string processed = preprocessSource(script, importedMacros);
  auto visible = resolveImportedFunctions(processed, externalLibs);
  const auto lineMap = makeLineMap(processed);
  std::vector<std::string> strings;
  std::vector<TokenPos> positions;
  std::vector<std::string> tokens =
      getTokens(processed, strings, &positions, &lineMap);
  return parseProgram(tokens, strings, visible, modules, positions, processed,
                      err);
}

} // namespace lumen

#endif
