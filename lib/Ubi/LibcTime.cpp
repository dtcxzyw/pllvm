// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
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

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long. Kept in sync with the layout
/// used by clock_gettime.
static std::optional<llvm::SmallVector<CType, 3>>
timespecFields(const TargetABI &ABI, CType TimeT) {
  std::optional<CTypeInfo> TimeInfo = ABI.getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI.getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;
  if (TimeInfo->Size == LongInfo->Size)
    return llvm::SmallVector<CType, 3>{TimeT, CType::Long};
  if (TimeInfo->Size != 8 || LongInfo->Size != 4)
    return std::nullopt;
  std::optional<CTypeInfo> PadInfo = ABI.getCType(CType::Int);
  if (!PadInfo || PadInfo->Size != 4)
    return std::nullopt;
  if (ABI.isLittleEndian())
    return llvm::SmallVector<CType, 3>{TimeT, CType::Long, CType::Int};
  return llvm::SmallVector<CType, 3>{TimeT, CType::Int, CType::Long};
}

/// Returns the index of tv_nsec in the field list returned by timespecFields.
static unsigned timespecNsecIndex(ArrayRef<CType> Fields,
                                  const TargetABI &ABI) {
  return Fields.size() == 3 && !ABI.isLittleEndian() ? 2 : 1;
}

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
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;

  std::optional<llvm::SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  if (!Fields) {
    Exec.reportError() << "nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "nanosleep: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &ReqPtr = Args[0].asPointer();
  auto [Obj, Offset] = Exec.verifyMemAccess(ReqPtr, Layout->Size,
                                            llvm::Align(Layout->Align), false);
  if (!Obj)
    return AnyValue::poison();

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);

  bool SecUndef = false;
  AnyValue SecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[0].Offset,
               Type::getIntNTy(Ctx.getContext(), TimeBits), &SecUndef);
  bool NsecUndef = false;
  AnyValue NsecValue =
      Ctx.load(*Obj, Offset + Layout->Fields[NsecIndex].Offset,
               Type::getIntNTy(Ctx.getContext(), LongBits), &NsecUndef);
  if (SecUndef || NsecUndef) {
    Exec.reportImmediateUB() << "nanosleep: uninitialized timespec.";
    return AnyValue::poison();
  }
  if (!SecValue.isInteger() || !NsecValue.isInteger())
    return AnyValue::poison();

  int64_t Sec = SecValue.asInteger().getSExtValue();
  int64_t Nsec = NsecValue.asInteger().getSExtValue();
  if (Sec < 0 || Nsec < 0 || Nsec >= 1'000'000'000) {
    setErrno(ErrnoInvalid);
    return AnyValue(APInt::getAllOnes(Exec.getIntSize()));
  }

  const auto &RemPtr = Args[1].asPointer();
  if (!RemPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto RemAccess = Exec.verifyMemAccess(RemPtr, Layout->Size,
                                          llvm::Align(Layout->Align), true);
    if (!RemAccess.first)
      return AnyValue::poison();
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::sleep(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::usleep(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::clockGetRes(ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(CType::TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  if (!TimeInfo || !LongInfo)
    return std::nullopt;

  std::optional<llvm::SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, CType::TimeT);
  if (!Fields) {
    Exec.reportError() << "clock_getres: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "clock_getres: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &ResPtr = Args[1].asPointer();
  if (!ResPtr.isNullPtr(0, Ctx.getDataLayout())) {
    auto [Obj, Offset] = Exec.verifyMemAccess(ResPtr, Layout->Size,
                                              llvm::Align(Layout->Align), true);
    if (!Obj)
      return AnyValue::poison();

    unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
    unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
    unsigned NsecIndex = timespecNsecIndex(*Fields, *ABI);

    Ctx.store(*Obj, Offset + Layout->Fields[0].Offset,
              AnyValue(APInt(TimeBits, 0)),
              Type::getIntNTy(Ctx.getContext(), TimeBits));
    Ctx.store(*Obj, Offset + Layout->Fields[NsecIndex].Offset,
              AnyValue(APInt(LongBits, 1)),
              Type::getIntNTy(Ctx.getContext(), LongBits));
  }

  return AnyValue(APInt(Exec.getIntSize(), 0));
}

std::optional<AnyValue> Libc::localtime(ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::gmtime(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::localtimeR(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::gmtimeR(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::mktime(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::timegm(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::strftime(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::difftime(ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::clockNanosleep(ArrayRef<AnyValue> Args,
                                             ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
