#ifndef RPJIT_HPP
#define RPJIT_HPP

#include "LmParser.hpp"
#include "asmjit/core/code_holder.h"
#include "asmjit/core/jit_runtime.h"
#include <cstdint>

namespace lumen {
namespace jit {

using Fn = std::int64_t (*)(std::int64_t *, void *);
using Bridge = std::int64_t (*)(void *ctx, const void *program,
                                std::int32_t fid, const std::int64_t *args,
                                std::uint8_t argc);
using NativeTramp = std::int64_t (*)(void *target, const std::int64_t *args);
#if defined(_WIN32) && !defined(_WIN64)
using NativeTrampStd = std::int64_t(__stdcall *)(void *target,
                                                 const std::int64_t *args);
#else
using NativeTrampStd = NativeTramp;
#endif
NativeTramp buildNativeTramp(const NativeSig &sig, asmjit::JitRuntime &rt,
                             bool sret = false);

struct JitValue {
  std::int64_t raw = 0;
  std::uint8_t kind = 0;
  std::uint8_t pad[7] = {};
};

struct JitHost {
  void *ctx = nullptr;
  std::int64_t (*callModule)(void *ctx, const char *module, const char *symbol,
                             const std::int64_t *args,
                             std::uint8_t argc) = nullptr;

  std::int64_t (*callVirt)(void *ctx, std::int64_t selfRaw, std::int32_t slot,
                           const std::int64_t *args,
                           std::uint8_t argc) = nullptr;
  std::int64_t *(*globalSlot)(void *ctx, const void *program,
                              std::int32_t index) = nullptr;
  std::int64_t *(*moduleGlobalSlot)(void *ctx, const char *module,
                                    const char *symbol) = nullptr;
  std::int32_t (*moduleGlobalKind)(void *ctx, const char *module,
                                   const char *symbol) = nullptr;
  std::uint8_t (*isLibraryData)(void *ctx, const char *module,
                                const char *symbol) = nullptr;
  Fn *(*callSlot)(void *ctx, const void *program, std::int32_t fid) = nullptr;

  unsigned char **(*memoryBaseSlot)(void *ctx) = nullptr;
  std::size_t *(*memorySizeSlot)(void *ctx) = nullptr;

  std::int32_t (*internType)(void *ctx, const void *typeRef) = nullptr;
  std::int64_t (*internString)(void *ctx, const char *s) = nullptr;
  std::int64_t (*internWideString)(void *ctx, const char *utf16Le,
                                   std::size_t byteLength) = nullptr;

  std::int64_t (*readTypedRaw)(void *ctx, std::int64_t ptr,
                               std::int32_t typeId) = nullptr;
  void (*writeTypedRaw)(void *ctx, std::int64_t ptr, std::int32_t typeId,
                        std::int64_t value) = nullptr;
  std::int64_t (*fieldLoadRaw)(void *ctx, std::int64_t base,
                               std::uint32_t offset,
                               std::int32_t typeId) = nullptr;
  void (*fieldStoreRaw)(void *ctx, std::int64_t base, std::uint32_t offset,
                        std::int64_t value, std::int32_t typeId) = nullptr;
  std::int64_t (*fieldAddressRaw)(void *ctx, std::int64_t base,
                                  std::uint32_t offset) = nullptr;
  std::int64_t (*indexLoadRaw)(void *ctx, std::int64_t base, std::int64_t index,
                               std::int32_t typeId) = nullptr;
  void (*indexStoreRaw)(void *ctx, std::int64_t base, std::int64_t index,
                        std::int64_t value, std::int32_t typeId) = nullptr;
  std::int64_t (*indexAddressRaw)(void *ctx, std::int64_t base,
                                  std::int64_t index,
                                  std::int32_t elemTypeId) = nullptr;
  std::int64_t (*readRefRaw)(void *ctx, std::int64_t ref,
                             std::int32_t typeId) = nullptr;
  void (*writeRefRaw)(void *ctx, std::int64_t ref, std::int64_t value,
                      std::int32_t typeId) = nullptr;

  std::int64_t (*concatRaw)(void *ctx, const JitValue *args,
                            std::uint32_t count) = nullptr;
  std::int32_t (*compareRaw)(void *ctx, const JitValue *args,
                             std::uint32_t count, std::uint8_t op) = nullptr;
  std::int64_t (*divUnsignedRaw)(void *ctx, std::uint64_t lhs,
                                 std::uint64_t rhs,
                                 std::uint8_t remainder) = nullptr;
  std::int64_t (*shiftRaw)(void *ctx, std::int64_t lhs, std::int64_t rhs,
                           std::uint8_t isRight) = nullptr;
  std::int64_t (*localRefRaw)(void *ctx, std::int64_t slotAddress) = nullptr;
  void (*stringAppendRaw)(void *ctx, std::int64_t slotAddress,
                          std::int64_t rhs) = nullptr;
  std::int32_t (*stringTruthyRaw)(void *ctx, std::int64_t s) = nullptr;
  std::int64_t (*resolveLocalRaw)(void *ctx, std::int64_t raw) = nullptr;
  std::int64_t (*castRaw)(void *ctx, std::int64_t raw, std::uint8_t srcKind,
                          std::int32_t typeId) = nullptr;

  std::int64_t (*arraySizeRaw)(void *ctx, std::int64_t arr,
                               std::uint8_t kind) = nullptr;
  std::int64_t (*arrayPushRaw)(void *ctx, std::int64_t arr, const JitValue *val,
                               std::int32_t elemTypeId) = nullptr;
  std::int64_t (*arrayInsertRaw)(void *ctx, std::int64_t arr,
                                 std::int64_t index, const JitValue *val,
                                 std::int32_t elemTypeId) = nullptr;
  void (*arrayEraseRaw)(void *ctx, std::int64_t arr, std::int64_t index,
                        std::int64_t count) = nullptr;
  void (*arrayPopRaw)(void *ctx, std::int64_t arr) = nullptr;
  void (*arrayClearRaw)(void *ctx, std::int64_t arr) = nullptr;
  std::int64_t (*copyArrayRaw)(void *ctx, std::int64_t arr) = nullptr;
  std::int64_t (*makeArrayRaw)(void *ctx, const JitValue *args,
                               std::uint8_t count,
                               std::int32_t elemTypeId) = nullptr;
  std::int64_t (*makeFixedArrayRaw)(void *ctx, std::uint8_t count,
                                    std::int32_t elemTypeId) = nullptr;
  std::int64_t (*arrayCapacityRaw)(void *ctx, std::int64_t arr) = nullptr;
  void (*arrayReserveRaw)(void *ctx, std::int64_t arr,
                          std::int64_t count) = nullptr;
  void (*arrayResizeRaw)(void *ctx, std::int64_t arr,
                         std::int64_t count) = nullptr;

  std::int64_t (*allocStructRaw)(void *ctx, const void *program,
                                 std::int32_t sid) = nullptr;
  std::int64_t (*newStructRaw)(void *ctx, const void *program,
                               std::int32_t sid) = nullptr;
  std::int64_t (*callExtRaw)(void *ctx, const char *name, const JitValue *args,
                             std::uint8_t argc,
                             std::int32_t retTypeId) = nullptr;
  std::int64_t (*callNativeRaw)(void *ctx, const void *program,
                                std::int32_t sigIdx, std::int64_t handle,
                                const std::int64_t *args) = nullptr;
  std::int64_t (*nativeTramp)(void *ctx, const void *sig) = nullptr;
  std::int64_t (*inputRaw)(void *ctx, const JitValue *args,
                           std::uint8_t argc) = nullptr;
  void (*printRaw)(void *ctx, const JitValue *args, std::uint8_t count,
                   std::uint8_t newline, const std::uint8_t *codes) = nullptr;

  std::int64_t (*globalValueRaw)(void *ctx, const void *program,
                                 std::int32_t idx) = nullptr;
  void (*setGlobalValueRaw)(void *ctx, const void *program, std::int32_t idx,
                            std::int64_t raw) = nullptr;
  std::int64_t (*moduleGlobalValueRaw)(void *ctx, const char *module,
                                       const char *symbol) = nullptr;
  void (*setModuleGlobalValueRaw)(void *ctx, const char *module,
                                  const char *symbol,
                                  std::int64_t raw) = nullptr;

  std::int64_t (*functionAddressRaw)(void *ctx, const void *program,
                                     std::int32_t fid,
                                     std::uint8_t callConv) = nullptr;
  std::int64_t (*moduleFunctionAddressRaw)(void *ctx, const char *module,
                                           const char *symbol,
                                           std::uint8_t callConv) = nullptr;
};

bool compileFunction(const Program &program, const FunctionInfo &fn,
                     Bridge bridge, asmjit::CodeHolder *code,
                     const JitHost *host = nullptr);

} // namespace jit
} // namespace lumen

#endif
