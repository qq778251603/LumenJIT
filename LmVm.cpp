#include "LmJit.hpp"
#include "LmParser.hpp"
#include "LmVm.hpp"
#include "asmjit/x86.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace lumen {
library getBuiltinsLibrary();
}

namespace lumen {
namespace {

std::size_t alignUp(std::size_t value, std::size_t align) {
  if (align == 0) {
    return value;
  }
  return (value + align - 1) / align * align;
}

constexpr std::uint64_t kLocalRefMagic = 0x7fff000000000000ULL;

constexpr std::int32_t kJitRefFrame = 0x7fff;

constexpr std::int32_t kGlobalRefFrame = 0x7ffe;

inline std::uint64_t encodeLocalRef(std::int32_t frame, std::int32_t local) {
  return kLocalRefMagic |
         (static_cast<std::uint64_t>(static_cast<std::uint16_t>(frame)) << 32) |
         static_cast<std::uint16_t>(local);
}

#ifdef LVM_PROFILE
std::uint64_t profileCounts[256] = {};
struct ProfileDump {
  ~ProfileDump() {
    std::vector<std::pair<std::uint64_t, int>> ranked;
    for (int i = 0; i < 256; ++i) {
      if (profileCounts[i] != 0) {
        ranked.push_back({profileCounts[i], i});
      }
    }
    std::sort(ranked.rbegin(), ranked.rend());
    for (std::size_t i = 0; i < ranked.size() && i < 16; ++i) {
      std::cerr << "op " << ranked[i].second << ": " << ranked[i].first << "\n";
    }
  }
} profileDump;
#endif

using LibraryFunction = void *(*)(void *, int, void **, char **);
using LibraryMethod = void *(*)(void *, void *, int, void **, char **);

struct LibraryClass {
  std::unordered_map<std::string, void *> data;
  std::unordered_map<std::string, funcInfo> funcSignatures;
  funcInfo ctor;
  funcInfo dtor;
};

struct Library {
  std::string name;
  float ver = 0.0f;
  std::string doc;
  std::unordered_map<std::string, void *> data;
  std::unordered_map<std::string, std::string> dataTypes;
  std::unordered_map<std::string, std::string> dataDocs;
  std::unordered_map<std::string, funcInfo> funcSignatures;
  std::unordered_set<std::string> readOnlyData;

  std::unordered_map<std::string, LibraryMethod> methods;
  std::unordered_map<std::string, LibraryClass> classes;
  std::vector<lumen::structInfo> structDefs;
  std::vector<lumen::fnStuctInfo> fnStructDefs;
};

extern "C" struct ArrayHeader {
  void *data = nullptr;
  std::uint64_t size = 0;
  std::uint64_t capacity = 0;
  std::uint32_t elemSize = 0;
  std::uint32_t external = 0;
};

TypeRef libraryDataType(const std::string &text) {
  if (text.empty()) {
    return TypeRef(ValueKind::Int);
  }
  std::size_t bracket = text.find('[');
  std::string base =
      bracket == std::string::npos ? text : text.substr(0, bracket);
  TypeRef t = kindFromTypename(base);
  if (t.kind == ValueKind::Void) {
    if (base == "*" || base == "ptr" || base == "void*" ||
        (base.size() > 1 && base.back() == '*')) {
      t = TypeRef(ValueKind::Ptr);
    }
  }
  if (bracket == std::string::npos || t.kind == ValueKind::Void) {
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
    arr.arrayLength =
        dim.empty() ? -1
                    : static_cast<std::int64_t>(std::stoll(dim, nullptr, 0));
    t = arr;
    q = close + 1;
  }
  return t;
}

struct VMValue {
  ValueKind kind = ValueKind::Void;
  std::int32_t structId = -1;
  bool external = false;
  bool localRef = false;
  bool referenceSlot = false;
  std::int32_t frameIndex = -1;
  std::int32_t localIndex = -1;
  bool inlineStr = false;
  std::uint8_t inlineLen = 0;
  char inlineData[8] = {};
  std::shared_ptr<TypeRef> element;
  std::int64_t fixedLength = -1;
  union {
    std::int64_t i;
    double d;
    std::size_t addr;
  };

  VMValue() : i(0) {}

  static VMValue fromInt(std::int64_t v, ValueKind k = ValueKind::Int) {
    VMValue x;
    x.kind = k;
    x.i = v;
    return x;
  }
  static VMValue fromDouble(double v, ValueKind k = ValueKind::Double) {
    VMValue x;
    x.kind = k;
    x.d = v;
    return x;
  }
  static VMValue fromAddr(std::size_t a, ValueKind k, std::int32_t sid = -1,
                          bool ext = false) {
    VMValue x;
    x.kind = k;
    x.structId = sid;
    x.addr = a;
    x.external = ext;
    return x;
  }
  static VMValue fromHostPointer(void *p, ValueKind k, std::int32_t sid = -1) {
    return fromAddr(reinterpret_cast<std::size_t>(p), k, sid, true);
  }
  static VMValue fromInlineString(const std::string &s) {
    VMValue x;
    x.kind = ValueKind::String;
    if (s.size() > sizeof(x.inlineData)) {
      return fromAddr(0, ValueKind::String);
    }
    x.inlineStr = true;
    x.inlineLen = static_cast<std::uint8_t>(s.size());
    if (!s.empty()) {
      std::memcpy(x.inlineData, s.data(), s.size());
    }
    return x;
  }
  static VMValue fromLocal(std::int32_t frame, std::int32_t local) {
    VMValue x;
    x.kind = ValueKind::Ptr;
    x.localRef = true;
    x.frameIndex = frame;
    x.localIndex = local;
    x.i = static_cast<std::int64_t>(encodeLocalRef(frame, local));
    return x;
  }
  static VMValue fromReference(const VMValue &address, ValueKind kind) {
    VMValue x = address;
    x.kind = kind == ValueKind::Void ? ValueKind::Ptr : kind;
    x.referenceSlot = true;
    x.localRef = address.localRef;
    return x;
  }
};

static ValueKind cabiKind(const TypeRef &t) {
  if (t.reference || t.kind == ValueKind::Struct ||
      t.kind == ValueKind::Array) {
    return ValueKind::Ptr;
  }
  switch (t.kind) {
  case ValueKind::UByte:
    return ValueKind::Byte;
  case ValueKind::WChar:
    return ValueKind::Short;
  case ValueKind::WideString:
    return ValueKind::Ptr;
  case ValueKind::UShort:
    return ValueKind::Short;
  case ValueKind::UInt:
    return ValueKind::Int;
  case ValueKind::ULong:
  case ValueKind::LongLong:
  case ValueKind::ULongLong:
    return ValueKind::Long;
  case ValueKind::LongDouble:
    return ValueKind::Double;
  default:
    return t.kind;
  }
}

using FunctionBridge = std::int64_t (*)(void *, const void *, std::int32_t,
                                        const std::int64_t *, std::uint8_t);

static void *buildFunctionCAbiTrampoline(const Program &prog, std::int32_t fid,
                                         bool stdcall, asmjit::JitRuntime &rt,
                                         void *ctx, FunctionBridge bridge) {
  using namespace asmjit;
  using namespace asmjit::x86;
  if (fid < 0 || static_cast<std::size_t>(fid) >= prog.functions.size()) {
    return nullptr;
  }
  const FunctionInfo &fn = prog.functions[static_cast<std::size_t>(fid)];
  const std::size_t argc = fn.sig.params.size();
  if (argc > 16) {
    return nullptr;
  }

  CodeHolder code;
  if (code.init(rt.environment()) != kErrorOk) {
    return nullptr;
  }
  Assembler a(&code);

#if ASMJIT_TARGET_ARCH_X86 == 64
  constexpr std::int32_t argsBase = 40;
  std::int32_t localSize =
      alignUp(40 + static_cast<std::uint32_t>(argc * 8), 16);
  const Gp gp[4] = {rcx, rdx, r8, r9};
  const Vec xs[4] = {xmm0, xmm1, xmm2, xmm3};

  a.push(rbp);
  a.mov(rbp, rsp);
  a.sub(rsp, localSize);

  for (std::size_t i = 0; i < argc && i < 4; ++i) {
    ValueKind k = cabiKind(fn.sig.params[i]);
    Mem dst = qword_ptr(rsp, argsBase + static_cast<std::int32_t>(i * 8));
    if (k == ValueKind::Float) {

      a.cvtss2sd(xmm4, xs[i]);
      a.movq(dst, xmm4);
    } else if (k == ValueKind::Double) {
      a.movq(dst, xs[i]);
    } else {
      a.mov(dst, gp[i]);
    }
  }
  for (std::size_t i = 4; i < argc; ++i) {
    Mem src = qword_ptr(rbp, 48 + static_cast<std::int32_t>((i - 4) * 8));
    Mem dst = qword_ptr(rsp, argsBase + static_cast<std::int32_t>(i * 8));
    a.mov(rax, src);
    a.mov(dst, rax);
  }

  a.mov(rcx, imm(reinterpret_cast<std::uint64_t>(ctx)));
  a.mov(rdx, imm(reinterpret_cast<std::uint64_t>(&prog)));
  a.mov(r8d, imm(static_cast<std::uint32_t>(fid)));
  a.lea(r9, qword_ptr(rsp, argsBase));
  a.mov(rax, imm(static_cast<std::uint64_t>(argc)));
  a.mov(qword_ptr(rsp, 32), rax);
  a.mov(rax, imm(reinterpret_cast<std::uint64_t>(bridge)));
  a.call(rax);

  switch (cabiKind(fn.sig.ret)) {
  case ValueKind::Double:
    a.movq(xmm0, rax);
    break;
  case ValueKind::Float:
    a.movq(xmm0, rax);
    a.cvtsd2ss(xmm0, xmm0);
    break;
  case ValueKind::Byte:
  case ValueKind::Bool:
    a.movzx(eax, al);
    break;
  case ValueKind::Short:
    a.movsx(eax, ax);
    break;
  case ValueKind::Int:
    a.movsxd(rax, eax);
    break;
  default:
    break;
  }
  a.add(rsp, localSize);
  a.pop(rbp);
  a.ret();
#else
  auto argBytes = [&]() -> std::uint32_t {
    std::uint32_t n = 0;
    for (const TypeRef &t : fn.sig.params) {
      ValueKind k = cabiKind(t);
      n += (k == ValueKind::Double || k == ValueKind::Long) ? 8 : 4;
    }
    return n;
  };
  constexpr std::int32_t argsBase = 16;
  std::int32_t localSize =
      alignUp(16 + static_cast<std::uint32_t>(argc * 8), 4);
  std::int32_t srcOff = 8;
  a.push(ebp);
  a.mov(ebp, esp);
  a.sub(esp, localSize);

  for (std::size_t i = 0; i < argc; ++i) {
    ValueKind k = cabiKind(fn.sig.params[i]);
    std::int32_t slot = argsBase + static_cast<std::int32_t>(i * 8);
    if (k == ValueKind::Float) {

      a.movd(xmm7, dword_ptr(ebp, srcOff));
      a.cvtss2sd(xmm7, xmm7);
      a.movq(qword_ptr(esp, slot), xmm7);
    } else if (k == ValueKind::Double || k == ValueKind::Long) {
      a.mov(eax, dword_ptr(ebp, srcOff));
      a.mov(dword_ptr(esp, slot), eax);
      a.mov(eax, dword_ptr(ebp, srcOff + 4));
      a.mov(dword_ptr(esp, slot + 4), eax);
    } else {
      a.mov(eax, dword_ptr(ebp, srcOff));
      a.mov(dword_ptr(esp, slot), eax);
      a.mov(dword_ptr(esp, slot + 4), 0);
    }
    srcOff += (k == ValueKind::Double || k == ValueKind::Long) ? 8 : 4;
  }

  a.mov(eax, imm(static_cast<std::uint32_t>(argc)));
  a.push(eax);
  a.lea(eax, dword_ptr(esp, argsBase + 4));
  a.push(eax);
  a.mov(eax, imm(static_cast<std::uint32_t>(fid)));
  a.push(eax);
  a.mov(eax, imm(reinterpret_cast<std::uint32_t>(&prog)));
  a.push(eax);
  a.mov(eax, imm(reinterpret_cast<std::uint32_t>(ctx)));
  a.push(eax);
  a.mov(eax, imm(reinterpret_cast<std::uint32_t>(bridge)));
  a.call(eax);
  a.add(esp, 20);

  ValueKind retKind = cabiKind(fn.sig.ret);
  if (retKind == ValueKind::Float || retKind == ValueKind::Double) {
    a.sub(esp, 8);
    a.mov(dword_ptr(esp), eax);
    a.mov(dword_ptr(esp, 4), edx);
    if (retKind == ValueKind::Float) {
      a.movq(xmm7, qword_ptr(esp));
      a.cvtsd2ss(xmm7, xmm7);
      a.movd(eax, xmm7);
      a.sub(esp, 4);
      a.mov(dword_ptr(esp), eax);
      a.fld(dword_ptr(esp));
      a.add(esp, 4);
    } else {
      a.fld(qword_ptr(esp));
    }
    a.add(esp, 8);
  } else if (retKind == ValueKind::Ptr) {
    a.xor_(edx, edx);
  }
  a.add(esp, localSize);
  a.pop(ebp);
  if (stdcall) {
    a.ret(static_cast<std::uint16_t>(argBytes()));
  } else {
    a.ret();
  }
#endif
  void *result = nullptr;
  if (rt.add(&result, &code) != kErrorOk) {
    return nullptr;
  }
  return result;
}

static TypeRef invokTypeFromName(const std::string &name) {
  TypeRef t = kindFromTypename(name);
  if (t.kind != ValueKind::Void) {
    return t;
  }
  if (name == "char") {
    return TypeRef(ValueKind::Byte);
  }
  if (name == "int64") {
    return TypeRef(ValueKind::Long);
  }
  if (name == "uint64") {
    return TypeRef(ValueKind::ULong);
  }
  if (name == "char*" || name == "const char*") {
    return TypeRef(ValueKind::String);
  }
  if (name == "pointer") {
    return TypeRef(ValueKind::Ptr);
  }
  return TypeRef(ValueKind::Int);
}

static std::string invokSigKey(const lumen::NativeSig &sig) {
  std::string k =
      std::to_string(static_cast<int>(sig.ret.kind)) + ":" +
      (sig.conv == lumen::NativeSig::CallConv::StdCall ? "s:" : "c:");
  for (const TypeRef &t : sig.params) {
    k += std::to_string(static_cast<int>(t.kind)) + ",";
  }
  return k;
}

struct NativeTrampolinePool {
  asmjit::JitRuntime runtime;
  std::unordered_map<std::string, lumen::jit::NativeTramp> cache;
};

std::weak_ptr<NativeTrampolinePool> g_nativeTrampolinePool;

std::shared_ptr<NativeTrampolinePool> acquireNativeTrampolinePool() {
  auto pool = g_nativeTrampolinePool.lock();
  if (!pool) {
    pool = std::make_shared<NativeTrampolinePool>();
    g_nativeTrampolinePool = pool;
  }
  return pool;
}

lumen::jit::NativeTramp
globalTrampFor(const lumen::NativeSig &sig,
               const std::shared_ptr<NativeTrampolinePool> &pool) {
  std::string key = invokSigKey(sig);
  auto it = pool->cache.find(key);
  if (it != pool->cache.end()) {
    return it->second;
  }
  auto tr = lumen::jit::buildNativeTramp(sig, pool->runtime);
  pool->cache[key] = tr;
  return tr;
}

static std::int64_t invokRawFromArg(void *p, ValueKind kind) {
  if (p == nullptr) {
    return 0;
  }
  switch (kind) {
  case ValueKind::Byte:
  case ValueKind::UByte:
    return static_cast<std::int64_t>(*static_cast<std::uint8_t *>(p));
  case ValueKind::Bool:
    return static_cast<std::int64_t>(*static_cast<bool *>(p) ? 1 : 0);
  case ValueKind::Short:
    return static_cast<std::int64_t>(*static_cast<std::int16_t *>(p));
  case ValueKind::UShort:
    return static_cast<std::int64_t>(*static_cast<std::uint16_t *>(p));
  case ValueKind::UInt:
    return static_cast<std::int64_t>(*static_cast<std::uint32_t *>(p));
  case ValueKind::Long:
  case ValueKind::LongLong:
    return *static_cast<std::int64_t *>(p);
  case ValueKind::ULong:
  case ValueKind::ULongLong:
    return static_cast<std::int64_t>(*static_cast<std::uint64_t *>(p));
  case ValueKind::Float: {
    double d = static_cast<double>(*static_cast<float *>(p));
    std::int64_t raw = 0;
    std::memcpy(&raw, &d, sizeof(raw));
    return raw;
  }
  case ValueKind::Double:
  case ValueKind::LongDouble: {
    std::int64_t raw = 0;
    std::memcpy(&raw, static_cast<double *>(p), sizeof(raw));
    return raw;
  }
  case ValueKind::String:
  case ValueKind::Ptr:
  case ValueKind::Struct:
  case ValueKind::Array: {
    void *value = *reinterpret_cast<void **>(p);
    return static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(value));
  }
  default:
    return static_cast<std::int64_t>(*static_cast<std::int32_t *>(p));
  }
}

static void *invokAllocReturn(const TypeRef &ret, std::int64_t raw) {
  switch (ret.kind) {
  case ValueKind::Byte:
    return new std::uint8_t(static_cast<std::uint8_t>(raw));
  case ValueKind::UByte:
    return new std::uint8_t(static_cast<std::uint8_t>(raw));
  case ValueKind::Bool:
    return new bool(raw != 0);
  case ValueKind::Short:
    return new std::int16_t(static_cast<std::int16_t>(raw));
  case ValueKind::UShort:
    return new std::uint16_t(static_cast<std::uint16_t>(raw));
  case ValueKind::UInt:
    return new std::uint32_t(static_cast<std::uint32_t>(raw));
  case ValueKind::Long:
  case ValueKind::LongLong:
    return new std::int64_t(raw);
  case ValueKind::ULong:
  case ValueKind::ULongLong:
    return new std::uint64_t(static_cast<std::uint64_t>(raw));
  case ValueKind::Float: {
    double d = 0;
    std::memcpy(&d, &raw, sizeof(d));
    return new float(static_cast<float>(d));
  }
  case ValueKind::Double:
  case ValueKind::LongDouble: {
    double d = 0;
    std::memcpy(&d, &raw, sizeof(d));
    return new double(d);
  }
  case ValueKind::String: {
    const char *src =
        reinterpret_cast<const char *>(static_cast<std::uintptr_t>(raw));
    std::size_t len = src != nullptr ? std::strlen(src) : 0;
    char *copy = static_cast<char *>(std::malloc(len + 1));
    if (copy != nullptr) {
      if (len > 0) {
        std::memcpy(copy, src, len);
      }
      copy[len] = '\0';
    }
    return new const char *(copy);
  }
  case ValueKind::Ptr:
  case ValueKind::Struct:
  case ValueKind::Array:
    return reinterpret_cast<void *>(static_cast<std::uintptr_t>(raw));
  default:
    return new std::int32_t(static_cast<std::int32_t>(raw));
  }
}

static void *callCAddress(void *fnAddr, const std::vector<void *> &args,
                          const std::vector<std::string> &argTypes,
                          const std::string &retType, bool stdcall) {
  if (fnAddr == nullptr) {
    return nullptr;
  }
  lumen::NativeSig sig;
  sig.ret = invokTypeFromName(retType.empty() ? "int" : retType);
  sig.conv = stdcall ? lumen::NativeSig::CallConv::StdCall
                     : lumen::NativeSig::CallConv::Cdecl;
  if (argTypes.empty()) {
    sig.params.assign(args.size(), TypeRef(ValueKind::Int));
  } else {
    for (const std::string &t : argTypes) {
      sig.params.push_back(invokTypeFromName(t));
    }
  }
  if (sig.params.size() != args.size()) {
    return nullptr;
  }

  std::shared_ptr<NativeTrampolinePool> poolHolder =
      acquireNativeTrampolinePool();
  auto tr = globalTrampFor(sig, poolHolder);
  if (tr == nullptr) {
    return nullptr;
  }
  std::vector<std::int64_t> raw(args.size());
  for (std::size_t i = 0; i < args.size(); ++i) {
    raw[i] = invokRawFromArg(args[i], sig.params[i].kind);
  }
  std::int64_t result = 0;
  if (stdcall) {
#if defined(_WIN32) && !defined(_WIN64)
    result =
        reinterpret_cast<lumen::jit::NativeTrampStd>(tr)(fnAddr, raw.data());
#else
    result = tr(fnAddr, raw.data());
#endif
  } else {
    result = tr(fnAddr, raw.data());
  }
  return invokAllocReturn(sig.ret, result);
}

struct Frame {
  std::int32_t funcId = -1;
  std::vector<VMValue> locals;
  std::vector<VMValue> stack;
  std::size_t stackSize = 0;
  std::size_t ip = 0;
  std::uint8_t lastOp = 0;

  Program *returnActive = nullptr;
  bool expectsResult = false;
};

struct ExecState {
  Program *active = nullptr;
  std::vector<Frame> frames;
  std::vector<Frame> framePool;

  std::size_t runTopBaseDepth = 0;

  bool jitFramesDirty = false;
  std::size_t gilDepth = 0;

  std::vector<std::string> scratchArgTypeStrs;
  std::vector<char *> scratchArgTypesRaw;
  std::vector<std::vector<unsigned char>> scratchBuffers;
  std::vector<void *> scratchArgv;
  std::vector<std::vector<unsigned char>> scratchMaterialized;
  std::vector<std::pair<std::size_t, VMValue>> scratchWritebacks;
  std::vector<ArrayHeader> scratchHostHeaders;

  std::vector<std::tuple<VMValue, void *, std::uint32_t>> arrayWritebacks;

  std::deque<std::vector<std::uint8_t>> scratchVec8;
  std::deque<std::vector<std::uint16_t>> scratchVec16;
  std::deque<std::vector<std::uint32_t>> scratchVec32;
  std::deque<std::vector<std::uint64_t>> scratchVec64;

  std::deque<std::string> scratchStdStrings;
  std::deque<std::wstring> scratchStdWStrings;

  std::deque<std::string> scratchCStrings;
};

} // namespace

struct LmVm::Impl {
  LmVm *owner = nullptr;

  static std::atomic<std::uint64_t> s_execGen;
  std::uint64_t execGen = ++s_execGen;
  Program mainProgram;

  std::map<std::string, std::string> sources;
  std::vector<std::string> sourceOrder;
  std::map<std::string, std::string> sourcePaths;
  std::map<std::string, Program> modules;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>>
      moduleMacros;

  bool loadSource(const std::string &name, const std::string &source,
                  const std::string &path) {
    if (name.empty()) {
      return false;
    }
    if (sources.find(name) == sources.end()) {
      sourceOrder.push_back(name);
    }
    sources[name] = source;
    sourcePaths[name] = path.empty() ? name : path;
    return true;
  }

  static bool hasPragmaOnce(const std::string &source) {
    std::istringstream in(source);
    std::string line;
    while (std::getline(in, line)) {
      std::size_t p = line.find_first_not_of(" \t\r");
      if (p == std::string::npos) {
        continue;
      }
      const std::string directive = "#pragma once";
      if (line.compare(p, directive.size(), directive) != 0) {
        continue;
      }
      const std::size_t after = p + directive.size();
      if (after == line.size()) {
        return true;
      }
      const std::size_t rest = line.find_first_not_of(" \t\r", after);
      if (rest == std::string::npos || line.compare(rest, 2, "//") == 0) {
        return true;
      }
    }
    return false;
  }

  static std::uint64_t sourceFingerprint(const std::string &source) {
    std::uint64_t hash = 1469598103934665603ULL;
    for (unsigned char c : source) {
      hash ^= c;
      hash *= 1099511628211ULL;
    }
    return hash;
  }

  static bool includeName(const std::string &line, std::string &name) {
    const std::size_t p = line.find_first_not_of(" \t\r");
    if (p == std::string::npos) {
      return false;
    }
    static const std::string kwImport = "import";
    static const std::string kwInclude = "#include";
    std::size_t start = std::string::npos;
    if (line.compare(p, kwImport.size(), kwImport) == 0 &&
        (p + kwImport.size() == line.size() ||
         !ppIsIdentChar(line[p + kwImport.size()]))) {
      start = p + kwImport.size();
    } else if (line.compare(p, kwInclude.size(), kwInclude) == 0 &&
               (p + kwInclude.size() == line.size() ||
                !ppIsIdentChar(line[p + kwInclude.size()]))) {
      std::size_t q = p + kwInclude.size();
      while (q < line.size() && (line[q] == ' ' || line[q] == '\t')) {
        ++q;
      }
      if (q >= line.size() || (line[q] != '<' && line[q] != '"')) {
        return false;
      }
      start = q + 1;
    } else {
      return false;
    }
    while (start < line.size() &&
           std::isspace(static_cast<unsigned char>(line[start]))) {
      ++start;
    }
    if (start >= line.size() || !ppIsIdentChar(line[start]) ||
        std::isdigit(static_cast<unsigned char>(line[start]))) {
      return false;
    }
    std::size_t finish = start;
    while (finish < line.size() && ppIsIdentChar(line[finish])) {
      ++finish;
    }
    name = line.substr(start, finish - start);
    return !name.empty();
  }

  struct ExpandedSource {
    std::string text;
    std::vector<SourceLineInfo> lines;
  };

  ExpandedSource expandedSource() const {
    ExpandedSource result;
    std::unordered_set<std::uint64_t> onceSeen;
    std::unordered_set<std::string> expanded;
    auto append = [&](const std::string &text, const std::string &file,
                      std::uint32_t line) {
      result.text += text;
      result.text += '\n';
      result.lines.push_back({file, line, text});
    };
    std::function<void(const std::string &)> expand =
        [&](const std::string &name) {
          const auto it = sources.find(name);
          if (it == sources.end()) {
            return;
          }
          if (!expanded.insert(name).second) {
            return;
          }
          const std::string &src = it->second;
          if (hasPragmaOnce(src) &&
              !onceSeen.insert(sourceFingerprint(src)).second) {
            return;
          }
          const auto pathIt = sourcePaths.find(name);
          const std::string file =
              pathIt != sourcePaths.end() ? pathIt->second : name;
          std::istringstream in(src);
          std::string line;
          std::uint32_t lineNo = 0;
          while (std::getline(in, line)) {
            ++lineNo;
            std::string inc;
            if (includeName(line, inc)) {
              if (sources.count(inc)) {
                expand(inc);
                append("", file, lineNo);
                continue;
              }

              const std::size_t p = line.find_first_not_of(" \t\r");
              if (p != std::string::npos &&
                  line.compare(p, 8, "#include") == 0) {
                append("import " + inc + ";", file, lineNo);
                continue;
              }
            }
            append(line, file, lineNo);
          }
        };
    for (const std::string &name : sourceOrder) {
      expand(name);
    }
    return result;
  }

  std::unordered_map<std::string, Library> libraries;

  std::deque<void *> libraryPointerSlots;

  mutable std::mutex gilMutex;

  static ExecState &execStateFor(const Impl *vm) {

    thread_local std::unordered_map<const void *, std::unique_ptr<ExecState>>
        states;
    thread_local const void *cachedOwner = nullptr;
    thread_local std::uint64_t cachedGen = 0;
    thread_local ExecState *cached = nullptr;
    if (cachedOwner != vm || cachedGen != vm->execGen) {
      std::unique_ptr<ExecState> &slot = states[vm];
      if (!slot) {
        slot = std::make_unique<ExecState>();
        slot->active = const_cast<Program *>(&vm->mainProgram);
      }
      cached = slot.get();
      cachedOwner = vm;
      cachedGen = vm->execGen;
    }
    return *cached;
  }
  ExecState &ex() const { return execStateFor(this); }

  void gilAcquire() const {
    ExecState &es = ex();
    if (es.gilDepth == 0) {
      gilMutex.lock();
    }
    ++es.gilDepth;
  }
  void gilRelease() const {
    ExecState &es = ex();
    if (es.gilDepth > 0 && --es.gilDepth == 0) {
      gilMutex.unlock();
    }
  }

  std::size_t gilReleaseAll() const {
    ExecState &es = ex();
    std::size_t saved = es.gilDepth;
    if (saved > 0) {
      es.gilDepth = 0;
      gilMutex.unlock();
    }
    return saved;
  }
  void gilRestore(std::size_t saved) const {
    if (saved > 0) {
      gilMutex.lock();
      ex().gilDepth = saved;
    }
  }

  struct GilWindow {
    const Impl *vm;
    std::size_t saved;
    explicit GilWindow(const Impl *v) : vm(v), saved(vm->gilReleaseAll()) {}
    ~GilWindow() { vm->gilRestore(saved); }
    GilWindow(const GilWindow &) = delete;
    GilWindow &operator=(const GilWindow &) = delete;
  };
  struct GilGuard {
    const Impl *vm;
    explicit GilGuard(const Impl *v) : vm(v) { vm->gilAcquire(); }
    ~GilGuard() { vm->gilRelease(); }
    GilGuard(const GilGuard &) = delete;
    GilGuard &operator=(const GilGuard &) = delete;
  };

  std::vector<unsigned char> memory;
  std::size_t allocPtr = 1;

  std::unordered_set<std::size_t> realizedStructs;

  struct StackCache {
    VMValue slots[2];
    std::uint8_t count = 0;
    std::size_t stored = 0;
    std::size_t depth = 0;
    std::vector<VMValue> *backing = nullptr;
    std::size_t *savedDepth = nullptr;

    void bind(std::vector<VMValue> &stack, std::size_t &depthField) {

      flush();
      backing = &stack;
      savedDepth = &depthField;
      stored = depthField;
      count = 0;
      depth = stored;
    }
    void flush() {
      if (backing != nullptr) {
        for (std::uint8_t k = 0; k < count; ++k) {
          if (stored < backing->size()) {
            (*backing)[stored++] = slots[k];
          } else {
            backing->push_back(slots[k]);
            ++stored;
          }
        }
      }
      count = 0;
      if (savedDepth != nullptr) {
        *savedDepth = stored;
      }
    }
    void push(const VMValue &v) {
      if (count < 2) {
        slots[count++] = v;
      } else {
        if (backing != nullptr) {
          if (stored < backing->size()) {
            (*backing)[stored++] = slots[0];
          } else {
            backing->push_back(slots[0]);
            ++stored;
          }
        }
        slots[0] = slots[1];
        slots[1] = v;
      }
      ++depth;
    }
    VMValue pop() {
      if (depth == 0) {
        return VMValue{};
      }
      --depth;
      if (count > 0) {
        VMValue v = slots[--count];
        if (count == 0 && stored > 0 && backing != nullptr) {
          slots[0] = (*backing)[--stored];
          count = 1;
        }
        return v;
      }
      if (stored > 0 && backing != nullptr) {
        return (*backing)[--stored];
      }
      return VMValue{};
    }
  };

  std::unordered_map<const Program *, std::vector<lumen::jit::Fn>> jitFns;

  struct VTableEntry {
    const Program *program = nullptr;
    std::vector<std::int32_t> fids;
  };
  std::unordered_map<std::int64_t, VTableEntry> vtableRegistry;
  std::unordered_map<const Program *, std::vector<std::int64_t>>
      structVtableIds;
  std::int64_t nextVtableId = 1;
  std::unordered_map<const Program *, std::vector<std::uint32_t>> jitCallCounts;
  std::unordered_map<const Program *, std::vector<std::uint8_t>> jitAttempted;
  std::uint32_t jitHotCalls = 23;

  std::unordered_map<std::string, lumen::jit::NativeTramp> nativeTramps_;

  std::unordered_map<std::string, void *> functionTrampolines_;
  struct ModuleTrampolineCtx {
    Impl *vm;
    std::string module;
    std::string symbol;
  };
  std::unordered_map<std::string, void *> moduleTrampolines_;
  std::vector<std::unique_ptr<ModuleTrampolineCtx>> moduleTrampolineCtxs_;
  std::vector<std::shared_ptr<Program>> moduleTrampolinePrograms_;

  std::shared_ptr<NativeTrampolinePool> nativeTrampolinePool =
      acquireNativeTrampolinePool();
  asmjit::JitRuntime jitRuntime;
  lumen::jit::JitHost jitHost;

  unsigned char *memBase = nullptr;
  std::size_t memSize = 0;

  std::unordered_map<std::size_t, std::size_t> stringLengths;

  struct StringBuilder {
    std::unique_ptr<char[]> buffer;
    std::size_t size = 0;
    std::size_t capacity = 0;
  };
  std::unordered_map<std::size_t, StringBuilder> builders;
  std::unordered_map<std::size_t, std::size_t> builderByData;
  std::vector<std::unique_ptr<char[]>> builderSnapshots;

  std::vector<TypeRef> jitTypes;
  std::unordered_map<std::string, std::int32_t> jitTypeIds;

  void refreshMemCache() {
    memBase = memory.data();
    memSize = memory.size();
  }

  std::string typeKey(const TypeRef &t) const {
    std::string k = std::to_string(static_cast<int>(t.kind)) + ":" +
                    std::to_string(t.structId) + ":" +
                    std::to_string(t.arrayLength) + ":" +
                    (t.reference ? "r" : "-");
    if (t.kind == ValueKind::Array && t.element != nullptr) {
      k += "[" + typeKey(*t.element) + "]";
    }
    return k;
  }

  std::int64_t rawOf(const VMValue &v) {
    if (v.kind == ValueKind::String && v.inlineStr) {
      return static_cast<std::int64_t>(makeString(stringValue(v)));
    }
    return v.i;
  }

  VMValue valueFromRaw(const TypeRef &t, std::int64_t raw) {
    VMValue v;
    if ((t.kind == ValueKind::Ptr || t.kind == ValueKind::Struct) &&
        decodeLocalRef(static_cast<std::uint64_t>(raw), v)) {
      v.kind = t.kind;
      v.structId = t.structId;
      return v;
    }
    v.kind = t.kind;
    v.structId = t.structId;
    v.element = t.element;
    if (t.kind == ValueKind::String && raw != 0 &&
        !isPoolAddr(static_cast<std::size_t>(raw))) {
      return VMValue::fromHostPointer(
          reinterpret_cast<void *>(static_cast<std::size_t>(raw)),
          ValueKind::String);
    }
    v.i = raw;

    if ((t.kind == ValueKind::Ptr || t.kind == ValueKind::Struct ||
         t.kind == ValueKind::Array) &&
        raw != 0 && !isPoolAddr(static_cast<std::size_t>(raw))) {
      v.external = true;
    }
    return v;
  }

  VMValue valueFromNativeArg(const TypeRef &t, std::int64_t raw) {
    TypeRef base = t;
    base.reference = false;
    if (t.reference) {
      std::uint64_t bits = static_cast<std::uint64_t>(raw);
      std::size_t addr = static_cast<std::size_t>(bits);
      VMValue v;
      if (decodeLocalRef(bits, v)) {
        v.kind = runtimeKind(base.kind);
        v.structId = base.structId;
        v.element = base.element;
        v.referenceSlot = true;
        return v;
      }
      v = VMValue::fromAddr(addr, runtimeKind(base.kind), base.structId, true);
      v.referenceSlot = true;
      v.element = base.element;
      return v;
    }
    if (base.kind == ValueKind::Struct || base.kind == ValueKind::Array) {
      std::uint64_t bits = static_cast<std::uint64_t>(raw);
      std::size_t addr = static_cast<std::size_t>(bits);
      VMValue v;
      if (decodeLocalRef(bits, v)) {
        v.kind = base.kind;
        v.structId = base.structId;
        v.element = base.element;
        return v;
      }
      if (addr != 0 && !isPoolAddr(addr)) {

        VMValue h = VMValue::fromHostPointer(reinterpret_cast<void *>(addr),
                                             base.kind, base.structId);
        h.element = base.element;
        return h;
      }
      v = VMValue::fromAddr(addr, base.kind, base.structId, false);
      v.element = base.element;
      return v;
    }
    return valueFromRaw(base, raw);
  }

  VMValue valueFromKindRaw(std::uint8_t k, std::int64_t raw) {
    ValueKind kind = static_cast<ValueKind>(k);
    VMValue v;
    if ((kind == ValueKind::Ptr || kind == ValueKind::Struct) &&
        decodeLocalRef(static_cast<std::uint64_t>(raw), v)) {
      v.kind = kind;
      return v;
    }
    if (kind == ValueKind::String && raw != 0 &&
        !isPoolAddr(static_cast<std::size_t>(raw))) {
      return VMValue::fromHostPointer(
          reinterpret_cast<void *>(static_cast<std::size_t>(raw)),
          ValueKind::String);
    }
    v.kind = kind;
    v.i = raw;

    switch (kind) {
    case ValueKind::Bool:
      if (raw > 1) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::Byte:
      if (raw > 127 || raw < -128) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::UByte:
      if (raw > 255 || raw < 0) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::Short:
      if (raw > 32767 || raw < -32768) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::WChar:
    case ValueKind::UShort:
      if (raw > 65535 || raw < 0) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::Int:
      if (raw > 2147483647LL || raw < -2147483648LL) {
        v.referenceSlot = true;
      }
      break;
    case ValueKind::UInt:
      if (raw > 4294967295LL || raw < 0) {
        v.referenceSlot = true;
      }
      break;
    default:
      break;
    }

    if ((kind == ValueKind::Ptr || kind == ValueKind::Struct ||
         kind == ValueKind::Array) &&
        raw != 0 && !isPoolAddr(static_cast<std::size_t>(raw))) {
      v.external = true;
    }
    return v;
  }

  VMValue valueFromPtrRaw(std::int64_t raw) {
    VMValue v;
    if (decodeLocalRef(static_cast<std::uint64_t>(raw), v)) {
      return v;
    }
    return VMValue::fromAddr(static_cast<std::size_t>(raw), ValueKind::Ptr, -1,
                             raw != 0 &&
                                 !isPoolAddr(static_cast<std::size_t>(raw)));
  }

  static std::int64_t jitRunInterpreted(Impl *self, Program *prog,
                                        std::int32_t fid,
                                        const std::int64_t *args,
                                        std::uint8_t argc) {
    if (fid < 0 || static_cast<std::size_t>(fid) >= prog->functions.size()) {
      return 0;
    }
    const FunctionInfo &f = prog->functions[static_cast<std::size_t>(fid)];
    bool methodThis = f.structId >= 0;
    std::vector<VMValue> a(argc);
    for (std::uint8_t k = 0; k < argc; ++k) {
      std::int64_t raw = args != nullptr ? args[k] : 0;
      if (methodThis && k == 0) {
        TypeRef thisType(ValueKind::Struct, f.structId);
        a[0] = self->valueFromNativeArg(thisType, raw);
        continue;
      }
      std::size_t pi = methodThis ? static_cast<std::size_t>(k) - 1 : k;
      const TypeRef &pt =
          pi < f.sig.params.size() ? f.sig.params[pi] : TypeRef(ValueKind::Int);
      a[k] = self->valueFromNativeArg(pt, raw);
    }
    std::vector<Frame> saved;
    saved.swap(self->ex().frames);
    self->ex().jitFramesDirty = true;
    Program *savedActive = self->ex().active;
    self->ex().active = prog;
    VMValue r = self->invoke(fid, a);
    self->ex().active = savedActive;
    self->ex().frames = std::move(saved);
    self->ex().jitFramesDirty = true;
    return self->rawOf(r);
  }

  static std::int64_t jitBridge(void *ctx, const void *program,
                                std::int32_t fid, const std::int64_t *args,
                                std::uint8_t argc) {
    Impl *self = static_cast<Impl *>(ctx);
    const Program *prog = static_cast<const Program *>(program);
    self->noteCall(prog, fid);
    auto it = self->jitFns.find(prog);
    if (it != self->jitFns.end() && fid >= 0 &&
        static_cast<std::size_t>(fid) < it->second.size() &&
        it->second[static_cast<std::size_t>(fid)] != nullptr) {
      return it->second[static_cast<std::size_t>(fid)](
          const_cast<std::int64_t *>(args), ctx);
    }
    return jitRunInterpreted(self, const_cast<Program *>(prog), fid, args,
                             argc);
  }

  static std::int64_t functionTrampolineBridge(void *ctx, const void *program,
                                               std::int32_t fid,
                                               const std::int64_t *args,
                                               std::uint8_t argc) {
    Impl *self = static_cast<Impl *>(ctx);

    Impl::GilGuard gil(self);
    Program *prog =
        const_cast<Program *>(static_cast<const Program *>(program));
    self->noteCall(prog, fid);
    auto it = self->jitFns.find(prog);
    if (it != self->jitFns.end() && fid >= 0 &&
        static_cast<std::size_t>(fid) < it->second.size() &&
        it->second[static_cast<std::size_t>(fid)] != nullptr) {
      return it->second[static_cast<std::size_t>(fid)](
          const_cast<std::int64_t *>(args), ctx);
    }

    if (fid < 0 || prog == nullptr ||
        static_cast<std::size_t>(fid) >= prog->functions.size()) {
      return 0;
    }
    const FunctionInfo &f = prog->functions[static_cast<std::size_t>(fid)];
    bool methodThis = f.structId >= 0;
    std::vector<VMValue> a(argc);
    for (std::uint8_t k = 0; k < argc; ++k) {
      std::int64_t raw = args != nullptr ? args[k] : 0;
      if (methodThis && k == 0) {
        TypeRef thisType(ValueKind::Struct, f.structId);
        a[0] = self->valueFromNativeArg(thisType, raw);
        continue;
      }
      std::size_t pi = methodThis ? static_cast<std::size_t>(k) - 1 : k;
      const TypeRef &pt =
          pi < f.sig.params.size() ? f.sig.params[pi] : TypeRef(ValueKind::Int);
      a[k] = self->valueFromNativeArg(pt, raw);
    }
    Program *savedActive = self->ex().active;
    self->ex().active = prog;
    VMValue r = self->invoke(fid, a);
    self->ex().active = savedActive;
    return self->rawOf(r);
  }

  static std::int64_t moduleFunctionTrampolineBridge(void *ctx, const void *,
                                                     std::int32_t,
                                                     const std::int64_t *args,
                                                     std::uint8_t argc) {
    auto *tc = static_cast<ModuleTrampolineCtx *>(ctx);
    Impl *self = tc->vm;

    Impl::GilGuard gil(self);
    auto mit = self->modules.find(tc->module);
    if (mit == self->modules.end()) {
      return 0;
    }
    Program *mp = &mit->second;
    std::int32_t fid = self->moduleFunctionId(tc->module, tc->symbol);
    if (fid < 0) {
      return 0;
    }
    self->noteCall(mp, fid);
    auto jit = self->jitFns.find(mp);
    if (jit != self->jitFns.end() &&
        static_cast<std::size_t>(fid) < jit->second.size() &&
        jit->second[static_cast<std::size_t>(fid)] != nullptr) {
      return jit->second[static_cast<std::size_t>(fid)](
          const_cast<std::int64_t *>(args), self);
    }
    const FunctionInfo &f = mp->functions[static_cast<std::size_t>(fid)];
    bool methodThis = f.structId >= 0;
    std::vector<VMValue> a(argc);
    for (std::uint8_t k = 0; k < argc; ++k) {
      std::int64_t raw = args != nullptr ? args[k] : 0;
      if (methodThis && k == 0) {
        TypeRef thisType(ValueKind::Struct, f.structId);
        a[0] = self->valueFromNativeArg(thisType, raw);
        continue;
      }
      std::size_t pi = methodThis ? static_cast<std::size_t>(k) - 1 : k;
      const TypeRef &pt =
          pi < f.sig.params.size() ? f.sig.params[pi] : TypeRef(ValueKind::Int);
      a[k] = self->valueFromNativeArg(pt, raw);
    }
    Program *savedActive = self->ex().active;
    self->ex().active = mp;
    VMValue r = self->invoke(fid, a);
    self->ex().active = savedActive;
    return self->rawOf(r);
  }

  VMValue vmValueFromDeclaredType(const std::string &type, std::int64_t raw) {
    std::string base = type;
    bool isArray = false;
    std::size_t bracket = base.find('[');
    if (bracket != std::string::npos) {
      base = base.substr(0, bracket);
      isArray = true;
    }
    if (!base.empty() && base.back() == '&') {
      base.pop_back();
    }
    ValueKind k = kindFromTypename(base).kind;
    if (isArray) {
      VMValue v =
          valueFromKindRaw(static_cast<std::uint8_t>(ValueKind::Array), raw);
      if (!v.element) {
        ValueKind ek = k != ValueKind::Void ? k : ValueKind::Long;
        v.element = std::make_shared<TypeRef>(ek);
      }
      return v;
    }

    if (k == ValueKind::Void) {
      k = ValueKind::Ptr;
    }
    return valueFromKindRaw(static_cast<std::uint8_t>(k), raw);
  }

  static std::int64_t jitCallModule(void *ctx, const char *module,
                                    const char *symbol,
                                    const std::int64_t *args,
                                    std::uint8_t argc) {
    Impl *self = static_cast<Impl *>(ctx);
    auto mit = self->modules.find(module);
    if (mit == self->modules.end()) {

      const funcInfo *sig = self->findLibrarySig(symbol);
      if (sig == nullptr) {
        return 0;
      }
      std::vector<VMValue> a(argc);
      for (std::uint8_t k = 0; k < argc; ++k) {
        std::string t = static_cast<std::size_t>(k) < sig->argTypes.size()
                            ? sig->argTypes[static_cast<std::size_t>(k)]
                            : std::string("*");
        a[k] = self->vmValueFromDeclaredType(t, args != nullptr ? args[k] : 0);
      }

      std::string rt = sig->reType;
      bool retArr = false;
      std::size_t rb = rt.find('[');
      if (rb != std::string::npos) {
        rt = rt.substr(0, rb);
        retArr = true;
      }
      ValueKind rk = kindFromTypename(rt).kind;
      if (rk == ValueKind::Void && retArr) {
        rk = ValueKind::Long;
      }
      TypeRef ret(rk);
      if (retArr) {
        ret = TypeRef::arrayOf(rk);
      }
      VMValue r = self->callExternal(symbol, a, ret);
      return self->rawOf(r);
    }
    std::int32_t fid = self->moduleFunctionId(module, symbol);
    if (fid < 0) {
      return 0;
    }
    Program *mp = &mit->second;
    self->noteCall(mp, fid);
    auto it = self->jitFns.find(mp);
    if (it != self->jitFns.end() && fid >= 0 &&
        static_cast<std::size_t>(fid) < it->second.size() &&
        it->second[static_cast<std::size_t>(fid)] != nullptr) {
      return it->second[static_cast<std::size_t>(fid)](
          const_cast<std::int64_t *>(args), ctx);
    }
    return jitRunInterpreted(self, mp, fid, args, argc);
  }

  static std::int64_t jitCallVirt(void *ctx, std::int64_t selfRaw,
                                  std::int32_t slot, const std::int64_t *args,
                                  std::uint8_t argc) {
    Impl *self = static_cast<Impl *>(ctx);
    std::int64_t vtId = 0;
    std::size_t addr = static_cast<std::size_t>(selfRaw);
    if (addr != 0 && self->isPoolAddr(addr)) {
      vtId = self->read<std::int64_t>(addr);
    }
    auto vit = self->vtableRegistry.find(vtId);
    if (vit == self->vtableRegistry.end() || slot < 0 ||
        static_cast<std::size_t>(slot) >= vit->second.fids.size()) {
      return 0;
    }
    Program *mp = const_cast<Program *>(vit->second.program);
    std::int32_t fid = vit->second.fids[static_cast<std::size_t>(slot)];
    self->noteCall(mp, fid);
    auto it = self->jitFns.find(mp);
    if (it != self->jitFns.end() && fid >= 0 &&
        static_cast<std::size_t>(fid) < it->second.size() &&
        it->second[static_cast<std::size_t>(fid)] != nullptr) {
      return it->second[static_cast<std::size_t>(fid)](
          const_cast<std::int64_t *>(args), ctx);
    }
    return jitRunInterpreted(self, mp, fid, args, argc);
  }

  static std::int64_t *jitGlobalSlot(void *ctx, const void *program,
                                     std::int32_t index) {
    Impl *self = static_cast<Impl *>(ctx);
    std::vector<VMValue> &slots =
        self->globalsOf(static_cast<const Program *>(program));
    if (index < 0 || static_cast<std::size_t>(index) >= slots.size()) {
      return nullptr;
    }
    return &slots[static_cast<std::size_t>(index)].i;
  }

  static std::int64_t *jitModuleGlobalSlot(void *ctx, const char *module,
                                           const char *symbol) {
    Impl *self = static_cast<Impl *>(ctx);
    auto it = self->modules.find(module);
    if (it == self->modules.end()) {
      return nullptr;
    }
    std::int32_t gi = self->moduleGlobalIndex(it->second, symbol);
    if (gi < 0) {
      return nullptr;
    }
    return &self->globalsOf(&it->second)[static_cast<std::size_t>(gi)].i;
  }

  static std::int32_t jitModuleGlobalKind(void *ctx, const char *module,
                                          const char *symbol) {
    Impl *self = static_cast<Impl *>(ctx);
    auto it = self->modules.find(module);
    if (it != self->modules.end()) {
      std::int32_t gi = self->moduleGlobalIndex(it->second, symbol);
      if (gi >= 0) {
        return static_cast<std::int32_t>(
            it->second.globals[static_cast<std::size_t>(gi)].type.kind);
      }
    }
    if (self->isLibraryDataSymbol(module, symbol)) {
      auto li = self->libraries.find(module);
      auto dt = li->second.dataTypes.find(symbol);
      TypeRef t = dt != li->second.dataTypes.end() ? libraryDataType(dt->second)
                                                   : TypeRef(ValueKind::Int);

      if (t.kind == ValueKind::Array) {
        return -1;
      }
      return static_cast<std::int32_t>(t.kind);
    }
    return -1;
  }

  static std::uint8_t jitIsLibraryDataRaw(void *ctx, const char *module,
                                          const char *symbol) {
    Impl *self = static_cast<Impl *>(ctx);
    return self->isReadOnlyLibraryData(module, symbol) ? 1 : 0;
  }

  static lumen::jit::Fn *jitCallSlot(void *ctx, const void *program,
                                     std::int32_t fid) {
    Impl *self = static_cast<Impl *>(ctx);
    auto it = self->jitFns.find(static_cast<const Program *>(program));
    if (it == self->jitFns.end() || fid < 0 ||
        static_cast<std::size_t>(fid) >= it->second.size()) {
      return nullptr;
    }
    return &it->second[static_cast<std::size_t>(fid)];
  }

  static std::int64_t jitFunctionAddressRaw(void *ctx, const void *program,
                                            std::int32_t fid,
                                            std::uint8_t callConv) {
    Impl *self = static_cast<Impl *>(ctx);
    return reinterpret_cast<std::int64_t>(self->functionTrampoline(
        static_cast<const Program *>(program), fid,
        callConv != 0 ? lumen::NativeSig::CallConv::StdCall
                      : lumen::NativeSig::CallConv::Cdecl));
  }

  static std::int64_t jitModuleFunctionAddressRaw(void *ctx, const char *module,
                                                  const char *symbol,
                                                  std::uint8_t callConv) {
    Impl *self = static_cast<Impl *>(ctx);
    return reinterpret_cast<std::int64_t>(self->moduleFunctionTrampoline(
        module != nullptr ? module : "", symbol != nullptr ? symbol : "",
        callConv != 0 ? lumen::NativeSig::CallConv::StdCall
                      : lumen::NativeSig::CallConv::Cdecl));
  }

  static unsigned char **jitMemoryBaseSlot(void *ctx) {
    return &static_cast<Impl *>(ctx)->memBase;
  }
  static std::size_t *jitMemorySizeSlot(void *ctx) {
    return &static_cast<Impl *>(ctx)->memSize;
  }
  static std::int32_t jitInternType(void *ctx, const void *typeRefPtr) {
    Impl *self = static_cast<Impl *>(ctx);
    const TypeRef &t = *static_cast<const TypeRef *>(typeRefPtr);
    std::string key = self->typeKey(t);
    auto it = self->jitTypeIds.find(key);
    if (it != self->jitTypeIds.end()) {
      return it->second;
    }
    self->jitTypes.push_back(t);
    std::int32_t id = static_cast<std::int32_t>(self->jitTypes.size() - 1);
    self->jitTypeIds.emplace(std::move(key), id);
    return id;
  }
  static std::int64_t jitInternString(void *ctx, const char *s) {
    return static_cast<std::int64_t>(
        static_cast<Impl *>(ctx)->makeString(s ? s : ""));
  }
  static std::int64_t jitInternWideString(void *ctx, const char *bytes,
                                          std::size_t len) {
    std::string data = bytes ? std::string(bytes, len) : std::string("\0\0", 2);
    return static_cast<std::int64_t>(
        static_cast<Impl *>(ctx)->makeWideString(data));
  }

  static std::int64_t jitReadTypedRaw(void *ctx, std::int64_t ptr,
                                      std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return 0;
    }
    VMValue r =
        self->readTyped(self->valueFromPtrRaw(ptr),
                        self->jitTypes[static_cast<std::size_t>(typeId)]);
    return self->rawOf(r);
  }
  static void jitWriteTypedRaw(void *ctx, std::int64_t ptr, std::int32_t typeId,
                               std::int64_t value) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return;
    }
    const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
    self->writeTyped(self->valueFromPtrRaw(ptr), t,
                     self->valueFromRaw(t, value));
  }
  static std::int64_t jitFieldLoadRaw(void *ctx, std::int64_t base,
                                      std::uint32_t offset,
                                      std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return 0;
    }
    VMValue r = self->readTyped(
        self->offsetPointer(self->resolveLocal(self->valueFromPtrRaw(base)),
                            offset),
        self->jitTypes[static_cast<std::size_t>(typeId)]);
    return self->rawOf(r);
  }
  static void jitFieldStoreRaw(void *ctx, std::int64_t base,
                               std::uint32_t offset, std::int64_t value,
                               std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return;
    }
    const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
    self->writeTyped(
        self->offsetPointer(self->resolveLocal(self->valueFromPtrRaw(base)),
                            offset),
        t, self->valueFromRaw(t, value));
  }
  static std::int64_t jitFieldAddressRaw(void *ctx, std::int64_t base,
                                         std::uint32_t offset) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue r = self->offsetPointer(
        self->resolveLocal(self->valueFromPtrRaw(base)), offset);
    r.kind = ValueKind::Ptr;
    r.structId = -1;
    r.element = nullptr;
    return self->rawOf(r);
  }
  static std::int64_t jitIndexLoadRaw(void *ctx, std::int64_t base,
                                      std::int64_t index, std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return 0;
    }
    const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
    VMValue b = self->resolveLocal(self->valueFromPtrRaw(base));
    VMValue ptr = b;
    std::uint32_t elemSize = 8;
    if (b.kind == ValueKind::String && b.inlineStr) {
      std::int64_t i = static_cast<std::int64_t>(index);
      std::uint8_t byte = (i >= 0 && static_cast<std::size_t>(i) < b.inlineLen)
                              ? static_cast<std::uint8_t>(
                                    b.inlineData[static_cast<std::size_t>(i)])
                              : 0;
      return self->rawOf(VMValue::fromInt(byte, t.kind));
    }
    if (b.kind == ValueKind::Array) {
      ArrayHeader header = self->readArrayHeaderFast(b);
      ptr = self->arrayDataPointer(header);
      elemSize = header.elemSize;
    } else {
      if (b.kind == ValueKind::String) {
        ptr = b;
      }
      elemSize = t.kind == ValueKind::Byte || t.kind == ValueKind::Bool ? 1
                 : t.kind == ValueKind::Short                           ? 2
                 : t.kind == ValueKind::Int                             ? 4
                                                                        : 8;
    }
    VMValue r = self->readTyped(
        self->offsetPointer(ptr, static_cast<std::size_t>(index) * elemSize),
        t);
    return self->rawOf(r);
  }
  static void jitIndexStoreRaw(void *ctx, std::int64_t base, std::int64_t index,
                               std::int64_t value, std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return;
    }
    const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
    VMValue b = self->resolveLocal(self->valueFromPtrRaw(base));
    VMValue ptr = b;
    std::uint32_t elemSize = 8;
    if (b.kind == ValueKind::Array) {
      ArrayHeader header = self->readArrayHeaderFast(b);
      ptr = self->arrayDataPointer(header);
      elemSize = header.elemSize;
    } else {
      if (b.kind == ValueKind::String) {
        ptr = b;
      }
      elemSize = t.kind == ValueKind::Byte || t.kind == ValueKind::Bool ? 1
                 : t.kind == ValueKind::Short                           ? 2
                 : t.kind == ValueKind::Int                             ? 4
                                                                        : 8;
    }
    self->writeTyped(
        self->offsetPointer(ptr, static_cast<std::size_t>(index) * elemSize), t,
        self->valueFromRaw(t, value));
  }
  static std::int64_t jitIndexAddressRaw(void *ctx, std::int64_t base,
                                         std::int64_t index,
                                         std::int32_t elemTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (elemTypeId < 0 ||
        static_cast<std::size_t>(elemTypeId) >= self->jitTypes.size()) {
      return 0;
    }
    const TypeRef &t = self->jitTypes[static_cast<std::size_t>(elemTypeId)];

    ValueKind containerKind =
        t.kind == ValueKind::String ? ValueKind::String : ValueKind::Array;
    VMValue b = self->resolveLocal(
        self->valueFromKindRaw(static_cast<std::uint8_t>(containerKind), base));
    VMValue ptr = b;
    std::uint32_t elemSize = 8;
    if (b.kind == ValueKind::Array) {
      ArrayHeader header = self->readArrayHeaderFast(b);
      ptr = self->arrayDataPointer(header);
      elemSize = header.elemSize;
    } else if (b.kind == ValueKind::String) {

      ptr = b;
      elemSize = 1;
    }
    VMValue address =
        self->offsetPointer(ptr, static_cast<std::size_t>(index) * elemSize);
    VMValue ref = VMValue::fromReference(address, t.kind);
    ref.structId = t.structId;
    if (t.kind == ValueKind::Array && t.element) {
      ref.element = t.element;
    }
    return self->rawOf(ref);
  }

  static std::int64_t jitConcatRaw(void *ctx, const lumen::jit::JitValue *args,
                                   std::uint32_t count) {
    Impl *self = static_cast<Impl *>(ctx);
    std::string joined;
    for (std::uint32_t i = 0; i < count; ++i) {
      VMValue v = self->valueFromKindRaw(args[i].kind, args[i].raw);

      if (v.kind == ValueKind::Ptr) {
        joined += self->nativeStringArg(static_cast<std::int64_t>(v.addr));
      } else if (v.kind == ValueKind::Byte) {
        joined += std::string(
            1, static_cast<char>(static_cast<std::uint8_t>(self->toInt(v))));
      } else if (v.kind == ValueKind::UShort) {
        std::uint16_t unit = static_cast<std::uint16_t>(self->toInt(v));
        const std::uint16_t units[2] = {unit, 0};
        joined += self->utf16LeToUtf8(units, 2);
      } else {
        joined += self->valueToString(v);
      }
    }
    return static_cast<std::int64_t>(self->makeString(joined));
  }
  static std::int32_t jitCompareRaw(void *ctx, const lumen::jit::JitValue *args,
                                    std::uint32_t count, std::uint8_t op) {
    Impl *self = static_cast<Impl *>(ctx);
    if (count < 2) {
      return 0;
    }
    int cmp =
        self->compareValues(self->valueFromKindRaw(args[0].kind, args[0].raw),
                            self->valueFromKindRaw(args[1].kind, args[1].raw));
    switch (static_cast<BinOp>(op)) {
    case BinOp::Eq:
      return cmp == 0 ? 1 : 0;
    case BinOp::Ne:
      return cmp != 0 ? 1 : 0;
    case BinOp::Lt:
      return cmp < 0 ? 1 : 0;
    case BinOp::Le:
      return cmp <= 0 ? 1 : 0;
    case BinOp::Gt:
      return cmp > 0 ? 1 : 0;
    case BinOp::Ge:
      return cmp >= 0 ? 1 : 0;
    default:
      return cmp;
    }
  }
  static std::int64_t jitDivUnsignedRaw(void *, std::uint64_t lhs,
                                        std::uint64_t rhs,
                                        std::uint8_t remainder) {
    if (rhs == 0) {
      return 0;
    }
    return static_cast<std::int64_t>(remainder != 0 ? (lhs % rhs)
                                                    : (lhs / rhs));
  }

  static std::int64_t jitShiftRaw(void *, std::int64_t lhs, std::int64_t rhs,
                                  std::uint8_t isRight) {
    unsigned sh = static_cast<unsigned>(rhs) & 63u;
    if (isRight != 0) {
      return lhs >> sh;
    }
    return static_cast<std::int64_t>(static_cast<std::uint64_t>(lhs) << sh);
  }

  void appendStringSlot(VMValue &slot, std::int64_t rhsRaw) {
    const std::size_t slotKey = reinterpret_cast<std::size_t>(&slot);
    auto existing = builderByData.find(slot.addr);
    const bool reuse = slot.kind == ValueKind::String && !slot.inlineStr &&
                       existing != builderByData.end() &&
                       existing->second == slotKey;
    const std::string current = reuse ? std::string() : valueToString(slot);
    VMValue rhs;
    rhs.kind = ValueKind::String;
    rhs.addr = static_cast<std::size_t>(rhsRaw);
    rhs.external = rhs.addr != 0 && !isPoolAddr(rhs.addr);
    const std::string extra = valueToString(rhs);
    const std::size_t addr = appendBuilderText(slotKey, current, extra, reuse);
    slot = VMValue::fromHostPointer(reinterpret_cast<void *>(addr),
                                    ValueKind::String);
  }

  static void jitStringAppendRaw(void *ctx, std::int64_t slotAddress,
                                 std::int64_t rhsRaw) {
    Impl *self = static_cast<Impl *>(ctx);
    const std::size_t addr = static_cast<std::size_t>(slotAddress);
    VMValue current =
        self->valueFromKindRaw(static_cast<std::uint8_t>(ValueKind::String),
                               self->read<std::int64_t>(addr));
    auto existing = self->builderByData.find(current.addr);
    const bool reuse =
        current.kind == ValueKind::String && !current.inlineStr &&
        existing != self->builderByData.end() && existing->second == addr;
    const std::string text =
        reuse ? std::string() : self->valueToString(current);
    VMValue rhs;
    rhs.kind = ValueKind::String;
    rhs.addr = static_cast<std::size_t>(rhsRaw);
    rhs.external = rhs.addr != 0 && !self->isPoolAddr(rhs.addr);
    const std::string extra = self->valueToString(rhs);
    const std::size_t result =
        self->appendBuilderText(addr, text, extra, reuse);
    self->write<std::int64_t>(addr, static_cast<std::int64_t>(result));
  }

  static std::int64_t jitMakeLocalRefRaw(void *ctx, std::int64_t slotAddress) {
    Impl *self = static_cast<Impl *>(ctx);
    std::size_t cell = self->allocate(sizeof(std::size_t));
    self->write<std::size_t>(cell, static_cast<std::size_t>(slotAddress));
    std::int32_t id = static_cast<std::int32_t>(self->jitRefCells.size());
    self->jitRefCells.push_back(cell);
    return static_cast<std::int64_t>(encodeLocalRef(kJitRefFrame, id));
  }
  static std::int32_t jitStringTruthyRaw(void *ctx, std::int64_t s) {
    Impl *self = static_cast<Impl *>(ctx);
    return self->truthy(self->valueFromKindRaw(
               static_cast<std::uint8_t>(ValueKind::String), s))
               ? 1
               : 0;
  }
  static std::int64_t jitResolveLocalRaw(void *ctx, std::int64_t raw) {
    Impl *self = static_cast<Impl *>(ctx);
    return self->rawOf(self->resolveLocal(self->valueFromPtrRaw(raw)));
  }
  static std::int64_t jitCastRaw(void *ctx, std::int64_t raw,
                                 std::uint8_t srcKind, std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (typeId < 0 ||
        static_cast<std::size_t>(typeId) >= self->jitTypes.size()) {
      return raw;
    }
    const TypeRef &target = self->jitTypes[static_cast<std::size_t>(typeId)];
    VMValue value = self->valueFromKindRaw(srcKind, raw);
    if (isIntegerKind(value.kind) &&
        (target.kind == ValueKind::Ptr || target.kind == ValueKind::Struct ||
         target.kind == ValueKind::Array)) {
      value = VMValue::fromAddr(value.addr, target.kind, target.structId, true);
    }
    return self->rawOf(self->coerceTo(value, target));
  }
  static std::int64_t jitReadRefRaw(void *ctx, std::int64_t raw,
                                    std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue ref = self->valueFromPtrRaw(raw);
    ref.referenceSlot = true;
    if (typeId >= 0 &&
        static_cast<std::size_t>(typeId) < self->jitTypes.size()) {
      const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
      ref.kind = t.kind;
      ref.structId = t.structId;
      if (t.kind == ValueKind::Array && t.element) {
        ref.element = t.element;
      }
    }
    return self->rawOf(self->readReference(ref));
  }
  static void jitWriteRefRaw(void *ctx, std::int64_t rawRef,
                             std::int64_t rawValue, std::int32_t typeId) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue ref = self->valueFromPtrRaw(rawRef);
    ref.referenceSlot = true;
    if (typeId >= 0 &&
        static_cast<std::size_t>(typeId) < self->jitTypes.size()) {
      const TypeRef &t = self->jitTypes[static_cast<std::size_t>(typeId)];
      ref.kind = t.kind;
      ref.structId = t.structId;
      if (t.kind == ValueKind::Array && t.element) {
        ref.element = t.element;
      }
    }
    TypeRef t(ref.kind);
    t.structId = ref.structId;
    if (ref.element) {
      t.element = ref.element;
    }
    self->writeReference(ref, self->valueFromRaw(t, rawValue));
  }

  static std::int64_t jitArraySizeRaw(void *ctx, std::int64_t arr,
                                      std::uint8_t kind) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue base = self->resolveLocal(self->valueFromKindRaw(kind, arr));
    if (base.kind == ValueKind::String) {
      return static_cast<std::int64_t>(self->stringLength(base));
    }
    if (base.kind == ValueKind::Ptr && base.element &&
        base.element->kind == ValueKind::WChar) {
      return static_cast<std::int64_t>(self->wideStringLength(base));
    }
    ArrayHeader header = self->readArrayHeaderFast(base);
    return static_cast<std::int64_t>(header.size);
  }
  static std::int64_t jitArrayPushRaw(void *ctx, std::int64_t arr,
                                      const lumen::jit::JitValue *val,
                                      std::int32_t elemTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (elemTypeId < 0 ||
        static_cast<std::size_t>(elemTypeId) >= self->jitTypes.size()) {
      return arr;
    }
    const TypeRef &element =
        self->jitTypes[static_cast<std::size_t>(elemTypeId)];
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    ArrayHeader header = self->readArrayHeaderFast(array);
    std::uint32_t elemSize = self->vmTypeSize(element);
    if (elemSize == 0) {
      elemSize = 1;
    }
    if (header.capacity <= header.size || header.data == nullptr) {
      std::uint64_t newCapacity =
          header.capacity == 0 ? 4 : header.capacity * 2;
      std::size_t newData =
          self->allocate(static_cast<std::size_t>(newCapacity * elemSize));
      if (header.data != nullptr && header.size > 0 && header.elemSize > 0) {
        std::vector<unsigned char> buffer(
            static_cast<std::size_t>(header.size * header.elemSize));
        self->readBytes(reinterpret_cast<std::size_t>(header.data),
                        buffer.data(), buffer.size());
        self->writeBytes(newData, buffer.data(), buffer.size());
      }
      header.data = reinterpret_cast<void *>(newData);
      header.capacity = newCapacity;
      header.elemSize = elemSize;
    }
    std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data) +
                           static_cast<std::size_t>(header.size) * elemSize;
    VMValue slot = VMValue::fromAddr(dataAddr, ValueKind::Ptr);
    self->writeTyped(
        slot, element,
        self->valueFromKindRaw(val ? val->kind
                                   : static_cast<std::uint8_t>(element.kind),
                               val ? val->raw : 0));
    ++header.size;
    if (array.addr != 0) {
      self->write<ArrayHeader>(array.addr, header);
    }
    return static_cast<std::int64_t>(array.addr);
  }
  static std::int64_t jitArrayInsertRaw(void *ctx, std::int64_t arr,
                                        std::int64_t index,
                                        const lumen::jit::JitValue *val,
                                        std::int32_t elemTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (elemTypeId < 0 ||
        static_cast<std::size_t>(elemTypeId) >= self->jitTypes.size()) {
      return arr;
    }
    const TypeRef &element =
        self->jitTypes[static_cast<std::size_t>(elemTypeId)];
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array) {
      return static_cast<std::int64_t>(array.addr);
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    std::uint32_t elemSize = self->vmTypeSize(element);
    if (elemSize == 0) {
      elemSize = 1;
    }
    std::int64_t idx = index;
    if (idx < 0) {
      idx = 0;
    }
    if (idx > static_cast<std::int64_t>(header.size)) {
      idx = static_cast<std::int64_t>(header.size);
    }
    if (header.capacity <= header.size || header.data == nullptr) {
      std::uint64_t newCapacity =
          header.capacity == 0 ? 4 : header.capacity * 2;
      std::size_t newData =
          self->allocate(static_cast<std::size_t>(newCapacity * elemSize));
      if (header.data != nullptr && header.size > 0 && header.elemSize > 0) {
        std::vector<unsigned char> buffer(
            static_cast<std::size_t>(header.size * header.elemSize));
        self->readBytes(reinterpret_cast<std::size_t>(header.data),
                        buffer.data(), buffer.size());
        self->writeBytes(newData, buffer.data(), buffer.size());
      }
      header.data = reinterpret_cast<void *>(newData);
      header.capacity = newCapacity;
      header.elemSize = elemSize;
    }
    std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data);
    if (header.size > static_cast<std::uint64_t>(idx)) {
      std::size_t bytes = static_cast<std::size_t>(
                              header.size - static_cast<std::uint64_t>(idx)) *
                          elemSize;
      std::vector<unsigned char> buffer(bytes);
      self->readBytes(dataAddr + static_cast<std::size_t>(idx) * elemSize,
                      buffer.data(), bytes);
      self->writeBytes(dataAddr +
                           (static_cast<std::size_t>(idx) + 1) * elemSize,
                       buffer.data(), bytes);
    }
    VMValue slot = VMValue::fromAddr(
        dataAddr + static_cast<std::size_t>(idx) * elemSize, ValueKind::Ptr);
    self->writeTyped(
        slot, element,
        self->valueFromKindRaw(val ? val->kind
                                   : static_cast<std::uint8_t>(element.kind),
                               val ? val->raw : 0));
    ++header.size;
    if (array.addr != 0) {
      self->write<ArrayHeader>(array.addr, header);
    }
    return static_cast<std::int64_t>(array.addr);
  }
  static void jitArrayEraseRaw(void *ctx, std::int64_t arr, std::int64_t index,
                               std::int64_t count) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array) {
      return;
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    std::int64_t idx = index;
    std::int64_t cnt = count;
    if (idx < 0) {
      idx = 0;
    }
    if (cnt < 1) {
      cnt = 1;
    }
    if (idx >= static_cast<std::int64_t>(header.size)) {
      return;
    }
    std::int64_t end = idx + cnt;
    if (end > static_cast<std::int64_t>(header.size)) {
      end = static_cast<std::int64_t>(header.size);
    }
    std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
    std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data);
    std::int64_t tail = static_cast<std::int64_t>(header.size) - end;
    if (tail > 0 && header.data != nullptr) {
      std::size_t bytes = static_cast<std::size_t>(tail) * elemSize;
      std::vector<unsigned char> buffer(bytes);
      self->readBytes(dataAddr + static_cast<std::size_t>(end) * elemSize,
                      buffer.data(), bytes);
      self->writeBytes(dataAddr + static_cast<std::size_t>(idx) * elemSize,
                       buffer.data(), bytes);
    }
    header.size -= static_cast<std::uint64_t>(end - idx);
    if (array.addr != 0) {
      self->write<ArrayHeader>(array.addr, header);
    }
  }
  static void jitArrayPopRaw(void *ctx, std::int64_t arr) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array) {
      return;
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    if (header.size > 0) {
      --header.size;
      if (array.addr != 0) {
        self->write<ArrayHeader>(array.addr, header);
      }
    }
  }
  static void jitArrayClearRaw(void *ctx, std::int64_t arr) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    ArrayHeader header = self->readArrayHeaderFast(array);
    header.size = 0;
    if (array.addr != 0) {
      self->write<ArrayHeader>(array.addr, header);
    }
  }
  static std::int64_t jitArrayCapacityRaw(void *ctx, std::int64_t arr) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array) {
      return 0;
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    return static_cast<std::int64_t>(header.capacity);
  }
  static void jitArrayReserveRaw(void *ctx, std::int64_t arr,
                                 std::int64_t count) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array || array.addr == 0) {
      return;
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    std::int64_t n = count < 0 ? 0 : count;
    std::uint64_t want = static_cast<std::uint64_t>(n);
    if (want <= header.capacity) {
      return;
    }
    std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
    std::size_t newData =
        self->allocate(static_cast<std::size_t>(want * elemSize));
    if (header.data != nullptr && header.size > 0) {
      std::size_t bytes = static_cast<std::size_t>(header.size * elemSize);
      std::vector<unsigned char> buffer(bytes);
      self->readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                      bytes);
      self->writeBytes(newData, buffer.data(), bytes);
    }
    header.data = reinterpret_cast<void *>(newData);
    header.capacity = want;
    header.elemSize = elemSize;
    self->write<ArrayHeader>(array.addr, header);
  }
  static void jitArrayResizeRaw(void *ctx, std::int64_t arr,
                                std::int64_t count) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue array = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (array.kind != ValueKind::Array || array.addr == 0) {
      return;
    }
    ArrayHeader header = self->readArrayHeaderFast(array);
    std::int64_t n = count < 0 ? 0 : count;
    std::uint64_t want = static_cast<std::uint64_t>(n);
    std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
    if (want > header.capacity) {
      std::uint64_t newCap = header.capacity == 0 ? 4 : header.capacity;
      while (newCap < want) {
        newCap *= 2;
      }
      std::size_t newData =
          self->allocate(static_cast<std::size_t>(newCap * elemSize));
      if (header.data != nullptr && header.size > 0) {
        std::size_t bytes = static_cast<std::size_t>(header.size * elemSize);
        std::vector<unsigned char> buffer(bytes);
        self->readBytes(reinterpret_cast<std::size_t>(header.data),
                        buffer.data(), bytes);
        self->writeBytes(newData, buffer.data(), bytes);
      }
      header.data = reinterpret_cast<void *>(newData);
      header.capacity = newCap;
      header.elemSize = elemSize;
    }
    if (want > header.size) {
      std::size_t from = static_cast<std::size_t>(header.size * elemSize);
      std::size_t bytes =
          static_cast<std::size_t>((want - header.size) * elemSize);
      std::vector<unsigned char> zeros(bytes, 0);
      self->writeBytes(reinterpret_cast<std::size_t>(header.data) + from,
                       zeros.data(), bytes);
    }
    header.size = want;
    self->write<ArrayHeader>(array.addr, header);
  }
  static std::int64_t jitCopyArrayRaw(void *ctx, std::int64_t arr) {
    Impl *self = static_cast<Impl *>(ctx);
    VMValue src = self->resolveLocal(self->valueFromKindRaw(
        static_cast<std::uint8_t>(ValueKind::Array), arr));
    if (src.kind != ValueKind::Array) {
      return static_cast<std::int64_t>(src.addr);
    }
    ArrayHeader header = self->readArrayHeaderFast(src);
    std::size_t copyBytes =
        static_cast<std::size_t>(header.size) * header.elemSize;
    std::size_t data = self->allocate(copyBytes > 0 ? copyBytes : 1);
    if (copyBytes > 0 && header.data != nullptr) {
      std::vector<unsigned char> buffer(copyBytes);
      self->readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                      copyBytes);
      self->writeBytes(data, buffer.data(), copyBytes);
    }
    std::size_t headerAddr = self->allocate(sizeof(ArrayHeader));
    ArrayHeader out;
    out.data = reinterpret_cast<void *>(data);
    out.size = header.size;
    out.capacity = header.size;
    out.elemSize = header.elemSize;
    out.external = 0;
    self->write<ArrayHeader>(headerAddr, out);
    return static_cast<std::int64_t>(headerAddr);
  }
  static std::int64_t jitMakeArrayRaw(void *ctx,
                                      const lumen::jit::JitValue *args,
                                      std::uint8_t count,
                                      std::int32_t elemTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (elemTypeId < 0 ||
        static_cast<std::size_t>(elemTypeId) >= self->jitTypes.size()) {
      return 0;
    }
    const TypeRef &element =
        self->jitTypes[static_cast<std::size_t>(elemTypeId)];
    std::uint32_t elemSize = self->vmTypeSize(element);
    std::size_t bytes = static_cast<std::size_t>(count) * elemSize;
    std::size_t data = self->allocate(bytes == 0 ? 1 : bytes);
    for (std::size_t i = 0; i < count; ++i) {
      VMValue slot = VMValue::fromAddr(data + i * elemSize, ValueKind::Ptr);
      self->writeTyped(slot, element,
                       self->valueFromKindRaw(args[i].kind, args[i].raw));
    }
    std::size_t headerAddr = self->allocate(sizeof(ArrayHeader));
    ArrayHeader header;
    header.data = reinterpret_cast<void *>(data);
    header.size = count;
    header.capacity = count;
    header.elemSize = elemSize;
    self->write<ArrayHeader>(headerAddr, header);
    return static_cast<std::int64_t>(headerAddr);
  }
  static std::int64_t jitMakeFixedArrayRaw(void *ctx, std::uint8_t count,
                                           std::int32_t elemTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    if (elemTypeId < 0 ||
        static_cast<std::size_t>(elemTypeId) >= self->jitTypes.size()) {
      return 0;
    }
    const TypeRef &element =
        self->jitTypes[static_cast<std::size_t>(elemTypeId)];
    std::size_t headerAddr = self->allocFixedArray(count, element);
    return static_cast<std::int64_t>(headerAddr);
  }

  static std::int64_t jitAllocStructRaw(void *ctx, const void *program,
                                        std::int32_t sid) {
    Impl *self = static_cast<Impl *>(ctx);
    Program *prog = static_cast<Program *>(const_cast<void *>(program));
    Program *saved = self->ex().active;
    self->ex().active = prog;
    std::size_t addr = self->allocStruct(sid);
    self->ex().active = saved;
    return static_cast<std::int64_t>(addr);
  }
  static std::int64_t jitNewStructRaw(void *ctx, const void *program,
                                      std::int32_t sid) {
    Impl *self = static_cast<Impl *>(ctx);
    Program *prog = static_cast<Program *>(const_cast<void *>(program));
    Program *saved = self->ex().active;
    self->ex().active = prog;
    std::size_t addr = self->allocStruct(sid);
    self->ex().active = saved;
    return static_cast<std::int64_t>(addr);
  }
  static std::int64_t jitCallExtRaw(void *ctx, const char *name,
                                    const lumen::jit::JitValue *args,
                                    std::uint8_t argc, std::int32_t retTypeId) {
    Impl *self = static_cast<Impl *>(ctx);
    std::vector<VMValue> a(argc);
    for (std::uint8_t k = 0; k < argc; ++k) {
      a[k] = self->valueFromKindRaw(args[k].kind, args[k].raw);

      if (a[k].kind == ValueKind::Array && !a[k].element) {
        ArrayHeader header = self->readArrayHeaderFast(a[k]);
        ValueKind elemKind = ValueKind::Long;
        if (header.elemSize == 1) {
          elemKind = ValueKind::Byte;
        } else if (header.elemSize == 2) {
          elemKind = ValueKind::Short;
        } else if (header.elemSize == 4) {
          elemKind = ValueKind::Int;
        }
        a[k].element = std::make_shared<TypeRef>(elemKind);
      }
    }
    TypeRef ret = (retTypeId >= 0 &&
                   static_cast<std::size_t>(retTypeId) < self->jitTypes.size())
                      ? self->jitTypes[static_cast<std::size_t>(retTypeId)]
                      : TypeRef(ValueKind::Void);
    VMValue r = self->callExternal(name, a, ret);
    return self->rawOf(r);
  }

  lumen::jit::NativeTramp nativeTrampFor(const lumen::NativeSig &sig,
                                         bool sret = false) {
    std::string key = std::to_string(static_cast<int>(sig.conv)) + "|" +
                      std::to_string(static_cast<int>(sig.ret.kind)) + ":" +
                      std::to_string(sig.ret.structId) + "|" +
                      (sret ? "1" : "0");
    for (const TypeRef &t : sig.params) {
      key += "," + std::to_string(static_cast<int>(t.kind)) + ":" +
             std::to_string(t.structId);
    }
    auto it = nativeTramps_.find(key);
    if (it != nativeTramps_.end()) {
      return it->second;
    }
    lumen::jit::NativeTramp tr =
        lumen::jit::buildNativeTramp(sig, jitRuntime, sret);
    nativeTramps_.emplace(key, tr);
    return tr;
  }

  static std::int64_t jitNativeTrampHost(void *ctx, const void *sig) {
    Impl *self = static_cast<Impl *>(ctx);
    return reinterpret_cast<std::int64_t>(static_cast<void *>(
        self->nativeTrampFor(*static_cast<const lumen::NativeSig *>(sig))));
  }

  static std::string utf16LeToUtf8(const std::uint16_t *units,
                                   std::size_t maxUnits) {
    std::string out;
    if (units == nullptr) {
      return out;
    }
    for (std::size_t i = 0; i < maxUnits && units[i] != 0; ++i) {
      std::uint32_t cp = units[i];
      if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < maxUnits &&
          units[i + 1] >= 0xDC00 && units[i + 1] <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (units[i + 1] - 0xDC00);
        ++i;
      }
      if (cp <= 0x7F) {
        out.push_back(static_cast<char>(cp));
      } else if (cp <= 0x7FF) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else if (cp <= 0xFFFF) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      }
    }
    return out;
  }

  static std::string utf8ToUtf16Le(const std::string &utf8) {
    std::string out;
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
      for (std::size_t k = 1; k <= extra; ++k) {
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
        std::uint16_t hi = static_cast<std::uint16_t>(0xD800 + (cp >> 10));
        std::uint16_t lo = static_cast<std::uint16_t>(0xDC00 + (cp & 0x3FF));
        out.append(reinterpret_cast<const char *>(&hi), 2);
        out.append(reinterpret_cast<const char *>(&lo), 2);
      } else {
        std::uint16_t u = static_cast<std::uint16_t>(cp);
        out.append(reinterpret_cast<const char *>(&u), 2);
      }
    }
    return out;
  }

  std::string printValueToString(const VMValue &v, std::uint8_t code) const {
    if (code == 1) {
      return nativeStringArg(static_cast<std::int64_t>(v.addr));
    }
    if (code == 2) {
      return utf16LeToUtf8(reinterpret_cast<const std::uint16_t *>(v.addr),
                           4096);
    }
    if (code == 4) {

      std::ostringstream os;
      os << "0x" << std::hex << v.addr;
      return os.str();
    }
    return valueToString(v);
  }

  std::string nativeStringArg(std::int64_t raw) const {
    std::size_t r = static_cast<std::size_t>(raw);
    if (r == 0) {
      return {};
    }
    if (isPoolAddr(r)) {
      return stringAt(r);
    }
    const char *text = reinterpret_cast<const char *>(r);
    return text ? std::string(text) : std::string();
  }

  static std::int64_t jitCallNativeRaw(void *ctx, const void *program,
                                       std::int32_t sigIdx, std::int64_t handle,
                                       const std::int64_t *args) {
    Impl *self = static_cast<Impl *>(ctx);
    const Program *prog = static_cast<const Program *>(program);
    if (prog == nullptr || args == nullptr || sigIdx < 0 ||
        static_cast<std::size_t>(sigIdx) >= prog->nativeSigs.size()) {
      return 0;
    }
    const lumen::NativeSig &sig =
        prog->nativeSigs[static_cast<std::size_t>(sigIdx)];
    if (lumen::isFuncHandle(handle)) {
      std::int32_t fid = static_cast<std::int32_t>(
          static_cast<std::uint32_t>(handle & 0xFFFFFFFFu));
      if (fid >= 0 && static_cast<std::size_t>(fid) < prog->functions.size()) {
        return jitBridge(ctx, prog, fid, args,
                         static_cast<std::uint8_t>(sig.params.size()));
      }
      return 0;
    }
    if (handle == 0) {
      return 0;
    }
    std::size_t retSize = 0;
    if (sig.ret.kind == ValueKind::Struct && sig.ret.structId >= 0 &&
        static_cast<std::size_t>(sig.ret.structId) < prog->structs.size()) {
      retSize = prog->structs[static_cast<std::size_t>(sig.ret.structId)].size;
    }

#if defined(_WIN64)
    const bool sret = sig.ret.kind == ValueKind::Struct && retSize > 8;
#else
    const bool sret = false;
#endif
    std::size_t structAddr = 0;
    if (sret) {
      structAddr = self->allocStruct(sig.ret.structId);
    }
    lumen::jit::NativeTramp tr = self->nativeTrampFor(sig, sret);
    if (tr == nullptr) {
      return 0;
    }

    std::vector<std::int64_t> converted;
    const std::int64_t *callArgs = args;
    bool needConvert = sret;
    for (std::size_t i = 0; i < sig.params.size(); ++i) {
      ValueKind k = sig.params[i].kind;
      if (k == ValueKind::String || k == ValueKind::Ptr ||
          k == ValueKind::Struct) {
        needConvert = true;
        break;
      }
    }
    if (needConvert) {
      converted.resize(sig.params.size() + (sret ? 1 : 0));
      if (sret) {
        converted[0] = static_cast<std::int64_t>(structAddr);
      }
      for (std::size_t i = 0; i < sig.params.size(); ++i) {
        const std::size_t out = i + (sret ? 1 : 0);

        converted[out] = self->resolveNativeArgRaw(args[i]);
        converted[out] = self->cArgValue(converted[out], sig.params[i]);
      }
      callArgs = converted.data();
    }
    void *target = reinterpret_cast<void *>(
        static_cast<std::uintptr_t>(static_cast<std::uint64_t>(handle)));
    std::int64_t rv = 0;
    {

      GilWindow window(self);
      if (sig.conv == lumen::NativeSig::CallConv::StdCall) {
        rv = reinterpret_cast<lumen::jit::NativeTrampStd>(tr)(target, callArgs);
      } else {
        rv = tr(target, callArgs);
      }
    }
    for (std::size_t i = 0; i < sig.params.size(); ++i) {
      self->markNativeOutputPointer(args[i]);
    }

    if (sig.ret.kind == ValueKind::Struct) {
      if (sret) {
        rv = static_cast<std::int64_t>(structAddr);
      } else {
        std::size_t sz = retSize > 0 ? retSize : 8;
        std::size_t addr = self->allocStruct(sig.ret.structId);
        if (sz > 0 && sz <= 8) {
          std::memcpy(reinterpret_cast<void *>(addr), &rv, sz);
        }
        rv = static_cast<std::int64_t>(addr);
      }
    }
    return rv;
  }
  static std::int64_t jitInputRaw(void *ctx, const lumen::jit::JitValue *args,
                                  std::uint8_t argc) {
    Impl *self = static_cast<Impl *>(ctx);
    std::vector<VMValue> a(argc);
    for (std::uint8_t k = 0; k < argc; ++k) {
      a[k] = self->valueFromKindRaw(args[k].kind, args[k].raw);
    }
    VMValue r = self->callExternal("input", a, TypeRef(ValueKind::String));
    return self->rawOf(r);
  }
  static void jitPrintRaw(void *ctx, const lumen::jit::JitValue *args,
                          std::uint8_t count, std::uint8_t newline,
                          const std::uint8_t *codes) {
    Impl *self = static_cast<Impl *>(ctx);
    std::vector<std::string> values(count);
    for (std::size_t i = 0; i < count; ++i) {
      VMValue v = self->valueFromKindRaw(args[i].kind, args[i].raw);
      values[i] = self->printValueToString(v, codes != nullptr ? codes[i] : 0);
    }
    std::vector<std::vector<unsigned char>> buffers;
    std::vector<void *> argv;
    buffers.reserve(values.size());
    argv.reserve(values.size());

    std::deque<std::string> stringArgs(values.begin(), values.end());
    for (std::size_t i = 0; i < stringArgs.size(); ++i) {
      void *s = static_cast<void *>(&stringArgs[i]);
      constexpr std::size_t pointerSize = sizeof(void *);
      std::vector<unsigned char> buffer(pointerSize);
      std::memcpy(buffer.data(), &s, pointerSize);
      buffers.push_back(std::move(buffer));
      argv.push_back(buffers.back().data());
    }
    static char *printArgTypes[] = {const_cast<char *>("string"), nullptr};
    LibraryFunction fn =
        self->findLibraryFunction(newline != 0 ? "println" : "print");
    if (fn != nullptr) {
      fn(static_cast<void *>(self->owner), static_cast<int>(argv.size()),
         argv.empty() ? nullptr : argv.data(), printArgTypes);
    }
  }

  static std::int64_t jitGlobalValueRaw(void *ctx, const void *program,
                                        std::int32_t idx) {
    Impl *self = static_cast<Impl *>(ctx);
    std::vector<VMValue> &slots =
        self->globalsOf(static_cast<const Program *>(program));
    if (idx < 0 || static_cast<std::size_t>(idx) >= slots.size()) {
      return 0;
    }
    return self->rawOf(slots[static_cast<std::size_t>(idx)]);
  }
  static void jitSetGlobalValueRaw(void *ctx, const void *program,
                                   std::int32_t idx, std::int64_t raw) {
    Impl *self = static_cast<Impl *>(ctx);
    const Program *prog = static_cast<const Program *>(program);
    std::vector<VMValue> &slots = self->globalsOf(prog);
    if (idx < 0 || static_cast<std::size_t>(idx) >= slots.size()) {
      return;
    }
    const TypeRef &t = idx < static_cast<std::int32_t>(prog->globals.size())
                           ? prog->globals[static_cast<std::size_t>(idx)].type
                           : TypeRef(ValueKind::Int);
    slots[static_cast<std::size_t>(idx)] =
        self->materializeString(self->valueFromRaw(t, raw));
  }
  static std::int64_t jitModuleGlobalValueRaw(void *ctx, const char *module,
                                              const char *symbol) {
    Impl *self = static_cast<Impl *>(ctx);
    auto it = self->modules.find(module);
    if (it != self->modules.end()) {
      std::int32_t gi = self->moduleGlobalIndex(it->second, symbol);
      if (gi >= 0) {
        return self->rawOf(
            self->globalsOf(&it->second)[static_cast<std::size_t>(gi)]);
      }
    }
    if (self->isLibraryDataSymbol(module, symbol)) {
      auto li = self->libraries.find(module);
      auto dt = li->second.dataTypes.find(symbol);
      TypeRef t = dt != li->second.dataTypes.end() ? libraryDataType(dt->second)
                                                   : TypeRef(ValueKind::Int);
      return self->rawOf(self->libraryDataValue(module, symbol, t));
    }
    return 0;
  }
  static void jitSetModuleGlobalValueRaw(void *ctx, const char *module,
                                         const char *symbol, std::int64_t raw) {
    Impl *self = static_cast<Impl *>(ctx);
    if (self->isReadOnlyLibraryData(module, symbol)) {
      return;
    }
    if (self->isLibraryDataSymbol(module, symbol)) {
      auto li = self->libraries.find(module);
      auto dt = li->second.dataTypes.find(symbol);
      TypeRef t = dt != li->second.dataTypes.end() ? libraryDataType(dt->second)
                                                   : TypeRef(ValueKind::Int);
      self->storeLibraryData(module, symbol, t, self->valueFromRaw(t, raw));
      return;
    }
    auto it = self->modules.find(module);
    if (it == self->modules.end()) {
      return;
    }
    std::int32_t gi = self->moduleGlobalIndex(it->second, symbol);
    if (gi < 0) {
      return;
    }
    const Program &prog = it->second;
    const TypeRef &t = gi < static_cast<std::int32_t>(prog.globals.size())
                           ? prog.globals[static_cast<std::size_t>(gi)].type
                           : TypeRef(ValueKind::Int);
    self->globalsOf(&it->second)[static_cast<std::size_t>(gi)] =
        self->materializeString(self->valueFromRaw(t, raw));
  }

  void buildJit(const Program &p) {
#if 0
            if (getenv("LVM_JIT_PROBE")) {
                asmjit::CodeHolder t;
                t.init(jitRuntime.environment());
                asmjit::x86::Assembler a(&t);
                a.mov(asmjit::x86::rax, static_cast<std::uint64_t>(42));
                a.ret();
                lumen::jit::Fn f = nullptr;
                asmjit::Error err = jitRuntime.add(&f, &t);
                std::fprintf(stderr, "probe add err=%d fn=%p\n", static_cast<int>(err), (void*)f);
                if (f != nullptr) { std::fprintf(stderr, "probe value=%lld\n", (long long)f(nullptr, nullptr)); }
                asmjit::CodeHolder t2;
                t2.init(jitRuntime.environment());
                asmjit::x86::Assembler a2(&t2);
                a2.push(asmjit::x86::rbp);
                a2.mov(asmjit::x86::rbp, asmjit::x86::rsp);
                a2.push(asmjit::x86::rbx);
                a2.sub(asmjit::x86::rsp, static_cast<std::int32_t>(8));
                a2.mov(asmjit::x86::rax, static_cast<std::uint64_t>(43));
                a2.mov(asmjit::x86::rsp, asmjit::x86::rbp);
                a2.pop(asmjit::x86::rbx);
                a2.pop(asmjit::x86::rbp);
                a2.ret();
                lumen::jit::Fn f2 = nullptr;
                t2.flatten();
                {
                    std::size_t n2 = t2.code_size();
                    std::vector<std::uint8_t> b2(n2);
                    t2.copy_flattened_data(b2.data(), n2);
                    for (std::size_t q = 0; q < n2; ++q) {
                        std::fprintf(stderr, "%02X ", b2[q]);
                    }
                    std::fprintf(stderr, "\n");
                }
                jitRuntime.add(&f2, &t2);
                if (f2 != nullptr) { std::fprintf(stderr, "probe2 value=%lld\n", (long long)f2(nullptr, nullptr)); }
            }
#endif
    jitHost.ctx = this;
    jitHost.callModule = &Impl::jitCallModule;
    jitHost.callVirt = &Impl::jitCallVirt;
    jitHost.globalSlot = &Impl::jitGlobalSlot;
    jitHost.moduleGlobalSlot = &Impl::jitModuleGlobalSlot;
    jitHost.moduleGlobalKind = &Impl::jitModuleGlobalKind;
    jitHost.isLibraryData = &Impl::jitIsLibraryDataRaw;
    jitHost.callSlot = &Impl::jitCallSlot;
    jitHost.memoryBaseSlot = &Impl::jitMemoryBaseSlot;
    jitHost.memorySizeSlot = &Impl::jitMemorySizeSlot;
    jitHost.internType = &Impl::jitInternType;
    jitHost.internString = &Impl::jitInternString;
    jitHost.internWideString = &Impl::jitInternWideString;
    jitHost.readTypedRaw = &Impl::jitReadTypedRaw;
    jitHost.writeTypedRaw = &Impl::jitWriteTypedRaw;
    jitHost.fieldLoadRaw = &Impl::jitFieldLoadRaw;
    jitHost.fieldStoreRaw = &Impl::jitFieldStoreRaw;
    jitHost.fieldAddressRaw = &Impl::jitFieldAddressRaw;
    jitHost.indexLoadRaw = &Impl::jitIndexLoadRaw;
    jitHost.indexStoreRaw = &Impl::jitIndexStoreRaw;
    jitHost.indexAddressRaw = &Impl::jitIndexAddressRaw;
    jitHost.readRefRaw = &Impl::jitReadRefRaw;
    jitHost.writeRefRaw = &Impl::jitWriteRefRaw;
    jitHost.concatRaw = &Impl::jitConcatRaw;
    jitHost.compareRaw = &Impl::jitCompareRaw;
    jitHost.divUnsignedRaw = &Impl::jitDivUnsignedRaw;
    jitHost.shiftRaw = &Impl::jitShiftRaw;
    jitHost.localRefRaw = &Impl::jitMakeLocalRefRaw;
    jitHost.stringAppendRaw = &Impl::jitStringAppendRaw;
    jitHost.stringTruthyRaw = &Impl::jitStringTruthyRaw;
    jitHost.resolveLocalRaw = &Impl::jitResolveLocalRaw;
    jitHost.castRaw = &Impl::jitCastRaw;
    jitHost.arraySizeRaw = &Impl::jitArraySizeRaw;
    jitHost.arrayPushRaw = &Impl::jitArrayPushRaw;
    jitHost.arrayInsertRaw = &Impl::jitArrayInsertRaw;
    jitHost.arrayEraseRaw = &Impl::jitArrayEraseRaw;
    jitHost.arrayPopRaw = &Impl::jitArrayPopRaw;
    jitHost.arrayClearRaw = &Impl::jitArrayClearRaw;
    jitHost.copyArrayRaw = &Impl::jitCopyArrayRaw;
    jitHost.makeArrayRaw = &Impl::jitMakeArrayRaw;
    jitHost.makeFixedArrayRaw = &Impl::jitMakeFixedArrayRaw;
    jitHost.arrayCapacityRaw = &Impl::jitArrayCapacityRaw;
    jitHost.arrayReserveRaw = &Impl::jitArrayReserveRaw;
    jitHost.arrayResizeRaw = &Impl::jitArrayResizeRaw;
    jitHost.allocStructRaw = &Impl::jitAllocStructRaw;
    jitHost.newStructRaw = &Impl::jitNewStructRaw;
    jitHost.callExtRaw = &Impl::jitCallExtRaw;
    jitHost.callNativeRaw = &Impl::jitCallNativeRaw;
    jitHost.nativeTramp = &Impl::jitNativeTrampHost;
    jitHost.inputRaw = &Impl::jitInputRaw;
    jitHost.printRaw = &Impl::jitPrintRaw;
    jitHost.globalValueRaw = &Impl::jitGlobalValueRaw;
    jitHost.setGlobalValueRaw = &Impl::jitSetGlobalValueRaw;
    jitHost.moduleGlobalValueRaw = &Impl::jitModuleGlobalValueRaw;
    jitHost.setModuleGlobalValueRaw = &Impl::jitSetModuleGlobalValueRaw;
    jitHost.functionAddressRaw = &Impl::jitFunctionAddressRaw;
    jitHost.moduleFunctionAddressRaw = &Impl::jitModuleFunctionAddressRaw;
    refreshMemCache();

    if (const char *hot = getenv("LVM_JIT_HOT")) {
      jitHotCalls = static_cast<std::uint32_t>(atoi(hot));
    }
    jitFns[&p].assign(p.functions.size(), nullptr);
    jitAttempted[&p].assign(p.functions.size(), 0);
    jitCallCounts[&p].assign(p.functions.size(), 0);
  }

  bool compileOne(const Program &p, std::int32_t fid) {
    if (fid < 0) {
      return false;
    }
    std::size_t idx = static_cast<std::size_t>(fid);
    if (idx >= p.functions.size() || getenv("LVM_NO_JIT")) {
      return false;
    }
    auto att = jitAttempted.find(&p);
    if (att == jitAttempted.end() || idx >= att->second.size()) {
      return false;
    }
    if (att->second[idx]) {
      return jitFns[&p][idx] != nullptr;
    }
    att->second[idx] = 1;
    asmjit::CodeHolder code;
    if (code.init(jitRuntime.environment()) != asmjit::kErrorOk) {
      return false;
    }
    if (!lumen::jit::compileFunction(p, p.functions[idx], &Impl::jitBridge,
                                     &code, &jitHost)) {
      if (getenv("LVM_JIT_DEBUG")) {
        std::fprintf(stderr, "JIT skip: %s\n", p.functions[idx].name.c_str());
      }
      return false;
    }
    if (getenv("LVM_JIT_BYTES")) {
      code.flatten();
      std::size_t n = code.code_size();
      std::vector<std::uint8_t> buf(n);
      code.copy_flattened_data(buf.data(), n);
      char name[64];
      std::snprintf(name, sizeof(name), "jit_%zu.bin", idx);
      if (FILE *f = std::fopen(name, "wb")) {
        std::fwrite(buf.data(), 1, n, f);
        std::fclose(f);
      }
    }
    lumen::jit::Fn fn = nullptr;
    if (jitRuntime.add(&fn, &code) == asmjit::kErrorOk) {
      jitFns[&p][idx] = fn;
      if (getenv("LVM_JIT_DEBUG")) {
        std::fprintf(stderr, "JIT ok: %s\n", p.functions[idx].name.c_str());
      }
      return true;
    }
    return false;
  }

  void noteCall(const Program *p, std::int32_t fid) {
    if (p == nullptr || fid < 0 ||
        static_cast<std::size_t>(fid) >= p->functions.size()) {
      return;
    }
    std::size_t idx = static_cast<std::size_t>(fid);

    const bool forceJit = p->functions[idx].isStatic;
    auto cc = jitCallCounts.find(p);
    if (cc != jitCallCounts.end() && idx < cc->second.size()) {
      ++cc->second[idx];
    }
    if (!forceJit && (cc == jitCallCounts.end() || idx >= cc->second.size() ||
                      cc->second[idx] < jitHotCalls)) {
      return;
    }
    auto att = jitAttempted.find(p);
    if (att != jitAttempted.end() && idx < att->second.size() &&
        !att->second[idx]) {
      compileOne(*p, fid);
    }
  }
  void *functionTrampoline(const Program *prog, std::int32_t fid,
                           lumen::NativeSig::CallConv conv) {
    if (prog == nullptr || fid < 0 ||
        static_cast<std::size_t>(fid) >= prog->functions.size()) {
      return nullptr;
    }
    char key[96];
    std::snprintf(key, sizeof(key), "%p:%d:%d", static_cast<const void *>(prog),
                  fid, conv == lumen::NativeSig::CallConv::StdCall ? 1 : 0);
    auto it = functionTrampolines_.find(key);
    if (it != functionTrampolines_.end()) {
      return it->second;
    }
    void *tramp = buildFunctionCAbiTrampoline(
        *prog, fid, conv == lumen::NativeSig::CallConv::StdCall, jitRuntime,
        this, &Impl::functionTrampolineBridge);
    functionTrampolines_[key] = tramp;
    return tramp;
  }

  void *moduleFunctionTrampoline(const std::string &module,
                                 const std::string &symbol,
                                 lumen::NativeSig::CallConv conv) {
    std::string key = module + "::" + symbol + ":" +
                      (conv == lumen::NativeSig::CallConv::StdCall ? "s" : "c");
    auto it = moduleTrampolines_.find(key);
    if (it != moduleTrampolines_.end()) {
      return it->second;
    }
    std::int32_t fid = moduleFunctionId(module, symbol);
    auto mit = modules.find(module);
    if (fid < 0 || mit == modules.end()) {
      return nullptr;
    }

    auto synthetic = std::make_shared<Program>();
    synthetic->functions.push_back(
        mit->second.functions[static_cast<std::size_t>(fid)]);
    auto ctx = std::make_unique<ModuleTrampolineCtx>();
    ctx->vm = this;
    ctx->module = module;
    ctx->symbol = symbol;

    void *tramp = buildFunctionCAbiTrampoline(
        *synthetic, 0, conv == lumen::NativeSig::CallConv::StdCall, jitRuntime,
        ctx.get(), &Impl::moduleFunctionTrampolineBridge);
    if (tramp != nullptr) {
      moduleTrampolinePrograms_.push_back(std::move(synthetic));
      moduleTrampolineCtxs_.push_back(std::move(ctx));
    }
    moduleTrampolines_[key] = tramp;
    return tramp;
  }

  std::unordered_map<const Program *, std::vector<VMValue>> globalSlots;
  mutable std::unordered_map<const Program *, std::vector<VMValue>>
      constantValues;
  mutable std::unordered_map<std::string, const funcInfo *> sigCache;
  mutable std::unordered_map<std::string, LibraryFunction> libFnCache;
  mutable std::unordered_map<std::string, std::int32_t> moduleFuncCache;
  mutable std::unordered_map<std::string, std::int32_t> moduleGlobalCache;

  mutable std::deque<std::string> inlineStringStorage;
  mutable std::deque<std::vector<unsigned char>> castLocalBuffers;

  struct VectorMirror {
    void *begin;
    void *end;
    void *cap;
  };

  const char *hostCString(const VMValue &v) {
    ex().scratchCStrings.emplace_back(stringValue(v));
    return ex().scratchCStrings.back().c_str();
  }
  void *hostStdString(const VMValue &v) {
    ex().scratchStdStrings.emplace_back(stringValue(v));
    return static_cast<void *>(&ex().scratchStdStrings.back());
  }
  void *hostStdWString(const VMValue &v) {
    std::string bytes = stringValue(v);
    ex().scratchStdWStrings.emplace_back();
    std::wstring &ws = ex().scratchStdWStrings.back();
    ws.clear();
    for (std::size_t i = 0; i + 1 < bytes.size(); i += 2) {
      ws.push_back(static_cast<wchar_t>(
          static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[i])) |
          (static_cast<std::uint16_t>(static_cast<unsigned char>(bytes[i + 1]))
           << 8)));
    }
    return static_cast<void *>(&ws);
  }

  std::vector<std::size_t> jitRefCells;

  void *hostVector(const VMValue &v, std::uint32_t &outElemSize,
                   std::size_t &outCount) {
    ArrayHeader h = hostArrayHeader(v);
    std::uint32_t es = h.elemSize != 0 ? h.elemSize : 1;
    std::size_t n = static_cast<std::size_t>(h.size);
    outElemSize = es;
    outCount = n;
    const unsigned char *src = static_cast<const unsigned char *>(h.data);
    auto copyIn = [&](auto &vec) {
      using Cell = typename std::decay_t<decltype(vec)>::value_type;
      vec.resize(n);
      if (src != nullptr && n > 0) {
        std::memcpy(vec.data(), src, n * sizeof(Cell));
      }
      return static_cast<void *>(&vec);
    };
    if (es == 1) {
      ex().scratchVec8.emplace_back();
      return copyIn(ex().scratchVec8.back());
    }
    if (es == 2) {
      ex().scratchVec16.emplace_back();
      return copyIn(ex().scratchVec16.back());
    }
    if (es == 4) {
      ex().scratchVec32.emplace_back();
      return copyIn(ex().scratchVec32.back());
    }
    ex().scratchVec64.emplace_back();
    return copyIn(ex().scratchVec64.back());
  }

  VMValue arrayFromHostVector(void *result, const TypeRef &ret) {
    if (result == nullptr) {
      return VMValue{};
    }
    const VectorMirror *mirror = static_cast<const VectorMirror *>(result);
    std::uint32_t es = ret.element ? vmTypeSize(*ret.element) : 0;
    if (es == 0) {
      es = 1;
    }
    std::size_t bytes = mirror->end && mirror->begin
                            ? (reinterpret_cast<std::uint8_t *>(mirror->end) -
                               reinterpret_cast<std::uint8_t *>(mirror->begin))
                            : 0;
    std::size_t n = bytes / es;
    std::size_t data = allocate(bytes == 0 ? 1 : bytes);
    if (bytes > 0 && mirror->begin != nullptr) {
      writeBytes(data, static_cast<const unsigned char *>(mirror->begin),
                 bytes);
    }
    std::size_t headerAddr = allocate(sizeof(ArrayHeader));
    ArrayHeader out;
    out.data = reinterpret_cast<void *>(data);
    out.size = n;
    out.capacity = n;
    out.elemSize = es;
    out.external = 0;
    write<ArrayHeader>(headerAddr, out);
    VMValue value = VMValue::fromAddr(headerAddr, ValueKind::Array);
    value.element =
        ret.element ? ret.element : std::make_shared<TypeRef>(ValueKind::Byte);
    return value;
  }

  std::vector<VMValue> &globalsOf(const Program *p) {
    std::vector<VMValue> &slots = globalSlots[p];
    if (slots.size() < p->globals.size()) {
      slots.resize(p->globals.size());
    }
    return slots;
  }

  std::int32_t moduleFunctionId(const std::string &module,
                                const std::string &symbol) const {
    std::string key = module + "::" + symbol;
    auto cached = moduleFuncCache.find(key);
    if (cached != moduleFuncCache.end()) {
      return cached->second;
    }
    auto it = modules.find(module);
    if (it == modules.end()) {
      return -1;
    }
    const Program &p = it->second;

    if (symbol.size() > 1 && symbol[0] == '@') {
      std::int32_t id = -1;
      try {
        id = static_cast<std::int32_t>(std::stol(symbol.substr(1)));
      } catch (...) {
        id = -1;
      }
      if (id >= 0 && static_cast<std::size_t>(id) < p.functions.size()) {
        moduleFuncCache[key] = id;
        return id;
      }
      moduleFuncCache[key] = -1;
      return -1;
    }
    for (std::size_t i = 0; i < p.functions.size(); ++i) {
      const FunctionInfo &f = p.functions[i];
      bool matched = f.structId < 0 && f.callName == symbol;
      if (!matched && f.structId >= 0 &&
          static_cast<std::size_t>(f.structId) < p.structs.size()) {
        const std::string &owner =
            p.structs[static_cast<std::size_t>(f.structId)].name;
        matched = (owner + "_" + f.callName == symbol) ||
                  (f.isCtor && symbol == owner) ||
                  (f.isDtor && symbol == "~" + owner);
      }
      if (matched && (f.callName.empty() || f.callName[0] != '@')) {
        std::int32_t id = static_cast<std::int32_t>(i);
        moduleFuncCache[key] = id;
        return id;
      }
    }
    moduleFuncCache[key] = -1;
    return -1;
  }
  std::int32_t moduleGlobalIndex(const Program &p,
                                 const std::string &symbol) const {
    for (std::size_t i = 0; i < p.globals.size(); ++i) {
      if (p.globals[i].name == symbol) {
        return static_cast<std::int32_t>(i);
      }
    }
    return -1;
  }

  bool isLibraryDataSymbol(const std::string &lib,
                           const std::string &symbol) const {
    auto li = libraries.find(lib);
    if (li == libraries.end()) {
      return false;
    }
    return li->second.data.find(symbol) != li->second.data.end();
  }

  bool isReadOnlyLibraryData(const std::string &lib,
                             const std::string &symbol) const {
    auto li = libraries.find(lib);
    if (li == libraries.end()) {
      return false;
    }
    return li->second.readOnlyData.count(symbol) != 0;
  }

  VMValue libraryDataValue(const std::string &lib, const std::string &symbol,
                           const TypeRef &t) {
    auto li = libraries.find(lib);
    if (li == libraries.end()) {
      return {};
    }
    auto di = li->second.data.find(symbol);
    if (di == li->second.data.end() || di->second == nullptr) {
      return {};
    }
    if (t.kind == ValueKind::Array) {

      return arrayFromHostVector(di->second, t);
    }
    return readTyped(VMValue::fromHostPointer(di->second, t.kind, t.structId),
                     t);
  }

  void storeLibraryData(const std::string &lib, const std::string &symbol,
                        const TypeRef &t, const VMValue &value) {
    if (isReadOnlyLibraryData(lib, symbol)) {
      return;
    }
    auto li = libraries.find(lib);
    if (li == libraries.end()) {
      return;
    }
    auto di = li->second.data.find(symbol);
    if (di == li->second.data.end() || di->second == nullptr) {
      return;
    }
    writeTyped(VMValue::fromHostPointer(di->second, t.kind, t.structId), t,
               value);
  }

  void runGlobalInit(Program &prog) {
    if (prog.globalInitFunc < 0) {
      return;
    }
    Program *previous = ex().active;
    ex().active = &prog;
    invoke(prog.globalInitFunc, {});
    ex().active = previous;
  }

  VMValue *globalRefSlot(const VMValue &v) const {
    if (!v.localRef || v.frameIndex != kGlobalRefFrame || v.localIndex < 0) {
      return nullptr;
    }
    std::vector<VMValue> &slots =
        const_cast<Impl *>(this)->globalsOf(&program());
    if (static_cast<std::size_t>(v.localIndex) >= slots.size()) {
      return nullptr;
    }
    return &slots[static_cast<std::size_t>(v.localIndex)];
  }

  VMValue resolveLocalOnce(const VMValue &v) const {
    if (v.localRef) {
      std::size_t slot = 0;
      if (jitRefSlot(v, slot)) {
        VMValue raw;
        raw.kind = ValueKind::Int;
        raw.i = read<std::int64_t>(slot);
        return raw;
      }
    }
    if (v.localRef && v.frameIndex == kGlobalRefFrame) {
      VMValue *slot = globalRefSlot(v);
      return slot != nullptr ? *slot : VMValue{};
    }
    if (!v.localRef || v.frameIndex < 0 ||
        static_cast<std::size_t>(v.frameIndex) >= ex().frames.size()) {
      return v;
    }
    const Frame &frame = ex().frames[static_cast<std::size_t>(v.frameIndex)];
    if (v.localIndex < 0 ||
        static_cast<std::size_t>(v.localIndex) >= frame.locals.size()) {
      return VMValue{};
    }
    return frame.locals[static_cast<std::size_t>(v.localIndex)];
  }

  VMValue resolveLocal(const VMValue &v) const {
    VMValue current = v;
    for (int depth = 0; depth < 64 && current.localRef; ++depth) {
      std::size_t slot = 0;
      if (jitRefSlot(current, slot)) {
        VMValue raw;
        raw.kind = ValueKind::Int;
        raw.i = read<std::int64_t>(slot);
        return raw;
      }
      if (current.frameIndex == kGlobalRefFrame) {
        VMValue *slot = globalRefSlot(current);
        return slot != nullptr ? *slot : VMValue{};
      }
      if (current.frameIndex < 0 ||
          static_cast<std::size_t>(current.frameIndex) >= ex().frames.size()) {
        return VMValue{};
      }
      const Frame &frame =
          ex().frames[static_cast<std::size_t>(current.frameIndex)];
      if (current.localIndex < 0 ||
          static_cast<std::size_t>(current.localIndex) >= frame.locals.size()) {
        return VMValue{};
      }
      current = frame.locals[static_cast<std::size_t>(current.localIndex)];
    }
    return current;
  }

  std::size_t localRefAddress(const VMValue &v) const {
    VMValue resolved = resolveLocal(v);
    std::size_t size = 0;
    switch (resolved.kind) {
    case ValueKind::Byte:
    case ValueKind::UByte:
    case ValueKind::Bool:
      size = 1;
      break;
    case ValueKind::Short:
    case ValueKind::UShort:
      size = 2;
      break;
    case ValueKind::Int:
    case ValueKind::UInt:
    case ValueKind::Float:
      size = 4;
      break;
    case ValueKind::Long:
    case ValueKind::ULong:
    case ValueKind::LongLong:
    case ValueKind::ULongLong:
    case ValueKind::Double:
    case ValueKind::Ptr:
    case ValueKind::Struct:
    case ValueKind::Array:
      size = sizeof(std::size_t);
      break;
    default:
      return resolved.addr;
    }
    castLocalBuffers.emplace_back(size, 0);
    unsigned char *dst = castLocalBuffers.back().data();
    if (resolved.kind == ValueKind::Float) {
      float x = static_cast<float>(toDouble(resolved));
      std::memcpy(dst, &x, sizeof(x));
    } else if (resolved.kind == ValueKind::Double) {
      double x = toDouble(resolved);
      std::memcpy(dst, &x, sizeof(x));
    } else if (resolved.kind == ValueKind::Ptr ||
               resolved.kind == ValueKind::Struct ||
               resolved.kind == ValueKind::Array) {
      std::size_t x = resolved.addr;
      std::memcpy(dst, &x, size);
    } else {
      std::int64_t x = toInt(resolved);
      std::memcpy(dst, &x, size);
    }
    return reinterpret_cast<std::size_t>(dst);
  }

  VMValue readReference(const VMValue &ref) const {
    if (!ref.referenceSlot) {
      return resolveLocal(ref);
    }
    TypeRef t(ref.kind);
    t.structId = ref.structId;
    if (ref.element) {
      t.element = ref.element;
    }
    VMValue ptr = ref.localRef ? ref
                               : VMValue::fromAddr(ref.addr, ValueKind::Ptr,
                                                   ref.structId, ref.external);
    return const_cast<Impl *>(this)->readTyped(ptr, t);
  }

  void writeReference(const VMValue &ref, const VMValue &value) {
    if (!ref.referenceSlot) {
      if (ref.localRef && ref.frameIndex == kGlobalRefFrame) {
        VMValue *slot = globalRefSlot(ref);
        if (slot != nullptr) {
          *slot = materializeString(value);
        }
        return;
      }
      if (ref.localRef && ref.frameIndex >= 0 && ref.localIndex >= 0 &&
          static_cast<std::size_t>(ref.frameIndex) < ex().frames.size()) {
        Frame &frame = ex().frames[static_cast<std::size_t>(ref.frameIndex)];
        if (static_cast<std::size_t>(ref.localIndex) < frame.locals.size()) {
          frame.locals[static_cast<std::size_t>(ref.localIndex)] =
              materializeString(value);
        }
      }
      return;
    }
    TypeRef t(ref.kind);
    t.structId = ref.structId;
    if (ref.element) {
      t.element = ref.element;
    }
    VMValue ptr = ref.localRef ? ref
                               : VMValue::fromAddr(ref.addr, ValueKind::Ptr,
                                                   ref.structId, ref.external);
    writeTyped(ptr, t, value);
  }

  VMValue coerceTo(const VMValue &v, const TypeRef &t) {
    if (v.kind == ValueKind::Void) {
      return VMValue{};
    }
    switch (t.kind) {
    case ValueKind::Void:
      return VMValue{};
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
    case ValueKind::WChar: {
      std::int64_t raw = toInt(v);
      switch (t.kind) {
      case ValueKind::Byte:
      case ValueKind::UByte:
      case ValueKind::Bool:
        raw = static_cast<std::uint8_t>(raw);
        break;
      case ValueKind::Short:
        raw = static_cast<std::int16_t>(raw);
        break;
      case ValueKind::WChar:
      case ValueKind::UShort:
        raw = static_cast<std::uint16_t>(raw);
        break;
      case ValueKind::Int:
        raw = static_cast<std::int32_t>(raw);
        break;
      case ValueKind::UInt:
        raw = static_cast<std::uint32_t>(raw);
        break;
      default:
        break;
      }
      return VMValue::fromInt(raw, t.kind);
    }
    case ValueKind::Float:
    case ValueKind::Double:
    case ValueKind::LongDouble:
      return VMValue::fromDouble(toDouble(v), t.kind);
    case ValueKind::String:
      if (v.kind == ValueKind::String) {
        return v;
      }

      if (v.kind == ValueKind::Ptr) {
        return VMValue::fromAddr(
            makeString(nativeStringArg(static_cast<std::int64_t>(v.addr))),
            ValueKind::String);
      }
      return VMValue::fromAddr(makeString(valueToString(v)), ValueKind::String);
    case ValueKind::WideString:
    case ValueKind::Ptr:
    case ValueKind::Struct:
    case ValueKind::Array:

      if (t.kind == ValueKind::Ptr && v.kind == ValueKind::String &&
          t.element && t.element->kind == ValueKind::Byte) {
        return VMValue::fromHostPointer(const_cast<char *>(hostCString(v)),
                                        ValueKind::Ptr, t.structId);
      }
      if (v.kind == t.kind) {
        return v;
      }
      return VMValue::fromAddr(v.addr, t.kind, t.structId, v.external);
    }
    return VMValue{};
  }

  std::uint32_t vmTypeSize(const TypeRef &t) const {
    switch (t.kind) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      return 1;
    case ValueKind::Short:
    case ValueKind::WChar:
    case ValueKind::UShort:
      return 2;
    case ValueKind::Int:
    case ValueKind::UInt:
    case ValueKind::Float:
      return 4;
    case ValueKind::Void:
      return 0;
    case ValueKind::Long:
    case ValueKind::ULong:
    case ValueKind::LongLong:
    case ValueKind::ULongLong:
    case ValueKind::Double:
      return 8;

    default:
      return static_cast<std::uint32_t>(sizeof(void *));
    }
  }

  std::size_t allocFixedArray(std::uint32_t count, const TypeRef &element) {
    std::uint32_t es = vmTypeSize(element);
    if (es == 0) {
      es = 1;
    }
    std::size_t bytes = static_cast<std::size_t>(count) * es;
    std::size_t data = allocate(bytes == 0 ? 1 : bytes);
    if (bytes > 0) {
      std::memset(reinterpret_cast<void *>(data), 0, bytes);
    }
    if (element.kind == ValueKind::Array && element.element && count > 0) {
      std::uint32_t innerCount =
          element.arrayLength >= 0
              ? static_cast<std::uint32_t>(element.arrayLength)
              : 0;
      for (std::uint32_t i = 0; i < count; ++i) {
        std::size_t inner = allocFixedArray(innerCount, *element.element);
        write<std::size_t>(data + static_cast<std::size_t>(i) * es, inner);
      }
    }
    std::size_t headerAddr = allocate(sizeof(ArrayHeader));
    ArrayHeader header;
    header.data = reinterpret_cast<void *>(data);
    header.size = count;
    header.capacity = count;
    header.elemSize = es;
    header.external = 0;
    write<ArrayHeader>(headerAddr, header);
    return headerAddr;
  }

  std::size_t allocInlineFixedArray(std::uint32_t count,
                                    const TypeRef &element) {
    TypeRef fixed = TypeRef::arrayOf(element);
    fixed.arrayLength = count;
    const std::uint32_t bytes = vmCSizeOf(fixed);
    std::size_t data = allocate(bytes > 0 ? bytes : 1);
    if (bytes > 0) {
      std::memset(reinterpret_cast<void *>(data), 0, bytes);
    }
    initInlineArray(data, fixed);
    return data;
  }

  VMValue defaultValueFor(const TypeRef &t) {
    switch (t.kind) {
    case ValueKind::String:
      return VMValue::fromAddr(makeString(""), ValueKind::String);
    case ValueKind::Struct:
      return VMValue::fromAddr(allocStruct(t.structId), ValueKind::Struct,
                               t.structId);
    case ValueKind::Array: {
      std::uint32_t count =
          t.arrayLength >= 0 ? static_cast<std::uint32_t>(t.arrayLength) : 0;
      VMValue value = VMValue::fromAddr(
          allocInlineFixedArray(count, t.element ? *t.element
                                                 : TypeRef(ValueKind::Void)),
          ValueKind::Array);
      value.element = t.element;
      value.fixedLength = count;
      return value;
    }
    case ValueKind::Float:
    case ValueKind::Double:
      return VMValue::fromDouble(0.0, t.kind);
    default:
      return VMValue::fromInt(0, t.kind == ValueKind::Void ? ValueKind::Int
                                                           : t.kind);
    }
  }

  ArrayHeader readArrayHeader(const VMValue &v) const {
    VMValue array = resolveLocal(v);
    if (array.addr == 0) {
      return ArrayHeader{};
    }
    return readFrom<ArrayHeader>(array);
  }

  ArrayHeader readArrayHeaderFast(const VMValue &array) const {
    if (array.kind != ValueKind::Array || array.addr == 0) {
      return ArrayHeader{};
    }
    if (array.external) {
      ArrayHeader header{};
      std::memcpy(&header, reinterpret_cast<const void *>(array.addr),
                  sizeof(header));
      return header;
    }
    return read<ArrayHeader>(array.addr);
  }

  VMValue arrayDataPointer(const ArrayHeader &header) const {

    return VMValue::fromAddr(reinterpret_cast<std::size_t>(header.data),
                             ValueKind::Array, -1, header.external != 0);
  }

  Program &program() { return *ex().active; }
  const Program &program() const { return *ex().active; }

  std::int64_t ensureVtableId(const Program *p, std::int32_t sid) {
    if (p == nullptr || sid < 0 ||
        static_cast<std::size_t>(sid) >= p->structs.size()) {
      return 0;
    }
    auto &ids = structVtableIds[p];
    if (ids.size() < p->structs.size()) {
      ids.resize(p->structs.size(), 0);
    }
    if (ids[static_cast<std::size_t>(sid)] != 0) {
      return ids[static_cast<std::size_t>(sid)];
    }
    std::int64_t id = nextVtableId++;
    ids[static_cast<std::size_t>(sid)] = id;
    VTableEntry entry;
    entry.program = p;
    entry.fids = p->structs[static_cast<std::size_t>(sid)].vtable;
    vtableRegistry[id] = std::move(entry);
    return id;
  }

  TypeRef readTypeOperand(ByteReader &r) const {
    TypeRef t;
    t.kind = static_cast<ValueKind>(r.u8());
    t.structId = r.i32();
    t.arrayLength = r.i64();
    t.reference = r.u8() != 0;
    if ((t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) &&
        r.u8() != 0) {
      TypeRef element = readTypeOperand(r);
      t.element = std::make_shared<TypeRef>(element);
    }
    return t;
  }

  bool isPoolAddr(std::size_t a) const {
    std::size_t base = reinterpret_cast<std::size_t>(memBase);
    return a >= base && a - base < memSize;
  }

  std::size_t poolOffset(std::size_t a) const {
    return a - reinterpret_cast<std::size_t>(memBase);
  }

  bool growPool(std::size_t required) {
    if (required <= memory.size()) {
      return true;
    }
    if (required > memory.capacity()) {
      return false;
    }
    memory.resize(required);
    refreshMemCache();
    return true;
  }

  std::size_t allocate(std::size_t bytes) {
    if (bytes == 0) {
      bytes = 1;
    }
    std::size_t off = allocPtr;
    std::size_t next = alignUp(off + bytes, 8);
    if (!growPool(next)) {
      throw std::runtime_error("Lumen VM memory pool exhausted");
    }
    allocPtr = next;
    return reinterpret_cast<std::size_t>(memBase) + off;
  }

  void writeBytes(std::size_t addr, const void *src, std::size_t count) {
    if (addr == 0 || count == 0) {
      return;
    }

    if (isPoolAddr(addr) && poolOffset(addr) + count > memSize) {
      throw std::runtime_error("Lumen VM memory pool overflow");
    }
    std::memcpy(reinterpret_cast<void *>(addr), src, count);
  }

  void readBytes(std::size_t addr, void *dst, std::size_t count) const {
    if (addr == 0 || count == 0) {
      std::memset(dst, 0, count);
      return;
    }
    if (isPoolAddr(addr) && poolOffset(addr) + count > memSize) {
      std::memset(dst, 0, count);
      return;
    }
    std::memcpy(dst, reinterpret_cast<const void *>(addr), count);
  }

  template <typename T> T read(std::size_t addr) const {
    T v{};
    readBytes(addr, &v, sizeof(T));
    return v;
  }

  template <typename T> void write(std::size_t addr, const T &v) {
    writeBytes(addr, &v, sizeof(T));
  }

  unsigned char *hostPointer(const VMValue &v) const {
    if (v.inlineStr) {
      inlineStringStorage.emplace_back(v.inlineData, v.inlineLen);
      return reinterpret_cast<unsigned char *>(
          const_cast<char *>(inlineStringStorage.back().c_str()));
    }
    if (v.addr == 0) {
      return nullptr;
    }

    if (!v.external && !isPoolAddr(v.addr)) {
      return nullptr;
    }
    return reinterpret_cast<unsigned char *>(v.addr);
  }

  VMValue offsetPointer(const VMValue &base, std::size_t offset) const {
    VMValue result = base;
    result.addr += offset;
    return result;
  }

  VMValue pointerAddValue(const VMValue &a, const VMValue &b, bool sub) const {
    const VMValue &pv = a.kind == ValueKind::Ptr ? a : b;
    std::int64_t off = a.kind == ValueKind::Ptr ? toInt(b) : toInt(a);
    if (!pv.localRef) {
      VMValue baseVal = resolveLocal(pv);
      baseVal.kind = ValueKind::Ptr;
      baseVal.localRef = false;
      baseVal.referenceSlot = false;
      baseVal.structId = -1;
      if (sub) {
        baseVal.addr -= static_cast<std::size_t>(off);
      } else {
        baseVal.addr += static_cast<std::size_t>(off);
      }
      return baseVal;
    }
    std::int64_t raw = toInt(a) + (sub ? -toInt(b) : toInt(b));
    return VMValue::fromInt(raw);
  }

  bool decodeLocalRef(std::uint64_t raw, VMValue &out) const {
    if ((raw & kLocalRefMagic) != kLocalRefMagic) {
      return false;
    }
    out = VMValue{};
    out.kind = ValueKind::Ptr;
    out.localRef = true;
    out.frameIndex = static_cast<std::int16_t>((raw >> 32) & 0xffff);
    out.localIndex = static_cast<std::int16_t>(raw & 0xffff);
    out.i = static_cast<std::int64_t>(raw);
    return true;
  }

  bool jitRefSlot(const VMValue &ref, std::size_t &outSlot) const {
    if (!ref.localRef || ref.frameIndex != kJitRefFrame || ref.localIndex < 0 ||
        static_cast<std::size_t>(ref.localIndex) >= jitRefCells.size()) {
      return false;
    }
    std::size_t cell = jitRefCells[static_cast<std::size_t>(ref.localIndex)];
    if (cell == 0) {
      return false;
    }
    outSlot = read<std::size_t>(cell);
    return outSlot != 0;
  }

  std::int64_t resolveNativeArgRaw(std::int64_t raw) {
    VMValue ref;
    if (!decodeLocalRef(static_cast<std::uint64_t>(raw), ref)) {
      return raw;
    }
    std::size_t slot = 0;
    if (jitRefSlot(ref, slot)) {
      return static_cast<std::int64_t>(slot);
    }
    if (ref.frameIndex == kGlobalRefFrame) {
      VMValue *slot = globalRefSlot(ref);
      return slot != nullptr ? reinterpret_cast<std::int64_t>(&slot->i) : raw;
    }
    if (ref.frameIndex >= 0 &&
        static_cast<std::size_t>(ref.frameIndex) < ex().frames.size()) {
      Frame &fr = ex().frames[static_cast<std::size_t>(ref.frameIndex)];
      if (ref.localIndex >= 0 &&
          static_cast<std::size_t>(ref.localIndex) < fr.locals.size()) {
        return reinterpret_cast<std::int64_t>(
            &fr.locals[static_cast<std::size_t>(ref.localIndex)].i);
      }
    }
    return raw;
  }

  void markNativeOutputPointer(std::int64_t raw) {
    VMValue ref;
    if (!decodeLocalRef(static_cast<std::uint64_t>(raw), ref)) {
      return;
    }
    if (ref.frameIndex == kJitRefFrame) {
      return;
    }
    VMValue *slot = nullptr;
    if (ref.frameIndex == kGlobalRefFrame) {
      slot = globalRefSlot(ref);
    } else {
      if (ref.frameIndex < 0 ||
          static_cast<std::size_t>(ref.frameIndex) >= ex().frames.size()) {
        return;
      }
      Frame &fr = ex().frames[static_cast<std::size_t>(ref.frameIndex)];
      if (ref.localIndex < 0 ||
          static_cast<std::size_t>(ref.localIndex) >= fr.locals.size()) {
        return;
      }
      slot = &fr.locals[static_cast<std::size_t>(ref.localIndex)];
    }
    if (slot != nullptr && slot->kind == ValueKind::Ptr && slot->addr != 0 &&
        !isPoolAddr(slot->addr)) {
      slot->external = true;
    }
  }

  VMValue pointerFromRaw(std::size_t raw, bool containerExternal,
                         ValueKind kind, std::int32_t structId = -1) const {
    VMValue decoded;
    if ((kind == ValueKind::Ptr || kind == ValueKind::Struct) &&
        decodeLocalRef(raw, decoded)) {
      decoded.kind = kind;
      decoded.structId = structId;
      return decoded;
    }
    if (raw == 0) {
      return VMValue::fromAddr(0, kind, structId, containerExternal);
    }

    if (containerExternal || !isPoolAddr(raw)) {
      return VMValue::fromHostPointer(reinterpret_cast<void *>(raw), kind,
                                      structId);
    }
    return VMValue::fromAddr(raw, kind, structId);
  }

  void realizeStruct(std::size_t addr, std::int32_t sid) {
    if (addr == 0 || !isPoolAddr(addr) || sid < 0 ||
        static_cast<std::size_t>(sid) >= program().structs.size()) {
      return;
    }
    if (realizedStructs.count(addr)) {
      return;
    }
    realizedStructs.insert(addr);
    const StructInfo &info = program().structs[static_cast<std::size_t>(sid)];
    for (const FieldInfo &f : info.fields) {
      std::size_t fieldAddr = addr + static_cast<std::size_t>(f.offset);
      if (!isPoolAddr(fieldAddr) ||
          poolOffset(fieldAddr) + sizeof(std::size_t) > memSize) {
        continue;
      }
      if (f.type.kind == ValueKind::Struct) {
        std::size_t v = read<std::size_t>(fieldAddr);
        realizeStruct(v, f.type.structId);
      }
    }
  }

  std::int64_t cArgValue(std::int64_t raw, const TypeRef &t) {
    if (t.kind == ValueKind::Struct) {
      std::size_t r = static_cast<std::size_t>(raw);
      if (r != 0 && isPoolAddr(r)) {
        realizeStruct(r, t.structId);
      }
    }

    if (t.kind == ValueKind::String) {
      VMValue v;
      v.kind = ValueKind::String;
      v.addr = static_cast<std::size_t>(raw);
      return reinterpret_cast<std::int64_t>(hostStdString(v));
    }
    return raw;
  }

  template <typename T> T readFrom(const VMValue &ptr) const {
    T value{};
    unsigned char *p = hostPointer(ptr);
    if (p != nullptr) {
      std::memcpy(&value, p, sizeof(T));
    }
    return value;
  }

  template <typename T> void writeTo(const VMValue &ptr, const T &value) {
    unsigned char *p = hostPointer(ptr);
    if (p != nullptr) {
      std::memcpy(p, &value, sizeof(T));
    }
  }

  void writeVMString(const VMValue &ptr, const std::string &text) {
    void *p = hostPointer(ptr);
    if (p == nullptr) {
      return;
    }
    std::size_t addr = makeString(text);
    std::memcpy(p, &addr, sizeof(addr));
  }

  void writeRawPointer(const VMValue &ptr, void *value) {
    writeTo<std::size_t>(ptr, reinterpret_cast<std::size_t>(value));
  }

  std::size_t makeString(const std::string &s) {
    std::size_t len = s.size();
    std::size_t addr = allocate(len + 1);
    if (!s.empty()) {
      writeBytes(addr, s.data(), s.size());
    }
    writeBytes(addr + len, "", 1);
    stringLengths[addr] = len;
    return addr;
  }

  std::size_t makeWideString(const std::string &utf16Le) {
    std::size_t addr = allocate(utf16Le.size());
    if (!utf16Le.empty()) {
      writeBytes(addr, utf16Le.data(), utf16Le.size());
    }
    return addr;
  }

  std::size_t wideStringLength(const VMValue &v) const {
    if (v.addr == 0) {
      return 0;
    }
    const std::uint16_t *units =
        reinterpret_cast<const std::uint16_t *>(v.addr);
    std::size_t n = 0;
    while (units[n] != 0) {
      ++n;
    }
    return n;
  }

  VMValue materializeString(const VMValue &v) {
    if (v.kind == ValueKind::String && v.inlineStr) {
      return VMValue::fromAddr(makeString(stringValue(v)), ValueKind::String);
    }
    return v;
  }

  std::string stringAt(std::size_t addr) const {
    if (addr == 0) {
      return {};
    }
    auto cached = stringLengths.find(addr);
    if (cached != stringLengths.end()) {
      return std::string(reinterpret_cast<const char *>(addr), cached->second);
    }
    if (isPoolAddr(addr)) {
      const char *text = reinterpret_cast<const char *>(addr);
      std::size_t maxLen = memSize - poolOffset(addr);
      const void *nul = std::memchr(text, 0, maxLen);
      if (nul) {
        return std::string(text, static_cast<const char *>(nul) - text);
      }
    }

    return std::string(reinterpret_cast<const char *>(addr), 4096);
  }

  std::size_t stringLength(const VMValue &v) const {
    if (v.inlineStr) {
      return v.inlineLen;
    }
    if (v.kind != ValueKind::String || v.addr == 0) {
      return 0;
    }
    auto cached = stringLengths.find(v.addr);
    if (cached != stringLengths.end()) {
      return cached->second;
    }
    if (!v.external && !isPoolAddr(v.addr)) {
      return std::strlen(reinterpret_cast<const char *>(v.addr));
    }
    if (v.external) {
      return std::strlen(reinterpret_cast<const char *>(v.addr));
    }
    const char *text = reinterpret_cast<const char *>(v.addr);
    std::size_t maxLen = memSize - poolOffset(v.addr);
    const void *nul = std::memchr(text, 0, maxLen);
    return nul ? static_cast<std::size_t>(static_cast<const char *>(nul) - text)
               : maxLen;
  }

  std::size_t appendBuilderText(std::size_t slotKey, const std::string &current,
                                const std::string &extra, bool reuseBuilder) {
    auto it = builders.find(slotKey);
    if (it != builders.end() && !reuseBuilder) {
      StringBuilder &b = it->second;
      const bool same =
          b.size == current.size() &&
          (b.size == 0 ||
           std::memcmp(b.buffer.get(), current.data(), b.size) == 0);
      if (!same) {
        const std::size_t oldAddr =
            reinterpret_cast<std::size_t>(b.buffer.get());
        if (builderByData[oldAddr] == slotKey) {
          builderByData.erase(oldAddr);
        }
        if (b.buffer) {
          builderSnapshots.push_back(std::move(b.buffer));
        }
        builders.erase(it);
        it = builders.end();
      }
    }
    if (it == builders.end()) {
      StringBuilder fresh;
      fresh.size = current.size();
      fresh.capacity = current.size() + 1 > 64 ? current.size() + 1 : 64;
      fresh.buffer.reset(new char[fresh.capacity]);
      if (!current.empty()) {
        std::memcpy(fresh.buffer.get(), current.data(), current.size());
      }
      fresh.buffer[fresh.size] = '\0';
      it = builders.emplace(slotKey, std::move(fresh)).first;
    }

    StringBuilder &b = it->second;
    const std::size_t required = b.size + extra.size() + 1;
    if (b.capacity < required) {
      const std::size_t oldAddr = reinterpret_cast<std::size_t>(b.buffer.get());
      std::size_t newCapacity = b.capacity ? b.capacity * 2 : 64;
      while (newCapacity < required) {
        newCapacity *= 2;
      }
      std::unique_ptr<char[]> grown(new char[newCapacity]);
      std::memcpy(grown.get(), b.buffer.get(), b.size);
      builderSnapshots.push_back(std::move(b.buffer));
      b.buffer = std::move(grown);
      b.capacity = newCapacity;
      if (builderByData[oldAddr] == slotKey) {
        builderByData.erase(oldAddr);
      }
    }
    if (!extra.empty()) {
      std::memcpy(b.buffer.get() + b.size, extra.data(), extra.size());
      b.size += extra.size();
    }
    b.buffer[b.size] = '\0';
    const std::size_t addr = reinterpret_cast<std::size_t>(b.buffer.get());
    builderByData[addr] = slotKey;
    stringLengths[addr] = b.size;
    return addr;
  }

  std::string stringValue(const VMValue &v) const {
    if (v.inlineStr) {
      return std::string(v.inlineData, v.inlineLen);
    }
    if (v.kind != ValueKind::String || v.addr == 0) {
      return {};
    }
    if (v.external) {
      return std::string(reinterpret_cast<const char *>(v.addr));
    }
    return stringAt(v.addr);
  }

  std::uint32_t vmCSizeOf(const TypeRef &t, int depth = 0) const {
    if (t.kind == ValueKind::Array && t.arrayLength >= 0 && t.element &&
        depth < 16) {
      return static_cast<std::uint32_t>(t.arrayLength) *
             vmCSizeOf(*t.element, depth + 1);
    }
    if (t.kind == ValueKind::Struct && t.structId >= 0 && depth < 16 &&
        static_cast<std::size_t>(t.structId) < program().structs.size()) {
      return program().structs[static_cast<std::size_t>(t.structId)].size;
    }
    return vmTypeSize(t);
  }
  static bool isInlineAggregate(const TypeRef &t) {
    return t.kind == ValueKind::Struct ||
           (t.kind == ValueKind::Array && t.arrayLength >= 0);
  }
  static bool isSignedIntegerKind(ValueKind k) {
    return k == ValueKind::Byte || k == ValueKind::Short ||
           k == ValueKind::Int || k == ValueKind::Long ||
           k == ValueKind::LongLong;
  }

  std::uint64_t readBitUnit(std::size_t addr, const TypeRef &t) const {

    VMValue p = VMValue::fromHostPointer(reinterpret_cast<void *>(addr),
                                         ValueKind::Ptr);
    switch (vmTypeSize(t)) {
    case 1:
      return readFrom<std::uint8_t>(p);
    case 2:
      return readFrom<std::uint16_t>(p);
    case 4:
      return readFrom<std::uint32_t>(p);
    default:
      return readFrom<std::uint64_t>(p);
    }
  }
  void writeBitUnit(std::size_t addr, const TypeRef &t, std::uint64_t unit) {
    VMValue p = VMValue::fromHostPointer(reinterpret_cast<void *>(addr),
                                         ValueKind::Ptr);
    switch (vmTypeSize(t)) {
    case 1:
      writeTo<std::uint8_t>(p, static_cast<std::uint8_t>(unit));
      break;
    case 2:
      writeTo<std::uint16_t>(p, static_cast<std::uint16_t>(unit));
      break;
    case 4:
      writeTo<std::uint32_t>(p, static_cast<std::uint32_t>(unit));
      break;
    default:
      writeTo<std::uint64_t>(p, unit);
      break;
    }
  }
  VMValue readBitfield(std::size_t addr, const TypeRef &t,
                       std::uint8_t bitOffset, std::uint8_t bitWidth) const {
    std::uint64_t mask = bitWidth >= 64 ? ~0ULL : ((1ULL << bitWidth) - 1);
    std::uint64_t v = (readBitUnit(addr, t) >> bitOffset) & mask;
    if (isSignedIntegerKind(t.kind) && bitWidth > 0 && bitWidth < 64 &&
        ((v >> (bitWidth - 1)) & 1)) {
      v |= ~mask;
    }
    return VMValue::fromInt(static_cast<std::int64_t>(v), t.kind);
  }
  void writeBitfield(std::size_t addr, const TypeRef &t, std::uint8_t bitOffset,
                     std::uint8_t bitWidth, std::int64_t value) {
    std::uint64_t mask = bitWidth >= 64 ? ~0ULL : ((1ULL << bitWidth) - 1);
    std::uint64_t unit = readBitUnit(addr, t);
    unit = (unit & ~(mask << bitOffset)) |
           ((static_cast<std::uint64_t>(value) & mask) << bitOffset);
    writeBitUnit(addr, t, unit);
  }

  void initInlineArray(std::size_t addr, const TypeRef &t) {
    if (!t.element || t.arrayLength <= 0) {
      return;
    }
    const TypeRef &e = *t.element;
    const std::uint32_t es = vmCSizeOf(e);
    for (std::int64_t i = 0; i < t.arrayLength; ++i) {
      std::size_t a = addr + static_cast<std::size_t>(i) * es;
      if (e.kind == ValueKind::String) {
        write<std::size_t>(a, makeString(""));
      } else if (e.kind == ValueKind::Array && e.arrayLength >= 0) {
        initInlineArray(a, e);
      } else if (e.kind == ValueKind::Array) {
        std::size_t h = allocate(sizeof(ArrayHeader));
        ArrayHeader header{};
        header.elemSize = e.element ? vmTypeSize(*e.element) : 8;
        write<ArrayHeader>(h, header);
        write<std::size_t>(a, h);
      } else if (e.kind == ValueKind::Struct) {
        initInlineStruct(a, e.structId);
      }
    }
  }
  void initInlineStruct(std::size_t addr, std::int32_t sid) {
    if (sid < 0 || static_cast<std::size_t>(sid) >= program().structs.size()) {
      return;
    }
    const StructInfo &info = program().structs[static_cast<std::size_t>(sid)];
    const std::size_t count =
        info.isUnion ? (info.fields.empty() ? 0 : 1) : info.fields.size();
    for (std::size_t i = 0; i < count; ++i) {
      const FieldInfo &f = info.fields[i];
      std::size_t faddr = addr + f.offset;
      if (f.isBitfield) {
        if (f.hasDefault) {
          writeBitfield(faddr, f.type, f.bitOffset, f.bitWidth, f.defaultInt);
        }
        continue;
      }
      if (f.type.kind == ValueKind::String) {
        write<std::size_t>(faddr,
                           makeString(f.hasDefault ? f.defaultString : ""));
      } else if (f.type.kind == ValueKind::Array && f.type.arrayLength >= 0) {
        initInlineArray(faddr, f.type);
      } else if (f.type.kind == ValueKind::Array) {
        std::size_t h = allocate(sizeof(ArrayHeader));
        ArrayHeader header{};
        header.elemSize = f.type.element ? vmTypeSize(*f.type.element) : 8;
        write<ArrayHeader>(h, header);
        write<std::size_t>(faddr, h);
      } else if (f.type.kind == ValueKind::Struct) {
        initInlineStruct(faddr, f.type.structId);
      } else if (f.hasDefault) {
        VMValue target = VMValue::fromAddr(faddr, f.type.kind, f.type.structId);
        if (f.defaultKind == ValueKind::Float ||
            f.defaultKind == ValueKind::Double ||
            f.defaultKind == ValueKind::LongDouble) {
          writeTyped(target, f.type,
                     VMValue::fromDouble(f.defaultDouble, f.defaultKind));
        } else {
          writeTyped(target, f.type,
                     VMValue::fromInt(f.defaultInt, f.defaultKind));
        }
      }
    }
  }

  std::size_t allocStruct(std::int32_t id) {
    if (id < 0 || static_cast<std::size_t>(id) >= program().structs.size()) {
      return allocate(1);
    }
    const StructInfo &info = program().structs[static_cast<std::size_t>(id)];
    std::size_t addr = allocate(info.size > 0 ? info.size : 1);
    if (info.size > 0) {
      std::memset(reinterpret_cast<void *>(addr), 0, info.size);
    }
    if (info.hasVptr && info.size >= 8) {
      write<std::int64_t>(addr, ensureVtableId(&program(), id));
    }

    initInlineStruct(addr, id);
    return addr;
  }

  std::size_t cloneStringData(std::size_t addr) {
    if (addr == 0) {
      return 0;
    }
    return makeString(std::string(reinterpret_cast<const char *>(addr)));
  }

  std::size_t cloneArrayData(std::size_t headerAddr, const TypeRef &elemType) {
    if (headerAddr == 0) {
      return 0;
    }
    ArrayHeader h = read<ArrayHeader>(headerAddr);
    std::size_t bytes = static_cast<std::size_t>(h.size) * h.elemSize;
    std::size_t data = allocate(bytes > 0 ? bytes : 1);
    if (bytes > 0 && h.data != nullptr) {
      std::vector<unsigned char> buffer(bytes);
      readBytes(reinterpret_cast<std::size_t>(h.data), buffer.data(), bytes);
      writeBytes(data, buffer.data(), bytes);
    }
    for (std::uint64_t i = 0; i < h.size; ++i) {
      std::size_t src = reinterpret_cast<std::size_t>(h.data) +
                        static_cast<std::size_t>(i) * h.elemSize;
      std::size_t dst = data + static_cast<std::size_t>(i) * h.elemSize;
      switch (runtimeKind(elemType.kind)) {
      case ValueKind::String:
        write<std::size_t>(dst, cloneStringData(read<std::size_t>(src)));
        break;
      case ValueKind::Struct:
        write<std::size_t>(
            dst, cloneStructData(read<std::size_t>(src), elemType.structId));
        break;
      case ValueKind::Array:
        write<std::size_t>(dst, cloneArrayData(read<std::size_t>(src),
                                               elemType.element
                                                   ? *elemType.element
                                                   : TypeRef(ValueKind::Void)));
        break;
      default:
        break;
      }
    }
    ArrayHeader out = h;
    out.data = reinterpret_cast<void *>(data);
    out.capacity = h.size;
    out.external = 0;
    std::size_t newHeader = allocate(sizeof(ArrayHeader));
    write<ArrayHeader>(newHeader, out);
    return newHeader;
  }

  void cloneInlineContents(std::size_t src, std::size_t dst, const TypeRef &t) {
    if (t.kind == ValueKind::Struct && t.structId >= 0 &&
        static_cast<std::size_t>(t.structId) < program().structs.size()) {
      const StructInfo &info =
          program().structs[static_cast<std::size_t>(t.structId)];
      const std::size_t count =
          info.isUnion ? (info.fields.empty() ? 0 : 1) : info.fields.size();
      for (std::size_t i = 0; i < count; ++i) {
        const FieldInfo &f = info.fields[i];
        if (f.isBitfield) {
          continue;
        }
        std::size_t fs = src + f.offset;
        std::size_t fd = dst + f.offset;
        if (f.type.kind == ValueKind::String) {
          write<std::size_t>(fd, cloneStringData(read<std::size_t>(fs)));
        } else if (f.type.kind == ValueKind::Array && f.type.arrayLength >= 0) {
          cloneInlineContents(fs, fd, f.type);
        } else if (f.type.kind == ValueKind::Array) {
          write<std::size_t>(
              fd, cloneArrayData(read<std::size_t>(fs),
                                 f.type.element ? *f.type.element
                                                : TypeRef(ValueKind::Void)));
        } else if (f.type.kind == ValueKind::Struct) {
          cloneInlineContents(fs, fd, f.type);
        }
      }
    } else if (t.kind == ValueKind::Array && t.arrayLength >= 0 && t.element) {
      const std::uint32_t es = vmCSizeOf(*t.element);
      for (std::int64_t i = 0; i < t.arrayLength; ++i) {
        cloneInlineContents(src + static_cast<std::size_t>(i) * es,
                            dst + static_cast<std::size_t>(i) * es, *t.element);
      }
    }
  }
  std::size_t cloneInline(std::size_t src, const TypeRef &t) {
    const std::uint32_t bytes = vmCSizeOf(t);
    std::size_t dst = allocate(bytes > 0 ? bytes : 1);
    if (bytes > 0) {
      std::vector<unsigned char> buffer(bytes);
      readBytes(src, buffer.data(), bytes);
      writeBytes(dst, buffer.data(), bytes);
    }
    cloneInlineContents(src, dst, t);
    return dst;
  }
  void copyInlineInto(std::size_t src, std::size_t dst, const TypeRef &t) {
    const std::uint32_t bytes = vmCSizeOf(t);
    if (bytes > 0 && src != dst) {
      std::vector<unsigned char> buffer(bytes);
      readBytes(src, buffer.data(), bytes);
      writeBytes(dst, buffer.data(), bytes);
    }
    cloneInlineContents(dst, dst, t);
  }

  std::size_t cloneStructData(std::size_t src, std::int32_t sid) {
    if (src == 0 || sid < 0 ||
        static_cast<std::size_t>(sid) >= program().structs.size()) {
      return src;
    }
    const StructInfo &info = program().structs[static_cast<std::size_t>(sid)];
    std::size_t dst = allocate(info.size > 0 ? info.size : 1);
    if (info.size > 0) {
      std::vector<unsigned char> buffer(info.size);
      readBytes(src, buffer.data(), info.size);
      writeBytes(dst, buffer.data(), info.size);
    }
    cloneInlineContents(src, dst, TypeRef(ValueKind::Struct, sid));
    return dst;
  }

  VMValue cloneValue(const VMValue &value, const TypeRef &t) {
    VMValue src = resolveLocal(value);
    switch (runtimeKind(t.kind)) {
    case ValueKind::String: {
      std::size_t addr = (src.inlineStr || src.external)
                             ? makeString(stringValue(src))
                             : cloneStringData(src.addr);
      return VMValue::fromAddr(addr, ValueKind::String);
    }
    case ValueKind::Struct:
      return VMValue::fromAddr(cloneStructData(src.addr, t.structId),
                               ValueKind::Struct, t.structId);
    case ValueKind::Array: {
      if (t.arrayLength >= 0) {
        VMValue out =
            VMValue::fromAddr(cloneInline(src.addr, t), ValueKind::Array);
        out.element = t.element;
        out.fixedLength = t.arrayLength;
        return out;
      }
      VMValue out = VMValue::fromAddr(
          cloneArrayData(src.addr,
                         t.element ? *t.element : TypeRef(ValueKind::Void)),
          ValueKind::Array);
      out.element = t.element;
      return out;
    }
    default:
      return src;
    }
  }

  VMValue constantValue(const Constant &c) {
    if (c.kind == ValueKind::String) {

      return VMValue::fromAddr(makeString(c.s), ValueKind::String);
    }
    if (c.kind == ValueKind::WideString) {
      VMValue v = VMValue::fromAddr(makeWideString(c.s), ValueKind::Ptr);
      v.element = std::make_shared<TypeRef>(ValueKind::WChar);
      return v;
    }
    if (c.kind == ValueKind::Double || c.kind == ValueKind::Float) {
      return VMValue::fromDouble(c.d, c.kind);
    }
    return VMValue::fromInt(c.i, c.kind == ValueKind::Void ? ValueKind::Ptr
                                                           : c.kind);
  }

  const std::vector<VMValue> &ensureConstants(const Program *p) {
    auto &values = constantValues[p];
    if (values.empty() && !p->constants.empty()) {
      values.reserve(p->constants.size());
      for (const Constant &c : p->constants) {
        values.push_back(constantValue(c));
      }
    }
    return values;
  }

  double toDouble(const VMValue &v) const {
    switch (v.kind) {
    case ValueKind::Double:
    case ValueKind::Float:
      return v.d;
    case ValueKind::Bool:
    case ValueKind::Byte:
    case ValueKind::Short:
    case ValueKind::Int:
    case ValueKind::Long:
    case ValueKind::UByte:
    case ValueKind::UShort:
    case ValueKind::UInt:
    case ValueKind::ULong:
    case ValueKind::LongLong:
    case ValueKind::ULongLong:
      return static_cast<double>(v.i);
    case ValueKind::WideString:
    case ValueKind::Ptr:
    case ValueKind::Struct:
      return static_cast<double>(v.addr);
    default:
      return 0.0;
    }
  }

  std::int64_t toInt(const VMValue &v) const {
    switch (v.kind) {
    case ValueKind::Double:
    case ValueKind::Float:
      return static_cast<std::int64_t>(v.d);
    case ValueKind::WideString:
    case ValueKind::Ptr:
    case ValueKind::Struct:
      return static_cast<std::int64_t>(v.addr);
    default:
      return v.i;
    }
  }

  bool truthy(const VMValue &v) const {
    if (v.kind == ValueKind::String) {
      return !stringValue(v).empty();
    }
    return toInt(v) != 0 || (v.kind == ValueKind::Double && v.d != 0.0);
  }

  std::string valueToString(const VMValue &v) const {
    switch (v.kind) {
    case ValueKind::String:
      return stringValue(v);
    case ValueKind::Bool:
      return v.i != 0 ? "true" : "false";
    case ValueKind::Double:
    case ValueKind::Float:
    case ValueKind::LongDouble:
      return std::to_string(v.d);
    case ValueKind::Byte:
    case ValueKind::Short:
    case ValueKind::Int:
    case ValueKind::Long:
      return std::to_string(v.i);
    case ValueKind::UByte:
      return std::to_string(static_cast<std::uint8_t>(v.i));
    case ValueKind::WChar:
    case ValueKind::UShort:
      return std::to_string(static_cast<std::uint16_t>(v.i));
    case ValueKind::UInt:
      return std::to_string(static_cast<std::uint32_t>(v.i));
    case ValueKind::LongLong:
      return std::to_string(v.i);
    case ValueKind::ULong:
    case ValueKind::ULongLong:
      return std::to_string(static_cast<std::uint64_t>(v.i));
    case ValueKind::Ptr:
    case ValueKind::Struct: {
      std::ostringstream os;
      os << "0x" << std::hex << v.addr;
      return os.str();
    }
    default:
      return "";
    }
  }

  VMValue readTyped(const VMValue &ptrRef, const TypeRef &t) {
    if (ptrRef.localRef) {
      std::size_t slot = 0;
      if (jitRefSlot(ptrRef, slot)) {
        VMValue raw;
        raw.kind = t.kind;
        raw.i = read<std::int64_t>(slot);
        return coerceTo(raw, t);
      }
      return coerceTo(resolveLocalOnce(ptrRef), t);
    }
    VMValue ptr = resolveLocal(ptrRef);
    switch (t.kind) {
    case ValueKind::Byte:
    case ValueKind::UByte:
    case ValueKind::Bool:
      return VMValue::fromInt(readFrom<std::uint8_t>(ptr), t.kind);
    case ValueKind::Short:
      return VMValue::fromInt(readFrom<std::int16_t>(ptr), ValueKind::Short);
    case ValueKind::WChar:
      return VMValue::fromInt(readFrom<std::uint16_t>(ptr), ValueKind::WChar);
    case ValueKind::UShort:
      return VMValue::fromInt(readFrom<std::uint16_t>(ptr), ValueKind::UShort);
    case ValueKind::Int:
      return VMValue::fromInt(readFrom<std::int32_t>(ptr), ValueKind::Int);
    case ValueKind::UInt:
      return VMValue::fromInt(readFrom<std::uint32_t>(ptr), ValueKind::UInt);
    case ValueKind::Long:
      return VMValue::fromInt(readFrom<std::int64_t>(ptr), ValueKind::Long);
    case ValueKind::LongLong:
      return VMValue::fromInt(readFrom<std::int64_t>(ptr), ValueKind::LongLong);
    case ValueKind::ULong:
    case ValueKind::ULongLong:
      return VMValue::fromInt(readFrom<std::uint64_t>(ptr), t.kind);
    case ValueKind::Float:
      return VMValue::fromDouble(readFrom<float>(ptr), ValueKind::Float);
    case ValueKind::Double:
      return VMValue::fromDouble(readFrom<double>(ptr), ValueKind::Double);
    case ValueKind::String:
      return pointerFromRaw(readFrom<std::size_t>(ptr), ptr.external,
                            ValueKind::String);
    case ValueKind::Ptr:
      return pointerFromRaw(readFrom<std::size_t>(ptr), ptr.external,
                            ValueKind::Ptr);
    case ValueKind::Struct: {

      if (t.reference || ptr.referenceSlot || ptr.kind == ValueKind::Ptr) {
        return VMValue::fromAddr(ptr.addr, ValueKind::Struct, t.structId,
                                 ptr.external);
      }
      return pointerFromRaw(readFrom<std::size_t>(ptr), ptr.external,
                            ValueKind::Struct, t.structId);
    }
    case ValueKind::Array: {
      VMValue value;
      if (t.reference || ptr.referenceSlot || ptr.kind == ValueKind::Ptr) {
        value = VMValue::fromAddr(ptr.addr, ValueKind::Array, -1, ptr.external);
      } else {
        value = pointerFromRaw(readFrom<std::size_t>(ptr), ptr.external,
                               ValueKind::Array);
      }
      value.element = t.element;
      if (t.arrayLength >= 0) {
        value.fixedLength = t.arrayLength;
      }
      return value;
    }
    default:
      return VMValue{};
    }
  }

  void writeTyped(const VMValue &ptrRef, const TypeRef &t, const VMValue &v) {
    if (ptrRef.localRef) {
      std::size_t slot = 0;
      if (jitRefSlot(ptrRef, slot)) {
        VMValue coerced = coerceTo(v, t);
        write<std::int64_t>(slot, coerced.i);
        return;
      }
      if (ptrRef.frameIndex == kGlobalRefFrame) {
        VMValue *slot = globalRefSlot(ptrRef);
        if (slot != nullptr) {
          *slot = coerceTo(v, t);
        }
        return;
      }
      if (ptrRef.frameIndex >= 0 &&
          static_cast<std::size_t>(ptrRef.frameIndex) < ex().frames.size()) {
        Frame &frame = ex().frames[static_cast<std::size_t>(ptrRef.frameIndex)];
        if (ptrRef.localIndex >= 0 &&
            static_cast<std::size_t>(ptrRef.localIndex) < frame.locals.size()) {
          frame.locals[static_cast<std::size_t>(ptrRef.localIndex)] =
              coerceTo(v, t);
        }
      }
      return;
    }
    VMValue ptr = resolveLocal(ptrRef);
    switch (t.kind) {
    case ValueKind::Byte:
    case ValueKind::UByte:
    case ValueKind::Bool:
      writeTo<std::uint8_t>(ptr, static_cast<std::uint8_t>(toInt(v)));
      break;
    case ValueKind::Short:
      writeTo<std::int16_t>(ptr, static_cast<std::int16_t>(toInt(v)));
      break;
    case ValueKind::UShort:
      writeTo<std::uint16_t>(ptr, static_cast<std::uint16_t>(toInt(v)));
      break;
    case ValueKind::Int:
      writeTo<std::int32_t>(ptr, static_cast<std::int32_t>(toInt(v)));
      break;
    case ValueKind::UInt:
      writeTo<std::uint32_t>(ptr, static_cast<std::uint32_t>(toInt(v)));
      break;
    case ValueKind::Long:
      writeTo<std::int64_t>(ptr, toInt(v));
      break;
    case ValueKind::LongLong:
      writeTo<std::int64_t>(ptr, static_cast<std::int64_t>(toInt(v)));
      break;
    case ValueKind::ULong:
    case ValueKind::ULongLong:
      writeTo<std::uint64_t>(ptr, static_cast<std::uint64_t>(toInt(v)));
      break;
    case ValueKind::Float:
      writeTo<float>(ptr, static_cast<float>(toDouble(v)));
      break;
    case ValueKind::Double:
      writeTo<double>(ptr, toDouble(v));
      break;
    case ValueKind::String:
    case ValueKind::Ptr:
    case ValueKind::Struct:
    case ValueKind::Array: {
      if (t.kind == ValueKind::String && !ptr.external) {
        writeVMString(ptr, stringValue(v));
      } else if (!v.external && !v.inlineStr && v.addr != 0) {

        writeTo<std::size_t>(ptr, v.addr);
      } else {
        void *target = hostPointer(v);
        if (target == nullptr) {
          writeTo<std::size_t>(ptr, 0);
        } else {
          writeRawPointer(ptr, target);
        }
      }
      break;
    }
    default:
      break;
    }
  }

  static int unsignedBits(ValueKind k) {
    switch (k) {
    case ValueKind::UByte:
      return 8;
    case ValueKind::UShort:
      return 16;
    case ValueKind::UInt:
      return 32;
    default:
      return 64;
    }
  }
  static std::uint64_t unsignedValue(const VMValue &v, int width) {
    std::uint64_t u = static_cast<std::uint64_t>(v.i);
    if (width < 64) {
      u &= (1ULL << width) - 1ULL;
    }
    return u;
  }
  static int unsignedWidth(const VMValue &a, const VMValue &b) {
    return std::max(unsignedBits(a.kind), unsignedBits(b.kind));
  }

  int compareValues(const VMValue &a, const VMValue &b) const {
    if (a.kind == ValueKind::String && b.kind == ValueKind::String) {

      std::string sa = stringValue(a);
      std::string sb = stringValue(b);
      int cmp =
          std::memcmp(sa.data(), sb.data(), (std::min)(sa.size(), sb.size()));
      if (cmp != 0) {
        return cmp < 0 ? -1 : 1;
      }
      if (sa.size() < sb.size())
        return -1;
      if (sa.size() > sb.size())
        return 1;
      return 0;
    }

    if (a.kind == ValueKind::Double || a.kind == ValueKind::Float ||
        b.kind == ValueKind::Double || b.kind == ValueKind::Float) {
      double da = toDouble(a);
      double db = toDouble(b);
      if (da < db)
        return -1;
      if (da > db)
        return 1;
      return 0;
    }
    if (isUnsignedKind(a.kind) || isUnsignedKind(b.kind)) {
      int width = unsignedWidth(a, b);
      std::uint64_t ua = unsignedValue(a, width);
      std::uint64_t ub = unsignedValue(b, width);
      if (ua < ub)
        return -1;
      if (ua > ub)
        return 1;
      return 0;
    }
    std::int64_t ia = toInt(a);
    std::int64_t ib = toInt(b);
    if (ia < ib)
      return -1;
    if (ia > ib)
      return 1;
    return 0;
  }

  VMValue binary(BinOp op, const VMValue &a, const VMValue &b) {
    switch (op) {
    case BinOp::Add: {
      bool aStr = a.kind == ValueKind::String,
           bStr = b.kind == ValueKind::String;
      bool aPtr = a.kind == ValueKind::Ptr, bPtr = b.kind == ValueKind::Ptr;

      bool aWideVal = a.kind == ValueKind::UShort;
      bool bWideVal = b.kind == ValueKind::UShort;
      bool aWide = aPtr && a.element && a.element->kind == ValueKind::WChar;
      bool bWide = bPtr && b.element && b.element->kind == ValueKind::WChar;

      if (aStr || bStr || (aPtr && bPtr) || (aWide && bWideVal) ||
          (aWideVal && bWide)) {
        auto concatOperand = [&](const VMValue &v) -> std::string {
          if (v.kind == ValueKind::Ptr) {
            if (v.element && v.element->kind == ValueKind::WChar) {
              return utf16LeToUtf8(
                  reinterpret_cast<const std::uint16_t *>(v.addr),
                  wideStringLength(v));
            }
            return nativeStringArg(static_cast<std::int64_t>(v.addr));
          }
          if (v.kind == ValueKind::UShort) {

            std::uint16_t unit = static_cast<std::uint16_t>(toInt(v));
            const std::uint16_t units[2] = {unit, 0};
            return utf16LeToUtf8(units, 2);
          }
          if (v.kind == ValueKind::Byte) {

            char ch = static_cast<char>(static_cast<std::uint8_t>(toInt(v)));
            return std::string(1, ch);
          }
          return valueToString(v);
        };
        std::string joined = concatOperand(a) + concatOperand(b);

        if ((aWide || bWide) && !(aStr || bStr)) {
          std::size_t wide = makeWideString(utf8ToUtf16Le(joined));
          VMValue r = VMValue::fromAddr(wide, ValueKind::Ptr);
          r.element = std::make_shared<TypeRef>(ValueKind::WChar);
          return r;
        }
        return VMValue::fromAddr(makeString(joined), ValueKind::String);
      }

      if ((aPtr || bPtr) && !(aPtr && bPtr)) {
        const VMValue &pv = aPtr ? a : b;
        std::int64_t off = aPtr ? toInt(b) : toInt(a);
        if (!pv.localRef) {
          VMValue baseVal = resolveLocal(pv);
          baseVal.kind = ValueKind::Ptr;
          baseVal.localRef = false;
          baseVal.referenceSlot = false;
          baseVal.structId = -1;
          baseVal.addr += static_cast<std::size_t>(off);
          return baseVal;
        }
      }
    }
      if (a.kind == ValueKind::Double || b.kind == ValueKind::Double ||
          a.kind == ValueKind::Float || b.kind == ValueKind::Float) {
        return VMValue::fromDouble(toDouble(a) + toDouble(b));
      }
      return VMValue::fromInt(toInt(a) + toInt(b));
    case BinOp::Sub:
      if (a.kind == ValueKind::Double || b.kind == ValueKind::Double) {
        return VMValue::fromDouble(toDouble(a) - toDouble(b));
      }

      if (a.kind == ValueKind::Ptr && b.kind != ValueKind::Ptr && !a.localRef) {
        VMValue baseVal = resolveLocal(a);
        baseVal.kind = ValueKind::Ptr;
        baseVal.localRef = false;
        baseVal.referenceSlot = false;
        baseVal.structId = -1;
        baseVal.addr -= static_cast<std::size_t>(toInt(b));
        return baseVal;
      }
      return VMValue::fromInt(toInt(a) - toInt(b));
    case BinOp::Mul:
      if (a.kind == ValueKind::Double || b.kind == ValueKind::Double) {
        return VMValue::fromDouble(toDouble(a) * toDouble(b));
      }
      return VMValue::fromInt(toInt(a) * toInt(b));
    case BinOp::Div: {
      if (a.kind == ValueKind::Double || b.kind == ValueKind::Double) {
        return VMValue::fromDouble(toDouble(a) / toDouble(b));
      }
      if (isUnsignedKind(a.kind) || isUnsignedKind(b.kind)) {
        int width = unsignedWidth(a, b);
        std::uint64_t ua = unsignedValue(a, width);
        std::uint64_t ub = unsignedValue(b, width);
        return VMValue::fromInt(ub == 0 ? 0
                                        : static_cast<std::int64_t>(ua / ub));
      }
      return VMValue::fromInt(toInt(b) == 0 ? 0 : toInt(a) / toInt(b));
    }
    case BinOp::Mod: {
      if (isUnsignedKind(a.kind) || isUnsignedKind(b.kind)) {
        int width = unsignedWidth(a, b);
        std::uint64_t ua = unsignedValue(a, width);
        std::uint64_t ub = unsignedValue(b, width);
        return VMValue::fromInt(ub == 0 ? 0
                                        : static_cast<std::int64_t>(ua % ub));
      }
      return VMValue::fromInt(toInt(b) == 0 ? 0 : toInt(a) % toInt(b));
    }
    case BinOp::Eq:
      return VMValue::fromInt(compareValues(a, b) == 0 ? 1 : 0,
                              ValueKind::Bool);
    case BinOp::Ne:
      return VMValue::fromInt(compareValues(a, b) != 0 ? 1 : 0,
                              ValueKind::Bool);
    case BinOp::Lt:
      return VMValue::fromInt(compareValues(a, b) < 0 ? 1 : 0, ValueKind::Bool);
    case BinOp::Le:
      return VMValue::fromInt(compareValues(a, b) <= 0 ? 1 : 0,
                              ValueKind::Bool);
    case BinOp::Gt:
      return VMValue::fromInt(compareValues(a, b) > 0 ? 1 : 0, ValueKind::Bool);
    case BinOp::Ge:
      return VMValue::fromInt(compareValues(a, b) >= 0 ? 1 : 0,
                              ValueKind::Bool);
    case BinOp::And:
      return VMValue::fromInt(truthy(a) && truthy(b) ? 1 : 0, ValueKind::Bool);
    case BinOp::Or:
      return VMValue::fromInt(truthy(a) || truthy(b) ? 1 : 0, ValueKind::Bool);
    case BinOp::BitOr:
      return VMValue::fromInt(toInt(a) | toInt(b));
    case BinOp::BitXor:
      return VMValue::fromInt(toInt(a) ^ toInt(b));
    case BinOp::BitAnd:
      return VMValue::fromInt(toInt(a) & toInt(b));
    case BinOp::Shl: {
      std::uint64_t lhs = static_cast<std::uint64_t>(toInt(a));
      unsigned sh = static_cast<unsigned>(toInt(b)) & 63u;
      return VMValue::fromInt(static_cast<std::int64_t>(lhs << sh));
    }
    case BinOp::Shr: {
      std::int64_t lhs = toInt(a);
      unsigned sh = static_cast<unsigned>(toInt(b)) & 63u;
      return VMValue::fromInt(lhs >> sh);
    }
    }
    return VMValue{};
  }

  VMValue unary(UnOp op, const VMValue &v) const {
    switch (op) {
    case UnOp::Neg:
      if (v.kind == ValueKind::Double || v.kind == ValueKind::Float) {
        return VMValue::fromDouble(-v.d, v.kind);
      }
      return VMValue::fromInt(-toInt(v), v.kind);
    case UnOp::Not:
      return VMValue::fromInt(truthy(v) ? 0 : 1, ValueKind::Bool);
    case UnOp::BitNot:
      return VMValue::fromInt(~toInt(v));
    case UnOp::Inc:
      return VMValue::fromInt(toInt(v) + 1, v.kind);
    case UnOp::Dec:
      return VMValue::fromInt(toInt(v) - 1, v.kind);
    }
    return VMValue{};
  }

  VMValue pop(Frame &frame) {
    if (frame.stack.empty()) {
      return VMValue{};
    }
    VMValue v = frame.stack.back();
    frame.stack.pop_back();
    return v;
  }

  void push(Frame &frame, const VMValue &v) { frame.stack.push_back(v); }

  bool loadLibrary(const library &src) {
    if (src.name.empty()) {
      return false;
    }
    Library lib;
    lib.name = src.name;
    lib.ver = src.version;
    lib.doc = src.doc;
    for (const auto &d : src.datas) {
      if (!d.name.empty() && d.value != nullptr) {
        lib.data[d.name] = d.value;
        lib.dataTypes[d.name] = d.type.empty() ? "int" : d.type;
        lib.dataDocs[d.name] = d.doc;
        lib.readOnlyData.insert(d.name);
      }
    }
    auto addStructData = [&](const std::string &owner, const dataInfo &d,
                             LibraryClass *cls) {
      if (d.name.empty() || d.value == nullptr) {
        return;
      }
      const std::string exported = owner + "_" + d.name;
      lib.data[exported] = d.value;
      lib.dataTypes[exported] = d.type.empty() ? "int" : d.type;
      lib.dataDocs[exported] = d.doc;
      if (cls != nullptr) {
        (*cls).data[d.name] = d.value;
      }
    };

    for (const auto &s : src.structs) {
      if (s.name.empty()) {
        continue;
      }
      LibraryClass lc;
      for (const auto &d : s.dataList) {
        addStructData(s.name, d, &lc);
      }
      lib.classes[s.name] = std::move(lc);
    }
    for (const auto &fn : src.functions) {
      if (!fn.name.empty() && fn.fnAddr != nullptr) {
        lib.funcSignatures[fn.name] = fn;
      }
    }
    for (const auto &cls : src.fnStructs) {
      if (cls.name.empty()) {
        continue;
      }
      LibraryClass lc;
      for (const auto &d : cls.dataList) {
        addStructData(cls.name, d, &lc);
      }
      auto addMethod = [&](const funcInfo &fn,
                           const std::string &exportedName) {
        if (fn.name.empty() || fn.fnAddr == nullptr) {
          return;
        }
        lc.funcSignatures[fn.name] = fn;

        funcInfo method = fn;
        method.name = exportedName;
        method.argTypes.insert(method.argTypes.begin(),
                               lib.name + "::" + cls.name + "*");
        if (!method.paramDefaults.empty()) {
          method.paramDefaults.insert(method.paramDefaults.begin(),
                                      kNoParamDefault);
        }
        lib.funcSignatures[exportedName] = method;
        lib.methods[exportedName] = reinterpret_cast<LibraryMethod>(fn.fnAddr);
      };
      if (!cls.ctor.name.empty() && cls.ctor.fnAddr != nullptr) {
        addMethod(cls.ctor, cls.name + "_" + cls.name);
        lc.ctor = cls.ctor;
      }
      if (!cls.dtor.name.empty() && cls.dtor.fnAddr != nullptr) {
        addMethod(cls.dtor, cls.name + "_~" + cls.name);
        lc.dtor = cls.dtor;
      }
      for (const auto &fn : cls.fnList) {
        addMethod(fn, cls.name + "_" + fn.name);
      }
      lib.classes[cls.name] = std::move(lc);
    }
    lib.structDefs = src.structs;
    lib.fnStructDefs = src.fnStructs;
    libraries[lib.name] = std::move(lib);
    sigCache.clear();
    libFnCache.clear();
    return true;
  }

  LibraryFunction findLibraryFunction(const std::string &name) const {
    auto found = libFnCache.find(name);
    if (found != libFnCache.end()) {
      return found->second;
    }
    std::string simple = name;
    auto sep = simple.rfind("::");
    if (sep != std::string::npos) {
      simple = simple.substr(sep + 2);
    }
    for (const auto &entry : libraries) {
      auto it = entry.second.funcSignatures.find(simple);
      if (it != entry.second.funcSignatures.end()) {
        LibraryFunction fn =
            reinterpret_cast<LibraryFunction>(it->second.fnAddr);
        libFnCache[name] = fn;
        return fn;
      }
      it = entry.second.funcSignatures.find(entry.first + "::" + simple);
      if (it != entry.second.funcSignatures.end()) {
        LibraryFunction fn =
            reinterpret_cast<LibraryFunction>(it->second.fnAddr);
        libFnCache[name] = fn;
        return fn;
      }
    }
    return nullptr;
  }

  const funcInfo *findLibrarySig(const std::string &name) const {
    auto cached = sigCache.find(name);
    if (cached != sigCache.end()) {
      return cached->second;
    }
    std::string simple = name;
    auto sep = simple.rfind("::");
    std::string prefix =
        (sep != std::string::npos) ? simple.substr(0, sep) : std::string();
    if (sep != std::string::npos) {
      simple = simple.substr(sep + 2);
    }

    for (const auto &entry : libraries) {
      auto it = entry.second.funcSignatures.find(name);
      if (it != entry.second.funcSignatures.end()) {
        sigCache[name] = &it->second;
        return &it->second;
      }
    }

    for (const auto &entry : libraries) {
      auto it = entry.second.funcSignatures.find(simple);
      if (it != entry.second.funcSignatures.end()) {
        sigCache[name] = &it->second;
        return &it->second;
      }
    }
    return nullptr;
  }

  bool hasLibraryFunction(const std::string &name) const {
    return findLibraryFunction(name) != nullptr;
  }

  LibraryMethod findLibraryMethod(const std::string &name) const {
    auto it = libraries.find(name);
    if (it != libraries.end()) {
      auto found = it->second.methods.find(name);
      if (found != it->second.methods.end()) {
        return found->second;
      }
    }
    std::string simple = name;
    auto sep = simple.rfind("::");
    if (sep != std::string::npos) {
      simple = simple.substr(sep + 2);
    }
    for (const auto &entry : libraries) {
      auto found = entry.second.methods.find(simple);
      if (found != entry.second.methods.end()) {
        return found->second;
      }
    }
    return nullptr;
  }

  std::unordered_map<std::string, library> externalLibraries() const {
    std::unordered_map<std::string, library> result;
    for (const auto &entry : libraries) {
      library lib;
      lib.name = entry.first;
      lib.version = entry.second.ver;
      for (const auto &kv : entry.second.funcSignatures) {
        lib.functions.push_back(kv.second);
      }
      for (const auto &kv : entry.second.data) {
        dataInfo d;
        d.name = kv.first;
        auto sig = entry.second.dataTypes.find(kv.first);
        d.type = sig != entry.second.dataTypes.end() ? sig->second : "int";
        d.value = kv.second;
        lib.datas.push_back(d);
      }
      result[entry.first] = std::move(lib);
    }
    return result;
  }

  std::string exportTypeName(const Program &p, const std::string &module,
                             const TypeRef &t) const {
    if (t.kind == ValueKind::Array) {
      const std::string elem = t.element ? exportTypeName(p, module, *t.element)
                                         : std::string("void");
      return elem + "[" +
             (t.arrayLength >= 0 ? std::to_string(t.arrayLength)
                                 : std::string()) +
             "]";
    }
    if (t.kind == ValueKind::Struct && t.structId >= 0 &&
        static_cast<std::size_t>(t.structId) < p.structs.size()) {
      const std::string &name =
          p.structs[static_cast<std::size_t>(t.structId)].name;
      return module + "::" + name;
    }
    std::string plain = typeName(t);
    if (plain == "ptr" || plain == "void*") {
      return "void*";
    }
    return plain;
  }

  std::uint32_t libraryFieldSize(const std::string &type) const {
    const std::string t = type.empty() ? "int" : type;
    if (t.find("[]") != std::string::npos || t.find('*') != std::string::npos ||
        t.find("string") != std::string::npos) {
      return static_cast<std::uint32_t>(sizeof(void *));
    }
    if (t.rfind("unsigned", 0) == 0 || t.rfind("signed", 0) == 0) {
      if (t.find("long long") != std::string::npos) {
        return 8;
      }
      if (t.find("long") != std::string::npos) {
        return 8;
      }
      if (t.find("short") != std::string::npos) {
        return 2;
      }
      if (t.find("char") != std::string::npos ||
          t.find("byte") != std::string::npos) {
        return 1;
      }
      return 4;
    }
    if (t == "long" || t == "ulong" || t == "long long" || t == "ulonglong" ||
        t == "double" || t == "long double") {
      return 8;
    }
    if (t == "short" || t == "ushort") {
      return 2;
    }
    if (t == "byte" || t == "ubyte" || t == "bool") {
      return 1;
    }
    return 4;
  }

  std::unordered_map<std::string, moduleInfo> moduleSymbols() const {
    std::unordered_map<std::string, moduleInfo> result;
    for (const auto &entry : modules) {
      moduleInfo mi;
      mi.name = entry.first;
      auto macroIt = moduleMacros.find(entry.first);
      if (macroIt != moduleMacros.end()) {
        mi.macros = macroIt->second;
      }
      const Program &p = entry.second;
      auto makeFuncInfo = [&](const FunctionInfo &f,
                              const std::string &exportedName) {
        funcInfo fi;
        fi.name = exportedName;
        fi.symbolName = exportedName;
        fi.reType = exportTypeName(p, entry.first, f.sig.ret);
        for (const TypeRef &t : f.sig.params) {
          fi.argTypes.push_back(exportTypeName(p, entry.first, t));
        }
        fi.paramDefaults = f.paramDefaults;
        fi.callConv = f.callConv;
        fi.fnAddr = nullptr;
        return fi;
      };
      std::unordered_map<std::string, int> exportedNameCounts;
      std::vector<std::string> functionExportSymbols(p.functions.size());
      for (std::size_t fnIndex = 0; fnIndex < p.functions.size(); ++fnIndex) {
        const FunctionInfo &f = p.functions[fnIndex];
        if (!f.callName.empty() && f.callName[0] == '@') {
          continue;
        }
        std::string exported = f.callName;
        if (f.structId >= 0 &&
            static_cast<std::size_t>(f.structId) < p.structs.size()) {
          const std::string &owner =
              p.structs[static_cast<std::size_t>(f.structId)].name;
          if (f.isCtor) {
            exported = owner;
          } else if (f.isDtor) {
            exported = "~" + owner;
          } else {
            exported = owner + "_" + f.callName;
          }
        }

        const std::string uniqueSymbol = "@" + std::to_string(fnIndex);
        funcInfo fi = makeFuncInfo(f, exported);
        fi.symbolName = uniqueSymbol;
        functionExportSymbols[fnIndex] = uniqueSymbol;
        mi.functions.push_back(fi);
      }
      for (const GlobalInfo &g : p.globals) {
        if (g.isStatic) {
          continue;
        }
        dataInfo d;
        d.name = g.name;
        d.type = exportTypeName(p, entry.first, g.type);
        d.value = nullptr;
        mi.datas.push_back(d);
      }
      for (const AliasInfo &a : p.aliases) {
        moduleAliasInfo item;
        item.name = a.name;
        item.type = exportTypeName(p, entry.first, a.type);
        mi.aliases.push_back(item);
      }
      for (const StructInfo &s : p.structs) {
        moduleStructInfo item;
        item.name = s.name;
        if (s.baseId >= 0 &&
            static_cast<std::size_t>(s.baseId) < p.structs.size()) {
          item.baseName = p.structs[static_cast<std::size_t>(s.baseId)].name;
        }
        for (const FieldInfo &f : s.fields) {
          moduleFieldInfo fi;
          fi.name = f.name;
          fi.type = exportTypeName(p, entry.first, f.type);
          fi.offset = f.offset;
          item.fields.push_back(fi);
        }
        item.size = s.size;
        item.isClass = s.isClass;
        for (const auto &vs : s.virtualSlots) {
          item.virtualSlots.push_back({vs.first, vs.second});
        }
        for (std::size_t fnIndex = 0; fnIndex < p.functions.size(); ++fnIndex) {
          const FunctionInfo &f = p.functions[fnIndex];
          if (f.structId < 0 || f.callName.empty() || f.callName[0] == '@' ||
              static_cast<std::size_t>(f.structId) >= p.structs.size()) {
            continue;
          }
          if (p.structs[static_cast<std::size_t>(f.structId)].name != s.name) {
            continue;
          }
          const std::string &sym = functionExportSymbols[fnIndex];
          if (f.isCtor) {
            funcInfo cfi = makeFuncInfo(f, s.name);
            cfi.symbolName = sym;
            item.ctors.push_back(cfi);
            if (item.ctor.name.empty()) {
              item.ctor = cfi;
            }
          } else if (f.isDtor) {
            funcInfo dfi = makeFuncInfo(f, "~" + s.name);
            dfi.symbolName = sym;
            item.dtor = dfi;
          } else if (f.callName.rfind("operator", 0) == 0) {
            funcInfo ofi = makeFuncInfo(f, s.name + "_" + f.callName);
            ofi.symbolName = sym;
            item.operators.push_back(ofi);
          } else {
            funcInfo mfi = makeFuncInfo(f, s.name + "_" + f.callName);
            mfi.symbolName = sym;
            item.methods.push_back(mfi);
          }
        }
        mi.structs.push_back(item);
      }
      result[entry.first] = std::move(mi);
    }

    for (const auto &entry : libraries) {
      moduleInfo mi;
      mi.name = entry.first;
      for (const auto &d : entry.second.data) {
        dataInfo item;
        item.name = d.first;
        auto it = entry.second.dataTypes.find(d.first);
        item.type = it != entry.second.dataTypes.end() ? it->second : "int";
        item.value = d.second;
        mi.datas.push_back(item);
        if (entry.second.readOnlyData.count(d.first) != 0) {
          mi.readOnlyDatas.push_back(d.first);
        }
      }
      auto addLibStruct = [&](const std::string &name,
                              const std::vector<lumen::dataInfo> &fields,
                              const std::string &ctorName,
                              const std::string &dtorName,
                              const std::vector<lumen::funcInfo> &methods) {
        moduleStructInfo item;
        item.name = name;
        std::uint32_t offset = 0;
        for (const auto &d : fields) {
          moduleFieldInfo fi;
          fi.name = d.name;
          fi.type = d.type.empty() ? "int" : d.type;
          fi.offset = offset;
          offset += libraryFieldSize(fi.type);
          item.fields.push_back(fi);
        }
        auto findSig = [&](const std::string &n, moduleStructInfo &out,
                           bool isCtor, bool isDtor) {
          auto found = entry.second.funcSignatures.find(n);
          if (found == entry.second.funcSignatures.end()) {
            return;
          }
          if (isCtor) {
            out.ctor = found->second;
          } else if (isDtor) {
            out.dtor = found->second;
          } else {
            out.methods.push_back(found->second);
          }
        };
        if (!ctorName.empty()) {
          findSig(ctorName, item, true, false);
        }
        if (!dtorName.empty()) {
          findSig(dtorName, item, false, true);
        }
        for (const auto &fn : methods) {
          if (!fn.name.empty()) {
            findSig(name + "_" + fn.name, item, false, false);
          }
        }
        mi.structs.push_back(item);
      };
      for (const auto &s : entry.second.structDefs) {
        if (!s.name.empty()) {
          addLibStruct(s.name, s.dataList, "", "", {});
        }
      }
      for (const auto &cls : entry.second.fnStructDefs) {
        if (cls.name.empty()) {
          continue;
        }
        const std::string ctorName =
            cls.ctor.name.empty() ? "" : cls.name + "_" + cls.name;
        const std::string dtorName =
            cls.dtor.name.empty() ? "" : cls.name + "_~" + cls.name;
        addLibStruct(cls.name, cls.dataList, ctorName, dtorName, cls.fnList);
      }
      if (!mi.datas.empty() || !mi.structs.empty()) {
        result[entry.first] = std::move(mi);
      }
    }
    return result;
  }

  static std::vector<char *> makeArgTypesArray(const funcInfo &fi) {
    std::vector<char *> arr;
    arr.reserve(fi.argTypes.size() + 1);
    for (const auto &s : fi.argTypes) {
      arr.push_back(const_cast<char *>(s.c_str()));
    }
    arr.push_back(nullptr);
    return arr;
  }

  void *callLibraryRaw(const std::string &name,
                       const std::vector<void *> &args) const {
    const funcInfo *sig = findLibrarySig(name);
    if (sig == nullptr || sig->fnAddr == nullptr) {
      return nullptr;
    }
    LibraryMethod method = findLibraryMethod(name);
    auto argTypes = makeArgTypesArray(*sig);
    if (method != nullptr) {
      if (args.empty()) {
        return nullptr;
      }

      GilWindow window(this);
      return method(static_cast<void *>(owner), args.front(),
                    static_cast<int>(args.size()) - 1,
                    const_cast<void **>(args.data() + 1), argTypes.data() + 1);
    }
    LibraryFunction fn = reinterpret_cast<LibraryFunction>(sig->fnAddr);
    GilWindow window(this);
    return fn(static_cast<void *>(owner), static_cast<int>(args.size()),
              args.empty() ? nullptr : const_cast<void **>(args.data()),
              argTypes.data());
  }

  VMValue marshalledResult(void *result, const TypeRef &ret) {
    if (ret.kind == ValueKind::Void || result == nullptr) {
      return VMValue{};
    }
    switch (ret.kind) {
    case ValueKind::Byte:
    case ValueKind::Bool: {
      std::uint8_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(v, ret.kind);
    }
    case ValueKind::Short: {
      std::int16_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(v, ret.kind);
    }
    case ValueKind::WChar: {
      std::uint16_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(v, ret.kind);
    }
    case ValueKind::Int: {
      std::int32_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(v, ret.kind);
    }
    case ValueKind::UByte:
    case ValueKind::UShort:
    case ValueKind::UInt: {
      std::uint32_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(static_cast<std::int64_t>(v), ret.kind);
    }
    case ValueKind::Long:
    case ValueKind::ULong:
    case ValueKind::LongLong:
    case ValueKind::ULongLong: {
      std::uint64_t v = 0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromInt(static_cast<std::int64_t>(v), ret.kind);
    }
    case ValueKind::Float: {
      float v = 0.0f;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromDouble(v, ret.kind);
    }
    case ValueKind::Double: {
      double v = 0.0;
      std::memcpy(&v, result, sizeof(v));
      return VMValue::fromDouble(v, ret.kind);
    }
    case ValueKind::String: {

      const std::string *s = static_cast<const std::string *>(result);
      std::size_t ma = makeString(s->c_str());
      return VMValue::fromAddr(ma, ValueKind::String);
    }
    case ValueKind::Ptr:

      if (ret.structId == -77 ||
          (ret.element && ret.element->kind == ValueKind::WChar)) {
        const std::uint16_t *units = static_cast<const std::uint16_t *>(result);
        std::size_t n = 0;
        while (units[n] != 0) {
          ++n;
        }
        std::string bytes(reinterpret_cast<const char *>(units), (n + 1) * 2);
        std::size_t addr = makeWideString(bytes);
        VMValue v = VMValue::fromAddr(addr, ValueKind::Ptr);
        v.element = std::make_shared<TypeRef>(ValueKind::WChar);
        return v;
      }
      return VMValue::fromHostPointer(result, ret.kind, ret.structId);
    case ValueKind::Struct:
      return VMValue::fromHostPointer(result, ret.kind, ret.structId);
    case ValueKind::Array: {

      return arrayFromHostVector(result, ret);
    }
    default:
      return VMValue{};
    }
  }

  static std::string kindString(ValueKind k,
                                const std::shared_ptr<TypeRef> &element) {
    switch (k) {
    case ValueKind::Void:
      return "void";
    case ValueKind::Byte:
      return "char";
    case ValueKind::Short:
      return "short";
    case ValueKind::Bool:
      return "bool";
    case ValueKind::Int:
      return "int";
    case ValueKind::Long:
      return "long";
    case ValueKind::Float:
      return "float";
    case ValueKind::Double:
      return "double";
    case ValueKind::UByte:
      return "unsigned char";
    case ValueKind::UShort:
      return "ushort";
    case ValueKind::UInt:
      return "uint";
    case ValueKind::ULong:
      return "ulong";
    case ValueKind::LongLong:
      return "long long";
    case ValueKind::ULongLong:
      return "ulonglong";
    case ValueKind::LongDouble:
      return "long double";
    case ValueKind::WChar:
      return "wchar_t";
    case ValueKind::WideString:
      return "const wchar_t*";
    case ValueKind::String:
      return "string";
    case ValueKind::Ptr:
    case ValueKind::Struct:
      return "*";
    case ValueKind::Array: {
      std::string elem;
      if (element)
        elem = kindString(element->kind, element->element);
      else
        elem = "void";
      return elem + "[]";
    }
    }
    return "void";
  }

  ArrayHeader hostArrayHeader(const VMValue &v) const {
    ArrayHeader h;
    unsigned char *hdr = hostPointer(v);
    if (hdr != nullptr) {
      std::memcpy(&h, hdr, sizeof(ArrayHeader));
    }

    if constexpr (sizeof(std::size_t) >= 8) {
      if (h.data != nullptr &&
          (reinterpret_cast<std::size_t>(h.data) >> 63) != 0) {
        h.data = nullptr;
      }
    }

    if (h.external == 0 && h.data != nullptr) {
      h.external = 1;
    }
    return h;
  }

  struct ExtCall {
    LibraryFunction fn = nullptr;
    LibraryMethod method = nullptr;
    void **argv = nullptr;
    char **argTypes = nullptr;
    int argc = 0;
    const std::vector<VMValue> *args = nullptr;
    std::vector<std::pair<std::size_t, VMValue>> *writebacks = nullptr;
    void *result = nullptr;
  };

  int extCallPrepare(const std::string &name, const std::vector<VMValue> &args,
                     ExtCall &call) {
    const funcInfo *sig = findLibrarySig(name);
    if (sig == nullptr || sig->fnAddr == nullptr) {
      return 0;
    }
    call.fn = reinterpret_cast<LibraryFunction>(sig->fnAddr);
    call.args = &args;

    auto &argTypeStrs = ex().scratchArgTypeStrs;
    auto &argTypesRaw = ex().scratchArgTypesRaw;
    auto &buffers = ex().scratchBuffers;
    auto &argv = ex().scratchArgv;
    auto &materialized = ex().scratchMaterialized;
    auto &writebacks = ex().scratchWritebacks;
    auto &hostHeaders = ex().scratchHostHeaders;
    argTypeStrs.clear();
    argTypesRaw.clear();
    buffers.clear();
    argv.clear();
    materialized.clear();
    writebacks.clear();
    hostHeaders.clear();
    ex().arrayWritebacks.clear();
    ex().scratchVec8.clear();
    ex().scratchVec16.clear();
    ex().scratchVec32.clear();
    ex().scratchVec64.clear();
    ex().scratchStdStrings.clear();
    ex().scratchStdWStrings.clear();
    argTypeStrs.reserve(args.size() + 1);
    argTypesRaw.reserve(args.size() + 1);
    buffers.reserve(args.size());
    hostHeaders.reserve(args.size());
    argv.reserve(args.size());
    for (std::size_t ai = 0; ai < args.size(); ++ai) {
      const VMValue &v = args[ai];
      std::vector<unsigned char> buffer;
      if (v.referenceSlot && v.localRef == 0 && v.kind != ValueKind::Array &&
          v.kind != ValueKind::Struct) {

        void *value = hostPointer(v);
        buffer.resize(sizeof(value));
        std::memcpy(buffer.data(), &value, sizeof(value));
      } else if (v.localRef) {
        VMValue resolved = resolveLocal(v);
        std::size_t scalarSize = 0;
        switch (resolved.kind) {
        case ValueKind::Byte:
        case ValueKind::Bool:
          scalarSize = 1;
          break;
        case ValueKind::Short:
          scalarSize = 2;
          break;
        case ValueKind::WChar:
          scalarSize = 2;
          break;
        case ValueKind::Int:
          scalarSize = 4;
          break;
        case ValueKind::Long:
        case ValueKind::Double:
        case ValueKind::ULong:
        case ValueKind::LongLong:
        case ValueKind::ULongLong:
          scalarSize = 8;
          break;
        case ValueKind::Float:
          scalarSize = 4;
          break;
        case ValueKind::UInt:
          scalarSize = 4;
          break;
        case ValueKind::UShort:
          scalarSize = 2;
          break;
        case ValueKind::UByte:
          scalarSize = 1;
          break;
        default:
          scalarSize = 0;
          break;
        }
        if (scalarSize > 0) {
          materialized.emplace_back(scalarSize, 0);
          std::vector<unsigned char> &data = materialized.back();
          switch (resolved.kind) {
          case ValueKind::Byte:
          case ValueKind::Bool: {
            std::uint8_t x = static_cast<std::uint8_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::Short: {
            std::int16_t x = static_cast<std::int16_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::UShort:
          case ValueKind::WChar: {
            std::uint16_t x = static_cast<std::uint16_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::Int: {
            std::int32_t x = static_cast<std::int32_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::UInt: {
            std::uint32_t x = static_cast<std::uint32_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::Long: {
            std::int64_t x = toInt(resolved);
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::ULong:
          case ValueKind::LongLong:
          case ValueKind::ULongLong: {
            std::uint64_t x = static_cast<std::uint64_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::UByte: {
            std::uint8_t x = static_cast<std::uint8_t>(toInt(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          case ValueKind::Float: {
            float x = static_cast<float>(toDouble(resolved));
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          default: {
            double x = toDouble(resolved);
            std::memcpy(data.data(), &x, sizeof(x));
            break;
          }
          }
          void *ptr = data.data();
          buffer.resize(sizeof(ptr));
          std::memcpy(buffer.data(), &ptr, sizeof(ptr));
          writebacks.push_back({ai, resolved});
        } else if (resolved.kind == ValueKind::Array) {
          std::uint32_t es = 0;
          std::size_t n = 0;
          void *value = hostVector(resolved, es, n);
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));

          ex().arrayWritebacks.push_back({resolved, value, es});
        } else {
          void *value = hostPointer(resolved);
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
        }
      } else {
        switch (v.kind) {
        case ValueKind::Byte:
        case ValueKind::UByte:
        case ValueKind::Bool: {
          std::uint8_t value = static_cast<std::uint8_t>(toInt(v));
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::Short: {
          std::int16_t value = static_cast<std::int16_t>(toInt(v));
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::UShort:
        case ValueKind::WChar: {
          std::uint16_t value = static_cast<std::uint16_t>(toInt(v));
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::Int:
        case ValueKind::UInt: {
          std::uint32_t value = static_cast<std::uint32_t>(toInt(v));
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::Long:
        case ValueKind::ULong:
        case ValueKind::LongLong:
        case ValueKind::ULongLong: {
          std::int64_t value = toInt(v);
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::Float: {
          float value = static_cast<float>(toDouble(v));
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::Double: {
          double value = toDouble(v);
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        case ValueKind::String: {

          void *value = hostStdString(v);
          constexpr std::size_t pointerSize = sizeof(void *);
          buffer.resize(pointerSize);
          std::memcpy(buffer.data(), &value, pointerSize);
          break;
        }
        case ValueKind::Ptr:
        case ValueKind::Struct:
        case ValueKind::Array: {
          void *value;
          if (v.kind == ValueKind::Array) {
            std::uint32_t es = 0;
            std::size_t n = 0;
            value = hostVector(v, es, n);
            ex().arrayWritebacks.push_back({v, value, es});
          } else {
            value = hostPointer(v);
          }
          buffer.resize(sizeof(value));
          std::memcpy(buffer.data(), &value, sizeof(value));
          break;
        }
        default:

          buffer.resize(sizeof(std::int64_t));
          break;
        }
      }
      buffers.push_back(std::move(buffer));
      argv.push_back(buffers.back().data());
      ValueKind actualKind;
      std::shared_ptr<TypeRef> elemType;
      if (v.localRef) {
        VMValue resolved = resolveLocal(v);
        actualKind = resolved.kind;
        elemType = resolved.element;
      } else {
        actualKind = v.kind;
        elemType = v.element;
      }
      argTypeStrs.push_back(kindString(actualKind, elemType));
    }
    for (auto &s : argTypeStrs) {
      argTypesRaw.push_back(const_cast<char *>(s.c_str()));
    }
    argTypesRaw.push_back(nullptr);

    if (name == "__delete" && !argv.empty() && argv[0] != nullptr &&
        !memory.empty()) {
      void *target = nullptr;
      std::memcpy(&target, argv[0], sizeof(target));
      auto addr = reinterpret_cast<std::uintptr_t>(target);
      auto base = reinterpret_cast<std::uintptr_t>(memory.data());
      if (addr >= base && addr < base + memory.size()) {
        return -1;
      }
    }
    call.method = findLibraryMethod(name);
    if (call.method != nullptr && argv.empty()) {
      return 0;
    }
    call.argc = static_cast<int>(argv.size());
    call.argv = argv.empty() ? nullptr : argv.data();
    call.argTypes = argTypesRaw.data();
    call.writebacks = &writebacks;
    return 1;
  }

  void *extCallInvoke(const ExtCall &call) {
    if (call.method != nullptr) {
      void *self = nullptr;
      std::memcpy(&self, call.argv[0], sizeof(self));
      return call.method(static_cast<void *>(owner), self, call.argc - 1,
                         call.argv + 1, call.argTypes + 1);
    }
    return call.fn(static_cast<void *>(owner), call.argc, call.argv,
                   call.argTypes);
  }
  VMValue extCallFinish(const ExtCall &call, const TypeRef &ret) {
    auto &writebacks = ex().scratchWritebacks;
    auto &materialized = ex().scratchMaterialized;
    const std::vector<VMValue> &args = *call.args;
    for (std::size_t wi = 0; wi < writebacks.size(); ++wi) {
      const std::vector<unsigned char> &data = materialized[wi];
      const VMValue &ref = args[writebacks[wi].first];
      const VMValue &resolved = writebacks[wi].second;
      VMValue nv;
      bool built = false;
      switch (resolved.kind) {
      case ValueKind::Byte:
      case ValueKind::Bool: {
        std::uint8_t value = 0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromInt(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::Short: {
        std::int16_t value = 0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromInt(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::WChar: {
        std::uint16_t value = 0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromInt(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::Int: {
        std::int32_t value = 0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromInt(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::Long: {
        std::int64_t value = 0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromInt(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::Float: {
        float value = 0.0f;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromDouble(value, resolved.kind);
        built = true;
        break;
      }
      case ValueKind::Double: {
        double value = 0.0;
        std::memcpy(&value, data.data(), sizeof(value));
        nv = VMValue::fromDouble(value, resolved.kind);
        built = true;
        break;
      }
      default:
        break;
      }
      if (!built) {
        continue;
      }
      if (ref.localRef && ref.frameIndex == kGlobalRefFrame) {

        VMValue *slot = globalRefSlot(ref);
        if (slot != nullptr) {
          *slot = nv;
        }
        continue;
      }
      if (ref.frameIndex < 0 ||
          static_cast<std::size_t>(ref.frameIndex) >= ex().frames.size()) {
        continue;
      }
      Frame &frame = ex().frames[static_cast<std::size_t>(ref.frameIndex)];
      if (ref.localIndex < 0 ||
          static_cast<std::size_t>(ref.localIndex) >= frame.locals.size()) {
        continue;
      }
      frame.locals[static_cast<std::size_t>(ref.localIndex)] = nv;
    }

    for (const auto &wb : ex().arrayWritebacks) {
      const VMValue &ref = std::get<0>(wb);
      void *vecObj = std::get<1>(wb);
      std::uint32_t es = std::get<2>(wb);
      if (vecObj == nullptr || ref.addr == 0) {
        continue;
      }
      const VectorMirror *mirror = static_cast<const VectorMirror *>(vecObj);
      std::size_t bytes =
          mirror->end && mirror->begin
              ? (reinterpret_cast<std::uint8_t *>(mirror->end) -
                 reinterpret_cast<std::uint8_t *>(mirror->begin))
              : 0;
      std::size_t n = bytes / (es != 0 ? es : 1);
      std::size_t data = allocate(bytes == 0 ? 1 : bytes);
      if (bytes > 0 && mirror->begin != nullptr) {
        writeBytes(data, static_cast<const unsigned char *>(mirror->begin),
                   bytes);
      }
      ArrayHeader out;
      out.data = reinterpret_cast<void *>(data);
      out.size = n;
      out.capacity = n;
      out.elemSize = es;
      out.external = 0;
      write<ArrayHeader>(ref.addr, out);
    }
    ex().scratchCStrings.clear();
    return marshalledResult(call.result, ret);
  }

  VMValue callExternal(const std::string &name,
                       const std::vector<VMValue> &args, const TypeRef &ret) {
    ExtCall call;
    int prep = extCallPrepare(name, args, call);
    if (prep <= 0) {
      return VMValue{};
    }
    {

      GilWindow window(this);
      call.result = extCallInvoke(call);
    }
    return extCallFinish(call, ret);
  }

  bool pushFrame(std::int32_t funcId, const std::vector<VMValue> &args,
                 Program *returnActive, bool expectsResult) {
    if (funcId < 0 ||
        static_cast<std::size_t>(funcId) >= program().functions.size()) {
      return false;
    }
    if (ex().frames.size() > 8192) {
      return false;
    }
    const FunctionInfo &info =
        program().functions[static_cast<std::size_t>(funcId)];
    Frame frame =
        ex().framePool.empty() ? Frame{} : std::move(ex().framePool.back());
    if (!ex().framePool.empty()) {
      ex().framePool.pop_back();
    }
    frame.funcId = funcId;
    frame.ip = 0;
    frame.stackSize = 0;
    frame.stack.resize(info.isLeaf ? 16 : 64);
    frame.locals.resize(info.locals.size());
    std::size_t count =
        std::min(args.size(), static_cast<std::size_t>(info.paramCount));
    for (std::size_t i = 0; i < count; ++i) {
      const TypeRef &pt =
          i < info.locals.size() ? info.locals[i] : info.sig.params[i];
      frame.locals[i] =
          pt.reference ? VMValue::fromReference(args[i], pt.kind) : args[i];
    }
    frame.returnActive = returnActive;
    frame.expectsResult = expectsResult;
    ex().frames.push_back(std::move(frame));
    return true;
  }

  bool pushFrameFromStack(std::int32_t funcId, std::uint8_t argc,
                          StackCache &st, Program *returnActive,
                          bool expectsResult) {
    if (funcId < 0 ||
        static_cast<std::size_t>(funcId) >= program().functions.size()) {
      return false;
    }
    if (ex().frames.size() > 8192) {
      return false;
    }
    const FunctionInfo &info =
        program().functions[static_cast<std::size_t>(funcId)];
    Frame frame =
        ex().framePool.empty() ? Frame{} : std::move(ex().framePool.back());
    if (!ex().framePool.empty()) {
      ex().framePool.pop_back();
    }
    frame.funcId = funcId;
    frame.ip = 0;
    frame.stackSize = 0;
    frame.stack.resize(info.isLeaf ? 16 : 64);
    frame.locals.resize(info.locals.size());
    std::size_t count =
        std::min(static_cast<std::size_t>(argc), info.locals.size());
    for (std::size_t i = count; i-- > 0;) {
      VMValue arg = st.pop();
      const TypeRef &pt = info.locals[i];
      frame.locals[i] =
          pt.reference ? VMValue::fromReference(arg, pt.kind) : arg;
    }

    st.flush();
    st.backing = nullptr;
    st.savedDepth = nullptr;
    st.stored = 0;
    st.depth = 0;
    frame.returnActive = returnActive;
    frame.expectsResult = expectsResult;
    ex().frames.push_back(std::move(frame));
    return true;
  }

  void recycleFrame() {
    Frame done = std::move(ex().frames.back());
    ex().frames.pop_back();
    ex().framePool.push_back(std::move(done));
  }

  VMValue invoke(std::int32_t funcId, const std::vector<VMValue> &args,
                 bool jitEntry = false, bool existingJitOnly = false) {

    if (jitEntry && ex().active != nullptr && funcId >= 0) {
      auto it = jitFns.find(ex().active);
      if (it != jitFns.end() &&
          static_cast<std::size_t>(funcId) < it->second.size()) {
        const bool staticFn =
            static_cast<std::size_t>(funcId) < ex().active->functions.size() &&
            ex().active->functions[static_cast<std::size_t>(funcId)].isStatic;
        if (!existingJitOnly || staticFn) {
          compileOne(*ex().active, funcId);
        }
        lumen::jit::Fn fn = it->second[static_cast<std::size_t>(funcId)];
        if (fn != nullptr) {
          const FunctionInfo &info =
              ex().active->functions[static_cast<std::size_t>(funcId)];
          std::vector<std::int64_t> raw(static_cast<std::size_t>(
              info.paramCount > 0 ? info.paramCount : 0));
          for (std::size_t k = 0; k < raw.size() && k < args.size(); ++k) {
            raw[k] = rawOf(args[k]);
          }
          std::int64_t r = fn(raw.data(), this);
          if (info.sig.ret.kind == ValueKind::Void) {
            return VMValue{};
          }
          return valueFromRaw(info.sig.ret, r);
        }
      }
    }
    std::size_t savedBase = ex().runTopBaseDepth;
    ex().runTopBaseDepth = ex().frames.size();
    bool pushed = pushFrame(funcId, args, ex().active, true);
    VMValue result = pushed ? runTop() : VMValue{};
    ex().runTopBaseDepth = savedBase;
    return result;
  }

  void invokeCtor(std::int32_t funcId, const std::vector<VMValue> &args) {
    std::size_t savedBase = ex().runTopBaseDepth;
    ex().runTopBaseDepth = ex().frames.size();
    if (pushFrame(funcId, args, ex().active, false)) {
      runTop();
    }
    ex().runTopBaseDepth = savedBase;
  }

  VMValue runTop() {
    std::size_t ip = 0;
    std::size_t boundFrame = static_cast<std::size_t>(-1);
    Frame *frame = nullptr;
    const Program *prog = nullptr;
    const FunctionInfo *info = nullptr;
    const std::vector<std::uint8_t> *code = nullptr;
    const std::vector<VMValue> *constants = nullptr;
    StackCache st;
    auto pushToCaller = [&](const VMValue &v) {
      Frame &caller = ex().frames.back();
      if (caller.stackSize >= caller.stack.size()) {
        caller.stack.push_back(v);
      } else {
        caller.stack[caller.stackSize] = v;
      }
      ++caller.stackSize;
    };
    VMValue returnedValue;
    bool doReturn = false;
    auto finishReturn = [&](const VMValue &result) {
      Program *returnTo = frame->returnActive;
      bool expects = frame->expectsResult;
      st.flush();
      recycleFrame();
      if (returnTo != nullptr) {
        ex().active = returnTo;
      }
      if (ex().frames.size() <= ex().runTopBaseDepth) {
        returnedValue = result;
        doReturn = true;
      } else if (expects) {
        pushToCaller(result);
      }
    };
    while (true) {
    dispatch_fetch:
      if (ex().jitFramesDirty || boundFrame != ex().frames.size() - 1) {
        ex().jitFramesDirty = false;
        frame = &ex().frames.back();
        st.bind(frame->stack, frame->stackSize);
        ip = frame->ip;
        boundFrame = ex().frames.size() - 1;
        prog = &program();
        info = &prog->functions[static_cast<std::size_t>(frame->funcId)];
        code = &info->code;
        constants = &ensureConstants(prog);
      }
      if (ip >= code->size()) {

        Program *returnTo = frame->returnActive;
        bool expects = frame->expectsResult;
        st.flush();
        recycleFrame();
        if (ex().frames.size() <= ex().runTopBaseDepth) {
          if (returnTo != nullptr) {
            ex().active = returnTo;
          }
          return VMValue{};
        }
        if (returnTo != nullptr) {
          ex().active = returnTo;
        }
        if (expects) {
          pushToCaller(VMValue{});
        }
        goto dispatch_fetch;
      }
      ByteReader r(*code, ip);
      Op op = static_cast<Op>(r.u8());
#ifdef LVM_PROFILE
      ++profileCounts[static_cast<std::size_t>(op)];
#endif
      frame->lastOp = static_cast<std::uint8_t>(op);
      static void *const dispatch[] = {
          &&op_PushConst,
          &&op_PushLocal,
          &&op_PushLocalRaw,
          &&op_StoreLocal,
          &&op_PushGlobal,
          &&op_StoreGlobal,
          &&op_Deref,
          &&op_StoreDeref,
          &&op_FieldLoad,
          &&op_FieldStore,
          &&op_IndexLoad,
          &&op_IndexStore,
          &&op_Bin,
          &&op_Un,
          &&op_Jmp,
          &&op_Jz,
          &&op_Jnz,
          &&op_Call,
          &&op_CallExt,
          &&op_AllocStruct,
          &&op_AddressOfLocal,
          &&op_MakeArray,
          &&op_ArraySize,
          &&op_ArrayPush,
          &&op_ArrayClear,
          &&op_CopyArray,
          &&op_ArrayPop,
          &&op_ArrayInsert,
          &&op_ArrayErase,
          &&op_ResolveLocal,
          &&op_Return,
          &&op_Pop,
          &&op_Dup,
          &&op_Malloc,
          &&op_Free,
          &&op_Print,
          &&op_Input,
          &&op_MakeFixedArray,
          &&op_Halt,
          &&op_NumCast,
          &&op_CallModule,
          &&op_PushModuleGlobal,
          &&op_StoreModuleGlobal,
          &&op_AddInt,
          &&op_SubInt,
          &&op_MulInt,
          &&op_DivInt,
          &&op_AddFloat,
          &&op_SubFloat,
          &&op_MulFloat,
          &&op_DivFloat,
          &&op_EqInt,
          &&op_NeInt,
          &&op_LtInt,
          &&op_LeInt,
          &&op_GtInt,
          &&op_GeInt,
          &&op_EqFloat,
          &&op_NeFloat,
          &&op_LtFloat,
          &&op_LeFloat,
          &&op_GtFloat,
          &&op_GeFloat,
          &&op_JmpS,
          &&op_JzS,
          &&op_JnzS,
          &&op_AddLocalConst,
          &&op_AddLocalLocal,
          &&op_AddLocalsReturn,
          &&op_ReturnLocal,
          &&op_ReturnConst,
          &&op_LtLocalConstJz,
          &&op_CallNative,
          &&op_NewStruct,
          &&op_IndexAddress,
          &&op_BindLocal,
          &&op_FunctionAddress,
          &&op_ModuleFunctionAddress,
          &&op_AddressOfData,
          &&op_StringAppend,
          &&op_Cast,
          &&op_ArrayCapacity,
          &&op_ArrayReserve,
          &&op_ArrayResize,
          &&op_CallVirt,
          &&op_FieldAddress,
          &&op_CloneValue,
          &&op_BitFieldLoad,
          &&op_BitFieldStore,
      };
      goto *dispatch[static_cast<std::size_t>(op)];
    op_PushConst: {
      std::int32_t index = r.i32();
      if (index < 0 || static_cast<std::size_t>(index) >= constants->size()) {
        st.push(VMValue{});
        goto dispatch_next;
      }
      VMValue constant = (*constants)[static_cast<std::size_t>(index)];

      if (constant.kind == ValueKind::Ptr && isFuncHandle(constant.i)) {
        constant.external = true;
      }
      st.push(constant);
      goto dispatch_next;
    }
    op_PushLocal: {
      std::int32_t index = r.i32();
      if (index < 0 ||
          static_cast<std::size_t>(index) >= frame->locals.size()) {
        st.push(VMValue{});
        goto dispatch_next;
      }

      VMValue lv = frame->locals[static_cast<std::size_t>(index)];
      st.push(lv);
      goto dispatch_next;
    }
    op_PushLocalRaw: {
      std::int32_t index = r.i32();
      if (index < 0 ||
          static_cast<std::size_t>(index) >= frame->locals.size()) {
        st.push(VMValue{});
      } else {
        st.push(frame->locals[static_cast<std::size_t>(index)]);
      }
      goto dispatch_next;
    }
    op_StoreLocal: {
      std::int32_t index = r.i32();
      VMValue v = materializeString(st.pop());
      if (index >= 0 &&
          static_cast<std::size_t>(index) < frame->locals.size()) {
        VMValue &slot = frame->locals[static_cast<std::size_t>(index)];
        if (slot.referenceSlot || slot.localRef) {
          writeReference(slot, v);
        } else {
          slot = std::move(v);
        }
      }
      goto dispatch_next;
    }
    op_StringAppend: {
      std::int32_t index = r.i32();
      const std::int64_t rhs = rawOf(st.pop());
      if (index >= 0 &&
          static_cast<std::size_t>(index) < frame->locals.size()) {
        appendStringSlot(frame->locals[static_cast<std::size_t>(index)], rhs);
      }
      goto dispatch_next;
    }
    op_BindLocal: {
      std::int32_t index = r.i32();
      VMValue v = st.pop();
      if (index >= 0 &&
          static_cast<std::size_t>(index) < frame->locals.size()) {
        frame->locals[static_cast<std::size_t>(index)] = materializeString(v);
      }
      goto dispatch_next;
    }
    op_PushGlobal: {
      std::int32_t index = r.i32();
      std::vector<VMValue> &slots = globalsOf(&program());
      if (index < 0 || static_cast<std::size_t>(index) >= slots.size()) {
        st.push(VMValue{});
      } else {
        st.push(slots[static_cast<std::size_t>(index)]);
      }
      goto dispatch_next;
    }
    op_StoreGlobal: {
      std::int32_t index = r.i32();
      std::vector<VMValue> &slots = globalsOf(&program());
      if (index >= 0 && static_cast<std::size_t>(index) < slots.size()) {
        slots[static_cast<std::size_t>(index)] = materializeString(st.pop());
      } else {
        st.pop();
      }
      goto dispatch_next;
    }
    op_Deref: {
      TypeRef t = readTypeOperand(r);
      VMValue ptr = st.pop();
      st.push(readTyped(ptr, t));
      goto dispatch_next;
    }
    op_StoreDeref: {
      TypeRef t = readTypeOperand(r);
      VMValue value = st.pop();
      VMValue ptr = st.pop();
      writeTyped(ptr, t, value);
      goto dispatch_next;
    }
    op_FieldLoad: {
      TypeRef t = readTypeOperand(r);
      std::uint32_t offset = r.u32();
      VMValue base = resolveLocal(st.pop());
      VMValue addr = offsetPointer(base, offset);
      if (isInlineAggregate(t)) {

        addr.kind = t.kind;
        addr.structId = t.structId;
        addr.fixedLength = t.kind == ValueKind::Array ? t.arrayLength : -1;
        if (t.element) {
          addr.element = t.element;
        }
        st.push(addr);
      } else {
        st.push(readTyped(addr, t));
      }
      goto dispatch_next;
    }
    op_FieldStore: {
      TypeRef t = readTypeOperand(r);
      std::uint32_t offset = r.u32();
      VMValue value = st.pop();
      VMValue base = resolveLocal(st.pop());
      VMValue addr = offsetPointer(base, offset);
      if (isInlineAggregate(t)) {
        VMValue src = resolveLocal(value);
        if (src.addr != 0) {
          copyInlineInto(src.addr, addr.addr, t);
        }
      } else {
        writeTyped(addr, t, value);
      }
      goto dispatch_next;
    }
    op_BitFieldLoad: {
      TypeRef t = readTypeOperand(r);
      std::uint32_t offset = r.u32();
      std::uint8_t bitOffset = r.u8();
      std::uint8_t bitWidth = r.u8();
      VMValue base = resolveLocal(st.pop());
      st.push(readBitfield(offsetPointer(base, offset).addr, t, bitOffset,
                           bitWidth));
      goto dispatch_next;
    }
    op_BitFieldStore: {
      TypeRef t = readTypeOperand(r);
      std::uint32_t offset = r.u32();
      std::uint8_t bitOffset = r.u8();
      std::uint8_t bitWidth = r.u8();
      VMValue value = st.pop();
      VMValue base = resolveLocal(st.pop());
      writeBitfield(offsetPointer(base, offset).addr, t, bitOffset, bitWidth,
                    toInt(value));
      goto dispatch_next;
    }
    op_FieldAddress: {
      std::uint32_t offset = r.u32();
      VMValue base = resolveLocal(st.pop());
      VMValue addr = offsetPointer(base, offset);
      addr.kind = ValueKind::Ptr;
      addr.structId = -1;
      addr.element = nullptr;
      addr.fixedLength = -1;
      st.push(addr);
      goto dispatch_next;
    }
    op_IndexLoad: {
      TypeRef t = readTypeOperand(r);
      VMValue index = st.pop();
      VMValue base = resolveLocal(st.pop());
      VMValue ptr;
      std::uint32_t elemSize = 8;
      bool inlineElem = false;
      if (base.kind == ValueKind::Array && base.fixedLength >= 0) {

        ptr = base;
        elemSize = vmCSizeOf(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
        inlineElem = isInlineAggregate(t);
      } else if (base.kind == ValueKind::Array) {
        ArrayHeader header = readArrayHeaderFast(base);
        ptr = arrayDataPointer(header);
        elemSize = header.elemSize;
      } else {
        if (base.kind == ValueKind::String && base.inlineStr) {
          std::int64_t i = toInt(index);
          std::uint8_t byte =
              (i >= 0 && static_cast<std::size_t>(i) < base.inlineLen)
                  ? static_cast<std::uint8_t>(
                        base.inlineData[static_cast<std::size_t>(i)])
                  : 0;
          st.push(VMValue::fromInt(byte, t.kind));
          goto dispatch_next;
        }
        ptr = base;
        elemSize = isInlineAggregate(t) ? vmCSizeOf(t) : vmTypeSize(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
        inlineElem = isInlineAggregate(t);
      }
      VMValue elem =
          offsetPointer(ptr, static_cast<std::size_t>(toInt(index)) * elemSize);
      if (inlineElem) {
        elem.kind = ValueKind::Ptr;
      }
      st.push(readTyped(elem, t));
      goto dispatch_next;
    }
    op_IndexAddress: {
      TypeRef t = readTypeOperand(r);
      VMValue index = st.pop();
      VMValue base = resolveLocal(st.pop());
      VMValue ptr;
      std::uint32_t elemSize = 8;
      if (base.kind == ValueKind::Array && base.fixedLength >= 0) {
        ptr = base;
        elemSize = vmCSizeOf(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
      } else if (base.kind == ValueKind::Array) {
        ArrayHeader header = readArrayHeaderFast(base);
        ptr = arrayDataPointer(header);
        elemSize = header.elemSize;
      } else if (base.kind == ValueKind::String) {
        base = materializeString(base);
        ptr = base;
        elemSize = 1;
      } else {
        ptr = base;
        elemSize = isInlineAggregate(t) ? vmCSizeOf(t) : vmTypeSize(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
      }
      VMValue address =
          offsetPointer(ptr, static_cast<std::size_t>(toInt(index)) * elemSize);
      VMValue ref = VMValue::fromReference(address, t.kind);
      ref.structId = t.structId;
      if (t.kind == ValueKind::Array && t.element) {
        ref.element = t.element;
      }
      if (t.kind == ValueKind::Array && t.arrayLength >= 0) {
        ref.fixedLength = t.arrayLength;
      }
      st.push(ref);
      goto dispatch_next;
    }
    op_IndexStore: {
      TypeRef t = readTypeOperand(r);
      VMValue value = st.pop();
      VMValue index = st.pop();
      VMValue base = resolveLocal(st.pop());
      VMValue ptr;
      std::uint32_t elemSize = 8;
      bool inlineElem = false;
      if (base.kind == ValueKind::Array && base.fixedLength >= 0) {
        ptr = base;
        elemSize = vmCSizeOf(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
        inlineElem = isInlineAggregate(t);
      } else if (base.kind == ValueKind::Array) {
        ArrayHeader header = readArrayHeaderFast(base);
        ptr = arrayDataPointer(header);
        elemSize = header.elemSize;
      } else {
        ptr = base;
        elemSize = isInlineAggregate(t) ? vmCSizeOf(t) : vmTypeSize(t);
        if (elemSize == 0) {
          elemSize = 1;
        }
        inlineElem = isInlineAggregate(t);
      }
      VMValue elem =
          offsetPointer(ptr, static_cast<std::size_t>(toInt(index)) * elemSize);
      if (inlineElem) {

        VMValue src = resolveLocal(value);
        if (src.addr != 0) {
          copyInlineInto(src.addr, elem.addr, t);
        }
      } else {
        writeTyped(elem, t, value);
      }
      goto dispatch_next;
    }
    op_Bin: {
      BinOp b = static_cast<BinOp>(r.u8());
      VMValue right = st.pop();
      VMValue left = st.pop();
      st.push(binary(b, left, right));
      goto dispatch_next;
    }
    op_AddInt: {
      VMValue rv = st.pop();
      VMValue lv = st.pop();
      if (lv.kind == ValueKind::Ptr || rv.kind == ValueKind::Ptr) {
        st.push(pointerAddValue(lv, rv, false));
      } else {
        st.push(VMValue::fromInt(toInt(lv) + toInt(rv)));
      }
      goto dispatch_next;
    }
    op_SubInt: {
      VMValue rv = st.pop();
      VMValue lv = st.pop();
      if (lv.kind == ValueKind::Ptr && rv.kind != ValueKind::Ptr) {
        st.push(pointerAddValue(lv, rv, true));
      } else {
        st.push(VMValue::fromInt(toInt(lv) - toInt(rv)));
      }
      goto dispatch_next;
    }
    op_MulInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left * right));
      goto dispatch_next;
    }
    op_DivInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(right == 0 ? 0 : left / right));
      goto dispatch_next;
    }
    op_AddFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromDouble(left + right));
      goto dispatch_next;
    }
    op_SubFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromDouble(left - right));
      goto dispatch_next;
    }
    op_MulFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromDouble(left * right));
      goto dispatch_next;
    }
    op_DivFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromDouble(left / right));
      goto dispatch_next;
    }
    op_EqInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left == right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_NeInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left != right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_LtInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left < right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_LeInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left <= right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_GtInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left > right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_GeInt: {
      std::int64_t right = toInt(st.pop());
      std::int64_t left = toInt(st.pop());
      st.push(VMValue::fromInt(left >= right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_EqFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left == right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_NeFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left != right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_LtFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left < right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_LeFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left <= right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_GtFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left > right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_GeFloat: {
      double right = toDouble(st.pop());
      double left = toDouble(st.pop());
      st.push(VMValue::fromInt(left >= right ? 1 : 0, ValueKind::Bool));
      goto dispatch_next;
    }
    op_Un: {
      UnOp u = static_cast<UnOp>(r.u8());
      VMValue v = st.pop();
      st.push(unary(u, v));
      goto dispatch_next;
    }
    op_Jmp: {
      std::int32_t offset = r.i32();
      ip =
          static_cast<std::size_t>(static_cast<std::int64_t>(r.pos()) + offset);
      goto dispatch_fetch;
    }
    op_Jz:
    op_Jnz: {
      std::int32_t offset = r.i32();
      bool value = truthy(st.pop());
      if ((op == Op::Jz && !value) || (op == Op::Jnz && value)) {
        ip = static_cast<std::size_t>(static_cast<std::int64_t>(r.pos()) +
                                      offset);
        goto dispatch_fetch;
      }
      goto dispatch_next;
    }
    op_JmpS: {
      std::uint8_t raw = r.u8();
      std::int8_t rel = 0;
      std::memcpy(&rel, &raw, 1);
      ip = static_cast<std::size_t>(static_cast<std::int64_t>(r.pos()) + rel);
      goto dispatch_fetch;
    }
    op_JzS:
    op_JnzS: {
      std::uint8_t raw = r.u8();
      std::int8_t rel = 0;
      std::memcpy(&rel, &raw, 1);
      bool value = truthy(st.pop());
      if ((op == Op::JzS && !value) || (op == Op::JnzS && value)) {
        ip = static_cast<std::size_t>(static_cast<std::int64_t>(r.pos()) + rel);
        goto dispatch_fetch;
      }
      goto dispatch_next;
    }
    op_AddLocalConst: {
      std::int32_t local = r.i32();
      std::int64_t imm = r.i64();
      if (local >= 0 &&
          static_cast<std::size_t>(local) < frame->locals.size()) {
        VMValue &slot = frame->locals[static_cast<std::size_t>(local)];
        if (slot.kind == ValueKind::Ptr) {
          slot = pointerAddValue(slot, VMValue::fromInt(imm), false);
        } else {
          slot = VMValue::fromInt(toInt(slot) + imm, slot.kind);
        }
      }
      goto dispatch_next;
    }
    op_AddLocalLocal: {
      std::int32_t a = r.i32();
      std::int32_t b = r.i32();
      std::int32_t d = r.i32();
      if (a >= 0 && b >= 0 && d >= 0 &&
          static_cast<std::size_t>(a) < frame->locals.size() &&
          static_cast<std::size_t>(b) < frame->locals.size() &&
          static_cast<std::size_t>(d) < frame->locals.size()) {
        const VMValue &va = frame->locals[static_cast<std::size_t>(a)];
        const VMValue &vb = frame->locals[static_cast<std::size_t>(b)];
        if (va.kind == ValueKind::Ptr || vb.kind == ValueKind::Ptr) {
          frame->locals[static_cast<std::size_t>(d)] =
              pointerAddValue(va, vb, false);
        } else {
          frame->locals[static_cast<std::size_t>(d)] =
              VMValue::fromInt(toInt(va) + toInt(vb), va.kind);
        }
      }
      goto dispatch_next;
    }
    op_AddLocalsReturn: {
      std::int32_t a = r.i32();
      std::int32_t b = r.i32();
      VMValue result;
      if (a >= 0 && b >= 0 &&
          static_cast<std::size_t>(a) < frame->locals.size() &&
          static_cast<std::size_t>(b) < frame->locals.size()) {
        const VMValue &va = frame->locals[static_cast<std::size_t>(a)];
        const VMValue &vb = frame->locals[static_cast<std::size_t>(b)];
        if (va.kind == ValueKind::Ptr || vb.kind == ValueKind::Ptr) {
          result = pointerAddValue(va, vb, false);
        } else {
          result = VMValue::fromInt(toInt(va) + toInt(vb), va.kind);
        }
      }
      finishReturn(result);
      if (doReturn) {
        return returnedValue;
      }
      goto dispatch_fetch;
    }
    op_ReturnLocal: {
      std::int32_t local = r.i32();
      VMValue result;
      if (local >= 0 &&
          static_cast<std::size_t>(local) < frame->locals.size()) {
        result = frame->locals[static_cast<std::size_t>(local)];
      }
      finishReturn(result);
      if (doReturn) {
        return returnedValue;
      }
      goto dispatch_fetch;
    }
    op_ReturnConst: {
      std::int64_t imm = r.i64();
      finishReturn(VMValue::fromInt(imm));
      if (doReturn) {
        return returnedValue;
      }
      goto dispatch_fetch;
    }
    op_LtLocalConstJz: {
      std::int32_t local = r.i32();
      std::int64_t imm = r.i64();
      std::int32_t target = r.i32();
      bool less = false;
      if (local >= 0 &&
          static_cast<std::size_t>(local) < frame->locals.size()) {
        less = toInt(frame->locals[static_cast<std::size_t>(local)]) < imm;
      }
      if (!less) {
        ip = static_cast<std::size_t>(target);
        goto dispatch_fetch;
      }
      goto dispatch_next;
    }
    op_Call: {
      std::int32_t fid = r.i32();
      std::uint8_t argc = r.u8();
      ip = r.pos();
      bool expects =
          fid >= 0 && static_cast<std::size_t>(fid) < prog->functions.size() &&
          prog->functions[static_cast<std::size_t>(fid)].sig.ret.kind !=
              ValueKind::Void;
      lumen::jit::Fn jitFn = nullptr;
      if (fid >= 0) {
        noteCall(prog, fid);
        auto jit = jitFns.find(prog);
        if (jit != jitFns.end() &&
            static_cast<std::size_t>(fid) < jit->second.size()) {
          jitFn = jit->second[static_cast<std::size_t>(fid)];
        }
      }
      if (jitFn != nullptr) {
        std::int64_t args[16];
        for (std::size_t k = argc; k-- > 0;) {
          args[k] = rawOf(st.pop());
        }

        st.flush();
        frame->ip = ip;
        std::int64_t jr = jitFn(args, this);

        const TypeRef &rt =
            prog->functions[static_cast<std::size_t>(fid)].sig.ret;
        VMValue rv;
        if (rt.kind != ValueKind::Void) {
          rv = valueFromRaw(rt, jr);
        }
        st.push(rv);
        goto dispatch_next;
      }

      frame->ip = ip;
      if (!pushFrameFromStack(fid, argc, st, ex().active, expects)) {
        st.push(VMValue{});
        goto dispatch_next;
      }
      goto dispatch_fetch;
    }
    op_CallVirt: {
      std::int32_t slot = r.i32();
      std::uint8_t argc = r.u8();
      ip = r.pos();
      st.flush();

      VMValue self = frame->stackSize >= argc
                         ? frame->stack[frame->stackSize - argc]
                         : VMValue{};
      std::size_t selfAddr = resolveLocal(self).addr;
      std::int64_t vtId = 0;
      if (selfAddr != 0 && isPoolAddr(selfAddr)) {
        vtId = read<std::int64_t>(selfAddr);
      }
      Program *targetProg = const_cast<Program *>(prog);
      std::int32_t fid = -1;
      auto vit = vtableRegistry.find(vtId);
      if (vit != vtableRegistry.end() && slot >= 0 &&
          static_cast<std::size_t>(slot) < vit->second.fids.size()) {
        targetProg = const_cast<Program *>(vit->second.program);
        fid = vit->second.fids[static_cast<std::size_t>(slot)];
      }
      bool expects =
          fid >= 0 &&
          static_cast<std::size_t>(fid) < targetProg->functions.size() &&
          targetProg->functions[static_cast<std::size_t>(fid)].sig.ret.kind !=
              ValueKind::Void;
      Program *callerActive = ex().active;
      frame->ip = ip;
      if (fid >= 0) {
        noteCall(targetProg, fid);
        ex().active = targetProg;
        if (!pushFrameFromStack(fid, argc, st, callerActive, expects)) {
          ex().active = callerActive;
          if (expects) {
            st.push(VMValue{});
          }
          goto dispatch_next;
        }
        goto dispatch_fetch;
      }
      if (expects) {
        st.push(VMValue{});
      }
      goto dispatch_next;
    }
    op_CallExt: {
      std::string name = r.str();
      std::uint8_t argc = r.u8();
      TypeRef ret = readTypeOperand(r);
      ip = r.pos();
      std::vector<VMValue> args(argc);
      for (int i = static_cast<int>(argc) - 1; i >= 0; --i) {
        args[static_cast<std::size_t>(i)] = st.pop();
      }
      VMValue result = callExternal(name, args, ret);
      if (ret.kind != ValueKind::Void) {
        st.push(result);
      }
      goto dispatch_next;
    }
    op_CallModule: {
      std::string module = r.str();
      std::string symbol = r.str();
      std::uint8_t argc = r.u8();
      TypeRef ret = readTypeOperand(r);
      ip = r.pos();
      std::int32_t fid = moduleFunctionId(module, symbol);
      bool expects = ret.kind != ValueKind::Void;
      Program *callerActive = ex().active;
      frame->ip = ip;
      if (fid >= 0) {
        noteCall(&modules[module], fid);
        ex().active = &modules[module];
        if (!pushFrameFromStack(fid, argc, st, callerActive, expects)) {
          ex().active = callerActive;
          if (expects) {
            st.push(VMValue{});
          }
          goto dispatch_next;
        }
        goto dispatch_fetch;
      }

      if (libraries.count(module) != 0) {
        std::vector<VMValue> margs(argc);
        for (int i = static_cast<int>(argc) - 1; i >= 0; --i) {
          margs[static_cast<std::size_t>(i)] = st.pop();
        }
        VMValue result = callExternal(symbol, margs, ret);
        if (expects) {
          st.push(result);
        }
        goto dispatch_next;
      }
      if (expects) {
        st.push(VMValue{});
      }
      goto dispatch_next;
    }
    op_FunctionAddress: {
      std::int32_t fid = r.i32();
      std::uint8_t conv = r.u8();
      void *tramp =
          functionTrampoline(prog, fid,
                             conv != 0 ? lumen::NativeSig::CallConv::StdCall
                                       : lumen::NativeSig::CallConv::Cdecl);
      VMValue v;
      v.kind = ValueKind::Ptr;
      v.i = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(tramp));
      v.external = tramp != nullptr;
      st.push(v);
      goto dispatch_next;
    }
    op_ModuleFunctionAddress: {
      std::string module = r.str();
      std::string symbol = r.str();
      std::uint8_t conv = r.u8();
      void *tramp = moduleFunctionTrampoline(
          module, symbol,
          conv != 0 ? lumen::NativeSig::CallConv::StdCall
                    : lumen::NativeSig::CallConv::Cdecl);
      VMValue v;
      v.kind = ValueKind::Ptr;
      v.i = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(tramp));
      v.external = tramp != nullptr;
      st.push(v);
      goto dispatch_next;
    }
    op_CallNative: {
      std::int32_t sigIdx = r.i32();
      ip = r.pos();
      const lumen::NativeSig *sig = nullptr;
      if (sigIdx >= 0 &&
          static_cast<std::size_t>(sigIdx) < prog->nativeSigs.size()) {
        sig = &prog->nativeSigs[static_cast<std::size_t>(sigIdx)];
      }
      std::size_t argc = sig != nullptr ? sig->params.size() : 0;
      std::int64_t args[16];
      std::vector<std::int64_t> argsExt;
      const std::int64_t *argPtr = args;
      VMValue vals[16];
      std::vector<VMValue> valsExt;
      if (argc > 16) {
        valsExt.resize(argc);
      }
      VMValue *values = argc <= 16 ? vals : valsExt.data();
      for (std::size_t i = argc; i-- > 0;) {
        values[i] = st.pop();
      }
      std::vector<std::string> nativeStrings;
      nativeStrings.reserve(argc);
      auto prepareArg = [&](std::size_t i, const VMValue &v) -> std::int64_t {
        if (v.localRef && v.frameIndex == kGlobalRefFrame) {
          VMValue *slot = globalRefSlot(v);
          if (slot != nullptr) {

            return reinterpret_cast<std::int64_t>(&slot->i);
          }
        }
        if (v.localRef && v.frameIndex >= 0 && v.localIndex >= 0 &&
            static_cast<std::size_t>(v.frameIndex) < ex().frames.size()) {
          Frame &fr = ex().frames[static_cast<std::size_t>(v.frameIndex)];
          if (static_cast<std::size_t>(v.localIndex) < fr.locals.size()) {

            return reinterpret_cast<std::int64_t>(
                &fr.locals[static_cast<std::size_t>(v.localIndex)].i);
          }
        }
        std::int64_t raw = rawOf(v);
        if (sig != nullptr && i < sig->params.size()) {
          const TypeRef &pt = sig->params[i];
          if (pt.kind == ValueKind::String || pt.kind == ValueKind::Ptr ||
              pt.kind == ValueKind::Struct) {
            return cArgValue(raw, pt);
          }
        }
        return raw;
      };
      if (argc <= 16) {
        for (std::size_t i = 0; i < argc; ++i) {
          args[i] = prepareArg(i, values[i]);
        }
      } else {
        argsExt.assign(argc, 0);
        argPtr = argsExt.data();
        for (std::size_t i = 0; i < argc; ++i) {
          argsExt[i] = prepareArg(i, values[i]);
        }
      }
      std::int64_t handle = rawOf(st.pop());
      std::int64_t rv =
          sig != nullptr
              ? Impl::jitCallNativeRaw(this, prog, sigIdx, handle, argPtr)
              : 0;

      for (std::size_t i = 0; i < argc; ++i) {
        const VMValue &av = values[i];
        if (!av.localRef) {
          continue;
        }
        VMValue *slotPtr = nullptr;
        if (av.frameIndex == kGlobalRefFrame) {
          slotPtr = globalRefSlot(av);
          if (slotPtr == nullptr) {
            continue;
          }
        } else {
          if (av.frameIndex < 0 || av.localIndex < 0 ||
              static_cast<std::size_t>(av.frameIndex) >= ex().frames.size()) {
            continue;
          }
          Frame &fr = ex().frames[static_cast<std::size_t>(av.frameIndex)];
          if (static_cast<std::size_t>(av.localIndex) >= fr.locals.size()) {
            continue;
          }
          slotPtr = &fr.locals[static_cast<std::size_t>(av.localIndex)];
        }
        VMValue &slot = *slotPtr;
        if (slot.kind == ValueKind::Ptr && slot.addr != 0 &&
            !isPoolAddr(slot.addr)) {
          slot.external = true;
        }
      }
      if (sig == nullptr || sig->ret.kind == ValueKind::Void) {
        goto dispatch_next;
      }
      st.push(valueFromRaw(sig->ret, rv));
      goto dispatch_next;
    }
    op_PushModuleGlobal:
    op_StoreModuleGlobal: {
      std::string module = r.str();
      std::string symbol = r.str();
      TypeRef type = readTypeOperand(r);
      ip = r.pos();
      auto it = modules.find(module);
      if (it != modules.end()) {
        std::int32_t gi = moduleGlobalIndex(it->second, symbol);
        std::vector<VMValue> &slots = globalsOf(&it->second);
        if (op == Op::PushModuleGlobal) {
          st.push(gi >= 0 ? slots[static_cast<std::size_t>(gi)] : VMValue{});
        } else {
          VMValue v = st.pop();
          if (gi >= 0) {
            slots[static_cast<std::size_t>(gi)] = v;
          }
        }
      } else if (isLibraryDataSymbol(module, symbol)) {
        if (op == Op::StoreModuleGlobal) {
          storeLibraryData(module, symbol, type, st.pop());
        } else {
          st.push(libraryDataValue(module, symbol, type));
        }
      } else if (op == Op::StoreModuleGlobal) {
        st.pop();
      } else {
        st.push(VMValue{});
      }
      goto dispatch_next;
    }
    op_NewStruct: {
      std::int32_t sid = r.i32();
      ip = r.pos();
      std::size_t addr = allocStruct(sid);
      st.push(VMValue::fromAddr(addr, ValueKind::Ptr, sid));
      goto dispatch_next;
    }
    op_AllocStruct: {
      std::int32_t sid = r.i32();
      ip = r.pos();
      std::size_t addr = allocStruct(sid);
      VMValue value = VMValue::fromAddr(addr, ValueKind::Struct, sid);
      st.push(value);
      goto dispatch_fetch;
    }
    op_AddressOfLocal: {
      std::int32_t local = r.i32();
      if (local < 0) {

        st.push(VMValue::fromLocal(kGlobalRefFrame, ~local));
      } else {
        st.push(VMValue::fromLocal(
            static_cast<std::int32_t>(ex().frames.size() - 1), local));
      }
      goto dispatch_next;
    }
    op_AddressOfData: {

      std::int32_t local = r.i32();
      VMValue slot = frame->locals[static_cast<std::size_t>(local)];
      if (slot.localRef) {
        slot = resolveLocal(slot);
      }
      if (slot.kind == ValueKind::String && slot.inlineStr) {
        slot = materializeString(slot);
      }
      st.push(VMValue::fromAddr(slot.addr, ValueKind::Ptr, slot.structId));
      goto dispatch_next;
    }
    op_MakeFixedArray: {
      std::uint8_t count = r.u8();
      TypeRef element = readTypeOperand(r);
      std::size_t data = allocInlineFixedArray(count, element);
      VMValue value = VMValue::fromAddr(data, ValueKind::Array);
      value.element = std::make_shared<TypeRef>(element);
      value.fixedLength = count;
      st.push(value);
      goto dispatch_next;
    }
    op_MakeArray: {
      std::uint8_t count = r.u8();
      TypeRef element = readTypeOperand(r);
      std::vector<VMValue> values(count);
      for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
        values[static_cast<std::size_t>(i)] = st.pop();
      }
      std::uint32_t elemSize = vmTypeSize(element);
      std::size_t bytes = static_cast<std::size_t>(count) * elemSize;
      std::size_t data = allocate(bytes == 0 ? 1 : bytes);
      for (std::size_t i = 0; i < values.size(); ++i) {
        VMValue slot = VMValue::fromAddr(data + i * elemSize, ValueKind::Ptr);
        writeTyped(slot, element, values[i]);
      }
      std::size_t headerAddr = allocate(sizeof(ArrayHeader));
      ArrayHeader header;
      header.data = reinterpret_cast<void *>(data);
      header.size = count;
      header.capacity = count;
      header.elemSize = elemSize;
      write<ArrayHeader>(headerAddr, header);
      VMValue value = VMValue::fromAddr(headerAddr, ValueKind::Array);
      value.element = std::make_shared<TypeRef>(element);
      st.push(value);
      goto dispatch_next;
    }
    op_ArraySize: {
      VMValue base = resolveLocal(st.pop());
      if (base.kind == ValueKind::String) {
        st.push(VMValue::fromInt(static_cast<std::int64_t>(stringLength(base)),
                                 ValueKind::Int));
        goto dispatch_next;
      }
      if (base.kind == ValueKind::Ptr && base.element &&
          base.element->kind == ValueKind::WChar) {
        st.push(VMValue::fromInt(
            static_cast<std::int64_t>(wideStringLength(base)), ValueKind::Int));
        goto dispatch_next;
      }
      if (base.kind == ValueKind::Array && base.fixedLength >= 0) {
        st.push(VMValue::fromInt(base.fixedLength, ValueKind::Int));
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(base);
      st.push(VMValue::fromInt(static_cast<std::int64_t>(header.size),
                               ValueKind::Int));
      goto dispatch_next;
    }
    op_ArrayPush: {
      TypeRef element = readTypeOperand(r);
      VMValue value = st.pop();
      VMValue array = resolveLocal(st.pop());
      ArrayHeader header = readArrayHeaderFast(array);
      std::uint32_t elemSize = vmTypeSize(element);
      if (elemSize == 0) {
        elemSize = 1;
      }
      if (header.capacity <= header.size || header.data == nullptr) {
        std::uint64_t newCapacity =
            header.capacity == 0 ? 4 : header.capacity * 2;
        std::size_t newData =
            allocate(static_cast<std::size_t>(newCapacity * elemSize));
        if (header.data != nullptr && header.size > 0 && header.elemSize > 0) {
          std::vector<unsigned char> buffer(
              static_cast<std::size_t>(header.size * header.elemSize));
          readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                    buffer.size());
          writeBytes(newData, buffer.data(), buffer.size());
        }
        header.data = reinterpret_cast<void *>(newData);
        header.capacity = newCapacity;
        header.elemSize = elemSize;
      }
      std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data) +
                             static_cast<std::size_t>(header.size) * elemSize;
      VMValue slot = VMValue::fromAddr(dataAddr, ValueKind::Ptr);
      writeTyped(slot, element, value);
      ++header.size;
      if (array.addr != 0) {
        write<ArrayHeader>(array.addr, header);
      }
      goto dispatch_next;
    }
    op_ArrayClear: {
      VMValue array = resolveLocal(st.pop());
      ArrayHeader header = readArrayHeaderFast(array);
      header.size = 0;
      if (array.addr != 0) {
        write<ArrayHeader>(array.addr, header);
      }
      goto dispatch_next;
    }
    op_CopyArray: {
      VMValue src = resolveLocal(st.pop());
      if (src.kind != ValueKind::Array) {
        st.push(src);
        goto dispatch_next;
      }
      if (src.fixedLength >= 0) {
        TypeRef fixed = TypeRef::arrayOf(
            src.element ? *src.element : TypeRef(ValueKind::Void));
        fixed.arrayLength = src.fixedLength;
        VMValue out =
            VMValue::fromAddr(cloneInline(src.addr, fixed), ValueKind::Array);
        out.element = src.element;
        out.fixedLength = src.fixedLength;
        st.push(out);
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(src);
      std::size_t copyBytes =
          static_cast<std::size_t>(header.size) * header.elemSize;
      std::size_t data = allocate(copyBytes > 0 ? copyBytes : 1);
      if (copyBytes > 0 && header.data != nullptr) {
        std::vector<unsigned char> buffer(copyBytes);
        readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                  copyBytes);
        writeBytes(data, buffer.data(), copyBytes);
      }
      std::size_t headerAddr = allocate(sizeof(ArrayHeader));
      ArrayHeader out;
      out.data = reinterpret_cast<void *>(data);
      out.size = header.size;
      out.capacity = header.size;
      out.elemSize = header.elemSize;
      out.external = 0;
      write<ArrayHeader>(headerAddr, out);
      VMValue value = VMValue::fromAddr(headerAddr, ValueKind::Array);
      value.element = src.element;
      st.push(value);
      goto dispatch_next;
    }
    op_CloneValue: {
      TypeRef t = readTypeOperand(r);
      st.push(cloneValue(st.pop(), t));
      goto dispatch_next;
    }
    op_ArrayPop: {
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array) {
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      if (header.size > 0) {
        --header.size;
        if (array.addr != 0) {
          write<ArrayHeader>(array.addr, header);
        }
      }
      goto dispatch_next;
    }
    op_ArrayInsert: {
      TypeRef element = readTypeOperand(r);
      VMValue value = st.pop();
      VMValue indexVal = st.pop();
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array) {
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      std::uint32_t elemSize = vmTypeSize(element);
      if (elemSize == 0) {
        elemSize = 1;
      }
      std::int64_t idx = toInt(indexVal);
      if (idx < 0) {
        idx = 0;
      }
      if (idx > static_cast<std::int64_t>(header.size)) {
        idx = header.size;
      }
      if (header.capacity <= header.size || header.data == nullptr) {
        std::uint64_t newCapacity =
            header.capacity == 0 ? 4 : header.capacity * 2;
        std::size_t newData =
            allocate(static_cast<std::size_t>(newCapacity * elemSize));
        if (header.data != nullptr && header.size > 0 && header.elemSize > 0) {
          std::vector<unsigned char> buffer(
              static_cast<std::size_t>(header.size * header.elemSize));
          readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                    buffer.size());
          writeBytes(newData, buffer.data(), buffer.size());
        }
        header.data = reinterpret_cast<void *>(newData);
        header.capacity = newCapacity;
        header.elemSize = elemSize;
      }
      std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data);
      if (header.size > static_cast<std::uint64_t>(idx)) {
        std::size_t bytes = static_cast<std::size_t>(
                                header.size - static_cast<std::uint64_t>(idx)) *
                            elemSize;
        std::vector<unsigned char> buffer(bytes);
        readBytes(dataAddr + static_cast<std::size_t>(idx) * elemSize,
                  buffer.data(), bytes);
        writeBytes(dataAddr + (static_cast<std::size_t>(idx) + 1) * elemSize,
                   buffer.data(), bytes);
      }
      VMValue slot = VMValue::fromAddr(
          dataAddr + static_cast<std::size_t>(idx) * elemSize, ValueKind::Ptr);
      writeTyped(slot, element, value);
      ++header.size;
      if (array.addr != 0) {
        write<ArrayHeader>(array.addr, header);
      }
      goto dispatch_next;
    }
    op_ArrayErase: {
      VMValue countVal = st.pop();
      VMValue indexVal = st.pop();
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array) {
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      std::int64_t idx = toInt(indexVal);
      std::int64_t count = toInt(countVal);
      if (idx < 0) {
        idx = 0;
      }
      if (count < 1) {
        count = 1;
      }
      if (idx >= static_cast<std::int64_t>(header.size)) {
        goto dispatch_next;
      }
      std::int64_t end = idx + count;
      if (end > static_cast<std::int64_t>(header.size)) {
        end = header.size;
      }
      std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
      std::size_t dataAddr = reinterpret_cast<std::size_t>(header.data);
      std::int64_t tail = static_cast<std::int64_t>(header.size) - end;
      if (tail > 0 && header.data != nullptr) {
        std::size_t bytes = static_cast<std::size_t>(tail) * elemSize;
        std::vector<unsigned char> buffer(bytes);
        readBytes(dataAddr + static_cast<std::size_t>(end) * elemSize,
                  buffer.data(), bytes);
        writeBytes(dataAddr + static_cast<std::size_t>(idx) * elemSize,
                   buffer.data(), bytes);
      }
      header.size -= static_cast<std::uint64_t>(end - idx);
      if (array.addr != 0) {
        write<ArrayHeader>(array.addr, header);
      }
      goto dispatch_next;
    }
    op_ArrayCapacity: {
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array) {
        st.push(VMValue::fromInt(0));
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      st.push(VMValue::fromInt(static_cast<std::int64_t>(header.capacity)));
      goto dispatch_next;
    }
    op_ArrayReserve: {
      VMValue countVal = st.pop();
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array || array.addr == 0) {
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      std::int64_t n = toInt(countVal);
      if (n < 0) {
        n = 0;
      }
      std::uint64_t want = static_cast<std::uint64_t>(n);
      if (want > header.capacity) {
        std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
        std::size_t newData =
            allocate(static_cast<std::size_t>(want * elemSize));
        if (header.data != nullptr && header.size > 0) {
          std::size_t bytes = static_cast<std::size_t>(header.size * elemSize);
          std::vector<unsigned char> buffer(bytes);
          readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                    bytes);
          writeBytes(newData, buffer.data(), bytes);
        }
        header.data = reinterpret_cast<void *>(newData);
        header.capacity = want;
        header.elemSize = elemSize;
        write<ArrayHeader>(array.addr, header);
      }
      goto dispatch_next;
    }
    op_ArrayResize: {
      VMValue countVal = st.pop();
      VMValue array = resolveLocal(st.pop());
      if (array.kind != ValueKind::Array || array.addr == 0) {
        goto dispatch_next;
      }
      ArrayHeader header = readArrayHeaderFast(array);
      std::int64_t n = toInt(countVal);
      if (n < 0) {
        n = 0;
      }
      std::uint64_t want = static_cast<std::uint64_t>(n);
      std::uint32_t elemSize = header.elemSize > 0 ? header.elemSize : 1;
      if (want > header.capacity) {
        std::uint64_t newCap = header.capacity == 0 ? 4 : header.capacity;
        while (newCap < want) {
          newCap *= 2;
        }
        std::size_t newData =
            allocate(static_cast<std::size_t>(newCap * elemSize));
        if (header.data != nullptr && header.size > 0) {
          std::size_t bytes = static_cast<std::size_t>(header.size * elemSize);
          std::vector<unsigned char> buffer(bytes);
          readBytes(reinterpret_cast<std::size_t>(header.data), buffer.data(),
                    bytes);
          writeBytes(newData, buffer.data(), bytes);
        }
        header.data = reinterpret_cast<void *>(newData);
        header.capacity = newCap;
        header.elemSize = elemSize;
      }
      if (want > header.size) {
        std::size_t from = static_cast<std::size_t>(header.size * elemSize);
        std::size_t bytes =
            static_cast<std::size_t>((want - header.size) * elemSize);
        std::vector<unsigned char> zeros(bytes, 0);
        writeBytes(reinterpret_cast<std::size_t>(header.data) + from,
                   zeros.data(), bytes);
      }
      header.size = want;
      write<ArrayHeader>(array.addr, header);
      goto dispatch_next;
    }
    op_ResolveLocal: {

      st.push(resolveLocal(st.pop()));
      goto dispatch_next;
    }
    op_Return: {
      std::uint8_t hasValue = r.u8();
      VMValue result = hasValue != 0 ? st.pop() : VMValue{};
      Program *returnTo = frame->returnActive;
      bool expects = frame->expectsResult;
      st.flush();
      recycleFrame();
      if (ex().frames.size() <= ex().runTopBaseDepth) {
        if (returnTo != nullptr) {
          ex().active = returnTo;
        }
        return result;
      }

      if (returnTo != nullptr) {
        ex().active = returnTo;
      }
      if (expects) {
        pushToCaller(result);
      }
      goto dispatch_fetch;
    }
    op_Pop:
      st.pop();
      goto dispatch_next;
    op_Dup: {

      VMValue v = st.pop();
      st.push(v);
      st.push(v);
      goto dispatch_next;
    }
    op_Malloc: {
      VMValue size = st.pop();
      st.push(callExternal("malloc", {size}, TypeRef(ValueKind::Ptr)));
      goto dispatch_next;
    }
    op_Free:
      callExternal("free", {st.pop()}, TypeRef(ValueKind::Void));
      goto dispatch_next;
    op_Print: {
      std::uint8_t count = r.u8();
      std::uint8_t newline = r.u8();
      std::vector<std::uint8_t> codes(count);
      for (std::uint8_t i = 0; i < count; ++i) {
        codes[i] = r.u8();
      }
      std::vector<std::string> values(count);
      for (int i = static_cast<int>(count) - 1; i >= 0; --i) {
        values[static_cast<std::size_t>(i)] =
            printValueToString(st.pop(), codes[static_cast<std::size_t>(i)]);
      }
      std::vector<std::vector<unsigned char>> buffers;
      std::vector<void *> argv;
      buffers.reserve(values.size());
      argv.reserve(values.size());

      std::deque<std::string> stringArgs(values.begin(), values.end());
      for (std::size_t i = 0; i < stringArgs.size(); ++i) {
        void *s = static_cast<void *>(&stringArgs[i]);
        constexpr std::size_t pointerSize = sizeof(void *);
        std::vector<unsigned char> buffer(pointerSize);
        std::memcpy(buffer.data(), &s, pointerSize);
        buffers.push_back(std::move(buffer));
        argv.push_back(buffers.back().data());
      }
      static char *printArgTypes[] = {const_cast<char *>("string"), nullptr};
      LibraryFunction fn =
          findLibraryFunction(newline != 0 ? "println" : "print");
      if (fn != nullptr) {
        fn(static_cast<void *>(owner), static_cast<int>(argv.size()),
           argv.empty() ? nullptr : argv.data(), printArgTypes);
      }
      goto dispatch_next;
    }
    op_Input: {
      std::uint8_t hasPrompt = r.u8();
      std::vector<VMValue> args;
      if (hasPrompt != 0) {
        args.push_back(st.pop());
      }
      st.push(callExternal("input", args, TypeRef(ValueKind::String)));
      goto dispatch_next;
    }
    op_NumCast: {
      TypeRef t = readTypeOperand(r);
      VMValue v = st.pop();

      st.push(coerceTo(v, t));
      goto dispatch_next;
    }
    op_Cast: {
      TypeRef t = readTypeOperand(r);
      VMValue v = st.pop();
      if (v.localRef) {
        if (t.kind == ValueKind::Ptr || t.kind == ValueKind::Struct ||
            t.kind == ValueKind::Array || isIntegerKind(t.kind)) {
          v = VMValue::fromAddr(localRefAddress(v), ValueKind::Ptr, -1, true);
        } else {
          v = resolveLocal(v);
        }
      }
      if (isIntegerKind(v.kind) &&
          (t.kind == ValueKind::Ptr || t.kind == ValueKind::Struct ||
           t.kind == ValueKind::Array)) {
        v = VMValue::fromAddr(v.addr, t.kind, t.structId, true);
      }
      st.push(coerceTo(v, t));
      goto dispatch_next;
    }
    op_Halt:
      st.flush();
      recycleFrame();
      return VMValue{};
    dispatch_next:
      ip = r.pos();
    }
    return VMValue{};
  }

  std::int32_t findFunction(const std::string &name,
                            const std::string &reType) const {
    auto it = program().globalFunctions.find(name);
    if (it == program().globalFunctions.end() || it->second.empty()) {
      return -1;
    }
    if (reType.empty()) {
      return it->second.front();
    }
    std::string wanted;
    for (char c : reType) {
      if (!std::isspace(static_cast<unsigned char>(c))) {
        wanted += c;
      }
    }
    for (std::int32_t id : it->second) {
      const FunctionInfo &f = program().functions[static_cast<std::size_t>(id)];
      std::string actual;
      for (char c : typeName(f.sig.ret)) {
        if (!std::isspace(static_cast<unsigned char>(c))) {
          actual += c;
        }
      }
      if (actual == wanted ||
          (wanted == "struct" && f.sig.ret.kind == ValueKind::Struct)) {
        return id;
      }
    }
    return -1;
  }

  std::vector<VMValue> hostArgs(const FunctionInfo &info,
                                const std::vector<void *> &args) {
    std::vector<VMValue> result;
    result.reserve(info.paramCount);
    std::size_t index = 0;
    if (info.structId >= 0) {
      void *p = index < args.size() ? args[index] : nullptr;
      if (index < args.size()) {
        ++index;
      }
      result.push_back(
          VMValue::fromHostPointer(p, ValueKind::Struct, info.structId));
    }
    for (const TypeRef &t : info.sig.params) {
      VMValue v;
      void *p = index < args.size() ? args[index] : nullptr;
      if (index < args.size()) {
        ++index;
      }
      TypeRef storage = t;
      if (storage.reference) {

        TypeRef asPtr(ValueKind::Ptr);
        asPtr.structId = storage.structId;
        asPtr.element = storage.element;
        storage = asPtr;
      }
      switch (storage.kind) {
      case ValueKind::Byte:
      case ValueKind::Bool:
        v = VMValue::fromInt(p ? *reinterpret_cast<std::uint8_t *>(p) : 0,
                             storage.kind);
        break;
      case ValueKind::Short:
        v = VMValue::fromInt(p ? *reinterpret_cast<std::int16_t *>(p) : 0,
                             storage.kind);
        break;
      case ValueKind::Int:
        v = VMValue::fromInt(p ? *reinterpret_cast<std::int32_t *>(p) : 0,
                             storage.kind);
        break;
      case ValueKind::Long:
        v = VMValue::fromInt(p ? *reinterpret_cast<std::int64_t *>(p) : 0,
                             storage.kind);
        break;
      case ValueKind::Float:
        v = VMValue::fromDouble(p ? *reinterpret_cast<float *>(p) : 0.0,
                                ValueKind::Float);
        break;
      case ValueKind::Double:
        v = VMValue::fromDouble(p ? *reinterpret_cast<double *>(p) : 0.0,
                                ValueKind::Double);
        break;
      case ValueKind::String: {
        const char *text = "";
        if (p != nullptr) {
          text = *reinterpret_cast<const char **>(p);
        }
        v = VMValue::fromAddr(makeString(text != nullptr ? text : ""),
                              ValueKind::String);
        break;
      }
      case ValueKind::Ptr:
        v = VMValue::fromHostPointer(p, ValueKind::Ptr, storage.structId);
        break;
      case ValueKind::Struct:
        v = VMValue::fromHostPointer(p, ValueKind::Struct, storage.structId);
        break;
      case ValueKind::Array: {
        if (t.arrayLength >= 0) {

          v = VMValue::fromHostPointer(p, ValueKind::Array);
          v.element = t.element;
          v.fixedLength = t.arrayLength;
          break;
        }

        ArrayHeader header{};
        if (p != nullptr) {
          const VectorMirror *mirror = static_cast<const VectorMirror *>(p);
          std::uint32_t es = t.element ? vmTypeSize(*t.element) : 0;
          if (es == 0) {
            es = 1;
          }
          std::size_t bytes =
              (mirror->end && mirror->begin)
                  ? (reinterpret_cast<std::uint8_t *>(mirror->end) -
                     reinterpret_cast<std::uint8_t *>(mirror->begin))
                  : 0;
          std::size_t data = allocate(bytes == 0 ? 1 : bytes);
          if (bytes > 0 && mirror->begin != nullptr) {
            writeBytes(data, static_cast<const unsigned char *>(mirror->begin),
                       bytes);
          }
          header.data = reinterpret_cast<void *>(data);
          header.size = bytes / es;
          header.capacity = header.size;
          header.elemSize = es;
        }
        std::size_t headerAddr = allocate(sizeof(header));
        write<ArrayHeader>(headerAddr, header);
        v = VMValue::fromAddr(headerAddr, ValueKind::Array);
        v.element = t.element;
        break;
      }
      default:
        break;
      }
      result.push_back(v);
    }
    return result;
  }

  void *hostResult(const VMValue &v, const TypeRef &t) {
    switch (t.kind) {
    case ValueKind::Void:
      return nullptr;
    case ValueKind::String:
    case ValueKind::WideString:
      return hostPointer(v);
    case ValueKind::Ptr:
    case ValueKind::Struct:
    case ValueKind::Array:
      return hostPointer(v);
    case ValueKind::Byte:
    case ValueKind::UByte:
    case ValueKind::Bool: {
      std::uint8_t value = static_cast<std::uint8_t>(toInt(v));
      std::size_t addr = allocate(sizeof(value));
      write<std::uint8_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::Short: {
      std::int16_t value = static_cast<std::int16_t>(toInt(v));
      std::size_t addr = allocate(sizeof(value));
      write<std::int16_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::WChar:
    case ValueKind::UShort: {
      std::uint16_t value = static_cast<std::uint16_t>(toInt(v));
      std::size_t addr = allocate(sizeof(value));
      write<std::uint16_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::Int: {
      std::int32_t value = static_cast<std::int32_t>(toInt(v));
      std::size_t addr = allocate(sizeof(value));
      write<std::int32_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::UInt: {
      std::uint32_t value = static_cast<std::uint32_t>(toInt(v));
      std::size_t addr = allocate(sizeof(value));
      write<std::uint32_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::Long:
    case ValueKind::LongLong:
    case ValueKind::ULong:
    case ValueKind::ULongLong: {
      std::int64_t value = toInt(v);
      std::size_t addr = allocate(sizeof(value));
      write<std::int64_t>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::Float: {
      float value = static_cast<float>(toDouble(v));
      std::size_t addr = allocate(sizeof(value));
      write<float>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    case ValueKind::Double:
    case ValueKind::LongDouble: {
      double value = toDouble(v);
      std::size_t addr = allocate(sizeof(value));
      write<double>(addr, value);
      return reinterpret_cast<void *>(addr);
    }
    }
    return nullptr;
  }

  static const char *opName(Op o) {
    switch (o) {
    case Op::PushConst:
      return "PushConst";
    case Op::PushLocal:
      return "PushLocal";
    case Op::PushLocalRaw:
      return "PushLocalRaw";
    case Op::StoreLocal:
      return "StoreLocal";
    case Op::PushGlobal:
      return "PushGlobal";
    case Op::StoreGlobal:
      return "StoreGlobal";
    case Op::Deref:
      return "Deref";
    case Op::StoreDeref:
      return "StoreDeref";
    case Op::FieldLoad:
      return "FieldLoad";
    case Op::FieldStore:
      return "FieldStore";
    case Op::FieldAddress:
      return "FieldAddress";
    case Op::IndexLoad:
      return "IndexLoad";
    case Op::IndexStore:
      return "IndexStore";
    case Op::IndexAddress:
      return "IndexAddress";
    case Op::BindLocal:
      return "BindLocal";
    case Op::StringAppend:
      return "StringAppend";
    case Op::FunctionAddress:
      return "FunctionAddress";
    case Op::ModuleFunctionAddress:
      return "ModuleFunctionAddress";
    case Op::Bin:
      return "Bin";
    case Op::Un:
      return "Un";
    case Op::Jmp:
      return "Jmp";
    case Op::Jz:
      return "Jz";
    case Op::Jnz:
      return "Jnz";
    case Op::Call:
      return "Call";
    case Op::CallExt:
      return "CallExt";
    case Op::CallNative:
      return "CallNative";
    case Op::AllocStruct:
      return "AllocStruct";
    case Op::NewStruct:
      return "NewStruct";
    case Op::AddressOfLocal:
      return "AddressOfLocal";
    case Op::AddressOfData:
      return "AddressOfData";
    case Op::MakeArray:
      return "MakeArray";
    case Op::ArraySize:
      return "ArraySize";
    case Op::ArrayPush:
      return "ArrayPush";
    case Op::ArrayClear:
      return "ArrayClear";
    case Op::CopyArray:
      return "CopyArray";
    case Op::CloneValue:
      return "CloneValue";
    case Op::BitFieldLoad:
      return "BitFieldLoad";
    case Op::BitFieldStore:
      return "BitFieldStore";
    case Op::ArrayPop:
      return "ArrayPop";
    case Op::ArrayInsert:
      return "ArrayInsert";
    case Op::ArrayErase:
      return "ArrayErase";
    case Op::ResolveLocal:
      return "ResolveLocal";
    case Op::Return:
      return "Return";
    case Op::Pop:
      return "Pop";
    case Op::Dup:
      return "Dup";
    case Op::Malloc:
      return "Malloc";
    case Op::Free:
      return "Free";
    case Op::Print:
      return "Print";
    case Op::Input:
      return "Input";
    case Op::MakeFixedArray:
      return "MakeFixedArray";
    case Op::Halt:
      return "Halt";
    case Op::NumCast:
      return "NumCast";
    case Op::Cast:
      return "Cast";
    case Op::ArrayCapacity:
      return "ArrayCapacity";
    case Op::ArrayReserve:
      return "ArrayReserve";
    case Op::ArrayResize:
      return "ArrayResize";
    case Op::CallVirt:
      return "CallVirt";
    case Op::CallModule:
      return "CallModule";
    case Op::PushModuleGlobal:
      return "PushModuleGlobal";
    case Op::StoreModuleGlobal:
      return "StoreModuleGlobal";
    case Op::AddInt:
      return "AddInt";
    case Op::SubInt:
      return "SubInt";
    case Op::MulInt:
      return "MulInt";
    case Op::DivInt:
      return "DivInt";
    case Op::AddFloat:
      return "AddFloat";
    case Op::SubFloat:
      return "SubFloat";
    case Op::MulFloat:
      return "MulFloat";
    case Op::DivFloat:
      return "DivFloat";
    case Op::EqInt:
      return "EqInt";
    case Op::NeInt:
      return "NeInt";
    case Op::LtInt:
      return "LtInt";
    case Op::LeInt:
      return "LeInt";
    case Op::GtInt:
      return "GtInt";
    case Op::GeInt:
      return "GeInt";
    case Op::EqFloat:
      return "EqFloat";
    case Op::NeFloat:
      return "NeFloat";
    case Op::LtFloat:
      return "LtFloat";
    case Op::LeFloat:
      return "LeFloat";
    case Op::GtFloat:
      return "GtFloat";
    case Op::GeFloat:
      return "GeFloat";
    case Op::JmpS:
      return "JmpS";
    case Op::JzS:
      return "JzS";
    case Op::JnzS:
      return "JnzS";
    case Op::AddLocalConst:
      return "AddLocalConst";
    case Op::AddLocalLocal:
      return "AddLocalLocal";
    case Op::AddLocalsReturn:
      return "AddLocalsReturn";
    case Op::ReturnLocal:
      return "ReturnLocal";
    case Op::ReturnConst:
      return "ReturnConst";
    case Op::LtLocalConstJz:
      return "LtLocalConstJz";
    }
    return "Op?";
  }

  static const char *binOpName(std::uint8_t b) {
    switch (static_cast<BinOp>(b)) {
    case BinOp::Add:
      return "add";
    case BinOp::Sub:
      return "sub";
    case BinOp::Mul:
      return "mul";
    case BinOp::Div:
      return "div";
    case BinOp::Mod:
      return "mod";
    case BinOp::Eq:
      return "eq";
    case BinOp::Ne:
      return "ne";
    case BinOp::Lt:
      return "lt";
    case BinOp::Le:
      return "le";
    case BinOp::Gt:
      return "gt";
    case BinOp::Ge:
      return "ge";
    case BinOp::And:
      return "and";
    case BinOp::Or:
      return "or";
    case BinOp::BitOr:
      return "bitor";
    case BinOp::BitXor:
      return "bitxor";
    case BinOp::BitAnd:
      return "bitand";
    case BinOp::Shl:
      return "shl";
    case BinOp::Shr:
      return "shr";
    }
    return "?";
  }

  static const char *unOpName(std::uint8_t b) {
    switch (static_cast<UnOp>(b)) {
    case UnOp::Neg:
      return "neg";
    case UnOp::Not:
      return "not";
    case UnOp::BitNot:
      return "bitnot";
    case UnOp::Inc:
      return "inc";
    case UnOp::Dec:
      return "dec";
    }
    return "?";
  }

  TypeRef disasmTypeOperand(ByteReader &r) const {
    TypeRef t;
    t.kind = static_cast<ValueKind>(r.u8());
    t.structId = r.i32();
    t.arrayLength = r.i64();
    t.reference = r.u8() != 0;

    if ((t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) &&
        r.u8() != 0) {
      t.element = std::make_shared<TypeRef>(disasmTypeOperand(r));
    }
    return t;
  }

  std::string constantText(const Program &prog, std::int32_t index) const {
    if (index < 0 || static_cast<std::size_t>(index) >= prog.constants.size()) {
      return "pool[" + std::to_string(index) + "]";
    }
    const Constant &c = prog.constants[static_cast<std::size_t>(index)];
    switch (c.kind) {
    case ValueKind::String:
      return "\"" + c.s + "\"";
    case ValueKind::WideString:
      return "L\"" + c.s + "\"";
    case ValueKind::Float:
    case ValueKind::Double: {
      std::ostringstream os;
      os << c.d;
      return os.str();
    }
    default:
      return std::to_string(c.i);
    }
  }

  std::string disasmFunction(const Program &prog, std::int32_t fid) const {
    const FunctionInfo &f = prog.functions[static_cast<std::size_t>(fid)];
    std::ostringstream out;
    out << "; ===== fn " << f.name << " (";
    for (std::size_t i = 0; i < f.sig.params.size(); ++i) {
      if (i > 0) {
        out << ", ";
      }
      out << typeName(f.sig.params[i]) << " " << f.paramNames[i];
      if (i < f.paramDefaults.size() && f.paramDefaults[i] != kNoParamDefault) {
        out << " = " << f.paramDefaults[i];
      }
    }
    out << ") -> " << typeName(f.sig.ret) << " ================\n";
    for (std::size_t i = 0; i < f.locals.size(); ++i) {
      out << ";   local[" << i << "] : " << typeName(f.locals[i]) << "\n";
    }
    ByteReader r(f.code);
    while (r.good() && r.pos() < f.code.size()) {
      std::size_t at = r.pos();

      std::size_t nextAt = at + instructionLength(f.code, at);
      if (nextAt <= at) {
        nextAt = at + 1;
      }
      Op o = static_cast<Op>(r.u8());
      std::ostringstream line;
      line << std::setw(4) << std::setfill('0') << at << ": " << std::left
           << std::setw(15) << std::setfill(' ') << opName(o);
      std::string comment;
      switch (o) {
      case Op::PushConst: {
        std::int32_t idx = r.i32();
        line << idx;
        comment = constantText(prog, idx);
        break;
      }
      case Op::PushLocal:
      case Op::PushLocalRaw:
      case Op::StoreLocal:
      case Op::BindLocal:
      case Op::AddressOfLocal:
      case Op::AddressOfData:
      case Op::StringAppend: {
        std::int32_t idx = r.i32();
        line << idx;
        if (idx >= 0 && static_cast<std::size_t>(idx) < f.locals.size()) {
          comment = typeName(f.locals[static_cast<std::size_t>(idx)]);
        }
        break;
      }
      case Op::PushGlobal:
      case Op::StoreGlobal: {
        line << r.i32();
        break;
      }
      case Op::Deref:
      case Op::StoreDeref:
      case Op::IndexLoad:
      case Op::IndexStore:
      case Op::IndexAddress:
      case Op::ArrayPush:
      case Op::ArrayInsert: {
        line << typeName(disasmTypeOperand(r));
        break;
      }
      case Op::CopyArray: {

        break;
      }
      case Op::CloneValue: {
        line << typeName(disasmTypeOperand(r));
        break;
      }
      case Op::FieldAddress: {
        line << "+" << r.u32();
        break;
      }
      case Op::FieldLoad:
      case Op::FieldStore: {
        std::string t = typeName(disasmTypeOperand(r));
        std::uint32_t off = r.u32();
        line << t << " +" << off;
        break;
      }
      case Op::BitFieldLoad:
      case Op::BitFieldStore: {
        std::string t = typeName(disasmTypeOperand(r));
        std::uint32_t off = r.u32();
        std::uint32_t bo = r.u8();
        std::uint32_t bw = r.u8();
        line << t << " +" << off << " bit " << bo << ":" << bw;
        break;
      }
      case Op::NumCast:
      case Op::Cast: {
        line << typeName(disasmTypeOperand(r));
        break;
      }
      case Op::Bin: {
        line << binOpName(r.u8());
        break;
      }
      case Op::Un: {
        line << unOpName(r.u8());
        break;
      }
      case Op::JmpS:
      case Op::JzS:
      case Op::JnzS: {
        std::uint8_t raw = r.u8();
        std::int8_t offset = 0;
        std::memcpy(&offset, &raw, 1);
        line << "-> " << (static_cast<std::int64_t>(at) + 2 + offset);
        break;
      }
      case Op::Jmp:
      case Op::Jz:
      case Op::Jnz: {
        std::int32_t offset = r.i32();
        line << "-> " << (static_cast<std::int64_t>(at) + 5 + offset);
        break;
      }
      case Op::Call: {
        std::int32_t callee = r.i32();
        std::uint8_t argc = r.u8();
        line << argc << " -> " << callee;
        if (callee >= 0 &&
            static_cast<std::size_t>(callee) < prog.functions.size()) {
          comment = prog.functions[static_cast<std::size_t>(callee)].name;
        }
        break;
      }
      case Op::CallVirt: {
        std::int32_t slot = r.i32();
        std::uint8_t argc = r.u8();
        line << argc << " -> slot " << slot;
        break;
      }
      case Op::CallExt: {
        std::string name = r.str();
        std::uint8_t argc = r.u8();
        std::string ret = typeName(disasmTypeOperand(r));
        line << argc << " \"" << name << "\" -> " << ret;
        break;
      }
      case Op::CallModule: {
        std::string module = r.str();
        std::string symbol = r.str();
        std::uint8_t argc = r.u8();
        std::string ret = typeName(disasmTypeOperand(r));
        line << argc << " \"" << module << "::" << symbol << "\" -> " << ret;
        break;
      }
      case Op::FunctionAddress: {
        std::int32_t fid = r.i32();
        std::uint8_t conv = r.u8();
        line << fid << " " << (conv != 0 ? "__stdcall" : "_cdecl");
        break;
      }
      case Op::ModuleFunctionAddress: {
        std::string module = r.str();
        std::string symbol = r.str();
        std::uint8_t conv = r.u8();
        line << "\"" << module << "::" << symbol << "\" "
             << (conv != 0 ? "__stdcall" : "_cdecl");
        break;
      }
      case Op::CallNative: {
        std::int32_t sigIdx = r.i32();
        line << sigIdx;
        if (sigIdx >= 0 &&
            static_cast<std::size_t>(sigIdx) < prog.nativeSigs.size()) {
          comment = "native sig";
        }
        break;
      }
      case Op::PushModuleGlobal:
      case Op::StoreModuleGlobal: {
        std::string module = r.str();
        std::string symbol = r.str();
        std::string type = typeName(disasmTypeOperand(r));
        line << "\"" << module << "::" << symbol << "\" : " << type;
        break;
      }
      case Op::AllocStruct:
      case Op::NewStruct: {
        std::int32_t sid = r.i32();
        line << sid;
        if (sid >= 0 && static_cast<std::size_t>(sid) < prog.structs.size()) {
          comment = prog.structs[static_cast<std::size_t>(sid)].name;
        }
        break;
      }
      case Op::MakeArray:
      case Op::MakeFixedArray: {
        std::uint8_t count = r.u8();
        line << static_cast<int>(count) << " "
             << typeName(disasmTypeOperand(r));
        break;
      }
      case Op::Return: {
        line << (r.u8() != 0 ? "value" : "void");
        break;
      }
      case Op::Print: {
        std::uint8_t count = r.u8();
        line << static_cast<int>(count) << " codes[";
        for (std::uint8_t ci = 0; ci < count; ++ci) {
          if (ci > 0) {
            line << ',';
          }
          line << static_cast<int>(r.u8());
        }
        line << ']' << (r.u8() != 0 ? " newline" : "");
        break;
      }
      case Op::Input: {
        line << (r.u8() != 0 ? "prompt" : "");
        break;
      }
      case Op::AddLocalConst: {
        line << r.i32() << " += " << r.i64();
        break;
      }
      case Op::AddLocalLocal: {
        std::int32_t a = r.i32();
        std::int32_t b = r.i32();
        line << a << " + " << b << " -> " << r.i32();
        break;
      }
      case Op::AddLocalsReturn: {
        line << r.i32() << " + " << r.i32();
        break;
      }
      case Op::ReturnLocal: {
        line << r.i32();
        break;
      }
      case Op::ReturnConst: {
        line << r.i64();
        break;
      }
      case Op::LtLocalConstJz: {
        line << r.i32() << " < " << r.i64() << " -> " << r.i32();
        break;
      }
      default:
        break;
      }
      if (!r.good()) {
        out << "; <truncated bytecode at offset " << at << ">\n";
        break;
      }

      if (r.pos() < nextAt && nextAt <= f.code.size()) {
        std::vector<std::uint8_t> sink;
        r.raw(nextAt - r.pos(), sink);
      }
      out << line.str();
      if (!comment.empty()) {
        out << "   ; " << comment;
      }
      out << "\n";
    }
    return out.str();
  }
};

std::atomic<std::uint64_t> LmVm::Impl::s_execGen{0};

LmVm::LmVm() : impl_(std::make_unique<Impl>()) {
  impl_->owner = this;

#ifdef _WIN64
  constexpr std::size_t kPoolCapacity = 512u * 1024u * 1024u;
#else
  constexpr std::size_t kPoolCapacity = 128u * 1024u * 1024u;
#endif
  impl_->memory.reserve(kPoolCapacity);
  impl_->memory.resize(16u * 1024u * 1024u);
  impl_->refreshMemCache();
  impl_->ex().frames.reserve(256);
  impl_->ex().framePool.reserve(256);
  impl_->loadLibrary(getBuiltinsLibrary());
}

LmVm::~LmVm() {

  impl_->functionTrampolines_.clear();
  impl_->moduleTrampolines_.clear();
  impl_->moduleTrampolineCtxs_.clear();
  impl_->moduleTrampolinePrograms_.clear();
  impl_->nativeTramps_.clear();
  impl_->nativeTrampolinePool.reset();
}

bool LmVm::loadSource(const std::string &name, const std::string &source,
                      const std::string &path) {
  return impl_->loadSource(name, source, path);
}

std::vector<unsigned char>
LmVm::compile(std::string &error, const std::vector<std::string> &defines) {
  error.clear();
  std::unordered_map<std::string, std::string> initialMacros;
  for (const std::string &define : defines) {
    const std::size_t eq = define.find('=');
    const std::string name =
        ppTrim(eq == std::string::npos ? define : define.substr(0, eq));
    if (name.empty()) {
      continue;
    }
    initialMacros[name] =
        eq == std::string::npos ? "1" : ppTrim(define.substr(eq + 1));
  }
  const auto expanded = impl_->expandedSource();
  Program program = compileProgram(expanded.text, impl_->externalLibraries(),
                                   initialMacros, expanded.lines, error);
  if (!error.empty()) {
    return {};
  }
  return serializeProgram(program);
}

bool LmVm::loadProgram(std::vector<unsigned char> programByteCode) {
  LmVm::Impl::GilGuard gil(impl_.get());
  Program loaded;
  if (!deserializeProgram(programByteCode, loaded)) {
    return false;
  }
  impl_->mainProgram = std::move(loaded);
  impl_->ex().active = &impl_->mainProgram;
  impl_->globalSlots.erase(&impl_->mainProgram);
  impl_->constantValues.erase(&impl_->mainProgram);
  impl_->globalsOf(&impl_->mainProgram);
  impl_->runGlobalInit(impl_->mainProgram);
  impl_->buildJit(impl_->mainProgram);
  return true;
}

bool LmVm::loadLibrary(library libstruct) {
  LmVm::Impl::GilGuard gil(impl_.get());
  return impl_->loadLibrary(libstruct);
}

std::string LmVm::getByteCodeText(std::vector<unsigned char> byteCode) {

  Program prog;

  std::ostringstream out;
  out << "; constants: " << prog.constants.size() << "\n";
  for (std::size_t i = 0; i < prog.constants.size(); ++i) {
    out << ";   pool[" << i
        << "] = " << impl_->constantText(prog, static_cast<std::int32_t>(i))
        << "\n";
  }
  for (std::size_t i = 0; i < prog.structs.size(); ++i) {
    const StructInfo &s = prog.structs[i];
    out << "; struct " << s.name << " (id=" << i << ", size=" << s.size
        << ")\n";
  }
  for (std::int32_t i = 0; i < static_cast<std::int32_t>(prog.functions.size());
       ++i) {
    out << impl_->disasmFunction(prog, i);
  }
  return out.str();
}

void *LmVm::execute(std::string fnName, std::vector<void *> args,
                    std::string reType) {
  LmVm::Impl::GilGuard gil(impl_.get());
  Program *previous = impl_->ex().active;
  std::string name = fnName;
  auto sep = name.find("::");
  if (sep != std::string::npos) {
    auto it = impl_->libraries.find(name.substr(0, sep));
    if (it == impl_->libraries.end()) {
      impl_->ex().active = &impl_->modules[name.substr(0, sep)];
    }
    name = name.substr(sep + 2);
  }
  auto dot = name.rfind('.');
  if (dot != std::string::npos) {
    auto it = impl_->modules.find(name.substr(0, dot));
    if (it != impl_->modules.end()) {
      impl_->ex().active = &it->second;
      name = name.substr(dot + 1);
    }
  }
  struct Restore {
    Program *&savedActive;
    Program *value;
    ~Restore() { savedActive = value; }
  } restore{impl_->ex().active, previous};

  std::int32_t fid = impl_->findFunction(name, reType);
  if (fid < 0) {
    if (impl_->hasLibraryFunction(name)) {
      return impl_->callLibraryRaw(name, args);
    }
    return nullptr;
  }
  const FunctionInfo &info =
      impl_->program().functions[static_cast<std::size_t>(fid)];
  try {
    static int disasmOnce = std::getenv("LVM_DISASM") ? 1 : 0;
    if (disasmOnce == 1) {
      const Program &dp = impl_->program();
      for (std::size_t i = 0; i < dp.functions.size(); ++i) {
        std::fprintf(
            stderr, "%s\n",
            impl_->disasmFunction(dp, static_cast<std::int32_t>(i)).c_str());
      }
      disasmOnce = 2;
    }
    std::vector<VMValue> vmArgs = impl_->hostArgs(info, args);
    VMValue result = impl_->invoke(fid, vmArgs, true);
    return impl_->hostResult(result, info.sig.ret);
  } catch (const std::exception &e) {
    std::cerr << "Lumen runtime error: " << e.what() << std::endl;
    return nullptr;
  }
}

bool LmVm::hasFunction(const std::string &fnName) {
  LmVm::Impl::GilGuard gil(impl_.get());
  Program *previous = impl_->ex().active;
  struct Restore {
    Program *&savedActive;
    Program *value;
    ~Restore() { savedActive = value; }
  } restore{impl_->ex().active, previous};

  std::string name = fnName;
  auto sep = name.find("::");
  if (sep != std::string::npos) {
    const std::string prefix = name.substr(0, sep);
    if (impl_->libraries.find(prefix) == impl_->libraries.end()) {
      auto mod = impl_->modules.find(prefix);
      if (mod != impl_->modules.end()) {
        impl_->ex().active = &mod->second;
      }
    }
    name = name.substr(sep + 2);
  }
  auto dot = name.rfind('.');
  if (dot != std::string::npos) {
    auto mod = impl_->modules.find(name.substr(0, dot));
    if (mod != impl_->modules.end()) {
      impl_->ex().active = &mod->second;
      name = name.substr(dot + 1);
    }
  }
  return impl_->findFunction(name, "") >= 0 || impl_->hasLibraryFunction(name);
}

void *LmVm::invokCallback(std::string fnName, void *fnAddr,
                          std::vector<void *> args) {
  Impl *self = impl_.get();

  Impl::GilGuard gil(self);
  Program *previous = self->ex().active;
  struct Restore {
    Program *&savedActive;
    Program *value;
    ~Restore() { savedActive = value; }
  } restore{self->ex().active, previous};

  std::int32_t fid = -1;
  std::uint64_t rawAddr =
      static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(fnAddr));
  if (fnAddr != nullptr && isFuncHandle(static_cast<std::int64_t>(rawAddr))) {
    fid = static_cast<std::int32_t>(static_cast<std::uint32_t>(rawAddr));
  } else if (fnAddr != nullptr) {

    for (const auto &entry : self->jitFns) {
      for (std::size_t i = 0; i < entry.second.size(); ++i) {
        if (entry.second[i] != nullptr &&
            reinterpret_cast<void *>(entry.second[i]) == fnAddr) {
          self->ex().active = const_cast<Program *>(entry.first);
          fid = static_cast<std::int32_t>(i);
          break;
        }
      }
      if (fid >= 0) {
        break;
      }
    }
  }

  if (fid < 0 && !fnName.empty()) {
    std::string name = fnName;
    auto sep = name.find("::");
    if (sep != std::string::npos) {
      auto it = self->libraries.find(name.substr(0, sep));
      if (it == self->libraries.end()) {
        self->ex().active = &self->modules[name.substr(0, sep)];
      }
      name = name.substr(sep + 2);
    }
    auto dot = name.rfind('.');
    if (dot != std::string::npos) {
      auto it = self->modules.find(name.substr(0, dot));
      if (it != self->modules.end()) {
        self->ex().active = &it->second;
        name = name.substr(dot + 1);
      }
    }
    fid = self->findFunction(name, "");
  }

  if (fid >= 0 && self->ex().active != nullptr &&
      static_cast<std::size_t>(fid) < self->ex().active->functions.size()) {
    const FunctionInfo &info =
        self->ex().active->functions[static_cast<std::size_t>(fid)];
    std::vector<VMValue> vmArgs = self->hostArgs(info, args);
    VMValue result = self->invoke(fid, vmArgs, true, true);
    return self->hostResult(result, info.sig.ret);
  }

  if (fnAddr != nullptr) {

    lumen::NativeSig sig;
    sig.ret = TypeRef(ValueKind::Ptr);
    for (std::size_t i = 0; i < args.size(); ++i) {
      sig.params.push_back(TypeRef(ValueKind::Ptr));
    }
    Program stub;
    stub.nativeSigs.push_back(sig);
    std::vector<std::int64_t> rawArgs(args.size(), 0);
    for (std::size_t i = 0; i < args.size(); ++i) {
      void *value = nullptr;
      if (args[i] != nullptr) {
        std::memcpy(&value, args[i], sizeof(value));
      }
      rawArgs[i] =
          static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(value));
    }
    std::int64_t rv = Impl::jitCallNativeRaw(
        self, &stub, 0, static_cast<std::int64_t>(rawAddr), rawArgs.data());
    return reinterpret_cast<void *>(static_cast<std::uintptr_t>(rv));
  }
  return nullptr;
}

void *invokName(void *LVM, std::string fnName, std::vector<void *> args) {
  if (LVM == nullptr) {
    return nullptr;
  }
  return static_cast<LmVm *>(LVM)->invokCallback(std::move(fnName), nullptr,
                                                 std::move(args));
}

void *invokAddr(void *fnAddr, std::vector<void *> args,
                const std::vector<std::string> &argTypes,
                const std::string &retType, bool stdcall) {
  return callCAddress(fnAddr, args, argTypes, retType, stdcall);
}

} // namespace lumen

#ifndef LMEXP
#ifdef __cplusplus
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LMEXP extern "C" __declspec(dllexport)
#else
#define LMEXP extern "C"
#endif
#else
#if defined(_WIN32) &&                                                         \
    (defined(_WINDLL) || defined(__DLL__) || defined(SHARED_API))
#define LMEXP __declspec(dllexport)
#else
#define LMEXP
#endif
#endif
#endif

LMEXP void *Lumen_invokName(void *LVM, const char *fnName, void **args,
                            int argc) {
  std::vector<void *> packed;
  if (args != nullptr && argc > 0) {
    packed.assign(args, args + argc);
  }
  return lumen::invokName(LVM, fnName != nullptr ? fnName : "",
                          std::move(packed));
}

LMEXP void *Lumen_invokAddr(void *fnAddr, void **args, int argc,
                            const char **argTypes, int typeCount,
                            const char *retType, int stdcall) {
  std::vector<void *> packed;
  if (args != nullptr && argc > 0) {
    packed.assign(args, args + argc);
  }
  std::vector<std::string> types;
  if (argTypes != nullptr && typeCount > 0) {
    for (int i = 0; i < typeCount; ++i) {
      types.push_back(argTypes[i] != nullptr ? argTypes[i] : "");
    }
  }
  return lumen::invokAddr(fnAddr, std::move(packed), types,
                          retType != nullptr ? retType : "int", stdcall != 0);
}
