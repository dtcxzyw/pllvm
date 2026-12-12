// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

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

enum class StdioVaOp { VPrintf, VFprintf, VSnprintf, VSprintf };

struct StdioVaProto {
  StringLiteral Name;
  StdioVaOp Op;
  CType Return;
  ArrayRef<CType> Params;
};

static const CType VPrintfParams[] = {CType::Ptr, CType::Ptr};
static const CType VFprintfParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
static const CType VSnprintfParams[] = {CType::Ptr, CType::SizeT, CType::Ptr,
                                        CType::Ptr};
static const CType VSprintfParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};

static const StdioVaProto StdioVaProtos[] = {
    {"vprintf", StdioVaOp::VPrintf, CType::Int, VPrintfParams},
    {"vfprintf", StdioVaOp::VFprintf, CType::Int, VFprintfParams},
    {"vsnprintf", StdioVaOp::VSnprintf, CType::Int, VSnprintfParams},
    {"vsprintf", StdioVaOp::VSprintf, CType::Int, VSprintfParams},
};

enum class VaArgClass { Integer, Pointer, Double, LongDouble };

/// The C-level type of the next variadic argument.
struct VaArgType {
  VaArgClass Kind = VaArgClass::Integer;
  uint64_t Size = 0;
  uint64_t Align = 1;
};

/// The two guest va_list representations implemented by this file.
enum class VaListKind {
  /// x86_64 System V: struct __va_list_tag { u32 gp_offset; u32 fp_offset;
  /// void *overflow_arg_area; void *reg_save_area; }.
  X86_64SysV,
  /// i386 System V: va_list is a pointer to the next stack argument.
  I386SysV,
};

struct FormatTypes {
  VaArgType Int;
  VaArgType Long;
  VaArgType LongLong;
  VaArgType Size;
  VaArgType Pointer;
  VaArgType Double;
  VaArgType LongDouble;
};

enum class FormatParseStatus { Continue, Poison };

} // namespace

static bool matchesProto(const TargetABI &ABI, const StdioVaProto &Proto,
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

static AnyValue addPtr(const AnyValue &Ptr, uint64_t Offset) {
  const APInt &Address = Ptr.asPointer().address();
  return AnyValue(Ptr.asPointer().getWithNewAddr(
      Address + APInt(Address.getBitWidth(), Offset)));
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

static std::optional<VaListKind> getVaListKind(const Context &Ctx) {
  Triple T(Ctx.getTargetTriple());
  if (T.getArch() == Triple::UnknownArch)
    T = Triple(sys::getDefaultTargetTriple());

  switch (T.getArch()) {
  case Triple::x86_64:
    // Windows has a register-save layout that is incompatible with the
    // System V va_list struct. The x32 ABI also uses a different pointer size.
    if (T.isOSWindows() || Ctx.getDataLayout().getPointerSizeInBits(0) != 64)
      return std::nullopt;
    return VaListKind::X86_64SysV;
  case Triple::x86:
    if (T.isOSWindows() || Ctx.getDataLayout().getPointerSizeInBits(0) != 32)
      return std::nullopt;
    return VaListKind::I386SysV;
  default:
    return std::nullopt;
  }
}

namespace {

/// Consumes arguments from a guest va_list, updating the guest state exactly
/// like the target's va_arg lowering does.
class StdioVaListReader {
public:
  StdioVaListReader(VaListKind Kind, StringRef Name, Type *LongDoubleTy,
                    ExecutorBase &Exec)
      : Kind(Kind), Name(Name), LongDoubleTy(LongDoubleTy), Exec(Exec) {}

  /// Reads the x86_64 __va_list_tag pointed to by \p Ap.
  bool initializeX86(const AnyValue &Ap) {
    Context &Ctx = Exec.getContext();
    LLVMContext &LLCtx = Ctx.getContext();
    Type *I32Ty = Type::getInt32Ty(LLCtx);
    Type *PtrTy = PointerType::get(LLCtx, 0);
    Align PtrAlign(Ctx.getDataLayout().getPointerABIAlignment(0));

    this->Ap = Ap;
    AnyValue Gp = Exec.load(addPtr(Ap, 0), Align(4), I32Ty, /*NoUndef=*/true);
    AnyValue Fp = Exec.load(addPtr(Ap, 4), Align(4), I32Ty, /*NoUndef=*/true);
    OverflowArgArea =
        Exec.load(addPtr(Ap, 8), PtrAlign, PtrTy, /*NoUndef=*/true);
    RegSaveArea = Exec.load(addPtr(Ap, 16), PtrAlign, PtrTy, /*NoUndef=*/true);
    if (!Gp.isInteger() || !Fp.isInteger() || !OverflowArgArea.isPointer() ||
        !RegSaveArea.isPointer())
      return false;

    GpOffset = Gp.asInteger().getZExtValue();
    FpOffset = Fp.asInteger().getZExtValue();
    if (GpOffset > 48 || GpOffset % 8 != 0 || FpOffset < 48 || FpOffset > 176 ||
        (FpOffset - 48) % 16 != 0) {
      Exec.reportImmediateUB() << Name << ": malformed va_list.";
      return false;
    }
    return true;
  }

  /// Starts consuming at the stack slot pointed to by \p Ap.
  void initializeI386(const AnyValue &Ap) { Cursor = Ap; }

  std::optional<AnyValue> consume(const VaArgType &ArgType) {
    switch (Kind) {
    case VaListKind::X86_64SysV:
      return consumeX86(ArgType);
    case VaListKind::I386SysV:
      return consumeI386(ArgType);
    }
    llvm_unreachable("unknown va_list ABI");
  }

private:
  std::optional<AnyValue> consumeX86(const VaArgType &ArgType) {
    Context &Ctx = Exec.getContext();
    LLVMContext &LLCtx = Ctx.getContext();

    // x86 long double is passed in memory, not in an FP register.
    if (ArgType.Kind == VaArgClass::LongDouble)
      return consumeX86Overflow(ArgType);

    Type *ValueTy = nullptr;
    switch (ArgType.Kind) {
    case VaArgClass::Integer:
      ValueTy = Type::getIntNTy(LLCtx, static_cast<unsigned>(ArgType.Size * 8));
      break;
    case VaArgClass::Pointer:
      ValueTy = PointerType::get(LLCtx, 0);
      break;
    case VaArgClass::Double:
      ValueTy = Type::getDoubleTy(LLCtx);
      break;
    case VaArgClass::LongDouble:
      llvm_unreachable("long double is consumed from memory");
    }

    if (ArgType.Kind == VaArgClass::Double) {
      if (FpOffset + 16 > 176)
        return consumeX86Overflow(ArgType);

      AnyValue Value = Exec.load(addPtr(RegSaveArea, FpOffset), Align(8),
                                 ValueTy, /*NoUndef=*/true);
      if (Value.isPoison())
        return std::nullopt;
      FpOffset += 16;
      storeX86State();
      return Value;
    }

    if (GpOffset + 8 > 48)
      return consumeX86Overflow(ArgType);

    AnyValue Value =
        Exec.load(addPtr(RegSaveArea, GpOffset), Align(ArgType.Align), ValueTy,
                  /*NoUndef=*/true);
    if (Value.isPoison())
      return std::nullopt;
    GpOffset += 8;
    storeX86State();
    return Value;
  }

  std::optional<AnyValue> consumeX86Overflow(const VaArgType &ArgType) {
    Context &Ctx = Exec.getContext();
    LLVMContext &LLCtx = Ctx.getContext();

    Type *ValueTy = nullptr;
    switch (ArgType.Kind) {
    case VaArgClass::Integer:
      ValueTy = Type::getIntNTy(LLCtx, static_cast<unsigned>(ArgType.Size * 8));
      break;
    case VaArgClass::Pointer:
      ValueTy = PointerType::get(LLCtx, 0);
      break;
    case VaArgClass::Double:
      ValueTy = Type::getDoubleTy(LLCtx);
      break;
    case VaArgClass::LongDouble:
      ValueTy = LongDoubleTy;
      break;
    }

    // Stack arguments are placed in eightbytes. Eight-byte accesses are
    // aligned; a 32-bit integer access only needs its natural alignment.
    if (ArgType.Align > 4) {
      const APInt &Address = OverflowArgArea.asPointer().address();
      uint64_t Addr = Address.getZExtValue();
      uint64_t Aligned = alignTo(Addr, ArgType.Align);
      if (Aligned != Addr)
        OverflowArgArea = addPtr(OverflowArgArea, Aligned - Addr);
    }

    AnyValue Value = Exec.load(OverflowArgArea, Align(ArgType.Align), ValueTy,
                               /*NoUndef=*/true);
    if (Value.isPoison())
      return std::nullopt;

    OverflowArgArea =
        addPtr(OverflowArgArea, alignTo(ArgType.Size, uint64_t(8)));
    storeX86State();
    return Value;
  }

  void storeX86State() {
    Context &Ctx = Exec.getContext();
    LLVMContext &LLCtx = Ctx.getContext();
    Type *I32Ty = Type::getInt32Ty(LLCtx);
    Type *PtrTy = PointerType::get(LLCtx, 0);
    Align PtrAlign(Ctx.getDataLayout().getPointerABIAlignment(0));

    Exec.store(addPtr(Ap, 0), Align(4), AnyValue(APInt(32, GpOffset)), I32Ty);
    Exec.store(addPtr(Ap, 4), Align(4), AnyValue(APInt(32, FpOffset)), I32Ty);
    Exec.store(addPtr(Ap, 8), PtrAlign, OverflowArgArea, PtrTy);
  }

  std::optional<AnyValue> consumeI386(const VaArgType &ArgType) {
    Context &Ctx = Exec.getContext();
    LLVMContext &LLCtx = Ctx.getContext();

    Type *ValueTy = nullptr;
    switch (ArgType.Kind) {
    case VaArgClass::Integer:
      ValueTy = Type::getIntNTy(LLCtx, static_cast<unsigned>(ArgType.Size * 8));
      break;
    case VaArgClass::Pointer:
      ValueTy = PointerType::get(LLCtx, 0);
      break;
    case VaArgClass::Double:
      ValueTy = Type::getDoubleTy(LLCtx);
      break;
    case VaArgClass::LongDouble:
      ValueTy = LongDoubleTy;
      break;
    }

    AnyValue Value = Exec.load(Cursor, Align(ArgType.Align), ValueTy,
                               /*NoUndef=*/true);
    if (Value.isPoison())
      return std::nullopt;

    Cursor = addPtr(Cursor, alignTo(ArgType.Size, uint64_t(4)));
    return Value;
  }

  VaListKind Kind;
  StringRef Name;
  Type *LongDoubleTy;
  ExecutorBase &Exec;

  // i386 System V state: the address of the next stack argument.
  AnyValue Cursor;

  // x86_64 System V state: the guest __va_list_tag and its fields.
  AnyValue Ap;
  AnyValue OverflowArgArea;
  AnyValue RegSaveArea;
  uint64_t GpOffset = 0;
  uint64_t FpOffset = 48;
};

} // namespace

/// Walks the format string with the same grammar as Libc::formatMessage and
/// pulls one guest argument per conversion into \p FormatArgs. Malformed
/// formats are left for formatMessage to diagnose.
static FormatParseStatus parseFormat(StringRef Format, const FormatTypes &Types,
                                     StdioVaListReader &Reader, StringRef Name,
                                     SmallVectorImpl<AnyValue> &FormatArgs,
                                     ExecutorBase &Exec) {
  auto Consume = [&](const VaArgType &Type) -> FormatParseStatus {
    std::optional<AnyValue> Value = Reader.consume(Type);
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
    const VaArgType *ArgType = nullptr;
    switch (Specifier) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
      if (Length == "j" || Length == "ll")
        ArgType = &Types.LongLong;
      else if (Length == "l" || Length == "t")
        ArgType = &Types.Long;
      else if (Length == "z")
        ArgType = &Types.Size;
      else if (Length.empty() || Length == "h" || Length == "hh")
        ArgType = &Types.Int;
      else
        return FormatParseStatus::Continue;
      break;
    case 'c':
      if (Length.empty() || Length == "l")
        ArgType = &Types.Int;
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
        ArgType = &Types.LongDouble;
      else if (Length.empty() || Length == "l")
        ArgType = &Types.Double;
      else
        return FormatParseStatus::Continue;
      break;
    case 'n':
      if (Length.empty() || Length == "h" || Length == "hh" || Length == "l" ||
          Length == "ll" || Length == "j" || Length == "z" || Length == "t")
        ArgType = &Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    case 'p':
      if (Length.empty())
        ArgType = &Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    case 's':
      if (Length.empty() || Length == "l")
        ArgType = &Types.Pointer;
      else
        return FormatParseStatus::Continue;
      break;
    default:
      // Leave unsupported conversions to formatMessage, which reports them
      // with the same diagnostics as the printf shims.
      return FormatParseStatus::Continue;
    }

    if (Consume(*ArgType) == FormatParseStatus::Poison)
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

  const StdioVaProto *Proto = nullptr;
  for (const StdioVaProto &Candidate : StdioVaProtos) {
    if (Candidate.Name != Callee.getName())
      continue;
    if (matchesProto(*ABI, Candidate, Callee.getFunctionType())) {
      Proto = &Candidate;
      break;
    }
  }
  if (!Proto)
    return std::nullopt;

  std::optional<VaListKind> Kind = getVaListKind(Exec.getContext());
  if (!Kind) {
    Exec.reportError() << Proto->Name
                       << ": unsupported target ABI for va_list.";
    return AnyValue::poison();
  }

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
  }

  if (!checkNonNullPointer(Args[FormatArg], Proto->Name, "format", Exec,
                           Exec.getContext()))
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
  case StdioVaOp::VPrintf:
  case StdioVaOp::VFprintf:
    break;
  }

  auto FormatOrErr = Exec.readCString(Args[FormatArg].asPointer());
  if (!FormatOrErr)
    return AnyValue::poison();

  auto GetType = [&](CType C, VaArgClass Kind) -> std::optional<VaArgType> {
    std::optional<CTypeInfo> Info = ABI->getCType(C);
    if (!Info)
      return std::nullopt;
    return VaArgType{Kind, Info->Size, Info->Align};
  };

  std::optional<VaArgType> IntVT = GetType(CType::Int, VaArgClass::Integer);
  std::optional<VaArgType> LongVT = GetType(CType::Long, VaArgClass::Integer);
  std::optional<VaArgType> LongLongVT =
      GetType(CType::LongLong, VaArgClass::Integer);
  std::optional<VaArgType> SizeVT = GetType(CType::SizeT, VaArgClass::Integer);
  std::optional<VaArgType> PtrVT = GetType(CType::Ptr, VaArgClass::Pointer);
  std::optional<VaArgType> DoubleVT =
      GetType(CType::Double, VaArgClass::Double);
  if (!IntVT || !LongVT || !LongLongVT || !SizeVT || !PtrVT || !DoubleVT) {
    Exec.reportError() << Proto->Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }

  Type *LongDoubleTy = getLongDoubleType(*ABI, Ctx.getContext());
  if (!LongDoubleTy) {
    Exec.reportError() << Proto->Name
                       << ": unsupported target long double ABI.";
    return AnyValue::poison();
  }
  CTypeInfo LongDoubleInfo = ABI->getLongDoubleType();
  VaArgType LongDoubleVT{VaArgClass::LongDouble, LongDoubleInfo.Size,
                         LongDoubleInfo.Align};
  FormatTypes Types{*IntVT, *LongVT,   *LongLongVT, *SizeVT,
                    *PtrVT, *DoubleVT, LongDoubleVT};

  StdioVaListReader Reader(*Kind, Proto->Name, LongDoubleTy, Exec);
  if (*Kind == VaListKind::X86_64SysV) {
    if (!Reader.initializeX86(Args[ApArg]))
      return AnyValue::poison();
  } else {
    Reader.initializeI386(Args[ApArg]);
  }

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
  }

  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result)));
}

} // namespace pllvm::ubi
