// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"
#include "VaList.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class StdioVaOp { VPrintf, VFprintf, VSnprintf, VSprintf, VAsprintf };

struct StdioVaProto {
  StringLiteral Name;
  StdioVaOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

const CType VPrintfParams[] = {CType::Ptr, CType::Ptr};
const CType VFprintfParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
const CType VSnprintfParams[] = {CType::Ptr, CType::SizeT, CType::Ptr,
                                 CType::Ptr};
const CType VSprintfParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
const CType VAsprintfParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};

const StdioVaProto StdioVaProtos[] = {
    {"vprintf", StdioVaOp::VPrintf, CType::Int, VPrintfParams},
    {"vfprintf", StdioVaOp::VFprintf, CType::Int, VFprintfParams},
    {"vsnprintf", StdioVaOp::VSnprintf, CType::Int, VSnprintfParams},
    {"vsprintf", StdioVaOp::VSprintf, CType::Int, VSprintfParams},
    {"vasprintf", StdioVaOp::VAsprintf, CType::Int, VAsprintfParams},
};

struct FormatArgTypes {
  Type *Int = nullptr;
  Type *Long = nullptr;
  Type *LongLong = nullptr;
  Type *Size = nullptr;
  Type *Pointer = nullptr;
  Type *Double = nullptr;
  Type *LongDouble = nullptr;
};

enum class FormatParseStatus { Continue, Poison };

} // namespace

static bool isArmVAListAggregate(const TargetABI &ABI, Type *Ty) {
  auto *AT = dyn_cast<ArrayType>(Ty);
  if (!AT || AT->getNumElements() != 1)
    return false;
  auto *IT = dyn_cast<IntegerType>(AT->getElementType());
  if (!IT)
    return false;
  std::optional<CTypeInfo> Ptr = ABI.getCType(CType::Ptr);
  return Ptr && IT->getBitWidth() == Ptr->Size * 8;
}

static bool matchesProto(const TargetABI &ABI, const StdioVaProto &Proto,
                         FunctionType *FT, bool AllowArmVAList) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() || FT->getNumParams() != Proto.Params.size())
    return false;
  for (unsigned I = 0; I != Proto.Params.size(); ++I) {
    Type *ParamTy = FT->getParamType(I);
    if (AllowArmVAList && I + 1 == Proto.Params.size() &&
        Proto.Params[I] == CType::Ptr && isArmVAListAggregate(ABI, ParamTy))
      continue;
    if (!ABI.matches(Proto.Params[I], ParamTy))
      return false;
  }
  return true;
}

static std::optional<AnyValue> checkPoisonArgs(ArrayRef<AnyValue> Args,
                                               ExecutorBase &Exec) {
  for (auto [I, Arg] : enumerate(Args)) {
    if (!Arg.isPoison())
      continue;
    Exec.reportImmediateUB()
        << "Poison argument passed to a library call at argument index " << I
        << ".";
    return AnyValue::poison();
  }
  return std::nullopt;
}

static Type *getLongDoubleType(const TargetABI &ABI, LLVMContext &LLCtx) {
  const fltSemantics &Sem = ABI.getLongDoubleFormat();
  if (&Sem == &APFloat::x87DoubleExtended())
    return Type::getX86_FP80Ty(LLCtx);
  if (&Sem == &APFloat::IEEEquad())
    return Type::getFP128Ty(LLCtx);
  if (&Sem == &APFloat::IEEEdouble())
    return Type::getDoubleTy(LLCtx);
  return nullptr;
}

static Type *getIntType(TargetABI &ABI, LLVMContext &LLCtx, CType Type) {
  std::optional<CTypeInfo> Info = ABI.getCType(Type);
  if (!Info || Info->Size == 0 || Info->Size > 8)
    return nullptr;
  return Type::getIntNTy(LLCtx, static_cast<unsigned>(Info->Size * 8));
}

static bool buildFormatArgTypes(TargetABI &ABI, Context &Ctx,
                                FormatArgTypes &Types) {
  LLVMContext &LLCtx = Ctx.getContext();
  Types.Int = getIntType(ABI, LLCtx, CType::Int);
  Types.Long = getIntType(ABI, LLCtx, CType::Long);
  Types.LongLong = getIntType(ABI, LLCtx, CType::LongLong);
  Types.Size = getIntType(ABI, LLCtx, CType::SizeT);
  Types.Pointer = PointerType::get(LLCtx, 0);
  Types.Double = Type::getDoubleTy(LLCtx);
  Types.LongDouble = getLongDoubleType(ABI, LLCtx);
  return Types.Int && Types.Long && Types.LongLong && Types.Size &&
         Types.Pointer && Types.Double && Types.LongDouble;
}

/// Walks the format string with the same grammar as Libc::formatMessage and
/// pulls one guest argument per conversion into \p FormatArgs. Malformed
/// formats are left for formatMessage to diagnose.
static FormatParseStatus parseFormat(StringRef Format,
                                     const FormatArgTypes &Types,
                                     VaListReader &Reader, StringRef Name,
                                     SmallVectorImpl<AnyValue> &FormatArgs,
                                     ExecutorBase &Exec) {
  auto Consume = [&](Type *Ty) -> FormatParseStatus {
    if (!Ty)
      return FormatParseStatus::Poison;
    std::optional<AnyValue> Value = Reader.consume(Ty, /*NoUndef=*/true);
    if (!Value)
      return FormatParseStatus::Poison;
    FormatArgs.push_back(std::move(*Value));
    return FormatParseStatus::Continue;
  };

  for (size_t I = 0; I < Format.size();) {
    if (Format[I] != '%') {
      ++I;
      continue;
    }
    ++I;
    if (I < Format.size() && Format[I] == '%') {
      ++I;
      continue;
    }

    size_t PositionStart = I;
    while (I < Format.size() && Format[I] >= '0' && Format[I] <= '9')
      ++I;
    if (I != PositionStart && I < Format.size() && Format[I] == '$') {
      Exec.reportError()
          << Name
          << ": positional arguments are not supported for va_list formats.";
      return FormatParseStatus::Poison;
    }
    I = PositionStart;

    while (I < Format.size() && StringRef("-+ #0'").contains(Format[I]))
      ++I;

    if (I < Format.size() && Format[I] == '*') {
      ++I;
      size_t WidthPositionStart = I;
      while (I < Format.size() && Format[I] >= '0' && Format[I] <= '9')
        ++I;
      if (I != WidthPositionStart && I < Format.size() && Format[I] == '$') {
        Exec.reportError()
            << Name
            << ": positional arguments are not supported for va_list "
               "formats.";
        return FormatParseStatus::Poison;
      }
      I = WidthPositionStart;
      if (Consume(Types.Int) == FormatParseStatus::Poison)
        return FormatParseStatus::Poison;
    } else {
      while (I < Format.size() && Format[I] >= '0' && Format[I] <= '9')
        ++I;
    }

    if (I < Format.size() && Format[I] == '.') {
      ++I;
      if (I < Format.size() && Format[I] == '*') {
        ++I;
        size_t PrecisionPositionStart = I;
        while (I < Format.size() && Format[I] >= '0' && Format[I] <= '9')
          ++I;
        if (I != PrecisionPositionStart && I < Format.size() &&
            Format[I] == '$') {
          Exec.reportError()
              << Name
              << ": positional arguments are not supported for va_list "
                 "formats.";
          return FormatParseStatus::Poison;
        }
        I = PrecisionPositionStart;
        if (Consume(Types.Int) == FormatParseStatus::Poison)
          return FormatParseStatus::Poison;
      } else {
        while (I < Format.size() && Format[I] >= '0' && Format[I] <= '9')
          ++I;
      }
    }

    size_t LengthStart = I;
    while (I < Format.size() && StringRef("hljztL").contains(Format[I]))
      ++I;
    StringRef Length = Format.slice(LengthStart, I);
    if (I >= Format.size())
      return FormatParseStatus::Continue;

    char Specifier = Format[I++];
    Type *ArgType = nullptr;
    switch (Specifier) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
    case 'b':
      if (Length == "j" || Length == "ll")
        ArgType = Types.LongLong;
      else if (Length == "l" || Length == "t")
        ArgType = Types.Long;
      else if (Length == "z")
        ArgType = Types.Size;
      else if (Length.empty() || Length == "h" || Length == "hh")
        ArgType = Types.Int;
      else
        return FormatParseStatus::Continue;
      break;
    case 'c':
      if (Length.empty() || Length == "l")
        ArgType = Types.Int;
      else
        return FormatParseStatus::Continue;
      break;
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A':
      if (Length == "L")
        ArgType = Types.LongDouble;
      else if (Length.empty() || Length == "l")
        ArgType = Types.Double;
      else
        return FormatParseStatus::Continue;
      break;
    case 'n':
      if (Length.empty() || Length == "h" || Length == "hh" || Length == "l" ||
          Length == "ll" || Length == "j" || Length == "z" || Length == "t")
        ArgType = Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    case 'p':
      if (Length.empty())
        ArgType = Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    case 's':
      if (Length.empty() || Length == "l")
        ArgType = Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    default:
      // Leave %m and unsupported conversions to formatMessage.
      return FormatParseStatus::Continue;
    }

    if (Consume(ArgType) == FormatParseStatus::Poison)
      return FormatParseStatus::Poison;
  }

  return FormatParseStatus::Continue;
}

std::optional<AnyValue> Libc::callStdioVa(Function &Callee, CallBase &CB,
                                          ArrayRef<AnyValue> Args,
                                          ExecutorBase &Exec) {
  (void)CB;

  if (!ABI)
    return std::nullopt;

  std::optional<VaListABI> ABIKind = getVaListABI(Exec.getContext());
  if (!ABIKind) {
    const StdioVaProto *NoABIProto = nullptr;
    for (const StdioVaProto &Candidate : StdioVaProtos) {
      if (Candidate.Name == Callee.getName() &&
          matchesProto(*ABI, Candidate, Callee.getFunctionType(), false)) {
        NoABIProto = &Candidate;
        break;
      }
    }
    if (!NoABIProto)
      return std::nullopt;
    Exec.reportError() << NoABIProto->Name
                       << ": unsupported target ABI for va_list.";
    return AnyValue::poison();
  }

  bool AllowArmVAList = *ABIKind == VaListABI::ARM32AAPCS;
  const StdioVaProto *Proto = nullptr;
  for (const StdioVaProto &Candidate : StdioVaProtos) {
    if (Candidate.Name != Callee.getName())
      continue;
    if (matchesProto(*ABI, Candidate, Callee.getFunctionType(),
                     AllowArmVAList)) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
    return Poison;

  unsigned FormatArg = 0;
  unsigned ApArg = 0;
  switch (Proto->Op) {
  case StdioVaOp::VPrintf:
    FormatArg = 0;
    ApArg = 1;
    break;
  case StdioVaOp::VFprintf:
    FormatArg = 1;
    ApArg = 2;
    break;
  case StdioVaOp::VSnprintf:
    FormatArg = 2;
    ApArg = 3;
    break;
  case StdioVaOp::VSprintf:
    FormatArg = 1;
    ApArg = 2;
    break;
  case StdioVaOp::VAsprintf:
    FormatArg = 1;
    ApArg = 2;
    break;
  }

  if (!checkNonNullPointer(Args[FormatArg], Proto->Name, "format", Exec, Ctx))
    return AnyValue::poison();

  std::FILE *File = nullptr;
  if (Proto->Op == StdioVaOp::VFprintf) {
    File = getFile(Args[0], Exec);
    if (!File)
      return AnyValue::poison();
  }

  uint64_t SnprintfSize = 0;
  switch (Proto->Op) {
  case StdioVaOp::VSnprintf:
    SnprintfSize = Args[1].asInteger().getZExtValue();
    if (SnprintfSize != 0) {
      if (!checkNonNullPointer(Args[0], "vsnprintf", "destination", Exec, Ctx))
        return AnyValue::poison();
      if (!Exec.verifyMemAccess(Args[0].asPointer(), 1, Align(1),
                                /*IsStore=*/true)
               .first)
        return AnyValue::poison();
    }
    break;
  case StdioVaOp::VSprintf:
    if (!checkNonNullPointer(Args[0], "vsprintf", "destination", Exec, Ctx))
      return AnyValue::poison();
    if (!Exec.verifyMemAccess(Args[0].asPointer(), 1, Align(1),
                              /*IsStore=*/true)
             .first)
      return AnyValue::poison();
    break;
  case StdioVaOp::VAsprintf: {
    if (!checkNonNullPointer(Args[0], "vasprintf", "strp", Exec, Ctx))
      return AnyValue::poison();
    const DataLayout &DL = Ctx.getDataLayout();
    if (!Exec.verifyMemAccess(Args[0].asPointer(), DL.getPointerSize(0),
                              DL.getPointerABIAlignment(0), true)
             .first)
      return AnyValue::poison();
    break;
  }
  case StdioVaOp::VPrintf:
  case StdioVaOp::VFprintf:
    break;
  }

  auto FormatOrErr = Exec.readCString(Args[FormatArg].asPointer());
  if (!FormatOrErr)
    return AnyValue::poison();

  FormatArgTypes Types;
  if (!buildFormatArgTypes(*ABI, Ctx, Types)) {
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  AnyValue VAPtrArg = Args[ApArg];
  if (!VAPtrArg.isPointer()) {
    if (!AllowArmVAList || !VAPtrArg.isAggregate() ||
        VAPtrArg.asAggregate().size() != 1 ||
        !VAPtrArg.asAggregate()[0].isInteger()) {
      Exec.reportError() << Proto->Name << ": unsupported va_list argument.";
      return AnyValue::poison();
    }
    const AnyValue &Bits = VAPtrArg.asAggregate()[0];
    if (Bits.isPoison()) {
      Exec.reportImmediateUB() << Proto->Name << ": poison va_list argument.";
      return AnyValue::poison();
    }
    unsigned PtrBits = Ctx.getDataLayout().getPointerSizeInBits(0);
    APInt Address = Bits.asInteger().zextOrTrunc(PtrBits);
    VAPtrArg = AnyValue(Pointer(Ctx.getWildcardProvenance(), Address));
  }
  bool DirectValue = *ABIKind == VaListABI::I386SysV ||
                     *ABIKind == VaListABI::ARM32AAPCS ||
                     *ABIKind == VaListABI::RISCV;
  VaListReader Reader(Exec, Proto->Name, *ABIKind, VAPtrArg, DirectValue);
  if (!Reader.isValid())
    return AnyValue::poison();

  SmallVector<AnyValue, 8> FormatArgs;
  FormatArgs.push_back(Args[FormatArg]);
  if (parseFormat(*FormatOrErr, Types, Reader, Proto->Name, FormatArgs, Exec) ==
      FormatParseStatus::Poison)
    return AnyValue::poison();

  std::string Output;
  std::optional<int> Result = formatMessage(FormatArgs, 0, Exec, Output);
  if (!Result)
    return AnyValue::poison();

  switch (Proto->Op) {
  case StdioVaOp::VPrintf:
    if (!Output.empty() &&
        std::fwrite(Output.data(), 1, Output.size(), stdout) != Output.size())
      return AnyValue::poison();
    std::fflush(stdout);
    break;
  case StdioVaOp::VFprintf:
    if (!Output.empty() &&
        std::fwrite(Output.data(), 1, Output.size(), File) != Output.size())
      return AnyValue::poison();
    std::fflush(File);
    break;
  case StdioVaOp::VSnprintf: {
    uint64_t Size = Args[1].asInteger().getZExtValue();
    const auto &Dest = Args[0].asPointer();
    if (Dest.isNullPtr(0, Ctx.getDataLayout())) {
      if (Size != 0) {
        Exec.reportImmediateUB()
            << "vsnprintf: null destination with nonzero size.";
        return AnyValue::poison();
      }
    } else if (Size != 0) {
      uint64_t CopySize = Output.size();
      if (CopySize >= Size)
        CopySize = Size - 1;
      std::vector<uint8_t> Bytes(Output.begin(), Output.begin() + CopySize);
      Bytes.push_back(0);
      if (!storeBytes(Args[0], Bytes, Exec))
        return AnyValue::poison();
    }
    break;
  }
  case StdioVaOp::VSprintf: {
    if (Args[0].asPointer().isNullPtr(0, Ctx.getDataLayout())) {
      Exec.reportImmediateUB() << "vsprintf: null destination.";
      return AnyValue::poison();
    }
    std::vector<uint8_t> Bytes(Output.begin(), Output.end());
    Bytes.push_back(0);
    if (!storeBytes(Args[0], Bytes, Exec))
      return AnyValue::poison();
    break;
  }
  case StdioVaOp::VAsprintf: {
    auto Obj = allocateString("vasprintf", Output);
    if (!Obj) {
      consumeError(Obj.takeError());
      setErrno(ErrnoNoMem);
      return AnyValue(
          APInt(Exec.getIntSize(), static_cast<uint64_t>(-1), true));
    }
    const DataLayout &DL = Ctx.getDataLayout();
    Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
    Exec.store(Args[0], DL.getPointerABIAlignment(0),
               AnyValue(Ctx.deriveFromMemoryObject(*Obj)), PtrTy);
    break;
  }
  }

  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

} // namespace pllvm::ubi
