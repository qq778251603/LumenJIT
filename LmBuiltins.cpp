#include "LmTools.hpp"
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#ifdef __cplusplus
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LAPI extern "C"
#define LMEXP extern "C" __declspec(dllexport)
#else
#define LAPI extern "C"
#define LMEXP extern "C"
#endif
#else
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LAPI
#define LMEXP __declspec(dllexport)
#else
#define LAPI
#define LMEXP
#endif
#endif
#define LMABI_FUNC void *LVM, int argc, void **argv, char **argTypes
#define LMABI_SFUNC                                                            \
  void *LVM, void *self, int argc, void **argv, char **argTypes

namespace {

struct SourceValue {
  enum class Kind { Int, Double, String, Pointer, ByteArray } kind = Kind::Int;
  std::int64_t i = 0;
  double d = 0.0;
  const char *s = "";
  void *p = nullptr;
  std::size_t arrSize = 0;
  void *arrData = nullptr;
};

SourceValue readSource(void *arg, const std::string &type) {
  SourceValue v;
  if (arg == nullptr) {
    return v;
  }
  auto startsWith = [&](const std::string &t, const char *prefix) {
    std::size_t pl = std::strlen(prefix);
    return t.size() >= pl && t.compare(0, pl, prefix) == 0;
  };
  if (type == "string") {

    v.kind = SourceValue::Kind::String;
    auto *s = *static_cast<std::string **>(arg);
    v.s = s != nullptr ? s->c_str() : "";
  } else if (startsWith(type, "char*") || startsWith(type, "wchar_t*") ||
             startsWith(type, "const char*") ||
             startsWith(type, "const wchar_t*")) {

    v.kind = SourceValue::Kind::Pointer;
    v.p = *static_cast<void **>(arg);
  } else if (startsWith(type, "char[") || startsWith(type, "byte[")) {
    v.kind = SourceValue::Kind::ByteArray;
    void *ptr = *static_cast<void **>(arg);
    if (ptr != nullptr) {

      struct VecMirror {
        void *begin;
        void *end;
        void *cap;
      };
      auto *h = static_cast<VecMirror *>(ptr);
      v.arrData = h->begin;
      v.arrSize =
          h->begin && h->end
              ? static_cast<std::size_t>(static_cast<unsigned char *>(h->end) -
                                         static_cast<unsigned char *>(h->begin))
              : 0;
    }
  } else if (type == "*" || type == "ptr" || type == "struct") {
    v.kind = SourceValue::Kind::Pointer;
    v.p = *static_cast<void **>(arg);
  } else if (type == "float") {
    v.kind = SourceValue::Kind::Double;
    v.d = *static_cast<float *>(arg);
  } else if (type == "double") {
    v.kind = SourceValue::Kind::Double;
    v.d = *static_cast<double *>(arg);
  } else if (type == "short") {
    v.i = *static_cast<std::int16_t *>(arg);
  } else if (type == "ushort") {
    v.i = *static_cast<std::uint16_t *>(arg);
  } else if (type == "unsigned char") {

    v.i = *static_cast<std::uint8_t *>(arg);
  } else if (type == "char") {
    v.i = *static_cast<std::int8_t *>(arg);
  } else if (type == "wchar_t") {
    v.i = *static_cast<std::uint16_t *>(arg);
  } else if (type == "byte" || type == "bool") {
    v.i = *static_cast<std::uint8_t *>(arg);
  } else if (type == "long" || type == "longlong" || type == "long long" ||
             type == "long long int") {

    v.i = *static_cast<std::int64_t *>(arg);
  } else if (type == "uint") {
    v.i = *static_cast<std::uint32_t *>(arg);
  } else if (type == "ulong" || type == "ulonglong" ||
             type == "unsigned long long") {
    v.i = static_cast<std::int64_t>(*static_cast<std::uint64_t *>(arg));
  } else {
    v.i = *static_cast<std::int32_t *>(arg);
  }
  return v;
}

SourceValue readBuiltinSource(int argc, void **argv, char **argTypes) {
  if (argc < 1 || argv == nullptr) {
    return SourceValue{};
  }

  for (int i = 0; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const char *t =
        (argTypes != nullptr && argTypes[i] != nullptr) ? argTypes[i] : "";

    if (std::strcmp(t, "string") == 0 && i < argc - 1) {
      auto *sp = *static_cast<std::string **>(argv[i]);
      const char *s = sp != nullptr ? sp->c_str() : "";
      if (s != nullptr && (std::strlen(s) <= 16) &&
          (std::strchr(s, '[') || std::strchr(s, '*') ||
           std::strcmp(s, "int") == 0 || std::strcmp(s, "long") == 0 ||
           std::strcmp(s, "char") == 0 || std::strcmp(s, "wchar_t") == 0 ||
           std::strcmp(s, "short") == 0 ||
           std::strcmp(s, "unsigned char") == 0 ||
           std::strcmp(s, "unsigned short") == 0 ||
           std::strcmp(s, "unsigned int") == 0 ||
           std::strcmp(s, "unsigned long") == 0 ||
           std::strcmp(s, "unsigned long long") == 0 ||
           std::strcmp(s, "long long") == 0 ||
           std::strcmp(s, "long double") == 0)) {
        continue;
      }
    }

    return readSource(argv[i], t);
  }
  return SourceValue{};
}

std::int64_t sourceToInt(const SourceValue &v) {
  switch (v.kind) {
  case SourceValue::Kind::ByteArray: {
    if (v.arrData == nullptr) {
      return 0;
    }
    std::string text(reinterpret_cast<const char *>(v.arrData), v.arrSize);
    if (text == "true") {
      return 1;
    }
    if (text == "false") {
      return 0;
    }
    return std::strtoll(text.c_str(), nullptr, 0);
  }
  case SourceValue::Kind::Double:
    return static_cast<std::int64_t>(v.d);
  case SourceValue::Kind::String: {
    std::string text = v.s != nullptr ? v.s : "";
    if (text == "true") {
      return 1;
    }
    if (text == "false") {
      return 0;
    }
    return std::strtoll(text.c_str(), nullptr, 0);
  }
  case SourceValue::Kind::Pointer:
    return reinterpret_cast<std::int64_t>(v.p);
  default:
    return v.i;
  }
}

double sourceToDouble(const SourceValue &v) {
  switch (v.kind) {
  case SourceValue::Kind::Double:
    return v.d;
  case SourceValue::Kind::String: {
    std::string text = v.s != nullptr ? v.s : "";
    if (text == "true") {
      return 1.0;
    }
    if (text == "false") {
      return 0.0;
    }
    return std::strtod(text.c_str(), nullptr);
  }
  default:
    return static_cast<double>(sourceToInt(v));
  }
}

std::string sourceToString(const SourceValue &v) {
  switch (v.kind) {
  case SourceValue::Kind::ByteArray: {
    if (v.arrData == nullptr || v.arrSize == 0) {
      return "";
    }
    auto *bytes = static_cast<const unsigned char *>(v.arrData);
    return std::string(reinterpret_cast<const char *>(bytes), v.arrSize);
  }
  case SourceValue::Kind::String:
    return v.s != nullptr ? v.s : "";
  case SourceValue::Kind::Double:
    return std::to_string(v.d);
  case SourceValue::Kind::Pointer: {
    std::ostringstream os;
    os << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(v.p);
    return os.str();
  }
  default:
    return std::to_string(v.i);
  }
}

bool sourceToBool(const SourceValue &v) {
  if (v.kind == SourceValue::Kind::String) {
    return v.s != nullptr && v.s[0] != '\0' && std::string(v.s) != "false";
  }
  if (v.kind == SourceValue::Kind::Pointer) {
    return v.p != nullptr;
  }
  return v.i != 0 || (v.kind == SourceValue::Kind::Double && v.d != 0.0);
}

} // namespace

struct VectorMirror {
  void *begin;
  void *end;
  void *cap;
};

extern "C" void *lumen_builtin_print(LMABI_FUNC) {

  bool typed = argTypes != nullptr;
  for (int i = 0; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const char *at = typed ? argTypes[i] : nullptr;
    if (at == nullptr) {
      typed = false;
    }
    if (typed && std::strcmp(at, "string") != 0) {
      std::cout << sourceToString(readSource(argv[i], at));
    } else {
      auto *s = *static_cast<std::string **>(argv[i]);
      std::cout << (s != nullptr ? *s : std::string());
    }
  }
  return nullptr;
}

LAPI void *lumen_builtin_println(LMABI_FUNC) {
  lumen_builtin_print(LVM, argc, argv, argTypes);
  std::cout << '\n';
  return nullptr;
}

LAPI void *lumen_builtin_input(LMABI_FUNC) {
  (void)argTypes;
  if (argc > 0 && argv[0] != nullptr) {
    auto *prompt = *static_cast<std::string **>(argv[0]);
    if (prompt != nullptr) {
      std::cout << *prompt;
    }
  }
  static thread_local std::string line;
  std::getline(std::cin, line);
  return &line;
}

LAPI void *lumen_builtin_malloc(LMABI_FUNC) {
  (void)argTypes;
  if (argc < 1 || argv[0] == nullptr) {
    return nullptr;
  }
  std::int32_t size = *static_cast<std::int32_t *>(argv[0]);
  return std::malloc(size > 0 ? static_cast<std::size_t>(size) : 1);
}

LAPI void *lumen_builtin_memcpy(LMABI_FUNC) {
  (void)argTypes;
  if (argc < 3 || argv[0] == nullptr || argv[1] == nullptr ||
      argv[2] == nullptr) {
    return nullptr;
  }
  void *dst = *static_cast<void **>(argv[0]);
  const void *src = *static_cast<const void **>(argv[1]);
  std::int32_t count = *static_cast<std::int32_t *>(argv[2]);
  if (dst != nullptr && src != nullptr && count > 0) {
    std::memcpy(dst, src, static_cast<std::size_t>(count));
  }
  return dst;
}

LAPI void *lumen_builtin_memset(LMABI_FUNC) {
  (void)argTypes;
  if (argc < 3 || argv[0] == nullptr || argv[1] == nullptr ||
      argv[2] == nullptr) {
    return nullptr;
  }
  void *dst = *static_cast<void **>(argv[0]);
  std::int32_t value = *static_cast<std::int32_t *>(argv[1]);
  std::int32_t count = *static_cast<std::int32_t *>(argv[2]);
  if (dst != nullptr && count > 0) {
    std::memset(dst, static_cast<int>(value), static_cast<std::size_t>(count));
  }
  return dst;
}

LAPI void *lumen_builtin_vec_from_raw(LMABI_FUNC) {
  static thread_local std::vector<unsigned char> buffer;
  static thread_local VectorMirror mirror;
  if (argc < 3 || argv == nullptr || argv[0] == nullptr) {
    return nullptr;
  }
  void *src = *static_cast<void **>(argv[0]);
  std::int64_t count = sourceToInt(readSource(
      argv[1],
      (argTypes != nullptr && argTypes[1] != nullptr) ? argTypes[1] : "int"));
  std::int64_t elemSize = sourceToInt(readSource(
      argv[2],
      (argTypes != nullptr && argTypes[2] != nullptr) ? argTypes[2] : "int"));
  if (count < 0) {
    count = 0;
  }
  if (elemSize <= 0) {
    elemSize = 1;
  }
  std::size_t bytes =
      static_cast<std::size_t>(count) * static_cast<std::size_t>(elemSize);
  buffer.resize(bytes);
  if (src != nullptr && bytes > 0) {
    std::memcpy(buffer.data(), src, bytes);
  }
  mirror.begin = bytes > 0 ? static_cast<void *>(buffer.data()) : nullptr;
  mirror.end = bytes > 0 ? static_cast<void *>(buffer.data() + bytes) : nullptr;
  mirror.cap = mirror.end;
  return &mirror;
}

LAPI void *lumen_builtin_free(LMABI_FUNC) {
  (void)argTypes;
  if (argc > 0 && argv[0] != nullptr) {
    std::free(*static_cast<void **>(argv[0]));
  }
  return nullptr;
}

LAPI void *lumen_builtin_new(LMABI_FUNC) {
  (void)argTypes;
  if (argc < 1 || argv[0] == nullptr) {
    return nullptr;
  }
  std::int64_t size = sourceToInt(readSource(
      argv[0],
      (argTypes != nullptr && argTypes[0] != nullptr) ? argTypes[0] : "int"));
  if (size <= 0) {
    size = 1;
  }
  return std::calloc(static_cast<std::size_t>(size), 1);
}

LAPI void *lumen_builtin_delete(LMABI_FUNC) {
  (void)argTypes;
  if (argc > 0 && argv[0] != nullptr) {
    std::free(*static_cast<void **>(argv[0]));
  }
  return nullptr;
}

LAPI void *lumen_builtin_to_string(LMABI_FUNC) {
  static thread_local std::string value;

  if (argc >= 2 && argTypes != nullptr && argTypes[0] != nullptr &&
      argTypes[1] != nullptr && std::strcmp(argTypes[1], "string") != 0) {
    std::int64_t count = sourceToInt(readSource(argv[0], argTypes[0]));
    std::int64_t ch = sourceToInt(readSource(argv[1], argTypes[1]));
    if (count > 0) {
      value.assign(static_cast<std::size_t>(count), static_cast<char>(ch));
    } else {
      value.clear();
    }
    return &value;
  }
  SourceValue source = readBuiltinSource(argc, argv, argTypes);

  if (argc == 1 && source.kind == SourceValue::Kind::Pointer) {
    value = source.p != nullptr
                ? std::string(static_cast<const char *>(source.p))
                : std::string();
    return &value;
  }
  value = sourceToString(source);
  return &value;
}

LAPI void *lumen_builtin_to_char(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::int8_t value = 0;
  value = static_cast<std::int8_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_wchar(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint16_t value = 0;
  value = static_cast<std::uint16_t>(sourceToInt(source));
  return &value;
}

static std::wstring utf8ToUtf16Le(const std::string &utf8) {
  std::wstring out;
  std::size_t i = 0;
  while (i < utf8.size()) {
    unsigned char c = static_cast<unsigned char>(utf8[i]);
    std::uint32_t cp = 0;
    std::size_t extra = 0;
    if (c < 0x80) {
      cp = c;
      extra = 0;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      extra = 1;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      extra = 2;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      extra = 3;
    } else {
      ++i;
      continue;
    }
    if (extra != 0 && i + extra >= utf8.size()) {
      ++i;
      continue;
    }
    bool ok = true;
    for (std::size_t k = 1; k <= extra && ok; ++k) {
      unsigned char cc = static_cast<unsigned char>(utf8[i + k]);
      if ((cc & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      cp = (cp << 6) | (cc & 0x3F);
    }
    if (!ok) {
      ++i;
      continue;
    }
    i += extra + 1;
    if (cp >= 0x10000) {
      cp -= 0x10000;
      out.push_back(static_cast<wchar_t>(0xD800 + (cp >> 10)));
      out.push_back(static_cast<wchar_t>(0xDC00 + (cp & 0x3FF)));
    } else {
      out.push_back(static_cast<wchar_t>(cp));
    }
  }
  return out;
}

LAPI void *lumen_builtin_to_wstring(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::wstring value;
  value = utf8ToUtf16Le(sourceToString(source));
  return reinterpret_cast<void *>(const_cast<wchar_t *>(value.c_str()));
}

LAPI void *lumen_builtin_wstring_size(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  const std::uint16_t *units = nullptr;
  if (argc > 0 && argv[0] != nullptr) {
    units = *reinterpret_cast<const std::uint16_t **>(argv[0]);
  }
  std::int64_t n = 0;
  if (units != nullptr) {
    while (units[n] != 0) {
      ++n;
    }
  }
  result = n;
  return &result;
}

static const char *argCStr(int i, int argc, void **argv) {
  if (i >= argc || argv[i] == nullptr) {
    return "";
  }
  auto *s = *static_cast<std::string **>(argv[i]);
  return s != nullptr ? s->c_str() : "";
}
static std::int64_t argInt(int i, int argc, void **argv) {
  if (i >= argc || argv[i] == nullptr) {
    return 0;
  }

  return *static_cast<const std::int32_t *>(argv[i]);
}
static std::int64_t argScalar(int i, int argc, void **argv, char **argTypes) {
  if (i >= argc || argv[i] == nullptr) {
    return 0;
  }
  return sourceToInt(readSource(
      argv[i],
      (argTypes != nullptr && argTypes[i] != nullptr) ? argTypes[i] : "int"));
}

LAPI void *lumen_builtin_string_find(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  const char *s = argCStr(0, argc, argv);
  const char *sub = argCStr(1, argc, argv);
  std::size_t pos = argc > 2 ? static_cast<std::size_t>(std::max<std::int64_t>(
                                   0, argInt(2, argc, argv)))
                             : 0;
  std::string text(s ? s : "");
  std::size_t found = text.find(sub ? sub : "", pos);
  result = found == std::string::npos ? -1 : static_cast<std::int64_t>(found);
  return &result;
}

LAPI void *lumen_builtin_string_rfind(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  const char *s = argCStr(0, argc, argv);
  const char *sub = argCStr(1, argc, argv);
  std::string text(s ? s : "");
  std::size_t pos = argc > 2 ? static_cast<std::size_t>(argInt(2, argc, argv))
                             : std::string::npos;
  std::size_t found = text.rfind(sub ? sub : "", pos);
  result = found == std::string::npos ? -1 : static_cast<std::int64_t>(found);
  return &result;
}

LAPI void *lumen_builtin_string_substr(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  const char *s = argCStr(0, argc, argv);
  std::string text(s ? s : "");
  std::size_t pos = argc > 1 ? static_cast<std::size_t>(std::max<std::int64_t>(
                                   0, argInt(1, argc, argv)))
                             : 0;
  std::size_t count = argc > 2 && argInt(2, argc, argv) >= 0
                          ? static_cast<std::size_t>(argInt(2, argc, argv))
                          : std::string::npos;
  result = text.substr((std::min)(pos, text.size()), count);
  return &result;
}

LAPI void *lumen_builtin_string_compare(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  const char *a = argCStr(0, argc, argv);
  const char *b = argCStr(1, argc, argv);
  int cmp = std::strcmp(a ? a : "", b ? b : "");
  result = cmp < 0 ? -1 : (cmp > 0 ? 1 : 0);
  return &result;
}

LAPI void *lumen_builtin_string_replace(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  std::string text(argCStr(0, argc, argv));
  std::size_t pos = static_cast<std::size_t>(
      std::max<std::int64_t>(0, argInt(1, argc, argv)));
  std::size_t count = argc > 2 && argInt(2, argc, argv) >= 0
                          ? static_cast<std::size_t>(argInt(2, argc, argv))
                          : std::string::npos;
  const char *repl = argCStr(3, argc, argv);
  pos = (std::min)(pos, text.size());
  std::size_t end = count >= text.size() - pos ? text.size() : pos + count;
  result = text.substr(0, pos) + (repl ? repl : "") + text.substr(end);
  return &result;
}

LAPI void *lumen_builtin_string_erase(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  std::string text(argCStr(0, argc, argv));
  std::size_t pos = static_cast<std::size_t>(
      std::max<std::int64_t>(0, argInt(1, argc, argv)));
  std::size_t count = argc > 2 && argInt(2, argc, argv) >= 0
                          ? static_cast<std::size_t>(argInt(2, argc, argv))
                          : std::string::npos;
  pos = (std::min)(pos, text.size());
  std::size_t end = count >= text.size() - pos ? text.size() : pos + count;
  result = text.substr(0, pos) + text.substr(end);
  return &result;
}

LAPI void *lumen_builtin_string_insert(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  std::string text(argCStr(0, argc, argv));
  std::size_t pos = static_cast<std::size_t>(
      std::max<std::int64_t>(0, argInt(1, argc, argv)));
  const char *ins = argCStr(2, argc, argv);
  pos = (std::min)(pos, text.size());
  result = text.substr(0, pos) + (ins ? ins : "") + text.substr(pos);
  return &result;
}

LAPI void *lumen_builtin_string_resize(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  std::string text(argCStr(0, argc, argv));
  std::size_t count = static_cast<std::size_t>(
      std::max<std::int64_t>(0, argInt(1, argc, argv)));
  char ch = argc > 2 ? static_cast<char>(argInt(2, argc, argv)) : '\0';
  text.resize(count, ch);
  result = text;
  return &result;
}

LAPI void *lumen_builtin_string_starts_with(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::string text(argCStr(0, argc, argv));
  std::string sub(argCStr(1, argc, argv));
  result = text.rfind(sub, 0) == 0 ? 1 : 0;
  return &result;
}

LAPI void *lumen_builtin_string_ends_with(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::string text(argCStr(0, argc, argv));
  std::string sub(argCStr(1, argc, argv));
  result = (text.size() >= sub.size() &&
            text.compare(text.size() - sub.size(), sub.size(), sub) == 0)
               ? 1
               : 0;
  return &result;
}

LAPI void *lumen_builtin_string_push_back(LMABI_FUNC) {
  static thread_local std::string result;
  std::string text(argCStr(0, argc, argv));
  text.push_back(static_cast<char>(argScalar(1, argc, argv, argTypes)));
  result = text;
  return &result;
}

LAPI void *lumen_builtin_string_append(LMABI_FUNC) {
  static thread_local std::string result;
  result = std::string(argCStr(0, argc, argv)) + argCStr(1, argc, argv);
  return &result;
}

LAPI void *lumen_builtin_string_pop_back(LMABI_FUNC) {
  static thread_local std::string result;
  result = argCStr(0, argc, argv);
  if (!result.empty()) {
    result.pop_back();
  }
  return &result;
}

LAPI void *lumen_builtin_string_clear(LMABI_FUNC) {
  static thread_local std::string result;
  result.clear();
  return &result;
}

static const std::uint16_t *argWStr(int i, int argc, void **argv) {
  if (i >= argc || argv[i] == nullptr) {
    return nullptr;
  }
  return *static_cast<const std::uint16_t **>(argv[i]);
}
static std::size_t wlen(const std::uint16_t *s) {
  if (!s) {
    return 0;
  }
  std::size_t n = 0;
  while (s[n] != 0) {
    ++n;
  }
  return n;
}
static thread_local std::vector<std::uint16_t> wbuffer;

static std::wstring toWide(const std::uint16_t *s) {
  std::wstring out;
  if (s) {
    while (*s != 0) {
      out.push_back(static_cast<wchar_t>(*s++));
    }
  }
  return out;
}
static const char *wideToBytes(const std::wstring &s) {
  wbuffer.clear();
  for (wchar_t c : s) {
    wbuffer.push_back(static_cast<std::uint16_t>(c));
  }
  wbuffer.push_back(0);
  return reinterpret_cast<const char *>(wbuffer.data());
}

LAPI void *lumen_builtin_wstring_push_back(LMABI_FUNC) {
  wbuffer.clear();
  const std::uint16_t *raw = argWStr(0, argc, argv);
  for (std::size_t i = 0; i < wlen(raw); ++i) {
    wbuffer.push_back(raw[i]);
  }
  wbuffer.push_back(
      static_cast<std::uint16_t>(argScalar(1, argc, argv, argTypes)));
  wbuffer.push_back(0);
  return wbuffer.data();
}

LAPI void *lumen_builtin_wstring_append(LMABI_FUNC) {
  wbuffer.clear();
  const std::uint16_t *a = argWStr(0, argc, argv);
  const std::uint16_t *b = argWStr(1, argc, argv);
  for (std::size_t i = 0; i < wlen(a); ++i) {
    wbuffer.push_back(a[i]);
  }
  for (std::size_t i = 0; i < wlen(b); ++i) {
    wbuffer.push_back(b[i]);
  }
  wbuffer.push_back(0);
  return wbuffer.data();
}

LAPI void *lumen_builtin_wstring_pop_back(LMABI_FUNC) {
  wbuffer.clear();
  const std::uint16_t *raw = argWStr(0, argc, argv);
  std::size_t n = wlen(raw);
  if (n > 0) {
    --n;
  }
  for (std::size_t i = 0; i < n; ++i) {
    wbuffer.push_back(raw[i]);
  }
  wbuffer.push_back(0);
  return wbuffer.data();
}

LAPI void *lumen_builtin_wstring_clear(LMABI_FUNC) {
  wbuffer.clear();
  wbuffer.push_back(0);
  return wbuffer.data();
}

LAPI void *lumen_builtin_wstr_copy(LMABI_FUNC) {
  (void)argTypes;
  const std::uint16_t *units = nullptr;
  if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
    units = *reinterpret_cast<const std::uint16_t **>(argv[0]);
  }
  wbuffer.clear();
  if (units != nullptr) {
    while (*units != 0) {
      wbuffer.push_back(*units);
      ++units;
    }
  }
  wbuffer.push_back(0);
  return wbuffer.data();
}

LAPI void *lumen_builtin_wstring_find(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::wstring text = toWide(argWStr(0, argc, argv));
  std::wstring sub = toWide(argWStr(1, argc, argv));
  std::size_t pos = argc > 2 ? static_cast<std::size_t>(std::max<std::int64_t>(
                                   0, argInt(2, argc, argv)))
                             : 0;
  std::size_t found = text.find(sub, (std::min)(pos, text.size()));
  result = found == std::wstring::npos ? -1 : static_cast<std::int64_t>(found);
  return &result;
}

LAPI void *lumen_builtin_wstring_rfind(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::wstring text = toWide(argWStr(0, argc, argv));
  std::wstring sub = toWide(argWStr(1, argc, argv));
  std::size_t pos = argc > 2 ? static_cast<std::size_t>(std::max<std::int64_t>(
                                   0, argInt(2, argc, argv)))
                             : std::wstring::npos;
  std::size_t found = text.rfind(sub, (std::min)(pos, text.size()));
  result = found == std::wstring::npos ? -1 : static_cast<std::int64_t>(found);
  return &result;
}

LAPI void *lumen_builtin_wstring_substr(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::string result;
  const std::uint16_t *raw = argWStr(0, argc, argv);
  std::wstring text = toWide(raw);
  std::size_t pos = argc > 1 ? static_cast<std::size_t>(std::max<std::int64_t>(
                                   0, argInt(1, argc, argv)))
                             : 0;
  std::size_t count = argc > 2 && argInt(2, argc, argv) >= 0
                          ? static_cast<std::size_t>(argInt(2, argc, argv))
                          : std::wstring::npos;
  std::wstring sub = text.substr((std::min)(pos, text.size()), count);
  const char *bytes = wideToBytes(sub);
  result.assign(bytes, wbuffer.size() * 2);
  return &result;
}

LAPI void *lumen_builtin_wstring_starts_with(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::wstring text = toWide(argWStr(0, argc, argv));
  std::wstring sub = toWide(argWStr(1, argc, argv));
  result = text.rfind(sub, 0) == 0 ? 1 : 0;
  return &result;
}

LAPI void *lumen_builtin_wstring_ends_with(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  std::wstring text = toWide(argWStr(0, argc, argv));
  std::wstring sub = toWide(argWStr(1, argc, argv));
  result = (text.size() >= sub.size() &&
            text.compare(text.size() - sub.size(), sub.size(), sub) == 0)
               ? 1
               : 0;
  return &result;
}

LAPI void *lumen_builtin_wstring_compare(LMABI_FUNC) {
  (void)argTypes;
  static thread_local std::int64_t result = 0;
  const std::uint16_t *a = nullptr;
  const std::uint16_t *b = nullptr;
  if (argc > 0 && argv[0] != nullptr) {
    a = *reinterpret_cast<const std::uint16_t **>(argv[0]);
  }
  if (argc > 1 && argv[1] != nullptr) {
    b = *reinterpret_cast<const std::uint16_t **>(argv[1]);
  }
  std::size_t i = 0;
  while (a != nullptr && b != nullptr && a[i] != 0 && a[i] == b[i]) {
    ++i;
  }
  if (a == nullptr && b == nullptr) {
    result = 0;
  } else if (a == nullptr) {
    result = -1;
  } else if (b == nullptr) {
    result = 1;
  } else if (a[i] < b[i]) {
    result = -1;
  } else if (a[i] > b[i]) {
    result = 1;
  } else {
    result = 0;
  }
  return &result;
}

LAPI void *lumen_builtin_move(LMABI_FUNC) {
  if (argc < 1 || argv == nullptr || argv[0] == nullptr) {
    return nullptr;
  }
  const char *t =
      (argTypes != nullptr && argTypes[0] != nullptr) ? argTypes[0] : "";
  if (std::strcmp(t, "string") == 0) {
    return *static_cast<std::string **>(argv[0]);
  }
  if (std::strcmp(t, "*") == 0 || std::strcmp(t, "ptr") == 0 ||
      std::strcmp(t, "struct") == 0 || std::strchr(t, '[') != nullptr) {
    return *static_cast<void **>(argv[0]);
  }
  return argv[0];
}

LAPI void *lumen_builtin_copy(LMABI_FUNC) {
  if (argc < 1 || argv == nullptr || argv[0] == nullptr) {
    return nullptr;
  }
  const char *t =
      (argTypes != nullptr && argTypes[0] != nullptr) ? argTypes[0] : "";

  if (std::strcmp(t, "*") == 0 && argc >= 2 && argTypes[1] != nullptr &&
      std::strcmp(argTypes[1], "string") == 0 && argv[1] != nullptr) {
    auto *desc = *static_cast<std::string **>(argv[1]);
    if (desc != nullptr && desc->find("wchar_t") != std::string::npos) {
      const std::uint16_t *units =
          *reinterpret_cast<const std::uint16_t **>(argv[0]);
      wbuffer.clear();
      if (units != nullptr) {
        while (*units != 0) {
          wbuffer.push_back(*units);
          ++units;
        }
      }
      wbuffer.push_back(0);
      return wbuffer.data();
    }
  }
  if (std::strcmp(t, "string") == 0) {
    static thread_local std::string out;
    auto *s = *static_cast<std::string **>(argv[0]);
    if (s != nullptr) {
      out = *s;
    } else {
      out.clear();
    }
    return &out;
  }
  if (std::strchr(t, '[') != nullptr) {

    static thread_local std::vector<unsigned char> outBuffer;
    static thread_local VectorMirror out;
    auto *in = *static_cast<VectorMirror **>(argv[0]);
    outBuffer.clear();
    if (in != nullptr && in->begin != nullptr && in->end != nullptr) {
      outBuffer.assign(static_cast<unsigned char *>(in->begin),
                       static_cast<unsigned char *>(in->end));
    }
    out.begin =
        outBuffer.empty() ? nullptr : static_cast<void *>(outBuffer.data());
    out.end = outBuffer.empty()
                  ? nullptr
                  : static_cast<void *>(outBuffer.data() + outBuffer.size());
    out.cap = out.end;
    return &out;
  }
  if (std::strcmp(t, "*") == 0 || std::strcmp(t, "ptr") == 0 ||
      std::strcmp(t, "struct") == 0) {
    return *static_cast<void **>(argv[0]);
  }
  return argv[0];
}

LAPI void *lumen_builtin_to_short(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::int16_t value = 0;
  value = static_cast<std::int16_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_int(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::int32_t value = 0;
  value = static_cast<std::int32_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_long(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::int64_t value = 0;
  value = sourceToInt(source);
  return &value;
}

LAPI void *lumen_builtin_to_float(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local float value = 0.0f;
  value = static_cast<float>(sourceToDouble(source));
  return &value;
}

LAPI void *lumen_builtin_to_double(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local double value = 0.0;
  value = sourceToDouble(source);
  return &value;
}

LAPI void *lumen_builtin_to_bool(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint8_t value = 0;
  value = sourceToBool(source) ? 1 : 0;
  return &value;
}

LAPI void *lumen_builtin_to_uchar(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint8_t value = 0;
  value = static_cast<std::uint8_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_ushort(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint16_t value = 0;
  value = static_cast<std::uint16_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_uint(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint32_t value = 0;
  value = static_cast<std::uint32_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_ulong(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint64_t value = 0;
  value = static_cast<std::uint64_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_longlong(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::int64_t value = 0;
  value = static_cast<std::int64_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_ulonglong(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);
  static thread_local std::uint64_t value = 0;
  value = static_cast<std::uint64_t>(sourceToInt(source));
  return &value;
}

LAPI void *lumen_builtin_to_longdouble(LMABI_FUNC) {
  SourceValue source = readBuiltinSource(argc, argv, argTypes);

  static thread_local double value = 0.0;
  value = sourceToDouble(source);
  return &value;
}

namespace lumen {

#if defined(_WIN32)
static bool isRootedLibraryPath(const char *p) {
  if (p == nullptr || p[0] == '\0') {
    return true;
  }
  if (p[0] == '\\' || p[0] == '/') {
    return true;
  }
  const bool driveLetter =
      ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
      p[1] == ':';
  return driveLetter;
}

static std::string joinLibraryPath(const std::string &dir, const char *name) {
  if (dir.empty()) {
    return std::string(name);
  }
  const char last = dir.back();
  if (last == '\\' || last == '/') {
    return dir + name;
  }
  return dir + "\\" + name;
}

static std::string currentWorkingDirectory() {
  const DWORD length = GetCurrentDirectoryA(0, nullptr);
  if (length == 0) {
    return {};
  }
  std::string dir(length, '\0');
  const DWORD written = GetCurrentDirectoryA(length, &dir[0]);
  if (written == 0 || written >= length) {
    return {};
  }
  dir.resize(written);
  return dir;
}
#endif

LAPI void *lumen_builtin_load_library(LMABI_FUNC) {
  (void)argc;
  (void)argTypes;
  const char *name = (argv != nullptr && argv[0] != nullptr)
                         ? (*static_cast<std::string **>(argv[0]))->c_str()
                         : nullptr;
  if (name == nullptr || name[0] == '\0') {
    return nullptr;
  }
#if defined(_WIN32)
  if (!isRootedLibraryPath(name)) {

    std::string cwd = currentWorkingDirectory();
    if (!cwd.empty()) {
      std::string candidate = joinLibraryPath(cwd, name);
      if (HMODULE h = LoadLibraryA(candidate.c_str())) {
        return h;
      }
    }
    std::string appRoot = getAppRoot();
    if (!appRoot.empty()) {
      std::string candidate = joinLibraryPath(appRoot, name);
      if (HMODULE h = LoadLibraryA(candidate.c_str())) {
        return h;
      }
    }
  }
  return static_cast<void *>(LoadLibraryA(name));
#else
  return dlopen(name, RTLD_NOW | RTLD_LOCAL);
#endif
}

LAPI void *lumen_builtin_get_proc_address(LMABI_FUNC) {
  (void)argc;
  (void)argTypes;
  void *module = (argv != nullptr && argv[0] != nullptr)
                     ? *static_cast<void **>(argv[0])
                     : nullptr;
  const char *symbol = (argv != nullptr && argv[1] != nullptr)
                           ? (*static_cast<std::string **>(argv[1]))->c_str()
                           : nullptr;
  if (module == nullptr || symbol == nullptr || symbol[0] == '\0') {
    return nullptr;
  }
#if defined(_WIN32)
  return reinterpret_cast<void *>(
      ::GetProcAddress(static_cast<HMODULE>(module), symbol));
#else
  return dlsym(module, symbol);
#endif
}

LAPI void *lumen_builtin_free_library(LMABI_FUNC) {
  (void)argc;
  (void)argTypes;
  void *module = (argc > 0 && argv[0] != nullptr)
                     ? *static_cast<void **>(argv[0])
                     : nullptr;
  if (module != nullptr) {
#if defined(_WIN32)
    FreeLibrary(static_cast<HMODULE>(module));
#else
    dlclose(module);
#endif
  }
  return nullptr;
}

#define LVM_MATH1(name, fn)                                                    \
  LAPI void *lumen_builtin_##name(LMABI_FUNC) {                                \
    (void)argc;                                                                \
    static thread_local double r;                                              \
    double v = 0.0;                                                            \
    if (argc > 0 && argv[0] != nullptr) {                                      \
      v = sourceToDouble(                                                      \
          readSource(argv[0], (argTypes != nullptr && argTypes[0] != nullptr)  \
                                  ? argTypes[0]                                \
                                  : "double"));                                \
    }                                                                          \
    r = std::fn(v);                                                            \
    return &r;                                                                 \
  }

#define LVM_MATH2(name, fn)                                                    \
  LAPI void *lumen_builtin_##name(LMABI_FUNC) {                                \
    (void)argc;                                                                \
    static thread_local double r;                                              \
    double va = 0.0, vb = 0.0;                                                 \
    if (argc > 0 && argv[0] != nullptr) {                                      \
      va = sourceToDouble(                                                     \
          readSource(argv[0], (argTypes != nullptr && argTypes[0] != nullptr)  \
                                  ? argTypes[0]                                \
                                  : "double"));                                \
    }                                                                          \
    if (argc > 1 && argv[1] != nullptr) {                                      \
      vb = sourceToDouble(                                                     \
          readSource(argv[1], (argTypes != nullptr && argTypes[1] != nullptr)  \
                                  ? argTypes[1]                                \
                                  : "double"));                                \
    }                                                                          \
    r = std::fn(va, vb);                                                       \
    return &r;                                                                 \
  }

LVM_MATH1(sin, sin)
LVM_MATH1(cos, cos)
LVM_MATH1(tan, tan)
LVM_MATH1(asin, asin)
LVM_MATH1(acos, acos)
LVM_MATH1(atan, atan)
LVM_MATH1(sinh, sinh)
LVM_MATH1(cosh, cosh)
LVM_MATH1(tanh, tanh)
LVM_MATH1(exp, exp)
LVM_MATH1(log, log)
LVM_MATH1(log10, log10)
LVM_MATH1(sqrt, sqrt)
LVM_MATH1(fabs, fabs)
LVM_MATH1(floor, floor)
LVM_MATH1(ceil, ceil)
LVM_MATH1(round, round)
LVM_MATH1(cbrt, cbrt)
LVM_MATH2(atan2, atan2)
LVM_MATH2(pow, pow)
LVM_MATH2(fmod, fmod)

LAPI void *lumen_builtin_abs(LMABI_FUNC) {
  (void)argc;
  static thread_local std::int64_t r;
  std::int64_t v = 0;
  if (argc > 0 && argv[0] != nullptr) {
    v = sourceToInt(readSource(
        argv[0],
        (argTypes != nullptr && argTypes[0] != nullptr) ? argTypes[0] : "int"));
  }
  r = v < 0 ? -v : v;
  return &r;
}

static bool argTypeIsFloat(char **argTypes, int i) {
  if (argTypes == nullptr || argTypes[i] == nullptr) {
    return false;
  }
  return std::strcmp(argTypes[i], "float") == 0 ||
         std::strcmp(argTypes[i], "double") == 0;
}

LAPI void *lumen_builtin_max(LMABI_FUNC) {
  (void)argc;
  static thread_local double d;
  static thread_local std::int64_t i;
  if (argc < 2 || argv[0] == nullptr || argv[1] == nullptr) {
    return nullptr;
  }
  if (argTypeIsFloat(argTypes, 0) || argTypeIsFloat(argTypes, 1)) {
    d = std::max(sourceToDouble(readSource(argv[0], argTypes[0])),
                 sourceToDouble(readSource(argv[1], argTypes[1])));
    return &d;
  }
  i = std::max(sourceToInt(readSource(argv[0], argTypes[0])),
               sourceToInt(readSource(argv[1], argTypes[1])));
  return &i;
}

LAPI void *lumen_builtin_min(LMABI_FUNC) {
  (void)argc;
  static thread_local double d;
  static thread_local std::int64_t i;
  if (argc < 2 || argv[0] == nullptr || argv[1] == nullptr) {
    return nullptr;
  }
  if (argTypeIsFloat(argTypes, 0) || argTypeIsFloat(argTypes, 1)) {
    d = std::min(sourceToDouble(readSource(argv[0], argTypes[0])),
                 sourceToDouble(readSource(argv[1], argTypes[1])));
    return &d;
  }
  i = std::min(sourceToInt(readSource(argv[0], argTypes[0])),
               sourceToInt(readSource(argv[1], argTypes[1])));
  return &i;
}

library getBuiltinsLibrary() {
  library lib;
  lib.name = "rpbuiltins";
  lib.version = 1.0f;

  auto makeFn = [](const std::string &n, const std::string &rt,
                   std::vector<std::string> ats, void *addr,
                   const std::string &doc = "",
                   std::vector<std::string> paramNames = {}) -> funcInfo {
    funcInfo f;
    f.name = n;
    f.reType = rt;
    f.argTypes = std::move(ats);
    f.fnAddr = addr;
    f.doc = doc;
    f.paramNames = std::move(paramNames);
    return f;
  };

  lib.doc = "Lumen built-in functions: I/O, memory, conversion, dynamic "
            "library and math helpers.";

  lib.functions.push_back(makeFn("print", "void", {"string"},
                                 reinterpret_cast<void *>(&lumen_builtin_print),
                                 "Print without newline.", {"value"}));
  lib.functions.push_back(
      makeFn("println", "void", {"string"},
             reinterpret_cast<void *>(&lumen_builtin_println),
             "Print with newline.", {"value"}));
  lib.functions.push_back(makeFn("input", "string", {"string"},
                                 reinterpret_cast<void *>(&lumen_builtin_input),
                                 "Read a line from stdin.", {"prompt"}));
  lib.functions.push_back(
      makeFn("malloc", "void*", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_malloc),
             "Allocate raw memory.", {"size"}));
  lib.functions.push_back(
      makeFn("memcpy", "void*", {"void*", "void*", "int"},
             reinterpret_cast<void *>(&lumen_builtin_memcpy),
             "Copy raw memory.", {"dst", "src", "size"}));
  lib.functions.push_back(
      makeFn("memset", "void*", {"void*", "int", "int"},
             reinterpret_cast<void *>(&lumen_builtin_memset),
             "Fill raw memory with a byte value (like C memset).",
             {"ptr", "value", "count"}));
  lib.functions.push_back(makeFn(
      "__vec_from_raw", "void*", {"void*", "int", "int"},
      reinterpret_cast<void *>(&lumen_builtin_vec_from_raw),
      "vector<T>(ptr, count) constructor: copy count elements from raw memory.",
      {"ptr", "count", "elemSize"}));

  lib.functions.push_back(makeFn(
      "move", "*", {"*"}, reinterpret_cast<void *>(&lumen_builtin_move),
      "std::move: return the argument unchanged (rvalue cast semantics).",
      {"value"}));
  lib.functions.push_back(makeFn(
      "copy", "*", {"*"}, reinterpret_cast<void *>(&lumen_builtin_copy),
      "std::copy: return an independent deep copy (string/vector/wstring copy "
      "content; scalars and pointers by value).",
      {"value"}));
  lib.functions.push_back(makeFn("free", "void", {"void*"},
                                 reinterpret_cast<void *>(&lumen_builtin_free),
                                 "Free raw memory.", {"ptr"}));
  lib.functions.push_back(makeFn("__new", "void*", {"long"},
                                 reinterpret_cast<void *>(&lumen_builtin_new),
                                 "VM internal native allocation.", {"size"}));
  lib.functions.push_back(
      makeFn("__delete", "void", {"void*"},
             reinterpret_cast<void *>(&lumen_builtin_delete),
             "VM internal native free.", {"ptr"}));

  lib.functions.push_back(
      makeFn("string", "string", {"long"},
             reinterpret_cast<void *>(&lumen_builtin_to_string),
             "Convert value to string.", {"value"}));
  lib.functions.push_back(makeFn(
      "char", "char", {"int"}, reinterpret_cast<void *>(&lumen_builtin_to_char),
      "Convert to char.", {"value"}));
  lib.functions.push_back(
      makeFn("wchar", "wchar_t", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_wchar),
             "Convert to wchar_t.", {"value"}));
  lib.functions.push_back(
      makeFn("wstring", "void*", {"string"},
             reinterpret_cast<void *>(&lumen_builtin_to_wstring),
             "Convert value to wstring (UTF-16LE buffer).", {"value"}));
  lib.functions.push_back(
      makeFn("wstring_size", "int", {"void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_size),
             "Get wstring length in UTF-16 units.", {"value"}));
  lib.functions.push_back(makeFn(
      "__wstr_copy", "void*", {"void*"},
      reinterpret_cast<void *>(&lumen_builtin_wstr_copy),
      "wstring(wchar_t*) constructor: copy a UTF-16LE C string.", {"value"}));
  lib.functions.push_back(
      makeFn("wstring_compare", "int", {"void*", "void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_compare),
             "Compare two wstrings lexicographically.", {"a", "b"}));

  lib.functions.push_back(
      makeFn("__str_find", "int", {"string", "string", "int"},
             reinterpret_cast<void *>(&lumen_builtin_string_find),
             "std::string::find", {"s", "sub", "pos"}));
  lib.functions.push_back(
      makeFn("__str_rfind", "int", {"string", "string", "int"},
             reinterpret_cast<void *>(&lumen_builtin_string_rfind),
             "std::string::rfind", {"s", "sub", "pos"}));
  lib.functions.push_back(
      makeFn("__str_substr", "string", {"string", "int", "int"},
             reinterpret_cast<void *>(&lumen_builtin_string_substr),
             "std::string::substr", {"s", "pos", "count"}));
  lib.functions.push_back(
      makeFn("__str_compare", "int", {"string", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_compare),
             "std::string::compare", {"a", "b"}));
  lib.functions.push_back(
      makeFn("__str_replace", "string", {"string", "int", "int", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_replace),
             "std::string::replace", {"s", "pos", "count", "repl"}));
  lib.functions.push_back(
      makeFn("__str_erase", "string", {"string", "int", "int"},
             reinterpret_cast<void *>(&lumen_builtin_string_erase),
             "std::string::erase", {"s", "pos", "count"}));
  lib.functions.push_back(
      makeFn("__str_insert", "string", {"string", "int", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_insert),
             "std::string::insert", {"s", "pos", "str"}));
  lib.functions.push_back(
      makeFn("__str_resize", "string", {"string", "int", "int"},
             reinterpret_cast<void *>(&lumen_builtin_string_resize),
             "std::string::resize", {"s", "count", "ch"}));
  lib.functions.push_back(
      makeFn("__str_starts", "bool", {"string", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_starts_with),
             "std::string::starts_with", {"s", "sub"}));
  lib.functions.push_back(
      makeFn("__str_ends", "bool", {"string", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_ends_with),
             "std::string::ends_with", {"s", "sub"}));
  lib.functions.push_back(
      makeFn("__str_push_back", "string", {"string", "char"},
             reinterpret_cast<void *>(&lumen_builtin_string_push_back),
             "std::string::push_back", {"s", "ch"}));
  lib.functions.push_back(
      makeFn("__str_append", "string", {"string", "string"},
             reinterpret_cast<void *>(&lumen_builtin_string_append),
             "std::string::append", {"s", "str"}));
  lib.functions.push_back(
      makeFn("__str_pop_back", "string", {"string"},
             reinterpret_cast<void *>(&lumen_builtin_string_pop_back),
             "std::string::pop_back", {"s"}));
  lib.functions.push_back(
      makeFn("__str_clear", "string", {"string"},
             reinterpret_cast<void *>(&lumen_builtin_string_clear),
             "std::string::clear", {"s"}));

  lib.functions.push_back(
      makeFn("__wstr_find", "int", {"void*", "void*", "int"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_find),
             "std::wstring::find", {"s", "sub", "pos"}));
  lib.functions.push_back(
      makeFn("__wstr_rfind", "int", {"void*", "void*", "int"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_rfind),
             "std::wstring::rfind", {"s", "sub", "pos"}));
  lib.functions.push_back(
      makeFn("__wstr_substr", "void*", {"void*", "int", "int"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_substr),
             "std::wstring::substr", {"s", "pos", "count"}));
  lib.functions.push_back(
      makeFn("__wstr_starts", "bool", {"void*", "void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_starts_with),
             "std::wstring::starts_with", {"s", "sub"}));
  lib.functions.push_back(
      makeFn("__wstr_ends", "bool", {"void*", "void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_ends_with),
             "std::wstring::ends_with", {"s", "sub"}));
  lib.functions.push_back(
      makeFn("__wstr_push_back", "void*", {"void*", "wchar_t"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_push_back),
             "std::wstring::push_back", {"s", "ch"}));
  lib.functions.push_back(
      makeFn("__wstr_append", "void*", {"void*", "void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_append),
             "std::wstring::append", {"s", "str"}));
  lib.functions.push_back(
      makeFn("__wstr_pop_back", "void*", {"void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_pop_back),
             "std::wstring::pop_back", {"s"}));
  lib.functions.push_back(
      makeFn("__wstr_clear", "void*", {"void*"},
             reinterpret_cast<void *>(&lumen_builtin_wstring_clear),
             "std::wstring::clear", {"s"}));

  lib.functions.push_back(
      makeFn("uchar", "unsigned char", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_uchar),
             "Convert to unsigned char.", {"value"}));
  lib.functions.push_back(
      makeFn("short", "short", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_short),
             "Convert to short.", {"value"}));
  lib.functions.push_back(
      makeFn("ushort", "unsigned short", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_ushort),
             "Convert to unsigned short.", {"value"}));
  lib.functions.push_back(makeFn(
      "int", "int", {"int"}, reinterpret_cast<void *>(&lumen_builtin_to_int),
      "Convert to int.", {"value"}));
  lib.functions.push_back(
      makeFn("uint", "unsigned int", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_uint),
             "Convert to unsigned int.", {"value"}));
  lib.functions.push_back(makeFn(
      "long", "long", {"int"}, reinterpret_cast<void *>(&lumen_builtin_to_long),
      "Convert to long.", {"value"}));
  lib.functions.push_back(
      makeFn("ulong", "unsigned long", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_ulong),
             "Convert to unsigned long.", {"value"}));
  lib.functions.push_back(
      makeFn("longlong", "long long", {"long"},
             reinterpret_cast<void *>(&lumen_builtin_to_longlong),
             "Convert to long long.", {"value"}));
  lib.functions.push_back(
      makeFn("ulonglong", "unsigned long long", {"long"},
             reinterpret_cast<void *>(&lumen_builtin_to_ulonglong),
             "Convert to unsigned long long.", {"value"}));
  lib.functions.push_back(
      makeFn("float", "float", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_float),
             "Convert to float.", {"value"}));
  lib.functions.push_back(
      makeFn("double", "double", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_double),
             "Convert to double.", {"value"}));
  lib.functions.push_back(
      makeFn("longdouble", "long double", {"int"},
             reinterpret_cast<void *>(&lumen_builtin_to_longdouble),
             "Convert to long double.", {"value"}));
  lib.functions.push_back(makeFn(
      "bool", "bool", {"int"}, reinterpret_cast<void *>(&lumen_builtin_to_bool),
      "Convert to bool.", {"value"}));

  lib.functions.push_back(
      makeFn("LoadLibrary", "void*", {"string"},
             reinterpret_cast<void *>(&lumen_builtin_load_library),
             "Load a native dynamic library.", {"name"}));
  lib.functions.push_back(
      makeFn("GetProcAddress", "void*", {"void*", "string"},
             reinterpret_cast<void *>(&lumen_builtin_get_proc_address),
             "Resolve a native symbol address.", {"module", "name"}));
  lib.functions.push_back(
      makeFn("FreeLibrary", "void", {"void*"},
             reinterpret_cast<void *>(&lumen_builtin_free_library),
             "Unload a native dynamic library.", {"module"}));

  auto math1 = [&](const char *n, void *addr, const char *doc) {
    lib.functions.push_back(makeFn(n, "double", {"double"}, addr, doc, {"x"}));
  };
  auto math2 = [&](const char *n, void *addr, const char *doc) {
    lib.functions.push_back(
        makeFn(n, "double", {"double", "double"}, addr, doc, {"x", "y"}));
  };
  math1("sin", reinterpret_cast<void *>(&lumen_builtin_sin), "Sine.");
  math1("cos", reinterpret_cast<void *>(&lumen_builtin_cos), "Cosine.");
  math1("tan", reinterpret_cast<void *>(&lumen_builtin_tan), "Tangent.");
  math1("asin", reinterpret_cast<void *>(&lumen_builtin_asin), "Arc sine.");
  math1("acos", reinterpret_cast<void *>(&lumen_builtin_acos), "Arc cosine.");
  math1("atan", reinterpret_cast<void *>(&lumen_builtin_atan), "Arc tangent.");
  math2("atan2", reinterpret_cast<void *>(&lumen_builtin_atan2),
        "Arc tangent of y/x.");
  math1("sinh", reinterpret_cast<void *>(&lumen_builtin_sinh),
        "Hyperbolic sine.");
  math1("cosh", reinterpret_cast<void *>(&lumen_builtin_cosh),
        "Hyperbolic cosine.");
  math1("tanh", reinterpret_cast<void *>(&lumen_builtin_tanh),
        "Hyperbolic tangent.");
  math1("exp", reinterpret_cast<void *>(&lumen_builtin_exp), "Exponential.");
  math1("log", reinterpret_cast<void *>(&lumen_builtin_log),
        "Natural logarithm.");
  math1("log10", reinterpret_cast<void *>(&lumen_builtin_log10),
        "Base-10 logarithm.");
  math1("sqrt", reinterpret_cast<void *>(&lumen_builtin_sqrt), "Square root.");
  math2("pow", reinterpret_cast<void *>(&lumen_builtin_pow), "Power.");
  math2("fmod", reinterpret_cast<void *>(&lumen_builtin_fmod),
        "Floating-point remainder.");
  math1("fabs", reinterpret_cast<void *>(&lumen_builtin_fabs),
        "Absolute value.");
  math1("floor", reinterpret_cast<void *>(&lumen_builtin_floor), "Round down.");
  math1("ceil", reinterpret_cast<void *>(&lumen_builtin_ceil), "Round up.");
  math1("round", reinterpret_cast<void *>(&lumen_builtin_round),
        "Round to nearest.");
  math1("cbrt", reinterpret_cast<void *>(&lumen_builtin_cbrt), "Cube root.");
  lib.functions.push_back(makeFn("abs", "long", {"long"},
                                 reinterpret_cast<void *>(&lumen_builtin_abs),
                                 "Integer absolute value.", {"x"}));

  math2("max", reinterpret_cast<void *>(&lumen_builtin_max),
        "Maximum of two values.");
  math2("min", reinterpret_cast<void *>(&lumen_builtin_min),
        "Minimum of two values.");

  return lib;
}

} // namespace lumen
