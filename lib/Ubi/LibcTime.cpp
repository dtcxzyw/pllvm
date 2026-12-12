// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"

#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<AnyValue> Libc::clock(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  auto Ns = Env.clock();
  int64_t Ticks =
      std::chrono::duration_cast<std::chrono::microseconds>(Ns).count();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::Long);
  if (!Info) {
    Exec.reportError() << "clock: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  if (!llvm::isIntN(Bits, Ticks)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Bits));
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Ticks), true));
}

std::optional<AnyValue> Libc::time(ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  auto Ns = Env.clockGetTime(0);
  int64_t SecVal = std::chrono::duration_cast<std::chrono::seconds>(Ns).count();

  std::optional<CTypeInfo> Info = ABI->getCType(CType::TimeT);
  if (!Info) {
    Exec.reportError() << "time: unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);

  const auto &Ptr = Args[0].asPointer();
  if (!Ptr.isNullPtr(0, Ctx.getDataLayout())) {
    if (!llvm::isIntN(Bits, SecVal)) {
      setErrno(ErrnoOverflow);
      return AnyValue(APInt::getAllOnes(Bits));
    }
    auto [Obj, Offset] =
        Exec.verifyMemAccess(Ptr, Info->Size, llvm::Align(Info->Align), true);
    if (!Obj)
      return AnyValue::poison();
    Ctx.store(*Obj, Offset,
              AnyValue(APInt(Bits, static_cast<uint64_t>(SecVal), true)),
              Type::getIntNTy(Ctx.getContext(), Bits));
  }

  if (!llvm::isIntN(Bits, SecVal)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Bits));
  }
  return AnyValue(APInt(Bits, static_cast<uint64_t>(SecVal), true));
}

std::optional<AnyValue> Libc::gettimeofday(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!TimeInfo || !LongInfo || !IntInfo) {
    Exec.reportError() << "gettimeofday: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout =
      ABI->layout({CType::TimeT, CType::Long});
  if (!Layout) {
    Exec.reportError() << "gettimeofday: unsupported target ABI.";
    return AnyValue::poison();
  }

  auto Ns = Env.clockGetTime(0);
  auto Secs = std::chrono::duration_cast<std::chrono::seconds>(Ns);
  auto Nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(Ns - Secs);
  int64_t SecVal = Secs.count();
  uint64_t UsecVal = static_cast<uint64_t>(Nsecs.count()) / 1000;

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  if (!llvm::isIntN(TimeBits, SecVal)) {
    setErrno(ErrnoOverflow);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  const auto &TvPtr = Args[0].asPointer();
  if (!TvPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] = Exec.verifyMemAccess(TvPtr, Layout->Size,
                                              llvm::Align(Layout->Align), true);
    if (!Obj)
      return AnyValue::poison();
    Ctx.store(*Obj, Layout->Fields[0].Offset,
              AnyValue(APInt(TimeBits, static_cast<uint64_t>(SecVal), true)),
              Type::getIntNTy(Ctx.getContext(), TimeBits));
    Ctx.store(*Obj, Layout->Fields[1].Offset,
              AnyValue(APInt(LongBits, UsecVal)),
              Type::getIntNTy(Ctx.getContext(), LongBits));
  }

  const auto &TzPtr = Args[1].asPointer();
  if (!TzPtr.isNullPtr(0, Ctx.getDataLayout())) {
    std::vector<uint8_t> Zeros(IntInfo->Size * 2, 0);
    if (!storeBytes(Args[1], Zeros, Exec))
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::nanosleep(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::sleep(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::usleep(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::clockGetRes(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
