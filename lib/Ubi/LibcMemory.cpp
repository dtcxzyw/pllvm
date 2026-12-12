// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"
#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <cstdint>
#include <optional>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::Function;
using llvm::FunctionType;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

namespace {

enum class MemoryOp {
  Memcpy,
  Memmove,
  Memset,
  Mempcpy,
  Bcopy,
  Bzero,
  Memccpy,
};

struct MemoryFunction {
  StringRef Name;
  MemoryOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

const CType MemcpyParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
const CType MemmoveParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
const CType MemsetParams[] = {CType::Ptr, CType::Int, CType::SizeT};
const CType MempcpyParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
const CType BcopyParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
const CType BzeroParams[] = {CType::Ptr, CType::SizeT};
const CType MemccpyParams[] = {CType::Ptr, CType::Ptr, CType::Int,
                               CType::SizeT};

const MemoryFunction MemoryFunctions[] = {
    {"memcpy", MemoryOp::Memcpy, CType::Ptr, MemcpyParams},
    {"memmove", MemoryOp::Memmove, CType::Ptr, MemmoveParams},
    {"memset", MemoryOp::Memset, CType::Ptr, MemsetParams},
    {"mempcpy", MemoryOp::Mempcpy, CType::Ptr, MempcpyParams},
    {"bcopy", MemoryOp::Bcopy, CType::Void, BcopyParams},
    {"bzero", MemoryOp::Bzero, CType::Void, BzeroParams},
    {"memccpy", MemoryOp::Memccpy, CType::Ptr, MemccpyParams},
};

} // namespace

static const MemoryFunction *lookupMemoryFunction(StringRef Name) {
  for (const MemoryFunction &Function : MemoryFunctions)
    if (Function.Name == Name)
      return &Function;
  return nullptr;
}

static bool matchesSignature(const TargetABI &ABI,
                             const MemoryFunction &Function, FunctionType *FT) {
  if (FT->isVarArg() || FT->getNumParams() != Function.Params.size())
    return false;
  if (!ABI.matches(Function.Return, FT->getReturnType()))
    return false;
  for (unsigned I = 0; I != Function.Params.size(); ++I)
    if (!ABI.matches(Function.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Reports immediate UB for the first poison argument. The built-in library
/// performs the same check, but this hook runs before the fallback.
static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (unsigned I = 0; I != Args.size(); ++I) {
    if (!Args[I].isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

std::optional<AnyValue> Libc::callMemory(Function &Callee, llvm::CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  const MemoryFunction *Function = lookupMemoryFunction(Callee.getName());
  if (!Function)
    return std::nullopt;

  FunctionType *FT = CB.getFunctionType();
  if (!matchesSignature(*ABI, *Function, FT))
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  switch (Function->Op) {
  case MemoryOp::Memcpy: {
    uint64_t Length = Args[2].asInteger().getZExtValue();
    const AnyValue &Dest = Args[0];
    const AnyValue &Src = Args[1];
    if (!checkNonNullPointer(Dest, "memcpy", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Src, "memcpy", "source", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNoOverlap(Src.asPointer(), Length, Dest.asPointer(), Length,
                        "memcpy", "source", "destination", Exec))
      return AnyValue::poison();
    Exec.executeMemTransfer(Dest, Src, Args[2], llvm::Intrinsic::memcpy,
                            /*IsLibCall=*/true);
    return Dest;
  }
  case MemoryOp::Memmove: {
    const AnyValue &Dest = Args[0];
    const AnyValue &Src = Args[1];
    if (!checkNonNullPointer(Dest, "memmove", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Src, "memmove", "source", Exec, Ctx))
      return AnyValue::poison();
    Exec.executeMemTransfer(Dest, Src, Args[2], llvm::Intrinsic::memmove,
                            /*IsLibCall=*/true);
    return Dest;
  }
  case MemoryOp::Memset: {
    const AnyValue &Dest = Args[0];
    if (!checkNonNullPointer(Dest, "memset", "destination", Exec, Ctx))
      return AnyValue::poison();
    uint8_t Byte = static_cast<uint8_t>(Args[1].asInteger().getZExtValue());
    Exec.executeMemSet(Dest, AnyValue(APInt(8, Byte)), Args[2]);
    return Dest;
  }
  case MemoryOp::Mempcpy: {
    uint64_t Length = Args[2].asInteger().getZExtValue();
    const AnyValue &Dest = Args[0];
    const AnyValue &Src = Args[1];
    if (!checkNonNullPointer(Dest, "mempcpy", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Src, "mempcpy", "source", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNoOverlap(Src.asPointer(), Length, Dest.asPointer(), Length,
                        "mempcpy", "source", "destination", Exec))
      return AnyValue::poison();
    Exec.executeMemTransfer(Dest, Src, Args[2], llvm::Intrinsic::memcpy,
                            /*IsLibCall=*/true);
    return addToPointer(Dest.asPointer(), Length);
  }
  case MemoryOp::Bcopy: {
    uint64_t Length = Args[2].asInteger().getZExtValue();
    const AnyValue &Src = Args[0];
    const AnyValue &Dest = Args[1];
    if (!checkNonNullPointer(Src, "bcopy", "source", Exec, Ctx) ||
        !checkNonNullPointer(Dest, "bcopy", "destination", Exec, Ctx))
      return AnyValue::poison();
    if (!checkNoOverlap(Src.asPointer(), Length, Dest.asPointer(), Length,
                        "bcopy", "source", "destination", Exec))
      return AnyValue::poison();
    Exec.executeMemTransfer(Dest, Src, Args[2], llvm::Intrinsic::memcpy,
                            /*IsLibCall=*/true);
    return AnyValue();
  }
  case MemoryOp::Bzero: {
    const AnyValue &Dest = Args[0];
    if (!checkNonNullPointer(Dest, "bzero", "destination", Exec, Ctx))
      return AnyValue::poison();
    Exec.executeMemSet(Dest, AnyValue(APInt(8, 0)), Args[1]);
    return AnyValue();
  }
  case MemoryOp::Memccpy: {
    uint64_t Length = Args[3].asInteger().getZExtValue();
    const AnyValue &Dest = Args[0];
    const AnyValue &Src = Args[1];
    unsigned char Char =
        static_cast<unsigned char>(Args[2].asInteger().getZExtValue());
    if (!checkNonNullPointer(Dest, "memccpy", "destination", Exec, Ctx) ||
        !checkNonNullPointer(Src, "memccpy", "source", Exec, Ctx))
      return AnyValue::poison();

    uint64_t CopyLength = Length;
    bool Found = false;
    for (uint64_t I = 0; I != Length; ++I) {
      std::optional<uint8_t> Byte =
          loadByte(addToPointer(Src.asPointer(), I), Exec);
      if (!Byte)
        return AnyValue::poison();
      if (*Byte == Char) {
        CopyLength = I + 1;
        Found = true;
        break;
      }
    }

    if (!checkNoOverlap(Src.asPointer(), CopyLength, Dest.asPointer(),
                        CopyLength, "memccpy", "source", "destination", Exec))
      return AnyValue::poison();

    APInt CopySize(Args[3].asInteger().getBitWidth(), CopyLength);
    Exec.executeMemTransfer(Dest, Src, AnyValue(CopySize),
                            llvm::Intrinsic::memcpy,
                            /*IsLibCall=*/true);
    if (Found)
      return addToPointer(Dest.asPointer(), CopyLength);
    return nullPointer();
  }
  }
  llvm_unreachable("unhandled memory operation");
}

} // namespace pllvm::ubi
