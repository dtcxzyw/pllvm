// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/ErrorHandling.h"

#include <cerrno>
#include <cstdint>
#include <optional>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

static AnyValue intResult(int64_t Value, ExecutorBase &Exec) {
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(Value), true));
}

static bool verifyPointerRange(ExecutorBase &Exec, const AnyValue &Ptr,
                               uint64_t Size, bool IsStore) {
  auto Access = Exec.verifyMemAccess(Ptr.asPointer(), Size, Align(1), IsStore);
  return Access.first != nullptr;
}

std::optional<AnyValue> Libc::callThread(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)CB;
  if (!ABI)
    return std::nullopt;

  StringRef Name = Callee.getName();
  auto CheckPointer = [&](unsigned Index, StringRef Argument,
                          bool IsStore = false) -> bool {
    if (!checkNonNullPointer(Args[Index], Name, Argument, Exec, Ctx))
      return false;
    if (!verifyPointerRange(Exec, Args[Index], 1, IsStore)) {
      Exec.reportImmediateUB() << Name << ": invalid " << Argument << ".";
      return false;
    }
    return true;
  };

  if (Name == "pthread_self") {
    std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
    if (!LongInfo) {
      Exec.reportError() << "pthread_self: unsupported target ABI.";
      return AnyValue::poison();
    }
    return AnyValue(
        APInt(static_cast<unsigned>(LongInfo->Size * 8), uint64_t{1}));
  }
  if (Name == "pthread_key_create") {
    if (!CheckPointer(0, "key", true))
      return AnyValue::poison();
    constexpr uint32_t MaxKeys = 1024;
    if (NextThreadKey >= MaxKeys)
      return intResult(EAGAIN, Exec);
    uint32_t Key = NextThreadKey++;
    std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
    if (!IntInfo) {
      Exec.reportError() << "pthread_key_create: unsupported target ABI.";
      return AnyValue::poison();
    }
    std::vector<uint8_t> Bytes(static_cast<size_t>(IntInfo->Size), 0);
    for (uint64_t I = 0; I != IntInfo->Size; ++I) {
      unsigned Shift =
          ABI->isLittleEndian() ? I * 8 : (IntInfo->Size - 1 - I) * 8;
      Bytes[I] = static_cast<uint8_t>(Key >> Shift);
    }
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    ThreadSpecific[Key] = nullPointer();
    return intResult(0, Exec);
  }
  if (Name == "pthread_key_delete") {
    uint32_t Key = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    if (!ThreadSpecific.erase(Key))
      return intResult(EINVAL, Exec);
    return intResult(0, Exec);
  }
  if (Name == "pthread_getspecific") {
    uint32_t Key = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    auto It = ThreadSpecific.find(Key);
    if (It == ThreadSpecific.end())
      return nullPointer();
    return It->second;
  }
  if (Name == "pthread_setspecific") {
    uint32_t Key = static_cast<uint32_t>(Args[0].asInteger().getZExtValue());
    auto It = ThreadSpecific.find(Key);
    if (It == ThreadSpecific.end())
      return intResult(EINVAL, Exec);
    It->second = Args[1];
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutexattr_init") {
    if (!CheckPointer(0, "attr", true))
      return AnyValue::poison();
    std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
    if (!IntInfo) {
      Exec.reportError() << "pthread_mutexattr_init: unsupported target ABI.";
      return AnyValue::poison();
    }
    std::vector<uint8_t> Bytes(static_cast<size_t>(IntInfo->Size), 0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutexattr_destroy") {
    if (!CheckPointer(0, "attr"))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutexattr_setpshared") {
    if (!CheckPointer(0, "attr"))
      return AnyValue::poison();
    int PShared = static_cast<int>(Args[1].asInteger().getSExtValue());
    if (PShared != 0 && PShared != 1)
      return intResult(EINVAL, Exec);
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutexattr_setrobust") {
    if (!CheckPointer(0, "attr"))
      return AnyValue::poison();
    int Robust = static_cast<int>(Args[1].asInteger().getSExtValue());
    if (Robust != 0 && Robust != 1)
      return intResult(EINVAL, Exec);
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutex_init") {
    if (!CheckPointer(0, "mutex", true))
      return AnyValue::poison();
    if (!isNullPointer(Args[1], Ctx) && !CheckPointer(1, "attr"))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  if (Name == "pthread_mutex_destroy" || Name == "pthread_mutex_lock" ||
      Name == "pthread_mutex_trylock" || Name == "pthread_mutex_unlock" ||
      Name == "pthread_mutex_consistent") {
    if (!CheckPointer(0, "mutex", true))
      return AnyValue::poison();
    return intResult(0, Exec);
  }
  llvm_unreachable("unhandled pthread function");
}

} // namespace pllvm::ubi
