// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcProtos.inc"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/MathExtras.h"

#include <chrono>
#include <cstdint>
#include <optional>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::StringRef;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

static const LibcEntry *lookupLibcEntry(StringRef Name) {
  for (const LibcEntry &Entry : LibcEntries)
    if (Entry.Name == Name)
      return &Entry;
  return nullptr;
}

static bool matches(const TargetABI &ABI, const LibcEntry &Entry,
                    FunctionType *FT) {
  if (!ABI.matches(Entry.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() != Entry.VarArg)
    return false;
  if (FT->getNumParams() != Entry.Params.size())
    return false;
  for (unsigned I = 0; I != Entry.Params.size(); ++I)
    if (!ABI.matches(Entry.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Enforce the libcall-wide no-poison rule. Explicit noundef attributes are
/// already applied by the interpreter before the external-call hook; this
/// check mirrors the built-in Library so individual shims never inspect
/// isPoison() and so hand-written IR without noundef cannot reach asInteger().
static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : llvm::enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

/// Returns the fields of the target's struct timespec, including the explicit
/// padding used when time_t is wider than long.
///
/// glibc and musl both keep struct timespec compact when time_t and long have
/// the same size. On ILP32 with a 64-bit time_t, they add 32 bits of padding
/// so that tv_nsec is at offset 8 on little-endian and offset 12 on
/// big-endian. The padding field is only there to make the record size and
/// offsets match the guest ABI; the shim never writes it.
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

Libc::Libc(HostEnvironment &Env, llvm::ubi::Context &Ctx)
    : Env(Env), ABI(TargetABI::create(Ctx.getModule())) {}

std::optional<AnyValue> Libc::clockGetTime(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec, bool Time64) {
  if (!ABI)
    return std::nullopt;

  CType TimeT = Time64 ? CType::LongLong : CType::TimeT;
  std::optional<llvm::SmallVector<CType, 3>> Fields =
      timespecFields(*ABI, TimeT);
  if (!Fields) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  std::optional<CStructLayout> Layout = ABI->layout(*Fields);
  if (!Layout) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  const auto &Ptr = Args[1].asPointer();
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Ptr, Layout->Size, llvm::Align(Layout->Align), true);
  if (!Obj)
    return AnyValue::poison();

  std::optional<CTypeInfo> TimeInfo = ABI->getCType(TimeT);
  std::optional<CTypeInfo> LongInfo = ABI->getCType(CType::Long);
  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (!TimeInfo || !LongInfo || !IntInfo) {
    Exec.reportError() << "clock_gettime: unsupported target ABI.";
    return AnyValue::poison();
  }

  unsigned NsecIndex = 1;
  if (Fields->size() == 3 && !ABI->isLittleEndian())
    NsecIndex = 2;

  auto Ns =
      Env.clockGetTime(static_cast<int>(Args[0].asInteger().getSExtValue()));
  auto Secs = std::chrono::duration_cast<std::chrono::seconds>(Ns);
  auto Nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(Ns - Secs);
  int64_t SecVal = Secs.count();
  uint64_t NsecVal = static_cast<uint64_t>(Nsecs.count());

  unsigned TimeBits = static_cast<unsigned>(TimeInfo->Size * 8);
  unsigned LongBits = static_cast<unsigned>(LongInfo->Size * 8);
  unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  if (!llvm::isIntN(TimeBits, SecVal)) {
    // Linux's legacy 32-bit clock_gettime reports EOVERFLOW instead of
    // wrapping. errno is not modeled yet, so only the -1 return is visible.
    return AnyValue(APInt::getAllOnes(IntBits));
  }

  auto &Ctx = Exec.getContext();
  Ctx.store(*Obj, Layout->Fields[0].Offset,
            AnyValue(APInt(TimeBits, static_cast<uint64_t>(SecVal), true)),
            Type::getIntNTy(Ctx.getContext(), TimeBits));
  Ctx.store(*Obj, Layout->Fields[NsecIndex].Offset,
            AnyValue(APInt(LongBits, NsecVal)),
            Type::getIntNTy(Ctx.getContext(), LongBits));
  return AnyValue(APInt(IntBits, 0));
}

std::optional<AnyValue> Libc::call(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  const LibcEntry *Entry = lookupLibcEntry(Callee.getName());
  if (!Entry || !ABI || !matches(*ABI, *Entry, CB.getFunctionType()))
    return std::nullopt;

  if (Entry->Func == LibcFunc::ClockGetTime && !ABI->getCType(CType::TimeT))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  switch (Entry->Func) {
  case LibcFunc::ClockGetTime:
    return clockGetTime(Args, Exec, /*Time64=*/false);
  case LibcFunc::ClockGetTime64:
    return clockGetTime(Args, Exec, /*Time64=*/true);
  }
  llvm_unreachable("unhandled libc function");
}

} // namespace pllvm::ubi
