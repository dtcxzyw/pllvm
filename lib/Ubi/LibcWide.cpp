// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Triple.h"

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::FunctionType;
using llvm::PointerType;
using llvm::StringLiteral;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

namespace {

/// The guest ABI for this file is restricted to targets whose wchar_t is a
/// 32-bit value (Linux and other POSIX systems). The C locale mapping used
/// here is byte-oriented, so each wide character occupies one unit.
constexpr uint64_t WideUnitSize = 4;

/// EILSEQ on the supported Linux targets (glibc and musl both use 84).
constexpr int ErrnoIlseq = 84;

/// The C locale conversion state is always the initial state. Use the glibc
/// mbstate_t size when resetting a state object supplied by the guest.
constexpr uint64_t MbStateSize = 8;

enum class WideOp {
  Mbrtowc,
  Wcrtomb,
  Mbsrtowcs,
  Wcsrtombs,
  Mbstowcs,
  Wcstombs,
  Btowc,
  Wctob,
  Mbsinit,
  Wcslen,
  Wcscpy,
  Wcsncpy,
  Wcscat,
  Wcsncat,
  Wcscmp,
  Wcsncmp,
  Wcschr,
  Wcsrchr,
  Wcsstr,
  Wmemchr,
  Wmemcmp,
  Wmemcpy,
  Wmemmove,
  Wmemset,
  Wcstol,
  Wcstoul,
  Wcstoll,
  Wcstoull,
};

struct WideProto {
  StringLiteral Name;
  WideOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType PtrParam[] = {CType::Ptr};
static const CType PtrPtrParams[] = {CType::Ptr, CType::Ptr};
static const CType PtrPtrSizeParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
static const CType PtrIntParams[] = {CType::Ptr, CType::Int};
static const CType PtrIntSizeParams[] = {CType::Ptr, CType::Int, CType::SizeT};
static const CType IntParam[] = {CType::Int};
static const CType MbrtowcParams[] = {CType::Ptr, CType::Ptr, CType::SizeT,
                                      CType::Ptr};
static const CType WcrtombParams[] = {CType::Ptr, CType::Int, CType::Ptr};
static const CType MbstowcsParams[] = {CType::Ptr, CType::Ptr, CType::SizeT};
static const CType WcstolParams[] = {CType::Ptr, CType::Ptr, CType::Int};

static const WideProto WideProtos[] = {
    {"mbrtowc", WideOp::Mbrtowc, CType::SizeT, MbrtowcParams},
    {"wcrtomb", WideOp::Wcrtomb, CType::SizeT, WcrtombParams},
    {"mbsrtowcs", WideOp::Mbsrtowcs, CType::SizeT, MbrtowcParams},
    {"wcsrtombs", WideOp::Wcsrtombs, CType::SizeT, MbrtowcParams},
    {"mbstowcs", WideOp::Mbstowcs, CType::SizeT, MbstowcsParams},
    {"wcstombs", WideOp::Wcstombs, CType::SizeT, MbstowcsParams},
    {"btowc", WideOp::Btowc, CType::Int, IntParam},
    {"wctob", WideOp::Wctob, CType::Int, IntParam},
    {"mbsinit", WideOp::Mbsinit, CType::Int, PtrParam},
    {"wcslen", WideOp::Wcslen, CType::SizeT, PtrParam},
    {"wcscpy", WideOp::Wcscpy, CType::Ptr, PtrPtrParams},
    {"wcsncpy", WideOp::Wcsncpy, CType::Ptr, PtrPtrSizeParams},
    {"wcscat", WideOp::Wcscat, CType::Ptr, PtrPtrParams},
    {"wcsncat", WideOp::Wcsncat, CType::Ptr, PtrPtrSizeParams},
    {"wcscmp", WideOp::Wcscmp, CType::Int, PtrPtrParams},
    {"wcsncmp", WideOp::Wcsncmp, CType::Int, PtrPtrSizeParams},
    {"wcschr", WideOp::Wcschr, CType::Ptr, PtrIntParams},
    {"wcsrchr", WideOp::Wcsrchr, CType::Ptr, PtrIntParams},
    {"wcsstr", WideOp::Wcsstr, CType::Ptr, PtrPtrParams},
    {"wmemchr", WideOp::Wmemchr, CType::Ptr, PtrIntSizeParams},
    {"wmemcmp", WideOp::Wmemcmp, CType::Int, PtrPtrSizeParams},
    {"wmemcpy", WideOp::Wmemcpy, CType::Ptr, PtrPtrSizeParams},
    {"wmemmove", WideOp::Wmemmove, CType::Ptr, PtrPtrSizeParams},
    {"wmemset", WideOp::Wmemset, CType::Ptr, PtrIntSizeParams},
    {"wcstol", WideOp::Wcstol, CType::Long, WcstolParams},
    {"wcstoul", WideOp::Wcstoul, CType::Long, WcstolParams},
    {"wcstoll", WideOp::Wcstoll, CType::LongLong, WcstolParams},
    {"wcstoull", WideOp::Wcstoull, CType::LongLong, WcstolParams},
};

} // namespace

static bool matchesProto(const TargetABI &ABI, const WideProto &Proto,
                         FunctionType *FT) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() || FT->getNumParams() != Proto.Params.size())
    return false;
  for (unsigned I = 0; I != Proto.Params.size(); ++I)
    if (!ABI.matches(Proto.Params[I], FT->getParamType(I)))
      return false;
  return true;
}

/// Enforce the libcall-wide no-poison rule, mirroring the built-in Library.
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

/// Reads the guest pointer stored in the pointer-sized slot \p Slot. Returns
/// std::nullopt after reporting UB if the slot cannot be read or does not hold
/// a fully initialized pointer.
static std::optional<AnyValue> loadPointerSlot(const AnyValue &Slot,
                                               llvm::ubi::Context &Ctx,
                                               ExecutorBase &Exec) {
  const auto &Ptr = Slot.asPointer();
  auto Access = Exec.verifyMemAccess(
      Ptr, Ctx.getDataLayout().getPointerSize(0),
      Ctx.getDataLayout().getPointerABIAlignment(0), /*IsStore=*/false);
  if (!Access.first)
    return std::nullopt;

  bool ContainsUndefinedBits = false;
  AnyValue Value =
      Ctx.load(*Access.first, Access.second,
               PointerType::get(Ctx.getContext(), 0), &ContainsUndefinedBits);
  if (ContainsUndefinedBits) {
    Exec.reportImmediateUB() << "read of uninitialized pointer.";
    return std::nullopt;
  }
  if (!Value.isPointer())
    return std::nullopt;
  return Value;
}

/// Stores \p Value into the pointer-sized slot \p Slot. Returns false after
/// reporting UB if the slot is not writable.
static bool storePointerSlot(const AnyValue &Slot, const AnyValue &Value,
                             llvm::ubi::Context &Ctx, ExecutorBase &Exec) {
  const auto &Ptr = Slot.asPointer();
  auto Access = Exec.verifyMemAccess(
      Ptr, Ctx.getDataLayout().getPointerSize(0),
      Ctx.getDataLayout().getPointerABIAlignment(0), /*IsStore=*/true);
  if (!Access.first)
    return false;

  Ctx.store(*Access.first, Access.second, Value,
            PointerType::get(Ctx.getContext(), 0));
  return true;
}

std::optional<AnyValue> Libc::callWide(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  const WideProto *Proto = nullptr;
  for (const WideProto &Candidate : WideProtos) {
    if (Candidate.Name != Callee.getName())
      continue;
    if (matchesProto(*ABI, Candidate, CB.getFunctionType())) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  std::optional<CTypeInfo> IntInfo = ABI->getCType(CType::Int);
  if (Ctx.getTargetTriple().isOSWindows() || !IntInfo || IntInfo->Size != 4) {
    Exec.reportError() << StringRef(Proto->Name)
                       << ": unsupported target wide-character ABI.";
    return AnyValue::poison();
  }

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  const unsigned IntBits = static_cast<unsigned>(IntInfo->Size * 8);
  const unsigned SizeTBits = getSizeTBits();
  if (SizeTBits == 0) {
    Exec.reportError() << StringRef(Proto->Name) << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  const llvm::DataLayout &DL = Ctx.getDataLayout();
  const bool LittleEndian = DL.isLittleEndian();

  auto MakeSizeT = [&](uint64_t Value) {
    if (SizeTBits < 64)
      Value &= (uint64_t(1) << SizeTBits) - 1;
    return AnyValue(APInt(SizeTBits, Value));
  };
  auto MakeInt = [&](int64_t Value) {
    uint64_t Raw = static_cast<uint64_t>(Value);
    if (IntBits < 64)
      Raw &= (uint64_t(1) << IntBits) - 1;
    return AnyValue(APInt(IntBits, Raw));
  };

  auto LoadUnit = [&](const AnyValue &Base,
                      uint64_t Index) -> std::optional<uint32_t> {
    auto Bytes = loadBytes(addToPointer(Base.asPointer(), Index * WideUnitSize),
                           WideUnitSize, Exec);
    if (!Bytes)
      return std::nullopt;
    uint32_t Value;
    if (LittleEndian)
      Value = uint32_t((*Bytes)[0]) | (uint32_t((*Bytes)[1]) << 8) |
              (uint32_t((*Bytes)[2]) << 16) | (uint32_t((*Bytes)[3]) << 24);
    else
      Value = (uint32_t((*Bytes)[0]) << 24) | (uint32_t((*Bytes)[1]) << 16) |
              (uint32_t((*Bytes)[2]) << 8) | uint32_t((*Bytes)[3]);
    return Value;
  };

  auto StoreUnits = [&](const AnyValue &Base,
                        ArrayRef<uint32_t> Units) -> bool {
    if (Units.empty())
      return true;
    std::vector<uint8_t> Bytes;
    Bytes.reserve(Units.size() * WideUnitSize);
    for (uint32_t Unit : Units) {
      if (LittleEndian) {
        Bytes.push_back(static_cast<uint8_t>(Unit));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 8));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 16));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 24));
      } else {
        Bytes.push_back(static_cast<uint8_t>(Unit >> 24));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 16));
        Bytes.push_back(static_cast<uint8_t>(Unit >> 8));
        Bytes.push_back(static_cast<uint8_t>(Unit));
      }
    }
    return storeBytes(Base, Bytes, Exec);
  };

  auto ReadWideString = [&](const AnyValue &Base,
                            std::vector<uint32_t> &Units) -> bool {
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Base, I);
      if (!Unit)
        return false;
      Units.push_back(*Unit);
      if (*Unit == 0)
        return true;
    }
  };

  /// The C locale conversion state is stateless. Accept a null state pointer
  /// and reset a supplied state object to its initial, all-zero representation.
  auto ResetState = [&](const AnyValue &State) -> bool {
    if (State.asPointer().isNullPtr(0, DL))
      return true;
    const uint8_t Zeros[MbStateSize] = {};
    return storeBytes(State, ArrayRef<uint8_t>(Zeros, MbStateSize), Exec);
  };

  auto IsNull = [&](const AnyValue &Ptr) {
    return Ptr.asPointer().isNullPtr(0, DL);
  };

  auto WideToInteger = [&](bool Signed, CType Type) -> std::optional<AnyValue> {
    std::optional<CTypeInfo> Info = ABI->getCType(Type);
    if (!Info) {
      Exec.reportError() << StringRef(Proto->Name)
                         << ": unsupported target ABI.";
      return AnyValue::poison();
    }

    // Build the longest prefix of ASCII wide characters. Bytes in the C
    // locale are single-byte characters; anything above ASCII cannot be part
    // of an integer and therefore ends the source string for parsing.
    std::string Text;
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == 0 || *Unit > 0x7F)
        break;
      Text.push_back(static_cast<char>(*Unit));
    }

    int Base = static_cast<int>(Args[2].asInteger().getSExtValue());
    const char *Begin = Text.c_str();
    char *End = nullptr;
    errno = 0;
    uint64_t Raw = 0;
    bool Overflow = false;
    if (Signed) {
      long long Value = std::strtoll(Begin, &End, Base);
      Raw = static_cast<uint64_t>(Value);
      Overflow = errno == ERANGE;
    } else {
      unsigned long long Value = std::strtoull(Begin, &End, Base);
      Raw = static_cast<uint64_t>(Value);
      Overflow = errno == ERANGE;
    }

    uint64_t Offset = End ? static_cast<uint64_t>(End - Begin) : 0;
    if (!IsNull(Args[1])) {
      AnyValue Ptr = addToPointer(Args[0].asPointer(), Offset * WideUnitSize);
      if (!storePointerSlot(Args[1], Ptr, Ctx, Exec))
        return AnyValue::poison();
    }

    unsigned Bits = static_cast<unsigned>(Info->Size * 8);
    if (Signed) {
      int64_t Value = static_cast<int64_t>(Raw);
      if (!llvm::isIntN(Bits, Value)) {
        Overflow = true;
        if (Bits == 64) {
          Value = Value < 0 ? INT64_MIN : INT64_MAX;
        } else {
          int64_t Min = -(int64_t(1) << (Bits - 1));
          int64_t Max = (int64_t(1) << (Bits - 1)) - 1;
          Value = Value < 0 ? Min : Max;
        }
      }
      Raw = static_cast<uint64_t>(Value);
    } else {
      uint64_t Max = Bits == 64 ? UINT64_MAX : (uint64_t(1) << Bits) - 1;
      if (Raw > Max) {
        Overflow = true;
        Raw = Max;
      }
    }

    if (Overflow)
      setErrno(ErrnoRange);
    return AnyValue(APInt(Bits, Raw, Signed));
  };

  switch (Proto->Op) {
  case WideOp::Mbrtowc: {
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    if (IsNull(Args[1]))
      return MakeSizeT(0);

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (Limit == 0)
      return MakeSizeT(static_cast<uint64_t>(-2));

    auto Byte = loadByte(Args[1], Exec);
    if (!Byte)
      return AnyValue::poison();

    uint32_t Unit = *Byte;
    if (!IsNull(Args[0]) && !StoreUnits(Args[0], ArrayRef<uint32_t>(&Unit, 1)))
      return AnyValue::poison();
    return MakeSizeT(Unit == 0 ? 0 : 1);
  }

  case WideOp::Wcrtomb: {
    if (!ResetState(Args[2]))
      return AnyValue::poison();
    if (IsNull(Args[0]))
      return MakeSizeT(1);

    uint64_t Wide = Args[1].asInteger().getZExtValue();
    if (Wide > 0xFF) {
      setErrno(ErrnoIlseq);
      return MakeSizeT(static_cast<uint64_t>(-1));
    }

    uint8_t Byte = static_cast<uint8_t>(Wide);
    if (!storeBytes(Args[0], ArrayRef<uint8_t>(&Byte, 1), Exec))
      return AnyValue::poison();
    return MakeSizeT(1);
  }

  case WideOp::Mbsrtowcs: {
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    std::optional<AnyValue> Source = loadPointerSlot(Args[1], Ctx, Exec);
    if (!Source || IsNull(*Source))
      return AnyValue::poison();

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    bool Write = !IsNull(Args[0]);
    const llvm::ubi::Pointer &Src = Source->asPointer();

    uint64_t Count = 0;
    if (!Write) {
      for (;;) {
        std::optional<uint8_t> Byte = loadByte(addToPointer(Src, Count), Exec);
        if (!Byte)
          return AnyValue::poison();
        if (*Byte == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (; Count < Limit; ++Count) {
      std::optional<uint8_t> Byte = loadByte(addToPointer(Src, Count), Exec);
      if (!Byte)
        return AnyValue::poison();
      uint32_t Wide = *Byte;
      if (!StoreUnits(addToPointer(Args[0].asPointer(), Count * WideUnitSize),
                      ArrayRef<uint32_t>(&Wide, 1)))
        return AnyValue::poison();
      if (Wide == 0) {
        if (!storePointerSlot(Args[1], nullPointer(), Ctx, Exec))
          return AnyValue::poison();
        return MakeSizeT(Count);
      }
    }

    if (!storePointerSlot(Args[1], addToPointer(Src, Count), Ctx, Exec))
      return AnyValue::poison();
    return MakeSizeT(Count);
  }

  case WideOp::Wcsrtombs: {
    if (!ResetState(Args[3]))
      return AnyValue::poison();
    std::optional<AnyValue> Source = loadPointerSlot(Args[1], Ctx, Exec);
    if (!Source || IsNull(*Source))
      return AnyValue::poison();

    uint64_t Limit = Args[2].asInteger().getZExtValue();
    bool Write = !IsNull(Args[0]);
    const llvm::ubi::Pointer &Src = Source->asPointer();

    if (!Write) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint32_t> Unit = LoadUnit(*Source, Count);
        if (!Unit)
          return AnyValue::poison();
        if (*Unit > 0xFF) {
          setErrno(ErrnoIlseq);
          return MakeSizeT(static_cast<uint64_t>(-1));
        }
        if (*Unit == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(*Source, I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit > 0xFF) {
        setErrno(ErrnoIlseq);
        return MakeSizeT(static_cast<uint64_t>(-1));
      }
      uint8_t Byte = static_cast<uint8_t>(*Unit);
      if (!storeBytes(addToPointer(Args[0].asPointer(), I),
                      ArrayRef<uint8_t>(&Byte, 1), Exec))
        return AnyValue::poison();
      if (Byte == 0) {
        if (!storePointerSlot(Args[1], nullPointer(), Ctx, Exec))
          return AnyValue::poison();
        return MakeSizeT(I);
      }
    }

    if (!storePointerSlot(Args[1], addToPointer(Src, Limit * WideUnitSize), Ctx,
                          Exec))
      return AnyValue::poison();
    return MakeSizeT(Limit);
  }

  case WideOp::Mbstowcs: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (IsNull(Args[0])) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint8_t> Byte =
            loadByte(addToPointer(Args[1].asPointer(), Count), Exec);
        if (!Byte)
          return AnyValue::poison();
        if (*Byte == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint8_t> Byte =
          loadByte(addToPointer(Args[1].asPointer(), I), Exec);
      if (!Byte)
        return AnyValue::poison();
      uint32_t Unit = *Byte;
      if (!StoreUnits(addToPointer(Args[0].asPointer(), I * WideUnitSize),
                      ArrayRef<uint32_t>(&Unit, 1)))
        return AnyValue::poison();
      if (Unit == 0)
        return MakeSizeT(I);
    }
    return MakeSizeT(Limit);
  }

  case WideOp::Wcstombs: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    if (IsNull(Args[0])) {
      uint64_t Count = 0;
      for (;;) {
        std::optional<uint32_t> Unit = LoadUnit(Args[1], Count);
        if (!Unit)
          return AnyValue::poison();
        if (*Unit > 0xFF) {
          setErrno(ErrnoIlseq);
          return MakeSizeT(static_cast<uint64_t>(-1));
        }
        if (*Unit == 0)
          return MakeSizeT(Count);
        ++Count;
      }
    }

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit > 0xFF) {
        setErrno(ErrnoIlseq);
        return MakeSizeT(static_cast<uint64_t>(-1));
      }
      uint8_t Byte = static_cast<uint8_t>(*Unit);
      if (!storeBytes(addToPointer(Args[0].asPointer(), I),
                      ArrayRef<uint8_t>(&Byte, 1), Exec))
        return AnyValue::poison();
      if (Byte == 0)
        return MakeSizeT(I);
    }
    return MakeSizeT(Limit);
  }

  case WideOp::Btowc: {
    int64_t C = Args[0].asInteger().getSExtValue();
    if (C < 0 || C > 0xFF)
      return MakeInt(-1);
    return MakeInt(C);
  }

  case WideOp::Wctob: {
    uint64_t C = Args[0].asInteger().getZExtValue();
    if (C > 0xFF)
      return MakeInt(-1);
    return MakeInt(static_cast<int64_t>(C));
  }

  case WideOp::Mbsinit: {
    if (IsNull(Args[0]))
      return MakeInt(1);
    auto Bytes = loadBytes(Args[0], MbStateSize, Exec);
    if (!Bytes)
      return AnyValue::poison();
    bool Initial = llvm::all_of(*Bytes, [](uint8_t Byte) { return Byte == 0; });
    return MakeInt(Initial ? 1 : 0);
  }

  case WideOp::Wcslen: {
    uint64_t Length = 0;
    for (;; ++Length) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], Length);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == 0)
        break;
    }
    return MakeSizeT(Length);
  }

  case WideOp::Wcscpy: {
    std::vector<uint32_t> Source;
    if (!ReadWideString(Args[1], Source))
      return AnyValue::poison();
    if (!StoreUnits(Args[0], Source))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcsncpy: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    std::vector<uint32_t> Result;
    Result.reserve(Limit);
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Result.push_back(*Unit);
      if (*Unit == 0)
        break;
    }
    Result.resize(Limit, 0);
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcscat: {
    std::vector<uint32_t> Result;
    if (!ReadWideString(Args[0], Result))
      return AnyValue::poison();
    Result.pop_back();

    std::vector<uint32_t> Source;
    if (!ReadWideString(Args[1], Source))
      return AnyValue::poison();
    Result.insert(Result.end(), Source.begin(), Source.end());
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcsncat: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    std::vector<uint32_t> Result;
    if (!ReadWideString(Args[0], Result))
      return AnyValue::poison();
    Result.pop_back();

    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Result.push_back(*Unit);
      if (*Unit == 0)
        break;
    }
    if (Result.empty() || Result.back() != 0)
      Result.push_back(0);
    if (!StoreUnits(Args[0], Result))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcscmp: {
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B) {
        if (*A == 0)
          return MakeInt(0);
        continue;
      }
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
  }

  case WideOp::Wcsncmp: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B) {
        if (*A == 0)
          break;
        continue;
      }
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
    return MakeInt(0);
  }

  case WideOp::Wcschr: {
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        return addToPointer(Args[0].asPointer(), I * WideUnitSize);
      if (*Unit == 0)
        break;
    }
    return nullPointer();
  }

  case WideOp::Wcsrchr: {
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    std::optional<uint64_t> Found;
    for (uint64_t I = 0;; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        Found = I;
      if (*Unit == 0)
        break;
    }
    if (Found)
      return addToPointer(Args[0].asPointer(), *Found * WideUnitSize);
    return nullPointer();
  }

  case WideOp::Wcsstr: {
    std::vector<uint32_t> Haystack;
    std::vector<uint32_t> Needle;
    if (!ReadWideString(Args[0], Haystack) || !ReadWideString(Args[1], Needle))
      return AnyValue::poison();
    Haystack.pop_back();
    Needle.pop_back();
    if (Needle.empty())
      return Args[0];

    auto It = llvm::search(Haystack, Needle);
    if (It == Haystack.end())
      return nullPointer();
    return addToPointer(Args[0].asPointer(),
                        static_cast<uint64_t>(It - Haystack.begin()) *
                            WideUnitSize);
  }

  case WideOp::Wmemchr: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    uint32_t Target = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[0], I);
      if (!Unit)
        return AnyValue::poison();
      if (*Unit == Target)
        return addToPointer(Args[0].asPointer(), I * WideUnitSize);
    }
    return nullPointer();
  }

  case WideOp::Wmemcmp: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> A = LoadUnit(Args[0], I);
      std::optional<uint32_t> B = LoadUnit(Args[1], I);
      if (!A || !B)
        return AnyValue::poison();
      if (*A == *B)
        continue;
      int32_t SA = static_cast<int32_t>(*A);
      int32_t SB = static_cast<int32_t>(*B);
      return MakeInt(SA < SB ? -1 : 1);
    }
    return MakeInt(0);
  }

  case WideOp::Wmemcpy:
  case WideOp::Wmemmove: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    std::vector<uint32_t> Units;
    Units.reserve(Limit);
    for (uint64_t I = 0; I < Limit; ++I) {
      std::optional<uint32_t> Unit = LoadUnit(Args[1], I);
      if (!Unit)
        return AnyValue::poison();
      Units.push_back(*Unit);
    }
    if (!StoreUnits(Args[0], Units))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wmemset: {
    uint64_t Limit = Args[2].asInteger().getZExtValue();
    uint32_t Value = static_cast<uint32_t>(Args[1].asInteger().getZExtValue());
    if (!StoreUnits(Args[0], std::vector<uint32_t>(Limit, Value)))
      return AnyValue::poison();
    return Args[0];
  }

  case WideOp::Wcstol:
    return WideToInteger(/*Signed=*/true, CType::Long);
  case WideOp::Wcstoul:
    return WideToInteger(/*Signed=*/false, CType::Long);
  case WideOp::Wcstoll:
    return WideToInteger(/*Signed=*/true, CType::LongLong);
  case WideOp::Wcstoull:
    return WideToInteger(/*Signed=*/false, CType::LongLong);
  }
  llvm_unreachable("unhandled wide libc function");
}

} // namespace pllvm::ubi
