#include "LmJit.hpp"
#include "asmjit/x86.h"

#include <cstdio>
#include <cstring>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace lumen {
namespace jit {
namespace {

constexpr std::size_t kLocalsBase = 0;
constexpr std::size_t kStackBase = 256;
constexpr std::size_t kCallArgsBase = 512;

constexpr std::size_t kScratchBase = 1024;
constexpr std::size_t kScratchStrBase = 2048;
constexpr std::size_t kFrameSize = 4096;
constexpr std::size_t kMaxSlots = 64;
constexpr std::uint64_t kLocalRefMagic = 0x7fff000000000000ULL;
constexpr std::uint32_t kLocalRefMagicHigh = 0x7fff0000u;

using namespace asmjit;
using namespace asmjit::x86;

#if defined(_WIN32)
#define LVM_JIT_CTX_IN rdx
#define LVM_JIT_ARGS_IN rcx
#else
#define LVM_JIT_CTX_IN rsi
#define LVM_JIT_ARGS_IN rdi
#endif

std::int64_t jitDiv64(std::int64_t a, std::int64_t b) {
  return b == 0 ? 0 : a / b;
}

std::int64_t jitMod64(std::int64_t a, std::int64_t b) {
  return b == 0 ? 0 : a % b;
}

std::int64_t jitDoubleToI64(double v) { return static_cast<std::int64_t>(v); }

inline bool isScalarKind(ValueKind k) {
  switch (k) {
  case ValueKind::Byte:
  case ValueKind::Bool:
  case ValueKind::Int:
  case ValueKind::Long:
  case ValueKind::Short:
  case ValueKind::UByte:
  case ValueKind::UShort:
  case ValueKind::UInt:
  case ValueKind::ULong:
  case ValueKind::LongLong:
  case ValueKind::ULongLong:
  case ValueKind::Float:
  case ValueKind::Double:
  case ValueKind::LongDouble:
    return true;
  default:
    return false;
  }
}

inline ValueKind abiKind(const TypeRef &t) {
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

inline bool isIntFamily(ValueKind k) {
  switch (k) {
  case ValueKind::Byte:
  case ValueKind::Bool:
  case ValueKind::Int:
  case ValueKind::Long:
  case ValueKind::Short:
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

bool hasCInlineLayout(const Program &program) {
  for (const StructInfo &s : program.structs) {
    if (s.isUnion) {
      return true;
    }
    for (const FieldInfo &f : s.fields) {
      if (f.isBitfield || isInlineAggregate(f.type)) {
        return true;
      }
    }
  }
  for (const GlobalInfo &g : program.globals) {
    if (g.type.kind == ValueKind::Array && g.type.arrayLength >= 0) {
      return true;
    }
  }
  for (const FunctionInfo &fn : program.functions) {
    std::size_t pos = 0;
    while (pos < fn.code.size()) {
      Op op = static_cast<Op>(fn.code[pos]);
      if (op == Op::MakeFixedArray || op == Op::BitFieldLoad ||
          op == Op::BitFieldStore) {
        return true;
      }
      std::size_t len = instructionLength(fn.code, pos);
      if (len == 0) {
        break;
      }
      pos += len;
    }
  }
  return false;
}

bool supported(const Program &program, const FunctionInfo &fn,
               std::unordered_set<std::int32_t> &active) {
  if (hasCInlineLayout(program)) {
    return false;
  }
  std::size_t pos = 0;
  while (pos < fn.code.size()) {
    Op op = static_cast<Op>(fn.code[pos]);
    std::size_t len = instructionLength(fn.code, pos);
    if (len == 0) {
      return false;
    }
    if (op == Op::Call) {
      std::int32_t fid = 0;
      std::memcpy(&fid, fn.code.data() + pos + 1, sizeof(fid));
      if (fid < 0 ||
          static_cast<std::size_t>(fid) >= program.functions.size()) {
        return false;
      }

      if (active.count(fid)) {
        return false;
      }
      active.insert(fid);
      bool ok = supported(
          program, program.functions[static_cast<std::size_t>(fid)], active);
      active.erase(fid);
      if (!ok) {
        return false;
      }
    }
    pos += len;
  }
  return true;
}

} // namespace

bool compileFunction(const Program &program, const FunctionInfo &fn,
                     Bridge bridge, CodeHolder *code, const JitHost *host) {

#if ASMJIT_TARGET_ARCH_X86 == 64 || ASMJIT_TARGET_ARCH_X86 == 32
  std::unordered_set<std::int32_t> active;
  if (!supported(program, fn, active)) {
    return false;
  }

  Assembler a(code);
  std::unordered_map<std::size_t, Label> labels;

  auto targetOf = [&](std::size_t pos, std::size_t len,
                      bool wide) -> std::size_t {
    if (wide) {
      std::int32_t rel = 0;
      std::memcpy(&rel, fn.code.data() + pos + 1, sizeof(rel));
      return static_cast<std::size_t>(static_cast<std::int64_t>(pos + len) +
                                      rel);
    }
    std::int8_t rel = 0;
    std::memcpy(&rel, fn.code.data() + pos + 1, 1);
    return static_cast<std::size_t>(static_cast<std::int64_t>(pos + len) + rel);
  };

  std::size_t scan = 0;
  while (scan < fn.code.size()) {
    Op op = static_cast<Op>(fn.code[scan]);
    std::size_t len = instructionLength(fn.code, scan);
    if (len == 0) {
      return false;
    }
    if (op == Op::Jmp || op == Op::Jz || op == Op::Jnz) {
      labels.emplace(targetOf(scan, len, true), a.new_label());
    } else if (op == Op::JmpS || op == Op::JzS || op == Op::JnzS) {
      labels.emplace(targetOf(scan, len, false), a.new_label());
    } else if (op == Op::LtLocalConstJz) {
      std::int32_t target = 0;
      std::memcpy(&target, fn.code.data() + scan + 13, sizeof(target));
      labels.emplace(static_cast<std::size_t>(target), a.new_label());
    }
    scan += len;
  }
  Label endLabel = a.new_label();
  labels.emplace(fn.code.size(), endLabel);

  auto localOff = [&](std::size_t idx) -> std::int32_t {
    return static_cast<std::int32_t>(kLocalsBase + idx * 8);
  };

#if ASMJIT_TARGET_ARCH_X86 == 64

  a.push(rbp);
  a.mov(rbp, rsp);
  a.push(rbx);
  a.sub(rsp, static_cast<std::int32_t>(kFrameSize));
  a.mov(rbp, rsp);
  a.sub(rsp, static_cast<std::int32_t>(8));
  a.mov(r10, LVM_JIT_ARGS_IN);
  a.mov(rbx, LVM_JIT_CTX_IN);
  for (std::int32_t i = 0; i < fn.paramCount; ++i) {
    a.mov(rax, qword_ptr(r10, static_cast<std::int32_t>(i) * 8));
    a.mov(qword_ptr(rbp, localOff(static_cast<std::size_t>(i))), rax);
  }
  a.xor_(rax, rax);
  for (std::int32_t i = fn.paramCount;
       i < static_cast<std::int32_t>(fn.locals.size()); ++i) {
    a.mov(qword_ptr(rbp, localOff(static_cast<std::size_t>(i))), rax);
  }
#else

  a.push(ebp);
  a.mov(ebp, esp);
  a.push(ebx);
  a.push(esi);
  a.push(edi);
  a.mov(edi, dword_ptr(ebp, 8));
  a.mov(esi, dword_ptr(ebp, 12));
  a.sub(esp, static_cast<std::int32_t>(kFrameSize));
  a.mov(ebp, esp);
  for (std::int32_t i = 0; i < fn.paramCount; ++i) {
    std::int32_t off = localOff(static_cast<std::size_t>(i));
    a.mov(eax, dword_ptr(edi, static_cast<std::int32_t>(i) * 8));
    a.mov(dword_ptr(rbp, off), eax);
    a.mov(eax, dword_ptr(edi, static_cast<std::int32_t>(i) * 8 + 4));
    a.mov(dword_ptr(rbp, off + 4), eax);
  }
  a.xor_(eax, eax);
  for (std::int32_t i = fn.paramCount;
       i < static_cast<std::int32_t>(fn.locals.size()); ++i) {
    std::int32_t off = localOff(static_cast<std::size_t>(i));
    a.mov(dword_ptr(rbp, off), eax);
    a.mov(dword_ptr(rbp, off + 4), eax);
  }
#endif

  auto epilogue = [&]() {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rsp, rbp);
    a.add(rsp, static_cast<std::int32_t>(kFrameSize));
    a.pop(rbx);
    a.pop(rbp);
#else
    a.mov(esp, ebp);
    a.add(esp, static_cast<std::int32_t>(kFrameSize));
    a.pop(edi);
    a.pop(esi);
    a.pop(ebx);
    a.pop(ebp);
#endif
    a.ret();
  };
  auto bindLabel = [&](std::size_t pos) {
    auto it = labels.find(pos);
    if (it != labels.end()) {
      a.bind(it->second);
    }
  };
  auto jumpLabel = [&](std::size_t pos) -> Label {
    auto it = labels.find(pos);
    if (it == labels.end()) {
      return endLabel;
    }
    return it->second;
  };
  auto readI32 = [&](std::size_t pos) {
    std::int32_t v = 0;
    std::memcpy(&v, fn.code.data() + pos, sizeof(v));
    return v;
  };
  auto readI64 = [&](std::size_t pos) {
    std::int64_t v = 0;
    std::memcpy(&v, fn.code.data() + pos, sizeof(v));
    return v;
  };
  auto readU8 = [&](std::size_t pos) -> std::uint8_t { return fn.code[pos]; };

  auto readStrAt = [&](std::size_t off) -> std::string {
    if (off + 4 > fn.code.size()) {
      return {};
    }
    std::uint32_t n = 0;
    std::memcpy(&n, fn.code.data() + off, sizeof(n));
    if (off + 4 + n > fn.code.size()) {
      return {};
    }
    return std::string(reinterpret_cast<const char *>(fn.code.data() + off + 4),
                       n);
  };
  auto constBits = [&](std::int32_t idx) -> std::uint64_t {
    if (idx < 0 || static_cast<std::size_t>(idx) >= program.constants.size()) {
      return 0;
    }
    const Constant &c = program.constants[static_cast<std::size_t>(idx)];
    if (isFloatKind(c.kind)) {
      std::uint64_t bits = 0;
      std::memcpy(&bits, &c.d, sizeof(bits));
      return bits;
    }
    return static_cast<std::uint64_t>(c.i);
  };
  auto constIsFloat = [&](std::int32_t idx) -> bool {
    if (idx < 0 || static_cast<std::size_t>(idx) >= program.constants.size()) {
      return false;
    }
    return isFloatKind(program.constants[static_cast<std::size_t>(idx)].kind);
  };
  auto constKind = [&](std::int32_t idx) -> ValueKind {
    if (idx < 0 || static_cast<std::size_t>(idx) >= program.constants.size()) {
      return ValueKind::Int;
    }
    return program.constants[static_cast<std::size_t>(idx)].kind;
  };

  std::function<TypeRef(std::size_t, std::size_t &)> readTypeRefAt =
      [&](std::size_t off, std::size_t &end) -> TypeRef {
    TypeRef t;
    t.kind = static_cast<ValueKind>(readU8(off));
    t.structId = readI32(off + 1);
    t.arrayLength = readI64(off + 5);
    t.reference = readU8(off + 13) != 0;
    std::size_t p = off + 14;
    if (t.kind == ValueKind::Array || t.kind == ValueKind::Ptr) {
      if (p < fn.code.size() && readU8(p) != 0) {
        std::size_t e2 = 0;
        t.element = std::make_shared<TypeRef>(readTypeRefAt(p + 1, e2));
        p = e2;
      } else if (p < fn.code.size()) {

        p += 1;
      }
    }
    end = p;
    return t;
  };

  auto stackSlot = [&](std::size_t index) -> std::int32_t {
    return static_cast<std::int32_t>(kStackBase + (index % kMaxSlots) * 8);
  };

  std::uint8_t slotKind[kMaxSlots] = {};
  auto kindAt = [&](std::size_t index) -> ValueKind & {
    return *reinterpret_cast<ValueKind *>(&slotKind[index % kMaxSlots]);
  };
  auto localKind = [&](std::int32_t idx) -> ValueKind {
    if (idx < 0 || static_cast<std::size_t>(idx) >= fn.locals.size()) {
      return ValueKind::Int;
    }
    const TypeRef &lt = fn.locals[static_cast<std::size_t>(idx)];
    return lt.reference ? ValueKind::Ptr : runtimeKind(lt.kind);
  };
  auto localType = [&](std::int32_t idx) -> TypeRef {
    if (idx < 0 || static_cast<std::size_t>(idx) >= fn.locals.size()) {
      return TypeRef(ValueKind::Int);
    }
    TypeRef t = fn.locals[static_cast<std::size_t>(idx)];
    t.kind = runtimeKind(t.kind);
    if (t.element) {
      auto elem = *t.element;
      elem.kind = runtimeKind(elem.kind);
      t.element = std::make_shared<TypeRef>(elem);
    }
    return t;
  };
  auto localIsFloat = [&](std::int32_t idx) -> bool {
    return isFloatKind(localKind(idx));
  };

  auto loadValueAt = [&](std::int32_t disp) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rax, qword_ptr(rbp, disp));
#else
    a.mov(eax, dword_ptr(rbp, disp));
    a.mov(edx, dword_ptr(rbp, disp + 4));
#endif
  };
  auto storeValueAt = [&](std::int32_t disp) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(qword_ptr(rbp, disp), rax);
#else
    a.mov(dword_ptr(rbp, disp), eax);
    a.mov(dword_ptr(rbp, disp + 4), edx);
#endif
  };
  auto loadOperandAt = [&](std::int32_t disp) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rdx, qword_ptr(rbp, disp));
#else
    a.mov(ecx, dword_ptr(rbp, disp));
    a.mov(ebx, dword_ptr(rbp, disp + 4));
#endif
  };
  auto setValueBits = [&](std::uint64_t bits) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rax, bits);
#else
    a.mov(eax, static_cast<std::int32_t>(static_cast<std::uint32_t>(bits)));
    a.mov(edx, static_cast<std::int32_t>(bits >> 32));
#endif
  };
  auto zeroValue = [&]() {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.xor_(rax, rax);
#else
    a.xor_(eax, eax);
    a.xor_(edx, edx);
#endif
  };

  auto loadTestZero = [&](std::size_t index) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rax, qword_ptr(rbp, stackSlot(index)));
    a.test(rax, rax);
#else
    a.mov(eax, dword_ptr(rbp, stackSlot(index)));
    a.or_(eax, dword_ptr(rbp, stackSlot(index) + 4));
#endif
  };

  auto loadTestZeroFloat = [&](std::size_t index) {
    a.movsd(xmm0, qword_ptr(rbp, stackSlot(index)));
    a.xorps(xmm1, xmm1);
    a.ucomisd(xmm0, xmm1);
    a.sete(al);
    a.setnp(dl);
    a.and_(al, dl);
    a.xor_(al, 1);
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.movzx(rax, al);
    a.test(rax, rax);
#else
    a.movzx(eax, al);
    a.test(eax, eax);
#endif
  };
  auto addValueOperand = [&]() {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.add(rax, rdx);
#else
    a.add(eax, ecx);
    a.adc(edx, ebx);
#endif
  };
  auto subValueOperand = [&]() {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.sub(rax, rdx);
#else
    a.sub(eax, ecx);
    a.sbb(edx, ebx);
#endif
  };

  auto mulValueOperand = [&]() {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.imul(rax, rdx);
#else
    a.push(eax);
    a.push(edx);
    a.mul(ecx);
    a.push(edx);
    a.push(eax);
    a.mov(eax, dword_ptr(esp, 8));
    a.mul(ecx);
    a.push(eax);
    a.mov(eax, dword_ptr(esp, 16));
    a.mul(ebx);
    a.add(eax, dword_ptr(esp, 0));
    a.add(eax, dword_ptr(esp, 8));
    a.mov(edx, dword_ptr(esp, 4));
    a.add(esp, 20);
    a.xchg(eax, edx);
#endif
  };

  auto divValueOperand = [&](std::int32_t operandDisp,
                             bool wantRemainder = false) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    Label divDo = a.new_label();
    Label divDone = a.new_label();
    a.cmp(qword_ptr(rbp, operandDisp), 0);
    a.jne(divDo);
    a.xor_(rax, rax);
    a.jmp(divDone);
    a.bind(divDo);
    a.cqo();
    a.idiv(qword_ptr(rbp, operandDisp));
    if (wantRemainder) {
      a.mov(rax, rdx);
    }
    a.bind(divDone);
#else
    Label divDo = a.new_label();
    Label divDone = a.new_label();
    a.cmp(dword_ptr(rbp, operandDisp), 0);
    a.jne(divDo);
    a.cmp(dword_ptr(rbp, operandDisp + 4), 0);
    a.jne(divDo);
    a.xor_(eax, eax);
    a.xor_(edx, edx);
    a.jmp(divDone);
    a.bind(divDo);
    a.push(ebx);
    a.push(ecx);
    a.push(edx);
    a.push(eax);
    a.mov(eax, imm(static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(
                   wantRemainder ? &jitMod64 : &jitDiv64))));
    a.call(eax);
    a.add(esp, 16);
    a.bind(divDone);
#endif
  };
  auto addValueImm = [&](std::int64_t v) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rdx, static_cast<std::uint64_t>(v));
    a.add(rax, rdx);
#else
    a.add(eax, static_cast<std::int32_t>(static_cast<std::uint32_t>(v)));
    a.adc(edx, static_cast<std::int32_t>(v >> 32));
#endif
  };

  auto cmpValueImm = [&](std::int64_t v) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(rdx, static_cast<std::uint64_t>(v));
    a.cmp(rax, rdx);
#else
    a.sub(eax, static_cast<std::int32_t>(static_cast<std::uint32_t>(v)));
    a.sbb(edx, static_cast<std::int32_t>(v >> 32));
#endif
  };

  auto strTotal = [](const std::string &s) -> std::int32_t {
    return static_cast<std::int32_t>(((s.size() + 1) + 15) & ~std::size_t(15));
  };

  auto writeStackStringAt = [&](const std::string &s,
                                std::int32_t baseOff) -> void {
    std::size_t total = static_cast<std::size_t>(strTotal(s));
    std::vector<std::uint8_t> buf(total, 0);
    if (!s.empty()) {
      std::memcpy(buf.data(), s.data(), s.size());
    }
#if ASMJIT_TARGET_ARCH_X86 == 64
    for (std::size_t off = 0; off < total; off += 8) {
      std::uint64_t word = 0;
      std::memcpy(&word, buf.data() + off, 8);
      a.mov(rax, word);
      a.mov(qword_ptr(rsp, baseOff + static_cast<std::int32_t>(off)), rax);
    }
#else
    for (std::size_t off = 0; off < total; off += 4) {
      std::uint32_t word = 0;
      std::memcpy(&word, buf.data() + off, 4);
      a.mov(eax, static_cast<std::int32_t>(word));
      a.mov(dword_ptr(esp, baseOff + static_cast<std::int32_t>(off)), eax);
    }
#endif
  };

  bool hasMemHost =
      (host && host->memoryBaseSlot) && (host && host->memorySizeSlot);

  auto emitLoadTyped = [&](ValueKind tk, std::int32_t off = 0) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    switch (tk) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      a.movzx(rax, byte_ptr(rax, off));
      break;
    case ValueKind::Short:
      a.movsx(rax, word_ptr(rax, off));
      break;
    case ValueKind::UShort:
      a.movzx(rax, word_ptr(rax, off));
      break;
    case ValueKind::Int:
      a.movsxd(rax, dword_ptr(rax, off));
      break;
    case ValueKind::UInt:
      a.mov(eax, dword_ptr(rax, off));
      break;
    case ValueKind::Float:
      a.movss(xmm0, dword_ptr(rax, off));
      a.cvtss2sd(xmm0, xmm0);
      a.movq(rax, xmm0);
      break;
    default:
      a.mov(rax, qword_ptr(rax, off));
      break;
    }
#else
    switch (tk) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      a.movzx(eax, byte_ptr(eax, off));
      a.xor_(edx, edx);
      break;
    case ValueKind::Short:
      a.movsx(eax, word_ptr(eax, off));
      a.xor_(edx, edx);
      break;
    case ValueKind::UShort:
      a.movzx(eax, word_ptr(eax, off));
      a.xor_(edx, edx);
      break;
    case ValueKind::Int:
      a.mov(eax, dword_ptr(eax, off));
      a.cdq();
      break;
    case ValueKind::UInt:
      a.mov(eax, dword_ptr(eax, off));
      a.xor_(edx, edx);
      break;
    case ValueKind::Float:
      a.movss(xmm0, dword_ptr(eax, off));
      a.cvtss2sd(xmm0, xmm0);
      a.movd(eax, xmm0);
      a.xor_(edx, edx);
      break;
    case ValueKind::Double:
      a.mov(edx, dword_ptr(eax, off + 4));
      a.mov(eax, dword_ptr(eax, off));
      break;
    default:
      a.mov(edx, dword_ptr(eax, off + 4));
      a.mov(eax, dword_ptr(eax, off));
      break;
    }
#endif
  };

  auto emitStoreTyped = [&](ValueKind tk, std::int32_t off = 0) {
#if ASMJIT_TARGET_ARCH_X86 == 64
    switch (tk) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      a.mov(byte_ptr(rdx, off), cl);
      break;
    case ValueKind::Short:
    case ValueKind::UShort:
      a.mov(word_ptr(rdx, off), cx);
      break;
    case ValueKind::Int:
    case ValueKind::UInt:
      a.mov(dword_ptr(rdx, off), ecx);
      break;
    case ValueKind::Float:
      a.movq(xmm0, rcx);
      a.cvtsd2ss(xmm0, xmm0);
      a.movss(dword_ptr(rdx, off), xmm0);
      break;
    default:
      a.mov(qword_ptr(rdx, off), rcx);
      break;
    }
#else
    switch (tk) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      a.mov(byte_ptr(ecx, off), al);
      break;
    case ValueKind::Short:
    case ValueKind::UShort:
      a.mov(word_ptr(ecx, off), ax);
      break;
    case ValueKind::Int:
    case ValueKind::UInt:
      a.mov(dword_ptr(ecx, off), eax);
      break;
    case ValueKind::Float:
      a.push(edx);
      a.push(eax);
      a.movsd(xmm0, qword_ptr(esp));
      a.cvtsd2ss(xmm0, xmm0);
      a.movss(dword_ptr(ecx, off), xmm0);
      a.add(esp, 8);
      break;
    default:
      a.mov(dword_ptr(ecx, off), eax);
      a.mov(dword_ptr(ecx, off + 4), edx);
      break;
    }
#endif
  };

  struct HArg {
    enum Kind { Imm, PtrImm, Imm32, Slot, Rax, Scratch, RspOff } kind;
    std::int64_t v = 0;
  };
  auto emitSetReg64 = [&](const Gp &r, const HArg &arg) {
    switch (arg.kind) {
    case HArg::Imm:
    case HArg::PtrImm:
      a.mov(r, imm(static_cast<std::uint64_t>(arg.v)));
      break;
    case HArg::Imm32:
      a.mov(r, imm(static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::Slot:
      a.mov(r, qword_ptr(rbp, static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::Rax:
      a.mov(r, rax);
      break;
    case HArg::Scratch:
      a.lea(r, qword_ptr(rbp, static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::RspOff:
      a.lea(r, qword_ptr(rsp, static_cast<std::int32_t>(arg.v)));
      break;
    }
  };
  auto emitSetStack64 = [&](const Mem &m, const HArg &arg) {
    switch (arg.kind) {
    case HArg::Rax:
      a.mov(m, rax);
      break;
    case HArg::Slot:
      a.mov(r10, qword_ptr(rbp, static_cast<std::int32_t>(arg.v)));
      a.mov(m, r10);
      break;
    case HArg::Scratch:
      a.lea(r10, qword_ptr(rbp, static_cast<std::int32_t>(arg.v)));
      a.mov(m, r10);
      break;
    case HArg::RspOff:
      a.lea(r10, qword_ptr(rsp, static_cast<std::int32_t>(arg.v)));
      a.mov(m, r10);
      break;
    default:
      a.mov(r10, imm(static_cast<std::uint64_t>(arg.v)));
      a.mov(m, r10);
      break;
    }
  };
  auto emitPushArg32 = [&](const HArg &arg) {
    switch (arg.kind) {
    case HArg::Imm:
      a.push(imm(static_cast<std::int32_t>(arg.v >> 32)));
      a.push(imm(static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::PtrImm:
    case HArg::Imm32:
      a.push(imm(static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::Slot:
      a.push(dword_ptr(rbp, static_cast<std::int32_t>(arg.v) + 4));
      a.push(dword_ptr(rbp, static_cast<std::int32_t>(arg.v)));
      break;
    case HArg::Rax:
      a.push(edx);
      a.push(eax);
      break;
    case HArg::Scratch:
      a.lea(ecx, dword_ptr(ebp, static_cast<std::int32_t>(arg.v)));
      a.push(ecx);
      break;
    case HArg::RspOff:
      a.lea(ecx, dword_ptr(esp, static_cast<std::int32_t>(arg.v)));
      a.push(ecx);
      break;
    }
  };
  auto callHost = [&](const void *fn, std::initializer_list<HArg> list) {
    std::vector<HArg> args(list);
    std::size_t n = args.size();
#if ASMJIT_TARGET_ARCH_X86 == 64
#if defined(_WIN32)
    const Gp regMap[4] = {rcx, rdx, r8, r9};
    std::size_t extra = n > 4 ? n - 4 : 0;
    std::int32_t total = 32 + static_cast<std::int32_t>(extra * 8);
    if (extra % 2 == 1) {
      total += 8;
    }
    if (n > 4) {
      a.sub(rsp, total);
    }
    for (std::size_t k = 4; k < n; ++k) {
      emitSetStack64(
          qword_ptr(rsp, 32 + static_cast<std::int32_t>((k - 4) * 8)), args[k]);
    }
    for (std::size_t k = 0; k < n && k < 4; ++k) {
      emitSetReg64(regMap[k], args[k]);
    }
    a.mov(rax, imm(reinterpret_cast<std::uint64_t>(fn)));
    a.call(rax);
    if (n > 4) {
      a.add(rsp, total);
    }
#else
    const Gp regMap[6] = {rdi, rsi, rdx, rcx, r8, r9};
    std::size_t extra = n > 6 ? n - 6 : 0;
    std::int32_t total = static_cast<std::int32_t>(extra * 8);
    if (extra % 2 == 1) {
      total += 8;
    }
    if (n > 6) {
      a.sub(rsp, total);
    }
    for (std::size_t k = 6; k < n; ++k) {
      emitSetStack64(qword_ptr(rsp, static_cast<std::int32_t>((k - 6) * 8)),
                     args[k]);
    }
    for (std::size_t k = 0; k < n && k < 6; ++k) {
      emitSetReg64(regMap[k], args[k]);
    }
    a.mov(rax, imm(reinterpret_cast<std::uint64_t>(fn)));
    a.call(rax);
    if (n > 6) {
      a.add(rsp, total);
    }
#endif
#else

    std::size_t pushed = 0;
    for (std::size_t k = n; k-- > 0;) {
      emitPushArg32(args[k]);
      switch (args[k].kind) {
      case HArg::Imm:
      case HArg::Slot:
      case HArg::Rax:
        pushed += 2;
        break;
      default:
        pushed += 1;
        break;
      }
    }
    a.mov(eax,
          imm(static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(fn))));
    a.call(eax);
    if (pushed > 0) {
      a.add(esp, static_cast<std::int32_t>(pushed * 4));
    }
#endif
  };
  auto hctx = [&]() -> HArg {
    return HArg{HArg::PtrImm, static_cast<std::int64_t>(
                                  reinterpret_cast<std::uintptr_t>(host->ctx))};
  };

  auto packArgs = [&](std::size_t count, std::size_t d) -> std::int32_t {
    std::int32_t base = static_cast<std::int32_t>(kScratchBase);
    for (std::size_t i = 0; i < count; ++i) {
      std::size_t slot = d - count + i;
      loadValueAt(stackSlot(slot));
      storeValueAt(base + static_cast<std::int32_t>(i * 16));
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.mov(byte_ptr(rbp, base + static_cast<std::int32_t>(i * 16) + 8),
            static_cast<int>(kindAt(slot)));
#else
      a.mov(byte_ptr(ebp, base + static_cast<std::int32_t>(i * 16) + 8),
            static_cast<int>(kindAt(slot)));
#endif
    }
    return base;
  };

  auto writeFrameStringAt = [&](const std::string &s,
                                std::int32_t baseOff) -> void {
    std::size_t total = static_cast<std::size_t>(strTotal(s));
    std::vector<std::uint8_t> buf(total, 0);
    if (!s.empty()) {
      std::memcpy(buf.data(), s.data(), s.size());
    }
#if ASMJIT_TARGET_ARCH_X86 == 64
    for (std::size_t off = 0; off < total; off += 8) {
      std::uint64_t word = 0;
      std::memcpy(&word, buf.data() + off, 8);
      a.mov(rax, word);
      a.mov(qword_ptr(rbp, baseOff + static_cast<std::int32_t>(off)), rax);
    }
#else
    for (std::size_t off = 0; off < total; off += 4) {
      std::uint32_t word = 0;
      std::memcpy(&word, buf.data() + off, 4);
      a.mov(eax, static_cast<std::int32_t>(word));
      a.mov(dword_ptr(ebp, baseOff + static_cast<std::int32_t>(off)), eax);
    }
#endif
  };

  auto packOne = [&](std::size_t valueSlot, ValueKind kind) -> std::int32_t {
    std::int32_t base = static_cast<std::int32_t>(kScratchBase);
    loadValueAt(stackSlot(valueSlot));
    storeValueAt(base);
#if ASMJIT_TARGET_ARCH_X86 == 64
    a.mov(byte_ptr(rbp, base + 8), static_cast<int>(kind));
#else
    a.mov(byte_ptr(ebp, base + 8), static_cast<int>(kind));
#endif
    return base;
  };

  auto typeSizeOf = [](const TypeRef &t) -> std::int32_t {
    switch (t.kind) {
    case ValueKind::Byte:
    case ValueKind::Bool:
    case ValueKind::UByte:
      return 1;
    case ValueKind::Short:
    case ValueKind::UShort:
      return 2;
    case ValueKind::Int:
    case ValueKind::UInt:
    case ValueKind::Float:
      return 4;
    default:
      return 8;
    }
  };

  struct JitState {
    std::size_t depth;
    std::uint8_t kinds[kMaxSlots];
  };
  std::vector<JitState> states(fn.code.size(), JitState{SIZE_MAX, {}});
  {
    std::vector<std::size_t> work;
    auto mergeAt = [&](std::size_t p, std::size_t d,
                       const std::uint8_t *ks) -> bool {
      if (p > fn.code.size()) {
        return false;
      }
      if (p == fn.code.size()) {
        return true;
      }
      JitState &s = states[p];
      if (s.depth != SIZE_MAX) {
        if (s.depth != d) {
          if (getenv("LVM_JIT_DEBUG")) {
            std::fprintf(stderr, "  merge depth mismatch @%zu: %zu vs %zu\n", p,
                         s.depth, d);
          }
          return false;
        }

        std::size_t n = d < kMaxSlots ? d : kMaxSlots;
        for (std::size_t i = 0; i < n; ++i) {
          if (s.kinds[i] != ks[i]) {
            if (getenv("LVM_JIT_DEBUG")) {
              std::fprintf(
                  stderr, "  merge kind mismatch @%zu slot %zu: %d vs %d\n", p,
                  i, static_cast<int>(s.kinds[i]), static_cast<int>(ks[i]));
            }
            return false;
          }
        }
        return true;
      }
      s.depth = d;
      std::memcpy(s.kinds, ks, kMaxSlots);
      work.push_back(p);
      return true;
    };
    bool flowOk = !fn.code.empty();
    std::uint8_t kinds0[kMaxSlots] = {};
    if (flowOk) {
      flowOk = mergeAt(0, 0, kinds0);
    }
    std::size_t rejectPos = 0;
    while (flowOk && !work.empty()) {
      std::size_t p = work.back();
      work.pop_back();
      rejectPos = p;
      const JitState s = states[p];
      Op op = static_cast<Op>(fn.code[p]);
      std::size_t len = instructionLength(fn.code, p);
      if (len == 0) {
        flowOk = false;
        break;
      }
      std::size_t next = p + len;
      bool hasFall = true, hasTarget = false;
      std::size_t target = 0;
      std::int32_t delta = 0;
      std::uint8_t pushKind = 0xFF;
      std::uint8_t topIdx =
          static_cast<std::uint8_t>((s.depth ? (s.depth - 1) : 0) % kMaxSlots);
      auto topKind = [&]() -> ValueKind {
        return static_cast<ValueKind>(s.kinds[topIdx]);
      };
      switch (op) {
      case Op::PushConst:
        delta = 1;
        pushKind =
            static_cast<std::uint8_t>(runtimeKind(constKind(readI32(p + 1))));
        break;
      case Op::PushLocal:
      case Op::PushLocalRaw: {

        std::int32_t li = readI32(p + 1);
        delta = 1;
        pushKind = static_cast<std::uint8_t>(localKind(li));
        break;
      }
      case Op::Dup:
        delta = 1;
        pushKind = s.kinds[topIdx];
        break;
      case Op::Pop:
        delta = -1;
        break;
      case Op::BindLocal:
        delta = -1;
        break;
      case Op::StringAppend:
        if (!host || host->stringAppendRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = -1;
        break;
      case Op::StoreLocal: {
        std::int32_t li = readI32(p + 1);
        bool isRef = li >= 0 &&
                     static_cast<std::size_t>(li) < fn.locals.size() &&
                     fn.locals[static_cast<std::size_t>(li)].reference;
        if (isRef && (!host || host->writeRefRaw == nullptr)) {
          flowOk = false;
        }
        delta = -1;
        break;
      }
      case Op::AddInt:
      case Op::SubInt:
      case Op::MulInt:
      case Op::DivInt:
        delta = -1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Int);
        break;
      case Op::EqInt:
      case Op::NeInt:
      case Op::LtInt:
      case Op::LeInt:
      case Op::GtInt:
      case Op::GeInt:
        delta = -1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Bool);
        break;
      case Op::AddFloat:
      case Op::SubFloat:
      case Op::MulFloat:
      case Op::DivFloat:
        delta = -1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Double);
        break;
      case Op::EqFloat:
      case Op::NeFloat:
      case Op::LtFloat:
      case Op::LeFloat:
      case Op::GtFloat:
      case Op::GeFloat:
        delta = -1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Bool);
        break;
      case Op::Jmp:
        hasFall = false;
        target = targetOf(p, len, true);
        hasTarget = true;
        break;
      case Op::JmpS:
        hasFall = false;
        target = targetOf(p, len, false);
        hasTarget = true;
        break;
      case Op::Jz:
      case Op::Jnz:
        delta = -1;
        target = targetOf(p, len, true);
        hasTarget = true;
        break;
      case Op::JzS:
      case Op::JnzS:
        delta = -1;
        target = targetOf(p, len, false);
        hasTarget = true;
        break;
      case Op::LtLocalConstJz: {
        std::int32_t t = readI32(p + 13);
        target = static_cast<std::size_t>(t);
        hasTarget = true;
        break;
      }
      case Op::Call: {
        std::int32_t fid = readI32(p + 1);
        std::uint8_t argc = readU8(p + 5);
        if (fid < 0 ||
            static_cast<std::size_t>(fid) >= program.functions.size() ||
            argc > 60) {
          flowOk = false;
          break;
        }
        delta = 1 - static_cast<std::int32_t>(argc);
        pushKind = static_cast<std::uint8_t>(
            program.functions[static_cast<std::size_t>(fid)].sig.ret.kind);
        break;
      }
      case Op::CallVirt: {
        if (!host || host->callVirt == nullptr) {
          flowOk = false;
          break;
        }
        std::int32_t slot = readI32(p + 1);
        std::uint8_t argc = readU8(p + 5);
        if (slot < 0 || argc == 0 || argc > 60 || s.depth < argc) {
          flowOk = false;
          break;
        }

        ValueKind ret = ValueKind::Void;
        for (const StructInfo &si : program.structs) {
          if (slot < static_cast<std::int32_t>(si.vtable.size()) &&
              si.vtable[slot] >= 0 &&
              static_cast<std::size_t>(si.vtable[slot]) <
                  program.functions.size()) {
            ret = program.functions[static_cast<std::size_t>(si.vtable[slot])]
                      .sig.ret.kind;
            break;
          }
        }
        delta = 1 - static_cast<std::int32_t>(argc);
        pushKind = static_cast<std::uint8_t>(ret);
        break;
      }
      case Op::CallModule: {
        if (!host || host->callModule == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t off = p + 1;
        std::string module = readStrAt(off);
        std::string symbol = readStrAt(off + 4 + module.size());
        std::size_t argcOff = off + 8 + module.size() + symbol.size();
        if (argcOff >= fn.code.size()) {
          flowOk = false;
          break;
        }
        std::uint8_t argc = readU8(argcOff);
        if (argc > 60) {
          flowOk = false;
          break;
        }
        delta = 1 - static_cast<std::int32_t>(argc);
        pushKind = readU8(argcOff + 1);
        break;
      }
      case Op::PushGlobal:
      case Op::StoreGlobal: {
        if (!host || host->globalSlot == nullptr ||
            host->globalValueRaw == nullptr ||
            host->setGlobalValueRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::int32_t idx = readI32(p + 1);
        if (idx < 0 ||
            static_cast<std::size_t>(idx) >= program.globals.size()) {
          flowOk = false;
          break;
        }
        delta = (op == Op::PushGlobal) ? 1 : -1;
        pushKind = static_cast<std::uint8_t>(
            program.globals[static_cast<std::size_t>(idx)].type.kind);
        break;
      }
      case Op::PushModuleGlobal:
      case Op::StoreModuleGlobal: {
        if (!host || host->moduleGlobalSlot == nullptr ||
            host->moduleGlobalKind == nullptr ||
            host->moduleGlobalValueRaw == nullptr ||
            host->setModuleGlobalValueRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t off = p + 1;
        std::string module = readStrAt(off);
        std::string symbol = readStrAt(off + 4 + module.size());
        std::int32_t gk =
            host->moduleGlobalKind(host->ctx, module.c_str(), symbol.c_str());
        if (gk < 0) {
          flowOk = false;
          break;
        }
        delta = (op == Op::PushModuleGlobal) ? 1 : -1;
        pushKind = static_cast<std::uint8_t>(gk);
        break;
      }
      case Op::Bin: {
        BinOp b = static_cast<BinOp>(readU8(p + 1));
        if (s.depth < 2) {
          flowOk = false;
          break;
        }
        ValueKind lk =
            static_cast<ValueKind>(s.kinds[(s.depth - 2) % kMaxSlots]);
        ValueKind rk =
            static_cast<ValueKind>(s.kinds[(s.depth - 1) % kMaxSlots]);
        bool ls = lk == ValueKind::String, rs = rk == ValueKind::String;
        bool lf = isFloatKind(lk), rf = isFloatKind(rk);
        bool li = isIntFamily(lk), ri = isIntFamily(rk);
        switch (b) {
        case BinOp::Add:
          if (ls || rs) {
            delta = -1;
            pushKind = static_cast<std::uint8_t>(ValueKind::String);
            break;
          }
          if (lf || rf) {
            delta = -1;
            pushKind = static_cast<std::uint8_t>(ValueKind::Double);
            break;
          }
          if (li && ri) {
            delta = -1;
            break;
          }
          flowOk = false;
          break;
        case BinOp::Sub:
        case BinOp::Mul:
        case BinOp::Div:
          if (ls || rs) {
            flowOk = false;
            break;
          }
          if (lf || rf) {
            delta = -1;
            pushKind = static_cast<std::uint8_t>(ValueKind::Double);
            break;
          }
          if (li && ri) {
            delta = -1;
            break;
          }
          flowOk = false;
          break;
        case BinOp::Mod:
          if (li && ri) {
            delta = -1;
            break;
          }
          flowOk = false;
          break;
        case BinOp::Eq:
        case BinOp::Ne:
        case BinOp::Lt:
        case BinOp::Le:
        case BinOp::Gt:
        case BinOp::Ge:
          delta = -1;
          pushKind = static_cast<std::uint8_t>(ValueKind::Bool);
          break;
        case BinOp::And:
        case BinOp::Or:
        case BinOp::BitOr:
        case BinOp::BitXor:
        case BinOp::BitAnd:
          if (li && ri) {
            delta = -1;
            break;
          }
          flowOk = false;
          break;
        case BinOp::Shl:
        case BinOp::Shr:

          if (li && ri && host && host->shiftRaw) {
            delta = -1;
            break;
          }
          flowOk = false;
          break;
        }
        break;
      }
      case Op::Un: {
        UnOp u = static_cast<UnOp>(readU8(p + 1));
        ValueKind tk = topKind();
        if (u == UnOp::Not) {
          if (!isIntFamily(tk)) {
            flowOk = false;
            break;
          }
          pushKind = static_cast<std::uint8_t>(ValueKind::Int);
        } else if (u == UnOp::Neg) {
          if (!isIntFamily(tk) && !isFloatKind(tk)) {
            flowOk = false;
            break;
          }
          pushKind = 0xFF;
        } else {
          if (!isIntFamily(tk)) {
            flowOk = false;
            break;
          }
          pushKind = 0xFF;
        }
        break;
      }
      case Op::NumCast: {
        ValueKind tk = static_cast<ValueKind>(readU8(p + 1));
        if (!isScalarKind(tk) || !isScalarKind(topKind())) {
          flowOk = false;
          break;
        }
        pushKind = static_cast<std::uint8_t>(tk);
        break;
      }
      case Op::Cast: {
        if (!host || host->castRaw == nullptr || host->internType == nullptr ||
            s.depth < 1) {
          flowOk = false;
          break;
        }
        std::size_t e = 0;
        TypeRef t = readTypeRefAt(p + 1, e);
        if (t.kind == ValueKind::Void) {
          flowOk = false;
          break;
        }
        pushKind = static_cast<std::uint8_t>(runtimeKind(t.kind));
        break;
      }
      case Op::AddLocalConst:
      case Op::AddLocalLocal: {
        std::int32_t la = readI32(p + 1);
        if (!isIntFamily(localKind(la))) {
          flowOk = false;
          break;
        }
        delta = 0;
        break;
      }
      case Op::Deref:
      case Op::StoreDeref: {
        if (!hasMemHost || host->readTypedRaw == nullptr ||
            host->writeTypedRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t e = 0;
        TypeRef t = readTypeRefAt(p + 1, e);
        if (t.kind == ValueKind::Void || isFloatKind(topKind())) {
          flowOk = false;
          break;
        }
        delta = (op == Op::Deref) ? 0 : -2;
        pushKind = static_cast<std::uint8_t>(t.kind);
        break;
      }
      case Op::FieldLoad:
      case Op::FieldStore: {
        if (!hasMemHost || host->fieldLoadRaw == nullptr ||
            host->fieldStoreRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t e = 0;
        TypeRef t = readTypeRefAt(p + 1, e);
        if (t.kind == ValueKind::Void || isFloatKind(topKind())) {
          flowOk = false;
          break;
        }
        delta = (op == Op::FieldLoad) ? 0 : -2;
        pushKind = static_cast<std::uint8_t>(t.kind);
        break;
      }
      case Op::FieldAddress: {
        if (!host || host->fieldAddressRaw == nullptr || s.depth < 1) {
          flowOk = false;
          break;
        }
        delta = 0;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::IndexAddress: {
        if (!host || host->indexAddressRaw == nullptr || s.depth < 2) {
          flowOk = false;
          break;
        }
        delta = -1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::IndexLoad:
      case Op::IndexStore: {
        if (!hasMemHost || host->indexLoadRaw == nullptr ||
            host->indexStoreRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t e = 0;
        TypeRef t = readTypeRefAt(p + 1, e);
        std::size_t need = (op == Op::IndexLoad) ? 1 : 2;
        if (t.kind == ValueKind::Void || s.depth < need + 1 ||
            isFloatKind(static_cast<ValueKind>(
                s.kinds[(s.depth - need - 1) % kMaxSlots])) ||
            isFloatKind(static_cast<ValueKind>(
                s.kinds[(s.depth - need) % kMaxSlots]))) {
          flowOk = false;
          break;
        }
        delta = (op == Op::IndexLoad) ? -1 : -3;
        pushKind = static_cast<std::uint8_t>(t.kind);
        break;
      }
      case Op::AddressOfLocal:
        if (!host || host->localRefRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      case Op::AddressOfData:
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      case Op::AllocStruct: {
        if (!host || host->allocStructRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Struct);
        break;
      }
      case Op::NewStruct: {
        if (!host || host->newStructRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::MakeArray: {
        if (!host || host->makeArrayRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::uint8_t count = readU8(p + 1);
        if (s.depth < count) {
          flowOk = false;
          break;
        }
        delta = 1 - static_cast<std::int32_t>(count);
        pushKind = static_cast<std::uint8_t>(ValueKind::Array);
        break;
      }
      case Op::MakeFixedArray: {
        if (!host || host->makeFixedArrayRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Array);
        break;
      }
      case Op::ArraySize: {
        if (!host || host->arraySizeRaw == nullptr) {
          flowOk = false;
          break;
        }
        ValueKind tk = topKind();
        if (tk != ValueKind::String && tk != ValueKind::Array &&
            tk != ValueKind::Ptr) {
          flowOk = false;
          break;
        }
        delta = 0;
        pushKind = static_cast<std::uint8_t>(ValueKind::Int);
        break;
      }
      case Op::ArrayPush: {
        if (!host || host->arrayPushRaw == nullptr || s.depth < 2 ||
            static_cast<ValueKind>(s.kinds[(s.depth - 2) % kMaxSlots]) !=
                ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = -2;
        break;
      }
      case Op::ArrayCapacity: {
        if (!host || host->arrayCapacityRaw == nullptr ||
            topKind() != ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = 0;
        pushKind = static_cast<std::uint8_t>(ValueKind::Int);
        break;
      }
      case Op::ArrayReserve:
      case Op::ArrayResize: {
        const bool isReserve = op == Op::ArrayReserve;
        if (!host || s.depth < 2 ||
            static_cast<ValueKind>(s.kinds[(s.depth - 2) % kMaxSlots]) !=
                ValueKind::Array ||
            (isReserve ? host->arrayReserveRaw == nullptr
                       : host->arrayResizeRaw == nullptr)) {
          flowOk = false;
          break;
        }
        delta = -2;
        break;
      }
      case Op::ArrayClear: {
        if (!host || host->arrayClearRaw == nullptr ||
            topKind() != ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = -1;
        break;
      }
      case Op::ArrayPop: {
        if (!host || host->arrayPopRaw == nullptr ||
            topKind() != ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = -1;
        break;
      }
      case Op::CopyArray: {
        if (!host || host->copyArrayRaw == nullptr ||
            topKind() != ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = 0;
        pushKind = static_cast<std::uint8_t>(ValueKind::Array);
        break;
      }
      case Op::ArrayInsert: {
        if (!host || host->arrayInsertRaw == nullptr || s.depth < 3 ||
            static_cast<ValueKind>(s.kinds[(s.depth - 3) % kMaxSlots]) !=
                ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = -3;
        break;
      }
      case Op::ArrayErase: {
        if (!host || host->arrayEraseRaw == nullptr || s.depth < 3 ||
            static_cast<ValueKind>(s.kinds[(s.depth - 3) % kMaxSlots]) !=
                ValueKind::Array) {
          flowOk = false;
          break;
        }
        delta = -3;
        break;
      }
      case Op::Malloc: {
        if (!host || host->callExtRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 0;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::Free: {
        if (!host || host->callExtRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = -1;
        break;
      }
      case Op::Print: {
        if (!host || host->printRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::uint8_t count = readU8(p + 1);
        if (s.depth < count) {
          flowOk = false;
          break;
        }
        delta = -static_cast<std::int32_t>(count);
        break;
      }
      case Op::Input: {
        if (!host || host->inputRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = readU8(p + 1) != 0 ? 0 : 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::String);
        break;
      }
      case Op::CallExt: {
        if (!host || host->callExtRaw == nullptr) {
          flowOk = false;
          break;
        }
        std::size_t off = p + 1;
        std::string name = readStrAt(off);
        std::size_t argcOff = off + 4 + name.size();
        if (argcOff >= fn.code.size()) {
          flowOk = false;
          break;
        }
        std::uint8_t argc = readU8(argcOff);
        if (argc > 60) {
          flowOk = false;
          break;
        }
        delta = 1 - static_cast<std::int32_t>(argc);
        pushKind = readU8(argcOff + 1);
        break;
      }
      case Op::CallNative: {
        std::int32_t sigIdx = 0;
        std::memcpy(&sigIdx, fn.code.data() + p + 1, sizeof(sigIdx));
        if (sigIdx < 0 ||
            static_cast<std::size_t>(sigIdx) >= program.nativeSigs.size()) {
          flowOk = false;
          break;
        }
        const lumen::NativeSig &sig =
            program.nativeSigs[static_cast<std::size_t>(sigIdx)];
        if (sig.params.size() > 60) {
          flowOk = false;
          break;
        }

        delta = 1 - static_cast<std::int32_t>(sig.params.size() + 1);
        pushKind = static_cast<std::uint8_t>(sig.ret.kind);
        break;
      }
      case Op::FunctionAddress: {
        if (!host || host->functionAddressRaw == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::ModuleFunctionAddress: {
        if (!host || host->moduleFunctionAddressRaw == nullptr ||
            host->internString == nullptr) {
          flowOk = false;
          break;
        }
        delta = 1;
        pushKind = static_cast<std::uint8_t>(ValueKind::Ptr);
        break;
      }
      case Op::ReturnLocal:
      case Op::ReturnConst:
      case Op::AddLocalsReturn:
      case Op::Return:
        hasFall = false;
        break;
      default:
        flowOk = false;
        break;
      }
      if (!flowOk) {
        break;
      }
      std::int64_t nd = static_cast<std::int64_t>(s.depth) + delta;
      if (nd < 0) {
        flowOk = false;
        break;
      }
      std::uint8_t ks[kMaxSlots];
      std::memcpy(ks, s.kinds, kMaxSlots);
      if (pushKind != 0xFF) {
        ks[static_cast<std::size_t>(nd - 1) % kMaxSlots] = pushKind;
      }
      if (hasFall && !mergeAt(next, static_cast<std::size_t>(nd), ks)) {
        flowOk = false;
        break;
      }
      if (hasTarget && !mergeAt(target, static_cast<std::size_t>(nd), ks)) {
        flowOk = false;
        break;
      }
    }
    if (!flowOk) {
      if (getenv("LVM_JIT_DEBUG")) {
        std::fprintf(stderr, "JIT reject: %s at pos %zu (op=%d)\n",
                     fn.name.c_str(), rejectPos,
                     rejectPos < fn.code.size()
                         ? static_cast<int>(fn.code[rejectPos])
                         : -1);
      }
      return false;
    }
  }

  std::size_t pos = 0;
  while (pos < fn.code.size()) {
    bindLabel(pos);
    Op op = static_cast<Op>(fn.code[pos]);
    std::size_t len = instructionLength(fn.code, pos);
    const JitState &st = states[pos];
    if (st.depth == SIZE_MAX) {
      pos += len;
      continue;
    }
    std::size_t depth = st.depth;
    std::memcpy(slotKind, st.kinds, kMaxSlots);
    switch (op) {
    case Op::PushConst: {
      std::int32_t idx = readI32(pos + 1);
      ValueKind ck = constKind(idx);
      if (ck == ValueKind::String) {

        if (!host || host->internString == nullptr) {
          return false;
        }
        const Constant &c = program.constants[static_cast<std::size_t>(idx)];
        setValueBits(static_cast<std::uint64_t>(
            host->internString(host->ctx, c.s.c_str())));
      } else if (ck == ValueKind::WideString) {
        if (!host || host->internWideString == nullptr) {
          return false;
        }
        const Constant &c = program.constants[static_cast<std::size_t>(idx)];
        setValueBits(static_cast<std::uint64_t>(
            host->internWideString(host->ctx, c.s.data(), c.s.size())));
      } else {
        setValueBits(constBits(idx));
      }
      storeValueAt(stackSlot(depth));

      kindAt(depth) = runtimeKind(ck);
      ++depth;
      break;
    }
    case Op::PushLocal:
    case Op::PushLocalRaw: {
      std::int32_t idx = readI32(pos + 1);
      TypeRef lt = localType(idx);
      if (op == Op::PushLocalRaw) {
        loadValueAt(localOff(static_cast<std::size_t>(idx)));
        storeValueAt(stackSlot(depth));
        kindAt(depth) = lt.kind;
        ++depth;
        break;
      }

      loadValueAt(localOff(static_cast<std::size_t>(idx)));
      storeValueAt(stackSlot(depth));
      kindAt(depth) = lt.kind;
      ++depth;
      break;
    }
    case Op::BindLocal: {
      std::int32_t idx = readI32(pos + 1);
      loadValueAt(stackSlot(depth - 1));
      storeValueAt(localOff(static_cast<std::size_t>(idx)));
      --depth;
      break;
    }
    case Op::StoreLocal: {
      std::int32_t idx = readI32(pos + 1);
      TypeRef lt = localType(idx);
      if (lt.reference) {
        if (!host || host->writeRefRaw == nullptr) {
          return false;
        }
        TypeRef stored = lt;
        stored.reference = false;
        std::int32_t typeId = host->internType(host->ctx, &stored);
        loadValueAt(localOff(static_cast<std::size_t>(idx)));
        callHost(host->writeRefRaw, {hctx(), HArg{HArg::Rax, 0},
                                     HArg{HArg::Slot, stackSlot(depth - 1)},
                                     HArg{HArg::Imm32, typeId}});
      } else {
        loadValueAt(stackSlot(depth - 1));
        storeValueAt(localOff(static_cast<std::size_t>(idx)));
      }
      --depth;
      break;
    }
    case Op::StringAppend: {
      std::int32_t idx = readI32(pos + 1);
      std::int32_t lo = localOff(static_cast<std::size_t>(idx));
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.lea(rax, qword_ptr(rbp, lo));

      callHost(host->stringAppendRaw, {hctx(), HArg{HArg::Rax, 1},
                                       HArg{HArg::Slot, stackSlot(depth - 1)}});
#else
      a.lea(eax, dword_ptr(ebp, lo));
      a.xor_(edx, edx);
      callHost(host->stringAppendRaw, {hctx(), HArg{HArg::Rax, 1},
                                       HArg{HArg::Slot, stackSlot(depth - 1)}});
#endif
      --depth;
      break;
    }
    case Op::Pop:
      --depth;
      break;
    case Op::Dup:
      loadValueAt(stackSlot(depth - 1));
      storeValueAt(stackSlot(depth));
      kindAt(depth) = kindAt(depth - 1);
      ++depth;
      break;
    case Op::AddInt:
    case Op::SubInt:
    case Op::MulInt:
    case Op::DivInt: {
      loadValueAt(stackSlot(depth - 2));
      loadOperandAt(stackSlot(depth - 1));
      if (op == Op::AddInt) {
        addValueOperand();
      } else if (op == Op::SubInt) {
        subValueOperand();
      } else if (op == Op::MulInt) {
        mulValueOperand();
      } else {
        divValueOperand(stackSlot(depth - 1));
      }
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = ValueKind::Int;
      --depth;
      break;
    }
    case Op::AddFloat:
    case Op::SubFloat:
    case Op::MulFloat:
    case Op::DivFloat: {
      std::int32_t d2 = stackSlot(depth - 2);
      std::int32_t d1 = stackSlot(depth - 1);
      a.movsd(xmm0, qword_ptr(rbp, d2));
      if (op == Op::AddFloat) {
        a.addsd(xmm0, qword_ptr(rbp, d1));
      } else if (op == Op::SubFloat) {
        a.subsd(xmm0, qword_ptr(rbp, d1));
      } else if (op == Op::MulFloat) {
        a.mulsd(xmm0, qword_ptr(rbp, d1));
      } else {
        a.divsd(xmm0, qword_ptr(rbp, d1));
      }
      a.movsd(qword_ptr(rbp, d2), xmm0);
      kindAt(depth - 1) = ValueKind::Double;
      --depth;
      break;
    }
    case Op::EqInt:
    case Op::NeInt:
    case Op::LtInt:
    case Op::LeInt:
    case Op::GtInt:
    case Op::GeInt: {
      loadValueAt(stackSlot(depth - 2));
      loadOperandAt(stackSlot(depth - 1));
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.cmp(rax, rdx);
      switch (op) {
      case Op::EqInt:
        a.sete(al);
        break;
      case Op::NeInt:
        a.setne(al);
        break;
      case Op::LtInt:
        a.setl(al);
        break;
      case Op::LeInt:
        a.setle(al);
        break;
      case Op::GtInt:
        a.setg(al);
        break;
      default:
        a.setge(al);
        break;
      }
      a.movzx(rax, al);
#else

      if (op == Op::GtInt || op == Op::LeInt) {
        a.xchg(eax, ecx);
        a.xchg(edx, ebx);
      }
      a.sub(eax, ecx);
      a.sbb(edx, ebx);
      if (op == Op::EqInt || op == Op::NeInt) {
        a.or_(eax, edx);
      }
      switch (op) {
      case Op::EqInt:
        a.sete(al);
        break;
      case Op::NeInt:
        a.setne(al);
        break;
      case Op::LtInt:
      case Op::GtInt:
        a.setl(al);
        break;
      case Op::LeInt:
      case Op::GeInt:
        a.setge(al);
        break;
      }
      a.movzx(eax, al);
      a.xor_(edx, edx);
#endif
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = ValueKind::Bool;
      --depth;
      break;
    }
    case Op::EqFloat:
    case Op::NeFloat:
    case Op::LtFloat:
    case Op::LeFloat:
    case Op::GtFloat:
    case Op::GeFloat: {
      a.movsd(xmm0, qword_ptr(rbp, stackSlot(depth - 2)));
      a.movsd(xmm1, qword_ptr(rbp, stackSlot(depth - 1)));
      a.ucomisd(xmm0, xmm1);

      switch (op) {
      case Op::EqFloat:
        a.sete(al);
        a.setnp(dl);
        a.and_(al, dl);
        break;
      case Op::NeFloat:
        a.sete(al);
        a.setnp(dl);
        a.and_(al, dl);
        a.xor_(al, 1);
        break;
      case Op::LtFloat:
        a.setb(al);
        a.setnp(dl);
        a.and_(al, dl);
        break;
      case Op::LeFloat:
        a.setbe(al);
        a.setnp(dl);
        a.and_(al, dl);
        break;
      case Op::GtFloat:
        a.seta(al);
        a.setnp(dl);
        a.and_(al, dl);
        break;
      default:
        a.setae(al);
        a.setnp(dl);
        a.and_(al, dl);
        break;
      }
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.movzx(rax, al);
#else
      a.movzx(eax, al);
      a.xor_(edx, edx);
#endif
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = ValueKind::Bool;
      --depth;
      break;
    }
    case Op::Jmp:
      a.jmp(jumpLabel(targetOf(pos, len, true)));
      break;
    case Op::JmpS:
      a.jmp(jumpLabel(targetOf(pos, len, false)));
      break;
    case Op::Jz:
    case Op::Jnz:
    case Op::JzS:
    case Op::JnzS: {
      bool wide = (op == Op::Jz || op == Op::Jnz);
      Label target = jumpLabel(targetOf(pos, len, wide));
      ValueKind k = kindAt(depth - 1);
      if (k == ValueKind::String) {
#if ASMJIT_TARGET_ARCH_X86 == 64

        Label slow = a.new_label(), nonzero = a.new_label(),
              done = a.new_label();
        loadValueAt(stackSlot(depth - 1));
        a.test(rax, rax);
        a.jz(slow);
        a.cmp(byte_ptr(rax, 0), imm(0));
        a.jne(nonzero);
        a.bind(slow);
        if (!host || host->stringTruthyRaw == nullptr) {
          return false;
        }
        callHost(host->stringTruthyRaw, {hctx(), HArg{HArg::Rax, 0}});
        a.jmp(done);
        a.bind(nonzero);
        a.mov(eax, 1);
        a.bind(done);
        a.test(eax, eax);
#else
        if (!host || host->stringTruthyRaw == nullptr) {
          return false;
        }
        loadValueAt(stackSlot(depth - 1));
        callHost(host->stringTruthyRaw, {hctx(), HArg{HArg::Rax, 0}});
        a.test(eax, eax);
#endif
      } else if (isFloatKind(k)) {
        loadTestZeroFloat(depth - 1);
      } else {
        loadTestZero(depth - 1);
      }
      if (op == Op::Jz || op == Op::JzS) {
        a.jz(target);
      } else {
        a.jnz(target);
      }
      --depth;
      break;
    }
    case Op::Bin: {

      BinOp b = static_cast<BinOp>(readU8(pos + 1));
      ValueKind lk = kindAt(depth - 2);
      ValueKind rk = kindAt(depth - 1);

      if (b == BinOp::Add && (lk == ValueKind::Ptr && rk != ValueKind::Int ||
                              rk == ValueKind::Ptr && lk != ValueKind::Int)) {
        return false;
      }
      bool strOp = (lk == ValueKind::String || rk == ValueKind::String);
      bool fpOp = !strOp && (isFloatKind(lk) || isFloatKind(rk));

      if (b == BinOp::Add && strOp) {
        if (!host || host->concatRaw == nullptr) {
          return false;
        }
        std::int32_t scratch = packArgs(2, depth);
        callHost(host->concatRaw,
                 {hctx(), HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, 2}});
        storeValueAt(stackSlot(depth - 2));
        kindAt(depth - 1) = ValueKind::String;
        --depth;
        break;
      }
      if (b == BinOp::Eq || b == BinOp::Ne || b == BinOp::Lt ||
          b == BinOp::Le || b == BinOp::Gt || b == BinOp::Ge) {

        bool unsignedOp = isUnsignedKind(lk) || isUnsignedKind(rk);
        if (strOp || fpOp || unsignedOp || !isIntFamily(lk) ||
            !isIntFamily(rk)) {
          if (!host || host->compareRaw == nullptr) {
            return false;
          }
          std::int32_t scratch = packArgs(2, depth);
          callHost(host->compareRaw,
                   {hctx(), HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, 2},
                    HArg{HArg::Imm32, static_cast<std::int32_t>(
                                          static_cast<std::uint8_t>(b))}});
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movsxd(rax, eax);
#else
          a.cdq();
#endif
          storeValueAt(stackSlot(depth - 2));
          kindAt(depth - 1) = ValueKind::Bool;
          --depth;
          break;
        }

        loadValueAt(stackSlot(depth - 2));
        loadOperandAt(stackSlot(depth - 1));
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.cmp(rax, rdx);
        switch (b) {
        case BinOp::Eq:
          a.sete(al);
          break;
        case BinOp::Ne:
          a.setne(al);
          break;
        case BinOp::Lt:
          a.setl(al);
          break;
        case BinOp::Le:
          a.setle(al);
          break;
        case BinOp::Gt:
          a.setg(al);
          break;
        default:
          a.setge(al);
          break;
        }
        a.movzx(rax, al);
#else

        if (b == BinOp::Gt || b == BinOp::Le) {
          a.xchg(eax, ecx);
          a.xchg(edx, ebx);
        }
        a.sub(eax, ecx);
        a.sbb(edx, ebx);
        if (b == BinOp::Eq || b == BinOp::Ne) {
          a.or_(eax, edx);
        }
        switch (b) {
        case BinOp::Eq:
          a.sete(al);
          break;
        case BinOp::Ne:
          a.setne(al);
          break;
        case BinOp::Lt:
        case BinOp::Gt:
          a.setl(al);
          break;
        case BinOp::Le:
        case BinOp::Ge:
          a.setge(al);
          break;
        }
        a.movzx(eax, al);
        a.xor_(edx, edx);
#endif
        storeValueAt(stackSlot(depth - 2));
        kindAt(depth - 1) = ValueKind::Int;
        --depth;
        break;
      }
      if (fpOp && (b == BinOp::Add || b == BinOp::Sub || b == BinOp::Mul ||
                   b == BinOp::Div)) {

        std::int32_t d2 = stackSlot(depth - 2);
        std::int32_t d1 = stackSlot(depth - 1);
        if (isFloatKind(lk)) {
          a.movsd(xmm0, qword_ptr(rbp, d2));
        } else {
          a.cvtsi2sd(xmm0, qword_ptr(rbp, d2));
        }
        if (isFloatKind(rk)) {
          a.movsd(xmm1, qword_ptr(rbp, d1));
        } else {
          a.cvtsi2sd(xmm1, qword_ptr(rbp, d1));
        }
        if (b == BinOp::Add) {
          a.addsd(xmm0, xmm1);
        } else if (b == BinOp::Sub) {
          a.subsd(xmm0, xmm1);
        } else if (b == BinOp::Mul) {
          a.mulsd(xmm0, xmm1);
        } else {
          a.divsd(xmm0, xmm1);
        }
        a.movsd(qword_ptr(rbp, d2), xmm0);
        kindAt(depth - 1) = ValueKind::Double;
        --depth;
        break;
      }

      loadValueAt(stackSlot(depth - 2));
      loadOperandAt(stackSlot(depth - 1));
      bool unsignedDiv = (b == BinOp::Div || b == BinOp::Mod) &&
                         (isUnsignedKind(lk) || isUnsignedKind(rk));
      if (unsignedDiv) {
        if (!host || host->divUnsignedRaw == nullptr) {
          return false;
        }
        callHost(host->divUnsignedRaw,
                 {hctx(), HArg{HArg::Rax, 0},
                  HArg{HArg::Slot, stackSlot(depth - 1)},
                  HArg{HArg::Imm32, b == BinOp::Mod ? 1 : 0}});
      } else if (b == BinOp::Mod) {
        divValueOperand(stackSlot(depth - 1), true);
      } else if (b == BinOp::And || b == BinOp::Or) {

#if ASMJIT_TARGET_ARCH_X86 == 64
        a.test(rax, rax);
        a.setne(al);
        a.movzx(rax, al);
        a.test(rdx, rdx);
        a.setne(dl);
        a.movzx(rdx, dl);
        if (b == BinOp::And) {
          a.and_(rax, rdx);
        } else {
          a.or_(rax, rdx);
        }
#else
        a.or_(eax, edx);
        a.setne(al);
        a.movzx(eax, al);
        a.xor_(edx, edx);
        a.or_(ecx, ebx);
        a.setne(cl);
        a.movzx(ecx, cl);
        if (b == BinOp::And) {
          a.and_(eax, ecx);
        } else {
          a.or_(eax, ecx);
        }
        a.xor_(edx, edx);
#endif
      } else if (b == BinOp::Add || b == BinOp::Sub) {
        if (b == BinOp::Add) {
          addValueOperand();
        } else {
          subValueOperand();
        }
      } else if (b == BinOp::Mul) {
        mulValueOperand();
      } else if (b == BinOp::Div) {
        divValueOperand(stackSlot(depth - 1));
      } else if (b == BinOp::Shl || b == BinOp::Shr) {
#if ASMJIT_TARGET_ARCH_X86 == 64

        a.mov(rcx, rdx);
        a.and_(rcx, imm(63));
        if (b == BinOp::Shl) {
          a.shl(rax, cl);
        } else {
          a.sar(rax, cl);
        }
#else
        if (!host || host->shiftRaw == nullptr) {
          return false;
        }
        callHost(host->shiftRaw, {hctx(), HArg{HArg::Rax, 0},
                                  HArg{HArg::Slot, stackSlot(depth - 1)},
                                  HArg{HArg::Imm32, b == BinOp::Shr ? 1 : 0}});
#endif
      } else {
#if ASMJIT_TARGET_ARCH_X86 == 64
        if (b == BinOp::BitOr) {
          a.or_(rax, rdx);
        } else if (b == BinOp::BitXor) {
          a.xor_(rax, rdx);
        } else {
          a.and_(rax, rdx);
        }
#else
        if (b == BinOp::BitOr) {
          a.or_(eax, ecx);
          a.or_(edx, ebx);
        } else if (b == BinOp::BitXor) {
          a.xor_(eax, ecx);
          a.xor_(edx, ebx);
        } else {
          a.and_(eax, ecx);
          a.and_(edx, ebx);
        }
#endif
      }
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = ValueKind::Bool;
      --depth;
      break;
    }
    case Op::Un: {
      UnOp u = static_cast<UnOp>(readU8(pos + 1));
      bool f = isFloatKind(kindAt(depth - 1));
      if (f && u != UnOp::Neg) {
        return false;
      }
      loadValueAt(stackSlot(depth - 1));
      if (u == UnOp::Neg) {
#if ASMJIT_TARGET_ARCH_X86 == 64
        if (f) {

          a.mov(rdx, imm(static_cast<std::uint64_t>(0x8000000000000000ULL)));
          a.xor_(rax, rdx);
        } else {
          a.neg(rax);
        }
#else
        if (f) {
          a.xor_(edx, static_cast<std::int32_t>(0x80000000u));
        } else {
          a.not_(edx);
          a.not_(eax);
          a.add(eax, 1);
          a.adc(edx, 0);
        }
#endif
      } else if (u == UnOp::Not) {
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.test(rax, rax);
        a.sete(al);
        a.movzx(rax, al);
#else
        a.or_(eax, edx);
        a.sete(al);
        a.movzx(eax, al);
        a.xor_(edx, edx);
#endif
      } else if (u == UnOp::BitNot) {
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.not_(rax);
#else
        a.not_(eax);
        a.not_(edx);
#endif
      } else if (u == UnOp::Inc) {
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.add(rax, 1);
#else
        a.add(eax, 1);
        a.adc(edx, 0);
#endif
      } else {
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.sub(rax, 1);
#else
        a.sub(eax, 1);
        a.sbb(edx, 0);
#endif
      }
      storeValueAt(stackSlot(depth - 1));
      if (u == UnOp::Not) {
        kindAt(depth - 1) = ValueKind::Int;
      }
      break;
    }
    case Op::NumCast: {

      ValueKind tk = static_cast<ValueKind>(readU8(pos + 1));
      if (!isScalarKind(tk)) {
        return false;
      }
      bool srcFloat = isFloatKind(kindAt(depth - 1));
      std::int32_t disp = stackSlot(depth - 1);
      if (isFloatKind(tk)) {
        if (!srcFloat) {
          a.cvtsi2sd(xmm0, qword_ptr(rbp, disp));
          a.movsd(qword_ptr(rbp, disp), xmm0);
        }
        kindAt(depth - 1) = ValueKind::Double;
      } else {
        loadValueAt(disp);
        if (srcFloat) {
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.cvttsd2si(rax, qword_ptr(rbp, disp));
#else
          a.push(dword_ptr(rbp, disp + 4));
          a.push(dword_ptr(rbp, disp));
          a.mov(eax, imm(static_cast<std::int32_t>(
                         reinterpret_cast<std::uintptr_t>(&jitDoubleToI64))));
          a.call(eax);
          a.add(esp, 8);
#endif
        }
        switch (tk) {
        case ValueKind::Bool:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.test(rax, rax);
          a.setne(al);
          a.movzx(rax, al);
#else
          a.or_(eax, edx);
          a.setne(al);
          a.movzx(eax, al);
          a.xor_(edx, edx);
#endif
          break;
        case ValueKind::Byte:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movzx(rax, al);
#else
          a.movzx(eax, al);
          a.xor_(edx, edx);
#endif
          break;
        case ValueKind::Short:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movsx(rax, ax);
#else
          a.movsx(eax, ax);
          a.cdq();
#endif
          break;
        case ValueKind::UByte:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movzx(rax, al);
#else
          a.movzx(eax, al);
          a.xor_(edx, edx);
#endif
          break;
        case ValueKind::UShort:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movzx(rax, ax);
#else
          a.movzx(eax, ax);
          a.xor_(edx, edx);
#endif
          break;
        case ValueKind::UInt:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.mov(eax, eax);
#else
          a.xor_(edx, edx);
#endif
          break;
        case ValueKind::Int:
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.movsxd(rax, eax);
#else
          a.cdq();
#endif
          break;
        case ValueKind::Long:
        case ValueKind::ULong:
        case ValueKind::LongLong:
        case ValueKind::ULongLong:
        default:
          break;
        }
        storeValueAt(disp);
        kindAt(depth - 1) = tk;
      }
      break;
    }
    case Op::Cast: {
      if (!host || host->castRaw == nullptr || host->internType == nullptr) {
        return false;
      }
      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      if (t.kind == ValueKind::Void) {
        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      std::uint8_t srcKind = static_cast<std::uint8_t>(kindAt(depth - 1));
      loadValueAt(stackSlot(depth - 1));
      callHost(host->castRaw,
               {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Imm32, srcKind},
                HArg{HArg::Imm32, typeId}});
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = runtimeKind(t.kind);
      break;
    }
    case Op::PushGlobal: {
      std::int32_t idx = readI32(pos + 1);
      if (!host || host->globalSlot == nullptr ||
          host->globalValueRaw == nullptr) {
        return false;
      }
      if (idx < 0 || static_cast<std::size_t>(idx) >= program.globals.size()) {
        return false;
      }
      ValueKind gk = program.globals[static_cast<std::size_t>(idx)].type.kind;
      std::int32_t slot = stackSlot(depth);
      if (isScalarKind(gk)) {
        std::int64_t *globalAddr = host->globalSlot(host->ctx, &program, idx);
        if (globalAddr != nullptr) {

#if ASMJIT_TARGET_ARCH_X86 == 64
          a.mov(rax, imm(reinterpret_cast<std::uint64_t>(globalAddr)));
          a.mov(rax, qword_ptr(rax));
          a.mov(qword_ptr(rbp, slot), rax);
#else
          a.mov(ecx, imm(static_cast<std::uint32_t>(
                         reinterpret_cast<std::uintptr_t>(globalAddr))));
          a.mov(eax, dword_ptr(ecx));
          a.mov(edx, dword_ptr(ecx, 4));
          a.mov(dword_ptr(rbp, slot), eax);
          a.mov(dword_ptr(rbp, slot + 4), edx);
#endif
        } else {
#if ASMJIT_TARGET_ARCH_X86 == 64
#if defined(_WIN32)
          a.sub(rsp, 32);
          a.mov(rcx, rbx);
          a.mov(rdx, imm(reinterpret_cast<std::uint64_t>(&program)));
          a.mov(r8d, idx);
          a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->globalSlot)));
          a.call(rax);
          a.add(rsp, 32);
#else
          a.mov(rdi, rbx);
          a.mov(rsi, imm(reinterpret_cast<std::uint64_t>(&program)));
          a.mov(edx, idx);
          a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->globalSlot)));
          a.call(rax);
#endif
          a.mov(rax, qword_ptr(rax));
          a.mov(qword_ptr(rbp, slot), rax);
#else
          a.push(imm(idx));
          a.push(imm(static_cast<std::int32_t>(
              reinterpret_cast<std::uintptr_t>(&program))));
          a.push(esi);
          a.mov(eax, imm(static_cast<std::int32_t>(
                         reinterpret_cast<std::uintptr_t>(host->globalSlot))));
          a.call(eax);
          a.add(esp, 12);
          a.mov(ecx, dword_ptr(eax));
          a.mov(edx, dword_ptr(eax, 4));
          a.mov(eax, ecx);
          a.mov(dword_ptr(rbp, slot), eax);
          a.mov(dword_ptr(rbp, slot + 4), edx);
#endif
        }
      } else {

        callHost(host->globalValueRaw,
                 {hctx(),
                  HArg{HArg::PtrImm,
                       static_cast<std::int64_t>(
                           reinterpret_cast<std::uintptr_t>(&program))},
                  HArg{HArg::Imm32, idx}});
        storeValueAt(slot);
      }
      kindAt(depth) = gk;
      ++depth;
      break;
    }
    case Op::StoreGlobal: {
      std::int32_t idx = readI32(pos + 1);
      if (!host || host->globalSlot == nullptr ||
          host->setGlobalValueRaw == nullptr) {
        return false;
      }
      if (idx < 0 || static_cast<std::size_t>(idx) >= program.globals.size()) {
        return false;
      }
      ValueKind gk = program.globals[static_cast<std::size_t>(idx)].type.kind;
      if (isScalarKind(gk)) {
        std::int64_t *globalAddr = host->globalSlot(host->ctx, &program, idx);
        loadValueAt(stackSlot(depth - 1));
        if (globalAddr != nullptr) {
#if ASMJIT_TARGET_ARCH_X86 == 64
          a.mov(rdx, imm(reinterpret_cast<std::uint64_t>(globalAddr)));
          a.mov(qword_ptr(rdx), rax);
#else
          a.mov(ecx, imm(static_cast<std::uint32_t>(
                         reinterpret_cast<std::uintptr_t>(globalAddr))));
          a.mov(dword_ptr(ecx), eax);
          a.mov(dword_ptr(ecx, 4), edx);
#endif
        } else {
          std::int32_t tmp = stackSlot(depth);
          storeValueAt(tmp);
#if ASMJIT_TARGET_ARCH_X86 == 64
#if defined(_WIN32)
          a.sub(rsp, 32);
          a.mov(rcx, rbx);
          a.mov(rdx, imm(reinterpret_cast<std::uint64_t>(&program)));
          a.mov(r8d, idx);
          a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->globalSlot)));
          a.call(rax);
          a.add(rsp, 32);
#else
          a.mov(rdi, rbx);
          a.mov(rsi, imm(reinterpret_cast<std::uint64_t>(&program)));
          a.mov(edx, idx);
          a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->globalSlot)));
          a.call(rax);
#endif
          a.mov(rdx, qword_ptr(rbp, tmp));
          a.mov(qword_ptr(rax), rdx);
#else
          a.push(imm(idx));
          a.push(imm(static_cast<std::int32_t>(
              reinterpret_cast<std::uintptr_t>(&program))));
          a.push(esi);
          a.mov(eax, imm(static_cast<std::int32_t>(
                         reinterpret_cast<std::uintptr_t>(host->globalSlot))));
          a.call(eax);
          a.add(esp, 12);
          a.mov(edx, dword_ptr(rbp, tmp));
          a.mov(dword_ptr(eax), edx);
          a.mov(edx, dword_ptr(rbp, tmp + 4));
          a.mov(dword_ptr(eax, 4), edx);
#endif
        }
      } else {

        loadValueAt(stackSlot(depth - 1));
        callHost(host->setGlobalValueRaw,
                 {hctx(),
                  HArg{HArg::PtrImm,
                       static_cast<std::int64_t>(
                           reinterpret_cast<std::uintptr_t>(&program))},
                  HArg{HArg::Imm32, idx}, HArg{HArg::Rax, 0}});
      }
      --depth;
      break;
    }
    case Op::PushModuleGlobal:
    case Op::StoreModuleGlobal: {
      if (!host || host->moduleGlobalSlot == nullptr ||
          host->moduleGlobalKind == nullptr ||
          host->moduleGlobalValueRaw == nullptr ||
          host->setModuleGlobalValueRaw == nullptr) {
        return false;
      }
      std::size_t off = pos + 1;
      std::string module = readStrAt(off);
      std::string symbol = readStrAt(off + 4 + module.size());
      std::int32_t gk =
          host->moduleGlobalKind(host->ctx, module.c_str(), symbol.c_str());
      if (gk < 0) {
        return false;
      }
      bool isStore = (op == Op::StoreModuleGlobal);
      bool libData =
          host->isLibraryData != nullptr &&
          host->isLibraryData(host->ctx, module.c_str(), symbol.c_str()) != 0;
      bool scalar = !libData && isScalarKind(static_cast<ValueKind>(gk));
      std::int32_t tmp = stackSlot(depth);
      if (isStore && scalar) {
        loadValueAt(stackSlot(depth - 1));
        storeValueAt(tmp);
      }
#if ASMJIT_TARGET_ARCH_X86 == 64

      std::int32_t mTotal = strTotal(module);
      std::int32_t sTotal = strTotal(symbol);
      std::int32_t shadow = 0;
#if defined(_WIN32)
      shadow = 32;
#endif
      a.sub(rsp, shadow + mTotal + sTotal);
      writeStackStringAt(module, shadow);
      writeStackStringAt(symbol, shadow + mTotal);
      if (scalar) {
#if defined(_WIN32)
        a.mov(rcx, rbx);
        a.lea(rdx, qword_ptr(rsp, shadow));
        a.lea(r8, qword_ptr(rsp, shadow + mTotal));
        a.mov(rax,
              imm(reinterpret_cast<std::uint64_t>(host->moduleGlobalSlot)));
        a.call(rax);
#else
        a.mov(rdi, rbx);
        a.lea(rsi, qword_ptr(rsp, shadow));
        a.lea(rdx, qword_ptr(rsp, shadow + mTotal));
        a.mov(rax,
              imm(reinterpret_cast<std::uint64_t>(host->moduleGlobalSlot)));
        a.call(rax);
#endif
        if (isStore) {
          a.mov(rdx, qword_ptr(rbp, tmp));
          a.mov(qword_ptr(rax), rdx);
        } else {
          a.mov(rax, qword_ptr(rax));
          a.mov(qword_ptr(rbp, tmp), rax);
        }
      } else {
        if (isStore) {
          loadValueAt(stackSlot(depth - 1));
          callHost(host->setModuleGlobalValueRaw,
                   {hctx(), HArg{HArg::RspOff, shadow},
                    HArg{HArg::RspOff, shadow + mTotal}, HArg{HArg::Rax, 0}});
        } else {
          callHost(host->moduleGlobalValueRaw,
                   {hctx(), HArg{HArg::RspOff, shadow},
                    HArg{HArg::RspOff, shadow + mTotal}});
          storeValueAt(tmp);
        }
      }
      a.add(rsp, shadow + mTotal + sTotal);
#else
      std::int32_t mTotal = strTotal(module);
      std::int32_t sTotal = strTotal(symbol);
      a.sub(esp, mTotal + sTotal);
      writeStackStringAt(module, 0);
      writeStackStringAt(symbol, mTotal);
      if (scalar) {
        a.mov(ecx, esp);
        a.lea(edx, dword_ptr(esp, mTotal));
        a.push(edx);
        a.push(ecx);
        a.push(esi);
        a.mov(eax,
              imm(static_cast<std::int32_t>(
                  reinterpret_cast<std::uintptr_t>(host->moduleGlobalSlot))));
        a.call(eax);
        a.add(esp, 12);
        if (isStore) {
          a.mov(ecx, dword_ptr(rbp, tmp));
          a.mov(dword_ptr(eax), ecx);
          a.mov(ecx, dword_ptr(rbp, tmp + 4));
          a.mov(dword_ptr(eax, 4), ecx);
        } else {
          a.mov(ecx, dword_ptr(eax));
          a.mov(edx, dword_ptr(eax, 4));
          a.mov(dword_ptr(rbp, tmp), ecx);
          a.mov(dword_ptr(rbp, tmp + 4), edx);
        }
      } else {
        if (isStore) {
          loadValueAt(stackSlot(depth - 1));
          callHost(host->setModuleGlobalValueRaw,
                   {hctx(), HArg{HArg::RspOff, 0}, HArg{HArg::RspOff, mTotal},
                    HArg{HArg::Rax, 0}});
        } else {
          callHost(host->moduleGlobalValueRaw,
                   {hctx(), HArg{HArg::RspOff, 0}, HArg{HArg::RspOff, mTotal}});
          storeValueAt(tmp);
        }
      }
      a.add(esp, mTotal + sTotal);
#endif
      if (isStore) {
        --depth;
      } else {
        kindAt(depth) = static_cast<ValueKind>(gk);
        ++depth;
      }
      break;
    }
    case Op::AddLocalConst: {
      std::int32_t local = readI32(pos + 1);
      std::int64_t imm64 = readI64(pos + 5);
      loadValueAt(localOff(static_cast<std::size_t>(local)));
      addValueImm(imm64);
      storeValueAt(localOff(static_cast<std::size_t>(local)));
      break;
    }
    case Op::AddLocalLocal: {
      std::int32_t la = readI32(pos + 1);
      std::int32_t lb = readI32(pos + 5);
      std::int32_t ld = readI32(pos + 9);
      loadValueAt(localOff(static_cast<std::size_t>(la)));
      loadOperandAt(localOff(static_cast<std::size_t>(lb)));
      addValueOperand();
      storeValueAt(localOff(static_cast<std::size_t>(ld)));
      break;
    }
    case Op::LtLocalConstJz: {
      std::int32_t local = readI32(pos + 1);
      std::int64_t imm64 = readI64(pos + 5);
      std::int32_t target = readI32(pos + 13);
      if (localIsFloat(local)) {
        return false;
      }
      loadValueAt(localOff(static_cast<std::size_t>(local)));
      cmpValueImm(imm64);
      a.jge(jumpLabel(static_cast<std::size_t>(target)));
      break;
    }
    case Op::ReturnLocal: {
      std::int32_t local = readI32(pos + 1);
      loadValueAt(localOff(static_cast<std::size_t>(local)));
      epilogue();
      break;
    }
    case Op::ReturnConst: {

      setValueBits(static_cast<std::uint64_t>(readI64(pos + 1)));
      epilogue();
      break;
    }
    case Op::AddLocalsReturn: {
      std::int32_t la = readI32(pos + 1);
      std::int32_t lb = readI32(pos + 5);
      loadValueAt(localOff(static_cast<std::size_t>(la)));
      loadOperandAt(localOff(static_cast<std::size_t>(lb)));
      addValueOperand();
      epilogue();
      break;
    }
    case Op::Return:
      if (fn.code[pos + 1] != 0) {
        loadValueAt(stackSlot(depth - 1));
      } else {
        zeroValue();
      }
      epilogue();
      break;
    case Op::Call: {
      std::int32_t fid = readI32(pos + 1);
      std::uint8_t argc = readU8(pos + 5);
      if (fid < 0 ||
          static_cast<std::size_t>(fid) >= program.functions.size() ||
          argc > 60) {
        return false;
      }
      for (std::size_t k = 0; k < argc; ++k) {
        std::int32_t src = stackSlot(depth - argc + k);
        std::int32_t dst = static_cast<std::int32_t>(kCallArgsBase + k * 8);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, qword_ptr(rbp, src));
        a.mov(qword_ptr(rbp, dst), rax);
#else
        a.mov(eax, dword_ptr(rbp, src));
        a.mov(dword_ptr(rbp, dst), eax);
        a.mov(eax, dword_ptr(rbp, src + 4));
        a.mov(dword_ptr(rbp, dst + 4), eax);
#endif
      }
      depth -= argc;

      Fn *slot = (host && host->callSlot)
                     ? host->callSlot(host->ctx, &program, fid)
                     : nullptr;
      Label callDone;
      if (slot != nullptr) {
        callDone = a.new_label();
        Label callSlow = a.new_label();
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, imm(reinterpret_cast<std::uint64_t>(slot)));
        a.mov(rax, qword_ptr(rax));
        a.test(rax, rax);
        a.jz(callSlow);
#if defined(_WIN32)
        a.sub(rsp, 32);
        a.lea(rcx, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
        a.mov(rdx, rbx);
        a.call(rax);
        a.add(rsp, 32);
#else
        a.lea(rdi, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
        a.mov(rsi, rbx);
        a.call(rax);
#endif
#else
        a.mov(eax, imm(static_cast<std::int32_t>(
                       reinterpret_cast<std::uintptr_t>(slot))));
        a.mov(eax, dword_ptr(eax));
        a.test(eax, eax);
        a.jz(callSlow);
        a.lea(edx, dword_ptr(ebp, static_cast<std::int32_t>(kCallArgsBase)));
        a.push(esi);
        a.push(edx);
        a.call(eax);
        a.add(esp, 8);
#endif
        a.jmp(callDone);
        a.bind(callSlow);
      }
#if ASMJIT_TARGET_ARCH_X86 == 64

#if defined(_WIN32)
      a.sub(rsp, 48);
      a.mov(rcx, rbx);
      a.mov(rdx, imm(reinterpret_cast<std::uint64_t>(&program)));
      a.mov(r8d, fid);
      a.lea(r9, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
      a.mov(dword_ptr(rsp, 32), static_cast<std::int32_t>(argc));
      a.mov(rax, imm(reinterpret_cast<std::uint64_t>(bridge)));
      a.call(rax);
      a.add(rsp, 48);
#else
      a.mov(rdi, rbx);
      a.mov(rsi, imm(reinterpret_cast<std::uint64_t>(&program)));
      a.mov(edx, fid);
      a.lea(rcx, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
      a.mov(r8d, static_cast<std::int32_t>(argc));
      a.mov(rax, imm(reinterpret_cast<std::uint64_t>(bridge)));
      a.call(rax);
#endif
#else

      a.lea(edx, dword_ptr(ebp, static_cast<std::int32_t>(kCallArgsBase)));
      a.push(imm(static_cast<std::int32_t>(argc)));
      a.push(edx);
      a.push(imm(fid));
      a.push(imm(static_cast<std::int32_t>(
          reinterpret_cast<std::uintptr_t>(&program))));
      a.push(esi);
      a.mov(eax, imm(static_cast<std::int32_t>(
                     reinterpret_cast<std::uintptr_t>(bridge))));
      a.call(eax);
      a.add(esp, 20);
#endif
      if (slot != nullptr) {
        a.bind(callDone);
      }
      storeValueAt(stackSlot(depth));
      kindAt(depth) =
          program.functions[static_cast<std::size_t>(fid)].sig.ret.kind;
      ++depth;
      break;
    }
    case Op::CallVirt: {
      if (!host || host->callVirt == nullptr) {
        return false;
      }
      std::int32_t slot = readI32(pos + 1);
      std::uint8_t argc = readU8(pos + 5);
      if (slot < 0 || argc == 0 || argc > 60) {
        return false;
      }

      for (std::size_t k = 0; k < argc; ++k) {
        std::int32_t src = stackSlot(depth - argc + k);
        std::int32_t dst = static_cast<std::int32_t>(kCallArgsBase + k * 8);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, qword_ptr(rbp, src));
        a.mov(qword_ptr(rbp, dst), rax);
#else
        a.mov(eax, dword_ptr(rbp, src));
        a.mov(dword_ptr(rbp, dst), eax);
        a.mov(eax, dword_ptr(rbp, src + 4));
        a.mov(dword_ptr(rbp, dst + 4), eax);
#endif
      }
      callHost(host->callVirt,
               {hctx(), HArg{HArg::Slot, stackSlot(depth - argc)},
                HArg{HArg::Imm32, slot},
                HArg{HArg::Scratch, static_cast<std::int32_t>(kCallArgsBase)},
                HArg{HArg::Imm32, static_cast<std::int32_t>(argc)}});
      storeValueAt(stackSlot(depth - argc));
      ValueKind ret = ValueKind::Void;
      for (const StructInfo &si : program.structs) {
        if (slot < static_cast<std::int32_t>(si.vtable.size()) &&
            si.vtable[slot] >= 0 &&
            static_cast<std::size_t>(si.vtable[slot]) <
                program.functions.size()) {
          ret = program.functions[static_cast<std::size_t>(si.vtable[slot])]
                    .sig.ret.kind;
          break;
        }
      }
      kindAt(depth - argc) = ret;
      depth = depth - argc + 1;
      break;
    }
    case Op::CallModule: {
      if (!host || host->callModule == nullptr) {
        return false;
      }
      std::size_t off = pos + 1;
      std::string module = readStrAt(off);
      std::string symbol = readStrAt(off + 4 + module.size());
      std::size_t argcOff = off + 8 + module.size() + symbol.size();
      if (argcOff >= fn.code.size()) {
        return false;
      }
      std::uint8_t argc = readU8(argcOff);
      if (argc > 60) {
        return false;
      }
      ValueKind retKind = static_cast<ValueKind>(readU8(argcOff + 1));
      for (std::size_t k = 0; k < argc; ++k) {
        std::int32_t src = stackSlot(depth - argc + k);
        std::int32_t dst = static_cast<std::int32_t>(kCallArgsBase + k * 8);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, qword_ptr(rbp, src));
        a.mov(qword_ptr(rbp, dst), rax);
#else
        a.mov(eax, dword_ptr(rbp, src));
        a.mov(dword_ptr(rbp, dst), eax);
        a.mov(eax, dword_ptr(rbp, src + 4));
        a.mov(dword_ptr(rbp, dst + 4), eax);
#endif
      }
      depth -= argc;
#if ASMJIT_TARGET_ARCH_X86 == 64

      std::int32_t mTotal = strTotal(module);
      std::int32_t sTotal = strTotal(symbol);
      std::int32_t shadow = 0;
#if defined(_WIN32)
      shadow = 48;
#endif
      a.sub(rsp, shadow + mTotal + sTotal);
      writeStackStringAt(module, shadow);
      writeStackStringAt(symbol, shadow + mTotal);

#if defined(_WIN32)
      a.mov(rcx, rbx);
      a.lea(rdx, qword_ptr(rsp, shadow));
      a.lea(r8, qword_ptr(rsp, shadow + mTotal));
      a.lea(r9, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
      a.mov(dword_ptr(rsp, 32), static_cast<std::int32_t>(argc));
      a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->callModule)));
      a.call(rax);
#else
      a.mov(rdi, rbx);
      a.lea(rsi, qword_ptr(rsp, shadow));
      a.lea(rdx, qword_ptr(rsp, shadow + mTotal));
      a.lea(rcx, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
      a.mov(r8d, static_cast<std::int32_t>(argc));
      a.mov(rax, imm(reinterpret_cast<std::uint64_t>(host->callModule)));
      a.call(rax);
#endif
      a.add(rsp, shadow + mTotal + sTotal);
#else
      std::int32_t mTotal = strTotal(module);
      std::int32_t sTotal = strTotal(symbol);
      a.sub(esp, mTotal + sTotal);
      writeStackStringAt(module, 0);
      writeStackStringAt(symbol, mTotal);
      a.mov(ecx, esp);
      a.lea(edx, dword_ptr(esp, mTotal));
      a.lea(ebx, dword_ptr(ebp, static_cast<std::int32_t>(kCallArgsBase)));
      a.push(imm(static_cast<std::int32_t>(argc)));
      a.push(ebx);
      a.push(edx);
      a.push(ecx);
      a.push(esi);
      a.mov(eax, imm(static_cast<std::int32_t>(
                     reinterpret_cast<std::uintptr_t>(host->callModule))));
      a.call(eax);
      a.add(esp, 20 + mTotal + sTotal);
#endif
      storeValueAt(stackSlot(depth));
      kindAt(depth) = static_cast<ValueKind>(retKind);
      ++depth;
      break;
    }
    case Op::Deref: {

      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      if (t.kind == ValueKind::Struct || t.kind == ValueKind::Array) {

        kindAt(depth - 1) = t.kind;
        break;
      }
      if (!hasMemHost || host->readTypedRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 1))) {
        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      Label slow = a.new_label(), done = a.new_label();
      loadValueAt(stackSlot(depth - 1));
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.mov(r10, imm(kLocalRefMagic));
      a.test(rax, r10);
#else
      a.test(edx, imm(kLocalRefMagicHigh));
#endif
      a.jne(slow);
      emitLoadTyped(t.kind);
      a.jmp(done);
      a.bind(slow);
      callHost(host->readTypedRaw,
               {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Imm32, typeId}});
      a.bind(done);
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = t.kind;
      break;
    }
    case Op::StoreDeref: {

      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      if (!hasMemHost || host->writeTypedRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 2))) {
        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      std::int32_t ptrSlot = stackSlot(depth - 2);
      std::int32_t valSlot = stackSlot(depth - 1);

      if (t.kind == ValueKind::String) {
        loadValueAt(ptrSlot);
        callHost(host->writeTypedRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Imm32, typeId},
                  HArg{HArg::Slot, valSlot}});
      } else {
        Label slow = a.new_label(), done = a.new_label();
#if ASMJIT_TARGET_ARCH_X86 == 64
        loadOperandAt(ptrSlot);
        a.mov(r10, imm(kLocalRefMagic));
        a.test(rdx, r10);
        a.jne(slow);
        a.mov(rcx, qword_ptr(rbp, valSlot));
        emitStoreTyped(t.kind);
#else
        loadOperandAt(ptrSlot);
        a.test(ebx, imm(kLocalRefMagicHigh));
        a.jne(slow);
        loadValueAt(valSlot);
        emitStoreTyped(t.kind);
#endif
        a.jmp(done);
        a.bind(slow);
        loadValueAt(ptrSlot);
        callHost(host->writeTypedRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Imm32, typeId},
                  HArg{HArg::Slot, valSlot}});
        a.bind(done);
      }
      depth -= 2;
      break;
    }
    case Op::FieldLoad: {
      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      std::uint32_t offset = static_cast<std::uint32_t>(readI32(e));
      if (!hasMemHost || host->fieldLoadRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 1))) {
        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      Label slow = a.new_label(), done = a.new_label();
      loadValueAt(stackSlot(depth - 1));

#if ASMJIT_TARGET_ARCH_X86 == 64
      a.mov(r10, imm(kLocalRefMagic));
      a.test(rax, r10);
#else
      a.test(edx, imm(kLocalRefMagicHigh));
#endif
      a.jne(slow);
      emitLoadTyped(t.kind, static_cast<std::int32_t>(offset));
      a.jmp(done);
      a.bind(slow);
      callHost(host->fieldLoadRaw,
               {hctx(), HArg{HArg::Rax, 0},
                HArg{HArg::Imm32, static_cast<std::int32_t>(offset)},
                HArg{HArg::Imm32, typeId}});
      a.bind(done);
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = t.kind;
      break;
    }
    case Op::FieldStore: {
      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      std::uint32_t offset = static_cast<std::uint32_t>(readI32(e));
      if (!hasMemHost || host->fieldStoreRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 2))) {
        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      std::int32_t baseSlot = stackSlot(depth - 2);
      std::int32_t valSlot = stackSlot(depth - 1);
      if (t.kind == ValueKind::String) {
        loadValueAt(baseSlot);
        callHost(host->fieldStoreRaw,
                 {hctx(), HArg{HArg::Rax, 0},
                  HArg{HArg::Imm32, static_cast<std::int32_t>(offset)},
                  HArg{HArg::Slot, valSlot}, HArg{HArg::Imm32, typeId}});
      } else {
        Label slow = a.new_label(), done = a.new_label();
        loadValueAt(baseSlot);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(r10, imm(kLocalRefMagic));
        a.test(rax, r10);
#else
        a.test(edx, imm(kLocalRefMagicHigh));
#endif
        a.jne(slow);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rdx, rax);
        a.mov(rcx, qword_ptr(rbp, valSlot));
        emitStoreTyped(t.kind, static_cast<std::int32_t>(offset));
#else
        a.mov(ecx, eax);
        a.mov(ebx, edx);
        loadValueAt(valSlot);
        emitStoreTyped(t.kind, static_cast<std::int32_t>(offset));
#endif
        a.jmp(done);
        a.bind(slow);
        loadValueAt(baseSlot);
        callHost(host->fieldStoreRaw,
                 {hctx(), HArg{HArg::Rax, 0},
                  HArg{HArg::Imm32, static_cast<std::int32_t>(offset)},
                  HArg{HArg::Slot, valSlot}, HArg{HArg::Imm32, typeId}});
        a.bind(done);
      }
      depth -= 2;
      break;
    }
    case Op::FieldAddress: {
      if (!host || host->fieldAddressRaw == nullptr) {
        return false;
      }
      std::uint32_t offset = static_cast<std::uint32_t>(readI32(pos + 1));
      loadValueAt(stackSlot(depth - 1));
      callHost(host->fieldAddressRaw,
               {hctx(), HArg{HArg::Rax, 0},
                HArg{HArg::Imm32, static_cast<std::int32_t>(offset)}});
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = ValueKind::Ptr;
      break;
    }
    case Op::IndexAddress: {
      if (!host || host->indexAddressRaw == nullptr) {
        return false;
      }
      std::size_t e = 0;
      TypeRef elem = readTypeRefAt(pos + 1, e);
      std::int32_t elemTypeId = host->internType(host->ctx, &elem);
      loadValueAt(stackSlot(depth - 2));
      callHost(host->indexAddressRaw, {hctx(), HArg{HArg::Rax, 0},
                                       HArg{HArg::Slot, stackSlot(depth - 1)},
                                       HArg{HArg::Imm32, elemTypeId}});
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = ValueKind::Ptr;
      --depth;
      break;
    }
    case Op::IndexLoad: {
      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      if (!hasMemHost || host->indexLoadRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 2)) ||
          isFloatKind(kindAt(depth - 1)) ||
          kindAt(depth - 2) == ValueKind::Ptr) {

        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      std::int32_t baseSlot = stackSlot(depth - 2);
      std::int32_t idxSlot = stackSlot(depth - 1);
      Label slow = a.new_label(), done = a.new_label();
#if ASMJIT_TARGET_ARCH_X86 == 64
      loadValueAt(baseSlot);
      ValueKind bk = kindAt(depth - 2);
      if (bk == ValueKind::Array) {

        a.mov(rdx, qword_ptr(rbp, idxSlot));
        a.cmp(dword_ptr(rax, 28), 0);
        a.jne(slow);
        a.mov(ecx, dword_ptr(rax, 24));
        a.mov(r10, qword_ptr(rax));
        a.imul(rdx, rcx);
        a.lea(rax, qword_ptr(r10, rdx));
      } else if (bk == ValueKind::String) {

        a.mov(rdx, qword_ptr(rbp, idxSlot));
        a.imul(rdx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
        a.add(rax, rdx);
      } else {
        a.mov(rdx, qword_ptr(rbp, idxSlot));
        a.imul(rdx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
        a.add(rax, rdx);
      }
      emitLoadTyped(t.kind);
#else
      loadValueAt(baseSlot);
      ValueKind bk = kindAt(depth - 2);
      if (bk == ValueKind::Array) {
        a.cmp(dword_ptr(eax, 28), 0);
        a.jne(slow);
        a.mov(ecx, dword_ptr(ebp, idxSlot));
        a.mov(ebx, dword_ptr(eax, 24));
        a.imul(ebx, ecx);
        a.mov(eax, dword_ptr(eax));
        a.add(eax, ebx);
      } else if (bk == ValueKind::String) {

        a.mov(ecx, dword_ptr(ebp, idxSlot));
        a.imul(ecx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
        a.add(eax, ecx);
      } else {
        a.mov(ecx, dword_ptr(ebp, idxSlot));
        a.imul(ecx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
        a.add(eax, ecx);
      }
      emitLoadTyped(t.kind);
#endif
      a.jmp(done);
      a.bind(slow);
      loadValueAt(baseSlot);
      callHost(host->indexLoadRaw,
               {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Slot, idxSlot},
                HArg{HArg::Imm32, typeId}});
      a.bind(done);
      storeValueAt(stackSlot(depth - 2));
      kindAt(depth - 1) = t.kind;
      --depth;
      break;
    }
    case Op::IndexStore: {
      std::size_t e = 0;
      TypeRef t = readTypeRefAt(pos + 1, e);
      if (!hasMemHost || host->indexStoreRaw == nullptr ||
          t.kind == ValueKind::Void || isFloatKind(kindAt(depth - 3)) ||
          isFloatKind(kindAt(depth - 2)) ||
          kindAt(depth - 3) == ValueKind::Ptr) {

        return false;
      }
      std::int32_t typeId = host->internType(host->ctx, &t);
      std::int32_t baseSlot = stackSlot(depth - 3);
      std::int32_t idxSlot = stackSlot(depth - 2);
      std::int32_t valSlot = stackSlot(depth - 1);
      if (t.kind == ValueKind::String) {

        loadValueAt(baseSlot);
        callHost(host->indexStoreRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Slot, idxSlot},
                  HArg{HArg::Slot, valSlot}, HArg{HArg::Imm32, typeId}});
      } else {
        Label slow = a.new_label(), done = a.new_label();
#if ASMJIT_TARGET_ARCH_X86 == 64
        loadOperandAt(baseSlot);
        ValueKind bk = kindAt(depth - 3);
        if (bk == ValueKind::Array) {
          a.cmp(dword_ptr(rdx, 28), 0);
          a.jne(slow);
          a.mov(rcx, qword_ptr(rdx));
          a.mov(r10, dword_ptr(rdx, 24));
          a.mov(rax, qword_ptr(rbp, idxSlot));
          a.imul(rax, r10);
          a.add(rcx, rax);
          a.mov(rdx, rcx);
        } else if (bk == ValueKind::String) {

          a.mov(rax, qword_ptr(rbp, idxSlot));
          a.imul(rax, imm(static_cast<std::int32_t>(typeSizeOf(t))));
          a.add(rdx, rax);
        } else {
          a.mov(rax, qword_ptr(rbp, idxSlot));
          a.imul(rax, imm(static_cast<std::int32_t>(typeSizeOf(t))));
          a.add(rdx, rax);
        }
        a.mov(rcx, qword_ptr(rbp, valSlot));
        emitStoreTyped(t.kind);
#else
        loadOperandAt(baseSlot);
        ValueKind bk = kindAt(depth - 3);
        if (bk == ValueKind::Array) {
          a.cmp(dword_ptr(ecx, 28), 0);
          a.jne(slow);
          a.mov(eax, dword_ptr(ecx));
          a.mov(edx, dword_ptr(ebp, idxSlot));
          a.mov(ebx, dword_ptr(ecx, 24));
          a.imul(ebx, edx);
          a.add(eax, ebx);
        } else if (bk == ValueKind::String) {

          a.mov(edx, dword_ptr(ebp, idxSlot));
          a.imul(edx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
          a.lea(eax, dword_ptr(ecx, edx));
        } else {
          a.mov(edx, dword_ptr(ebp, idxSlot));
          a.imul(edx, imm(static_cast<std::int32_t>(typeSizeOf(t))));
          a.lea(eax, dword_ptr(ecx, edx));
        }
        a.push(eax);
        loadValueAt(valSlot);
        a.pop(ebx);

        a.mov(ecx, ebx);
        emitStoreTyped(t.kind);
#endif
        a.jmp(done);
        a.bind(slow);
        loadValueAt(baseSlot);
        callHost(host->indexStoreRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Slot, idxSlot},
                  HArg{HArg::Slot, valSlot}, HArg{HArg::Imm32, typeId}});
        a.bind(done);
      }
      depth -= 3;
      break;
    }
    case Op::AddressOfLocal: {

      std::int32_t idx = readI32(pos + 1);
      if (idx < 0) {

        return false;
      }
      std::int32_t lo = localOff(static_cast<std::size_t>(idx));
#if ASMJIT_TARGET_ARCH_X86 == 64
      a.lea(rax, qword_ptr(rbp, lo));
#else
      a.lea(eax, dword_ptr(ebp, lo));
      a.xor_(edx, edx);
#endif
      callHost(host->localRefRaw, {hctx(), HArg{HArg::Rax, 0}});
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::Ptr;
      ++depth;
      break;
    }
    case Op::AddressOfData: {

      std::int32_t idx = readI32(pos + 1);
      std::int32_t lo = localOff(static_cast<std::size_t>(idx));
      loadValueAt(lo);
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::Ptr;
      ++depth;
      break;
    }
    case Op::AllocStruct:
    case Op::NewStruct: {
      auto callback =
          op == Op::AllocStruct ? host->allocStructRaw : host->newStructRaw;
      if (!host || callback == nullptr) {
        return false;
      }
      std::int32_t sid = readI32(pos + 1);
      callHost(callback, {hctx(),
                          HArg{HArg::PtrImm,
                               static_cast<std::int64_t>(
                                   reinterpret_cast<std::uintptr_t>(&program))},
                          HArg{HArg::Imm32, sid}});
      storeValueAt(stackSlot(depth));
      kindAt(depth) =
          op == Op::AllocStruct ? ValueKind::Struct : ValueKind::Ptr;
      ++depth;
      break;
    }
    case Op::MakeArray: {
      if (!host || host->makeArrayRaw == nullptr) {
        return false;
      }
      std::uint8_t count = readU8(pos + 1);
      std::size_t e = 0;
      TypeRef elem = readTypeRefAt(pos + 2, e);
      std::int32_t elemTypeId = host->internType(host->ctx, &elem);
      std::int32_t scratch = packArgs(count, depth);
      callHost(host->makeArrayRaw,
               {hctx(), HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, count},
                HArg{HArg::Imm32, elemTypeId}});
      storeValueAt(stackSlot(depth - count));
      kindAt(depth - count) = ValueKind::Array;
      depth = depth + 1 - count;
      break;
    }
    case Op::MakeFixedArray: {
      if (!host || host->makeFixedArrayRaw == nullptr) {
        return false;
      }
      std::uint8_t count = readU8(pos + 1);
      std::size_t e = 0;
      TypeRef elem = readTypeRefAt(pos + 2, e);
      std::int32_t elemTypeId = host->internType(host->ctx, &elem);
      callHost(host->makeFixedArrayRaw, {hctx(), HArg{HArg::Imm32, count},
                                         HArg{HArg::Imm32, elemTypeId}});
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::Array;
      ++depth;
      break;
    }
    case Op::ArraySize: {
      if (!host || host->arraySizeRaw == nullptr) {
        return false;
      }
      ValueKind bk = kindAt(depth - 1);
      std::int32_t slot = stackSlot(depth - 1);
      if (bk == ValueKind::Array) {
        Label slow = a.new_label(), done = a.new_label();
        loadValueAt(slot);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, qword_ptr(rax, 8));
#else
        a.mov(edx, dword_ptr(eax, 12));
        a.mov(eax, dword_ptr(eax, 8));
#endif
        a.jmp(done);
        a.bind(slow);
        loadValueAt(slot);
        callHost(host->arraySizeRaw,
                 {hctx(), HArg{HArg::Rax, 0},
                  HArg{HArg::Imm32, static_cast<std::int32_t>(bk)}});
        a.bind(done);
      } else {

        loadValueAt(slot);
        callHost(host->arraySizeRaw,
                 {hctx(), HArg{HArg::Rax, 0},
                  HArg{HArg::Imm32, static_cast<std::int32_t>(bk)}});
      }
      storeValueAt(slot);
      kindAt(depth - 1) = ValueKind::Int;
      break;
    }
    case Op::ArrayPush: {
      if (!host || host->arrayPushRaw == nullptr) {
        return false;
      }
      std::size_t e = 0;
      TypeRef elem = readTypeRefAt(pos + 1, e);
      std::int32_t elemTypeId = host->internType(host->ctx, &elem);
      std::int32_t arrSlot = stackSlot(depth - 2);
      std::int32_t valSlot = stackSlot(depth - 1);
      if (elem.kind == ValueKind::String) {

        std::int32_t scratch = packOne(depth - 1, elem.kind);
        loadValueAt(arrSlot);
        callHost(host->arrayPushRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Scratch, scratch},
                  HArg{HArg::Imm32, elemTypeId}});
      } else {
        Label slow = a.new_label(), done = a.new_label();
#if ASMJIT_TARGET_ARCH_X86 == 64
        loadOperandAt(arrSlot);

        a.mov(rax, qword_ptr(rdx, 16));
        a.cmp(rax, qword_ptr(rdx, 8));
        a.jbe(slow);
        a.mov(rax, qword_ptr(rdx));
        a.mov(rcx, qword_ptr(rdx, 8));
        a.imul(rcx, imm(static_cast<std::int32_t>(typeSizeOf(elem))));
        a.add(rax, rcx);
        a.mov(rdx, rax);
        a.mov(rcx, qword_ptr(rbp, valSlot));
        emitStoreTyped(elem.kind);

        a.mov(rdx, qword_ptr(rbp, arrSlot));
        a.mov(rcx, qword_ptr(rdx, 8));
        a.inc(rcx);
        a.mov(qword_ptr(rdx, 8), rcx);
#else
        loadOperandAt(arrSlot);
        a.mov(eax, dword_ptr(ecx, 16));
        a.cmp(eax, dword_ptr(ecx, 8));
        a.jbe(slow);
        a.mov(eax, dword_ptr(ecx));
        a.mov(ebx, dword_ptr(ecx, 8));
        a.imul(ebx, imm(static_cast<std::int32_t>(typeSizeOf(elem))));
        a.add(eax, ebx);
        a.push(eax);
        loadValueAt(valSlot);
        a.pop(ebx);
        a.mov(ecx, ebx);
        emitStoreTyped(elem.kind);
        a.mov(ecx, dword_ptr(rbp, arrSlot));
        a.inc(dword_ptr(ecx, 8));
#endif
        a.jmp(done);
        a.bind(slow);
        std::int32_t scratch = packOne(depth - 1, elem.kind);
        loadValueAt(arrSlot);
        callHost(host->arrayPushRaw,
                 {hctx(), HArg{HArg::Rax, 0}, HArg{HArg::Scratch, scratch},
                  HArg{HArg::Imm32, elemTypeId}});
        a.bind(done);
      }
      depth -= 2;
      break;
    }
    case Op::ArrayClear:
    case Op::ArrayPop: {
      if (!host || host->arrayClearRaw == nullptr ||
          host->arrayPopRaw == nullptr) {
        return false;
      }
      loadValueAt(stackSlot(depth - 1));
      callHost(op == Op::ArrayClear ? host->arrayClearRaw : host->arrayPopRaw,
               {hctx(), HArg{HArg::Rax, 0}});
      --depth;
      break;
    }
    case Op::CopyArray: {
      if (!host || host->copyArrayRaw == nullptr) {
        return false;
      }
      loadValueAt(stackSlot(depth - 1));
      callHost(host->copyArrayRaw, {hctx(), HArg{HArg::Rax, 0}});
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = ValueKind::Array;
      break;
    }
    case Op::ArrayInsert: {
      if (!host || host->arrayInsertRaw == nullptr) {
        return false;
      }
      std::size_t e = 0;
      TypeRef elem = readTypeRefAt(pos + 1, e);
      std::int32_t elemTypeId = host->internType(host->ctx, &elem);
      std::int32_t scratch = packOne(depth - 1, kindAt(depth - 1));
      loadValueAt(stackSlot(depth - 3));
      callHost(host->arrayInsertRaw,
               {hctx(), HArg{HArg::Rax, 0},
                HArg{HArg::Slot, stackSlot(depth - 2)},
                HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, elemTypeId}});
      depth -= 3;
      break;
    }
    case Op::ArrayErase: {
      if (!host || host->arrayEraseRaw == nullptr) {
        return false;
      }
      loadValueAt(stackSlot(depth - 3));
      callHost(host->arrayEraseRaw, {hctx(), HArg{HArg::Rax, 0},
                                     HArg{HArg::Slot, stackSlot(depth - 2)},
                                     HArg{HArg::Slot, stackSlot(depth - 1)}});
      depth -= 3;
      break;
    }
    case Op::ArrayCapacity: {
      if (!host || host->arrayCapacityRaw == nullptr) {
        return false;
      }
      loadValueAt(stackSlot(depth - 1));
      callHost(host->arrayCapacityRaw, {hctx(), HArg{HArg::Rax, 0}});
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = ValueKind::Int;
      break;
    }
    case Op::ArrayReserve:
    case Op::ArrayResize: {
      const bool isReserve = op == Op::ArrayReserve;
      void *fn = isReserve ? host->arrayReserveRaw : host->arrayResizeRaw;
      if (!host || fn == nullptr) {
        return false;
      }
      loadValueAt(stackSlot(depth - 2));
      callHost(fn, {hctx(), HArg{HArg::Rax, 0},
                    HArg{HArg::Slot, stackSlot(depth - 1)}});
      depth -= 2;
      break;
    }
    case Op::Malloc: {
      if (!host || host->callExtRaw == nullptr) {
        return false;
      }

      TypeRef ret(ValueKind::Ptr);
      std::int32_t retTypeId = host->internType(host->ctx, &ret);
      std::int32_t scratch = packOne(depth - 1, ValueKind::Int);
      writeFrameStringAt("malloc", static_cast<std::int32_t>(kScratchStrBase));
      callHost(host->callExtRaw,
               {hctx(),
                HArg{HArg::Scratch, static_cast<std::int32_t>(kScratchStrBase)},
                HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, 1},
                HArg{HArg::Imm32, retTypeId}});
      storeValueAt(stackSlot(depth - 1));
      kindAt(depth - 1) = ValueKind::Ptr;
      break;
    }
    case Op::Free: {
      if (!host || host->callExtRaw == nullptr) {
        return false;
      }
      TypeRef ret(ValueKind::Void);
      std::int32_t retTypeId = host->internType(host->ctx, &ret);
      std::int32_t scratch = packOne(depth - 1, ValueKind::Ptr);
      writeFrameStringAt("free", static_cast<std::int32_t>(kScratchStrBase));
      callHost(host->callExtRaw,
               {hctx(),
                HArg{HArg::Scratch, static_cast<std::int32_t>(kScratchStrBase)},
                HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, 1},
                HArg{HArg::Imm32, retTypeId}});
      --depth;
      break;
    }
    case Op::Print: {
      if (!host || host->printRaw == nullptr) {
        return false;
      }
      std::uint8_t count = readU8(pos + 1);
      std::uint8_t newline = readU8(pos + 2);
      std::int32_t scratch = packArgs(count, depth);
      callHost(host->printRaw,
               {hctx(), HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, count},
                HArg{HArg::Imm32, newline},
                HArg{HArg::PtrImm,
                     static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(
                         fn.code.data() + pos + 3))}});
      depth -= count;
      break;
    }
    case Op::Input: {
      if (!host || host->inputRaw == nullptr) {
        return false;
      }
      std::uint8_t hasPrompt = readU8(pos + 1);
      std::int32_t scratch = 0;
      if (hasPrompt != 0) {
        scratch = packArgs(1, depth);
      }
      callHost(host->inputRaw,
               {hctx(),
                HArg{HArg::Scratch,
                     scratch != 0 ? scratch
                                  : static_cast<std::int32_t>(kScratchBase)},
                HArg{HArg::Imm32, hasPrompt != 0 ? 1 : 0}});
      if (hasPrompt != 0) {
        --depth;
      }
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::String;
      ++depth;
      break;
    }
    case Op::CallExt: {
      if (!host || host->callExtRaw == nullptr) {
        return false;
      }
      std::size_t off = pos + 1;
      std::string name = readStrAt(off);
      std::size_t argcOff = off + 4 + name.size();
      std::uint8_t argc = readU8(argcOff);
      std::size_t e = 0;
      TypeRef ret = readTypeRefAt(argcOff + 1, e);
      std::int32_t retTypeId = host->internType(host->ctx, &ret);
      std::int32_t scratch = packArgs(argc, depth);
      writeFrameStringAt(name, static_cast<std::int32_t>(kScratchStrBase));
      callHost(host->callExtRaw,
               {hctx(),
                HArg{HArg::Scratch, static_cast<std::int32_t>(kScratchStrBase)},
                HArg{HArg::Scratch, scratch}, HArg{HArg::Imm32, argc},
                HArg{HArg::Imm32, retTypeId}});
      storeValueAt(stackSlot(depth - argc));
      kindAt(depth - argc) = ret.kind;
      depth = depth + 1 - argc;
      break;
    }
    case Op::CallNative: {
      std::int32_t sigIdx = 0;
      std::memcpy(&sigIdx, fn.code.data() + pos + 1, sizeof(sigIdx));
      if (sigIdx < 0 ||
          static_cast<std::size_t>(sigIdx) >= program.nativeSigs.size()) {
        return false;
      }
      const lumen::NativeSig &sig =
          program.nativeSigs[static_cast<std::size_t>(sigIdx)];
      std::size_t argc = sig.params.size();
      if (argc > 60 || depth < argc + 1) {
        return false;
      }

      for (std::size_t k = 0; k < argc; ++k) {
        std::int32_t src = stackSlot(depth - argc + k);
        std::int32_t dst = static_cast<std::int32_t>(kCallArgsBase + k * 8);
#if ASMJIT_TARGET_ARCH_X86 == 64
        a.mov(rax, qword_ptr(rbp, src));
        a.mov(qword_ptr(rbp, dst), rax);
#else
        a.mov(eax, dword_ptr(rbp, src));
        a.mov(dword_ptr(rbp, dst), eax);
        a.mov(eax, dword_ptr(rbp, src + 4));
        a.mov(dword_ptr(rbp, dst + 4), eax);
#endif
      }

      loadValueAt(stackSlot(depth - argc - 1));
      lumen::jit::NativeTramp tramp = nullptr;
      if (host->nativeTramp != nullptr) {
        tramp = reinterpret_cast<lumen::jit::NativeTramp>(
            host->nativeTramp(host->ctx, &sig));

        for (const TypeRef &param : sig.params) {
          if (param.kind == ValueKind::String || param.kind == ValueKind::Ptr ||
              param.kind == ValueKind::Struct) {
            tramp = nullptr;
            break;
          }
        }

        if (sig.ret.kind == ValueKind::Struct) {
          tramp = nullptr;
        }
      }
      Label nativeDone = a.new_label();
      Label nativeSlow = a.new_label();
      if (tramp != nullptr) {
#if ASMJIT_TARGET_ARCH_X86 == 64

        a.mov(rdx, rax);
        a.shr(rdx, 32);
        a.cmp(rdx, imm(static_cast<std::uint32_t>(lumen::kFuncHandleMagic)));
        a.je(nativeSlow);

        a.mov(r10, rax);
        a.lea(rdx, qword_ptr(rbp, static_cast<std::int32_t>(kCallArgsBase)));
        a.mov(rcx, r10);
        a.mov(rax, imm(reinterpret_cast<std::uint64_t>(tramp)));
        a.call(rax);
        a.jmp(nativeDone);
#else

        a.cmp(edx, imm(static_cast<std::uint32_t>(lumen::kFuncHandleMagic)));
        a.je(nativeSlow);

        a.lea(ecx, dword_ptr(ebp, static_cast<std::int32_t>(kCallArgsBase)));
        a.push(ecx);
        a.push(eax);
        a.mov(eax, imm(static_cast<std::int32_t>(
                       reinterpret_cast<std::uintptr_t>(tramp))));
        a.call(eax);

        if (sig.conv != lumen::NativeSig::CallConv::StdCall) {
          a.add(esp, 8);
        }
        a.jmp(nativeDone);
#endif
      }
      a.bind(nativeSlow);
      callHost(
          host->callNativeRaw,
          {hctx(),
           HArg{HArg::PtrImm, static_cast<std::int64_t>(
                                  reinterpret_cast<std::uintptr_t>(&program))},
           HArg{HArg::Imm32, sigIdx}, HArg{HArg::Rax, 0},
           HArg{HArg::Scratch, static_cast<std::int32_t>(kCallArgsBase)}});
      a.bind(nativeDone);
      storeValueAt(stackSlot(depth - argc - 1));
      kindAt(depth - argc - 1) = sig.ret.kind;
      depth -= argc;
      break;
    }
    case Op::FunctionAddress: {
      if (!host || host->functionAddressRaw == nullptr) {
        return false;
      }
      std::int32_t fid = readI32(pos + 1);
      std::uint8_t conv = readU8(pos + 5);
      callHost(
          host->functionAddressRaw,
          {hctx(),
           HArg{HArg::PtrImm, static_cast<std::int64_t>(
                                  reinterpret_cast<std::uintptr_t>(&program))},
           HArg{HArg::Imm32, fid},
           HArg{HArg::Imm32, static_cast<std::int32_t>(conv)}});
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::Ptr;
      ++depth;
      break;
    }
    case Op::ModuleFunctionAddress: {
      if (!host || host->moduleFunctionAddressRaw == nullptr ||
          host->internString == nullptr) {
        return false;
      }
      std::size_t off = pos + 1;
      std::string module = readStrAt(off);
      std::string symbol = readStrAt(off + 4 + module.size());
      std::size_t convOff = off + 8 + module.size() + symbol.size();
      if (convOff >= fn.code.size()) {
        return false;
      }
      std::uint8_t conv = readU8(convOff);
      std::int64_t modulePtr = host->internString(host->ctx, module.c_str());
      std::int64_t symbolPtr = host->internString(host->ctx, symbol.c_str());
      callHost(host->moduleFunctionAddressRaw,
               {hctx(), HArg{HArg::PtrImm, modulePtr},
                HArg{HArg::PtrImm, symbolPtr},
                HArg{HArg::Imm32, static_cast<std::int32_t>(conv)}});
      storeValueAt(stackSlot(depth));
      kindAt(depth) = ValueKind::Ptr;
      ++depth;
      break;
    }
    default:

      return false;
    }
    pos += len;
  }
  a.bind(endLabel);
  epilogue();
  return true;
#else

  (void)program;
  (void)fn;
  (void)bridge;
  (void)host;
  (void)code;
  return false;
#endif
}

NativeTramp buildNativeTramp(const NativeSig &sig, asmjit::JitRuntime &rt,
                             bool sret) {
  asmjit::CodeHolder code;
  if (code.init(rt.environment()) != asmjit::kErrorOk) {
    return nullptr;
  }
  asmjit::x86::Assembler a(&code);

#if ASMJIT_TARGET_ARCH_X86 == 64 && defined(_WIN32)

  const Gp gp[4] = {rcx, rdx, r8, r9};
  const Vec xs[4] = {xmm0, xmm1, xmm2, xmm3};

  const std::int32_t shift = sret ? 1 : 0;
  const std::size_t named =
      sig.variadic ? (sig.namedParams < sig.params.size() ? sig.namedParams
                                                          : sig.params.size())
                   : sig.params.size();

  std::vector<std::int32_t> placeGp(sig.params.size(), -1);
  std::vector<std::int32_t> placeXmm(sig.params.size(), -1);
  std::vector<std::int32_t> placeStack(sig.params.size(), -1);
  std::size_t stackSeq = 0;
  for (std::size_t i = 0; i < sig.params.size(); ++i) {
    const std::size_t slot = i + static_cast<std::size_t>(shift);
    ValueKind k = abiKind(sig.params[i]);
    bool isFloat = k == ValueKind::Float || k == ValueKind::Double;
    if (i < named) {
      if (slot < 4) {
        if (isFloat) {
          placeXmm[i] = static_cast<std::int32_t>(slot);
        } else {
          placeGp[i] = static_cast<std::int32_t>(slot);
        }
      } else {
        placeStack[i] = static_cast<std::int32_t>(stackSeq++);
      }
    } else {
      if (slot < 4) {
        placeGp[i] = static_cast<std::int32_t>(slot);
      } else {
        placeStack[i] = static_cast<std::int32_t>(stackSeq++);
      }
    }
  }
  std::int32_t total = 32 + static_cast<std::int32_t>(stackSeq * 8);
  if (stackSeq % 2 == 0) {
    total += 8;
  }

  a.mov(r11, rcx);
  a.mov(r10, rdx);
  a.sub(rsp, total);

  for (std::size_t i = 0; i < sig.params.size(); ++i) {
    if (placeStack[i] < 0) {
      continue;
    }
    const std::int32_t aoff =
        static_cast<std::int32_t>((i + static_cast<std::size_t>(shift)) * 8);
    ValueKind k = abiKind(sig.params[i]);
    Mem dst = qword_ptr(rsp, 32 + placeStack[i] * 8);
    if (k == ValueKind::Float) {
      a.movsd(xmm5, qword_ptr(r10, aoff));
      a.cvtsd2ss(xmm5, xmm5);
      a.movd(eax, xmm5);
      a.mov(dst, rax);
    } else if (k == ValueKind::Double || k == ValueKind::Long ||
               k == ValueKind::Ptr) {
      a.mov(rax, qword_ptr(r10, aoff));
      a.mov(dst, rax);
    } else {
      a.mov(eax, dword_ptr(r10, aoff));
      a.mov(dst, rax);
    }
  }

  for (std::size_t i = 0; i < sig.params.size(); ++i) {
    const std::int32_t aoff =
        static_cast<std::int32_t>((i + static_cast<std::size_t>(shift)) * 8);
    ValueKind k = abiKind(sig.params[i]);
    if (placeGp[i] >= 0) {
      if (i >= named || k == ValueKind::Long || k == ValueKind::Ptr) {

        a.mov(gp[placeGp[i]], qword_ptr(r10, aoff));
      } else {
        a.mov(gp[placeGp[i]], dword_ptr(r10, aoff));
      }
    } else if (placeXmm[i] >= 0) {
      if (k == ValueKind::Float) {
        a.movsd(xs[placeXmm[i]], qword_ptr(r10, aoff));
        a.cvtsd2ss(xs[placeXmm[i]], xs[placeXmm[i]]);
      } else {
        a.movq(xs[placeXmm[i]], qword_ptr(r10, aoff));
      }
    }
  }
  if (sret) {
    a.mov(rcx, qword_ptr(r10, 0));
  }

  a.xor_(eax, eax);
  a.call(r11);
  a.add(rsp, total);

  if (!sret) {
    switch (abiKind(sig.ret)) {
    case ValueKind::Double:
      a.movq(rax, xmm0);
      break;
    case ValueKind::Float:
      a.cvtss2sd(xmm0, xmm0);
      a.movq(rax, xmm0);
      break;
    case ValueKind::Byte:
    case ValueKind::Bool:
      a.movzx(eax, al);
      break;
    case ValueKind::Short:
      a.movsx(eax, ax);
      a.movsxd(rax, eax);
      break;
    case ValueKind::Int:
      a.movsxd(rax, eax);
      break;
    default:
      break;
    }
  }
  a.ret();
  NativeTramp fn = nullptr;
  if (rt.add(&fn, &code) == asmjit::kErrorOk) {
    return fn;
  }
  return nullptr;
#else

  auto argBytes = [&]() -> std::int32_t {
    std::int32_t n = 0;
    for (const TypeRef &t : sig.params) {

      ValueKind k = abiKind(t);
      n += (k == ValueKind::Double || k == ValueKind::Long) ? 8 : 4;
    }
    return n;
  };
  a.mov(eax, dword_ptr(esp, 4));
  a.mov(ecx, dword_ptr(esp, 8));
  for (std::size_t i = sig.params.size(); i-- > 0;) {
    ValueKind k = abiKind(sig.params[i]);
    std::int32_t off = static_cast<std::int32_t>(i * 8);
    if (k == ValueKind::Float) {

      a.movq(xmm0, qword_ptr(ecx, off));
      a.cvtsd2ss(xmm0, xmm0);
      a.movd(edx, xmm0);
      a.push(edx);
    } else if (k == ValueKind::Double || k == ValueKind::Long) {
      a.push(dword_ptr(ecx, off + 4));
      a.push(dword_ptr(ecx, off));
    } else {

      a.push(dword_ptr(ecx, off));
    }
  }
  a.call(eax);

  bool stdcall = sig.conv == lumen::NativeSig::CallConv::StdCall;
  if (!stdcall) {
    a.add(esp, argBytes());
  }
  switch (abiKind(sig.ret)) {
  case ValueKind::Float:
  case ValueKind::Double:

    a.sub(esp, 8);
    a.fstp(qword_ptr(esp));
    a.mov(eax, dword_ptr(esp));
    a.mov(edx, dword_ptr(esp, 4));
    a.add(esp, 8);
    break;
  case ValueKind::Byte:
  case ValueKind::Bool:
    a.movzx(eax, al);
    a.xor_(edx, edx);
    break;
  case ValueKind::Short:
    a.movsx(eax, ax);
    a.cdq();
    break;
  case ValueKind::Int:
    a.cdq();
    break;
  case ValueKind::Ptr:
    a.xor_(edx, edx);
    break;
  default:
    break;
  }

  if (stdcall) {
    a.ret(static_cast<std::uint16_t>(8));
  } else {
    a.ret();
  }
  NativeTramp fn = nullptr;
  if (rt.add(&fn, &code) == asmjit::kErrorOk) {
    return fn;
  }
  return nullptr;
#endif
}

} // namespace jit
} // namespace lumen
