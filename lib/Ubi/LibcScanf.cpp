// SPDX-License-Identifier: Apache-2.0
//
// scanf-family shims.
//
// The guest format string is interpreted here and every destination is a guest
// pointer that is checked and written through the interpreter's memory
// interface. Guest pointers are never passed to the host's scanf.
#include "Libc.h"

#include "LibcUB.h"
#include "VaList.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

enum class ScanfOp { Scanf, Fscanf, Sscanf, VScanf, VFscanf, VSscanf };

struct ScanfProto {
  StringLiteral Name;
  ScanfOp Op;
  CType Return;
  ArrayRef<CType> Params;
  bool C23;
  bool IsVarArg = true;
  bool HasVAList = false;
};

const CType FormatParams[] = {CType::Ptr};
const CType StreamFormatParams[] = {CType::Ptr, CType::Ptr};
const CType StringFormatParams[] = {CType::Ptr, CType::Ptr};
const CType VFormatParams[] = {CType::Ptr, CType::Ptr};
const CType VStreamFormatParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};
const CType VStringFormatParams[] = {CType::Ptr, CType::Ptr, CType::Ptr};

const ScanfProto ScanfProtos[] = {
    {"scanf", ScanfOp::Scanf, CType::Int, FormatParams, false},
    {"__isoc99_scanf", ScanfOp::Scanf, CType::Int, FormatParams, false},
    {"__isoc23_scanf", ScanfOp::Scanf, CType::Int, FormatParams, true},
    {"fscanf", ScanfOp::Fscanf, CType::Int, StreamFormatParams, false},
    {"__isoc99_fscanf", ScanfOp::Fscanf, CType::Int, StreamFormatParams, false},
    {"__isoc23_fscanf", ScanfOp::Fscanf, CType::Int, StreamFormatParams, true},
    {"sscanf", ScanfOp::Sscanf, CType::Int, StringFormatParams, false},
    {"__isoc99_sscanf", ScanfOp::Sscanf, CType::Int, StringFormatParams, false},
    {"__isoc23_sscanf", ScanfOp::Sscanf, CType::Int, StringFormatParams, true},
    {"vscanf", ScanfOp::VScanf, CType::Int, VFormatParams, false, false, true},
    {"__isoc99_vscanf", ScanfOp::VScanf, CType::Int, VFormatParams, false,
     false, true},
    {"__isoc23_vscanf", ScanfOp::VScanf, CType::Int, VFormatParams, true, false,
     true},
    {"vfscanf", ScanfOp::VFscanf, CType::Int, VStreamFormatParams, false, false,
     true},
    {"__isoc99_vfscanf", ScanfOp::VFscanf, CType::Int, VStreamFormatParams,
     false, false, true},
    {"__isoc23_vfscanf", ScanfOp::VFscanf, CType::Int, VStreamFormatParams,
     true, false, true},
    {"vsscanf", ScanfOp::VSscanf, CType::Int, VStringFormatParams, false, false,
     true},
    {"__isoc99_vsscanf", ScanfOp::VSscanf, CType::Int, VStringFormatParams,
     false, false, true},
    {"__isoc23_vsscanf", ScanfOp::VSscanf, CType::Int, VStringFormatParams,
     true, false, true},
};

enum class ScanResult { Success, MatchingFailure, InputFailure };

enum class LengthModifier { None, HH, H, L, LL, J, Z, T, BigL };

/// Character source for one scanf call.
///
/// Lookahead and pushback let the scanner leave the first character after an
/// input item unread. For a host stream the pending characters are pushed back
/// with ungetc when the call finishes, so later stdio shims observe the same
/// stream position.
class ScanSource {
public:
  explicit ScanSource(std::string Input) : Input(std::move(Input)) {}
  explicit ScanSource(std::FILE *Stream) : Stream(Stream) {}

  ScanSource(const ScanSource &) = delete;
  ScanSource &operator=(const ScanSource &) = delete;

  int peek() {
    if (Input) {
      if (Index == Input->size())
        return EOF;
      return static_cast<unsigned char>((*Input)[Index]);
    }
    if (Pending.empty()) {
      int C = std::getc(Stream);
      if (C == EOF)
        return EOF;
      Pending.push_back(static_cast<char>(C));
    }
    return static_cast<unsigned char>(Pending.front());
  }

  int get() {
    int C = peek();
    if (C == EOF)
      return EOF;
    if (Input)
      ++Index;
    else
      Pending.erase(Pending.begin());
    ++Position;
    return C;
  }

  /// Return up to Count characters starting at the next character without
  /// consuming anything.
  StringRef peekAhead(size_t Count) {
    if (Input) {
      size_t Available = Input->size() - Index;
      return StringRef(*Input).substr(Index, std::min(Count, Available));
    }
    while (Pending.size() < Count) {
      int C = std::getc(Stream);
      if (C == EOF)
        break;
      Pending.push_back(static_cast<char>(C));
    }
    return StringRef(Pending).substr(0, Count);
  }

  uint64_t position() const { return Position; }

  /// Return pending lookahead to the host stream.
  void flush() {
    if (Input)
      return;
    for (size_t I = Pending.size(); I != 0; --I)
      std::ungetc(static_cast<unsigned char>(Pending[I - 1]), Stream);
    Pending.clear();
  }

private:
  std::optional<std::string> Input;
  std::FILE *Stream = nullptr;
  size_t Index = 0;
  std::string Pending;
  uint64_t Position = 0;
};

struct IntTarget {
  unsigned Bits = 0;
  uint64_t Align = 1;
  bool Signed = false;
};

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

static bool matchesProto(const TargetABI &ABI, const ScanfProto &Proto,
                         FunctionType *FT, bool AllowArmVAList) {
  if (!ABI.matches(Proto.Return, FT->getReturnType()))
    return false;
  if (FT->isVarArg() != Proto.IsVarArg)
    return false;
  if (FT->getNumParams() != Proto.Params.size())
    return false;
  for (unsigned I = 0; I != Proto.Params.size(); ++I) {
    Type *ParamTy = FT->getParamType(I);
    if (AllowArmVAList && Proto.HasVAList && I + 1 == Proto.Params.size() &&
        Proto.Params[I] == CType::Ptr && isArmVAListAggregate(ABI, ParamTy))
      continue;
    if (!ABI.matches(Proto.Params[I], ParamTy))
      return false;
  }
  return true;
}

/// Enforce the libcall-wide no-poison rule.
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

static bool isSpace(int C) { return C != EOF && std::isspace(C) != 0; }

static void skipWhitespace(ScanSource &Src) {
  while (isSpace(Src.peek()))
    Src.get();
}

static bool isDigit(int C) { return C != EOF && std::isdigit(C) != 0; }

static bool isHexDigit(int C) { return C != EOF && std::isxdigit(C) != 0; }

static bool isOctalDigit(int C) { return C >= '0' && C <= '7'; }
static bool isBinaryDigit(int C) { return C == '0' || C == '1'; }

static ScanResult matchLiteral(ScanSource &Src, unsigned char Literal) {
  int C = Src.peek();
  if (C == EOF)
    return ScanResult::InputFailure;
  if (C != Literal)
    return ScanResult::MatchingFailure;
  Src.get();
  return ScanResult::Success;
}

/// Collect an integer item following the field grammar. On success, Value is
/// the converted value. Matching failures consume every collected character,
/// which mirrors the host implementation for items such as "0x".
static ScanResult scanInteger(ScanSource &Src, uint64_t Width, int Base,
                              uint64_t &Value, bool C23) {
  skipWhitespace(Src);
  if (Src.peek() == EOF)
    return ScanResult::InputFailure;

  std::string Token;
  uint64_t Used = 0;
  auto CanRead = [&] { return Width == 0 || Used < Width; };
  auto Take = [&] {
    int C = Src.get();
    Token.push_back(static_cast<char>(C));
    ++Used;
  };
  auto Skip = [&] {
    Src.get();
    ++Used;
  };
  auto TakeIf = [&](int Expected) {
    if (!CanRead() || Src.peek() != Expected)
      return false;
    Take();
    return true;
  };

  if (CanRead() && (Src.peek() == '+' || Src.peek() == '-'))
    Take();

  bool HasDigits = false;
  int ParseBase = Base;
  switch (Base) {
  case 10:
  case 8: {
    auto IsBaseDigit = [&](int C) {
      return Base == 10 ? isDigit(C) : isOctalDigit(C);
    };
    while (CanRead() && IsBaseDigit(Src.peek())) {
      Take();
      HasDigits = true;
    }
    break;
  }
  case 2: {
    if (C23 && (Width == 0 || Width >= 2)) {
      StringRef Prefix = Src.peekAhead(2);
      if (Prefix.size() == 2 && Prefix[0] == '0' &&
          (Prefix[1] == 'b' || Prefix[1] == 'B')) {
        Skip();
        Skip();
      }
    }
    while (CanRead() && isBinaryDigit(Src.peek())) {
      Take();
      HasDigits = true;
    }
    break;
  }
  case 16: {
    if (TakeIf('0')) {
      HasDigits = true;
      if (TakeIf('x') || TakeIf('X')) {
        bool HexDigits = false;
        while (CanRead() && isHexDigit(Src.peek())) {
          Take();
          HexDigits = true;
        }
        // "0x" without a digit is a prefix of a matching sequence but is not
        // a matching sequence itself.
        if (!HexDigits)
          return ScanResult::MatchingFailure;
        break;
      }
    }
    while (CanRead() && isHexDigit(Src.peek())) {
      Take();
      HasDigits = true;
    }
    break;
  }
  case 0: {
    if (C23 && (Width == 0 || Width >= 2)) {
      StringRef Prefix = Src.peekAhead(2);
      if (Prefix.size() == 2 && Prefix[0] == '0' &&
          (Prefix[1] == 'b' || Prefix[1] == 'B')) {
        Skip();
        Skip();
        ParseBase = 2;
        while (CanRead() && isBinaryDigit(Src.peek())) {
          Take();
          HasDigits = true;
        }
        if (!HasDigits)
          return ScanResult::MatchingFailure;
        break;
      }
    }
    if (TakeIf('0')) {
      HasDigits = true;
      if (TakeIf('x') || TakeIf('X')) {
        bool HexDigits = false;
        while (CanRead() && isHexDigit(Src.peek())) {
          Take();
          HexDigits = true;
        }
        if (!HexDigits)
          return ScanResult::MatchingFailure;
      } else {
        while (CanRead() && isOctalDigit(Src.peek()))
          Take();
      }
      break;
    }
    while (CanRead() && isDigit(Src.peek())) {
      Take();
      HasDigits = true;
    }
    break;
  }
  default:
    llvm_unreachable("unexpected integer base");
  }

  if (!HasDigits)
    return ScanResult::MatchingFailure;

  char *End = nullptr;
  errno = 0;
  unsigned long long Parsed = std::strtoull(Token.c_str(), &End, ParseBase);
  if (End != Token.c_str() + Token.size())
    return ScanResult::MatchingFailure;
  Value = Parsed;
  return ScanResult::Success;
}

static bool equalsIgnoringCase(StringRef A, StringRef B) {
  if (A.size() != B.size())
    return false;
  for (size_t I = 0; I != A.size(); ++I)
    if (std::tolower(static_cast<unsigned char>(A[I])) !=
        std::tolower(static_cast<unsigned char>(B[I])))
      return false;
  return true;
}

/// Collect a floating-point item following the strtof/strtod/strtold grammar.
/// Incomplete prefixes such as "1e" or "0x" are matching failures.
static ScanResult scanFloat(ScanSource &Src, uint64_t Width, LengthModifier Len,
                            long double &Value) {
  skipWhitespace(Src);
  if (Src.peek() == EOF)
    return ScanResult::InputFailure;

  std::string Token;
  uint64_t Used = 0;
  auto CanRead = [&] { return Width == 0 || Used < Width; };
  auto Take = [&] {
    int C = Src.get();
    Token.push_back(static_cast<char>(C));
    ++Used;
  };
  auto TakeIf = [&](int Expected) {
    if (!CanRead() || Src.peek() != Expected)
      return false;
    Take();
    return true;
  };
  auto TakeWord = [&](StringRef Word) {
    for (char C : Word) {
      if (!CanRead() || std::tolower(static_cast<unsigned char>(Src.peek())) !=
                            std::tolower(static_cast<unsigned char>(C)))
        return false;
      Take();
    }
    return true;
  };

  if (CanRead() && (Src.peek() == '+' || Src.peek() == '-'))
    Take();

  bool IsAlpha = false;
  if (CanRead() &&
      (std::tolower(static_cast<unsigned char>(Src.peek())) == 'i' ||
       std::tolower(static_cast<unsigned char>(Src.peek())) == 'n')) {
    IsAlpha = true;
    if (TakeWord("inf")) {
      // Consume the full "infinity" spelling when it is present.
      if (CanRead() &&
          std::tolower(static_cast<unsigned char>(Src.peek())) == 'i' &&
          equalsIgnoringCase(Src.peekAhead(5), StringRef("inity"))) {
        for (unsigned I = 0; I != 5 && CanRead(); ++I)
          Take();
      }
    } else if (!TakeWord("nan")) {
      return ScanResult::MatchingFailure;
    } else if (CanRead() && Src.peek() == '(') {
      Take();
      while (CanRead() && (std::isalnum(Src.peek()) || Src.peek() == '_'))
        Take();
      TakeIf(')');
    }
  }

  if (!IsAlpha) {
    bool Hex = false;
    bool HasDigits = false;
    if (TakeIf('0')) {
      HasDigits = true;
      if (TakeIf('x') || TakeIf('X'))
        Hex = true;
    }
    while (CanRead() && (Hex ? isHexDigit(Src.peek()) : isDigit(Src.peek()))) {
      Take();
      HasDigits = true;
    }
    if (TakeIf('.')) {
      while (CanRead() &&
             (Hex ? isHexDigit(Src.peek()) : isDigit(Src.peek()))) {
        Take();
        HasDigits = true;
      }
    }
    if (!HasDigits)
      return ScanResult::MatchingFailure;

    int Exponent = Hex ? 'p' : 'e';
    if (CanRead() &&
        std::tolower(static_cast<unsigned char>(Src.peek())) == Exponent) {
      Take();
      if (CanRead() && (Src.peek() == '+' || Src.peek() == '-'))
        Take();
      if (!CanRead() || !isDigit(Src.peek()))
        return ScanResult::MatchingFailure;
      while (CanRead() && isDigit(Src.peek()))
        Take();
    }
  }

  char *End = nullptr;
  errno = 0;
  if (Len == LengthModifier::BigL) {
    Value = std::strtold(Token.c_str(), &End);
  } else if (Len == LengthModifier::L) {
    Value = std::strtod(Token.c_str(), &End);
  } else {
    Value = std::strtof(Token.c_str(), &End);
  }
  if (End != Token.c_str() + Token.size())
    return ScanResult::MatchingFailure;
  return ScanResult::Success;
}

/// Parse the body of a %[...] conversion. I points just past '[' and is
/// advanced past the closing ']'. Returns false on an unterminated set.
static bool parseScanset(StringRef Format, size_t &I,
                         std::array<bool, 256> &Set) {
  Set.fill(false);
  bool Negate = false;
  if (I < Format.size() && Format[I] == '^') {
    Negate = true;
    ++I;
  }

  size_t ItemsStart = I;
  if (I < Format.size() && Format[I] == ']')
    ++I;
  while (I < Format.size() && Format[I] != ']')
    ++I;
  if (I == Format.size())
    return false;
  size_t ItemsEnd = I;
  ++I;

  for (size_t J = ItemsStart; J != ItemsEnd; ++J) {
    unsigned char Lo = Format[J];
    if (J + 2 < ItemsEnd && Format[J + 1] == '-') {
      unsigned char Hi = Format[J + 2];
      if (Lo <= Hi) {
        for (unsigned C = Lo; C <= Hi; ++C)
          Set[C] = true;
      } else {
        Set[Lo] = true;
        Set[static_cast<unsigned char>('-')] = true;
        Set[Hi] = true;
      }
      J += 2;
    } else {
      Set[Lo] = true;
    }
  }

  if (Negate)
    for (bool &Member : Set)
      Member = !Member;
  return true;
}

static std::optional<IntTarget> getIntTarget(const TargetABI &ABI,
                                             const DataLayout &DL,
                                             LengthModifier Len, bool Signed) {
  auto FromCType = [&](CType Type) -> std::optional<IntTarget> {
    std::optional<CTypeInfo> Info = ABI.getCType(Type);
    if (!Info)
      return std::nullopt;
    return IntTarget{static_cast<unsigned>(Info->Size * 8), Info->Align,
                     Signed};
  };

  switch (Len) {
  case LengthModifier::None:
    return FromCType(CType::Int);
  case LengthModifier::HH:
    return IntTarget{8, 1, Signed};
  case LengthModifier::H:
    return IntTarget{16, 2, Signed};
  case LengthModifier::L:
    return FromCType(CType::Long);
  case LengthModifier::LL:
  case LengthModifier::J:
    return FromCType(CType::LongLong);
  case LengthModifier::Z:
    return FromCType(CType::SizeT);
  case LengthModifier::T:
    return IntTarget{DL.getPointerSizeInBits(0),
                     DL.getPointerABIAlignment(0).value(), Signed};
  case LengthModifier::BigL:
    return std::nullopt;
  }
  llvm_unreachable("unexpected length modifier");
}

/// Fetch the next destination argument. The caller only calls this for
/// conversions that assign.
static bool takeDestination(ArrayRef<AnyValue> Args, unsigned &ArgIndex,
                            AnyValue &Dest, ExecutorBase &Exec) {
  if (ArgIndex >= Args.size()) {
    Exec.reportImmediateUB()
        << "scanf: not enough arguments provided for the format string.";
    return false;
  }
  Dest = Args[ArgIndex++];
  if (!Dest.isPointer()) {
    Exec.reportImmediateUB() << "scanf: destination argument " << (ArgIndex - 1)
                             << " is not a pointer.";
    return false;
  }
  if (isNullPointer(Dest, Exec.getContext())) {
    Exec.reportImmediateUB()
        << "scanf: destination argument " << (ArgIndex - 1) << " is null.";
    return false;
  }
  return true;
}

/// Fetches scanf destination pointers either from the call's argument list or
/// from a guest va_list, depending on the scanf entry point.
namespace {

class DestinationReader {
public:
  DestinationReader(ArrayRef<AnyValue> Args, unsigned FirstDest,
                    ExecutorBase &Exec)
      : Args(Args), ArgIndex(FirstDest), Exec(Exec) {}
  DestinationReader(VaListReader &Reader, ExecutorBase &Exec)
      : Reader(&Reader), Exec(Exec) {}

  bool take(AnyValue &Dest) {
    if (!Reader)
      return takeDestination(Args, ArgIndex, Dest, Exec);
    Type *PtrTy = PointerType::get(Exec.getContext().getContext(), 0);
    std::optional<AnyValue> Value = Reader->consume(PtrTy, /*NoUndef=*/true);
    if (!Value)
      return false;
    Dest = std::move(*Value);
    if (Dest.isPoison()) {
      Exec.reportImmediateUB() << "scanf: poison destination argument.";
      return false;
    }
    if (!Dest.isPointer()) {
      Exec.reportImmediateUB()
          << "scanf: destination argument is not a pointer.";
      return false;
    }
    if (isNullPointer(Dest, Exec.getContext())) {
      Exec.reportImmediateUB() << "scanf: destination argument is null.";
      return false;
    }
    return true;
  }

private:
  ArrayRef<AnyValue> Args;
  unsigned ArgIndex = 0;
  VaListReader *Reader = nullptr;
  ExecutorBase &Exec;
};

} // namespace

static bool storeInteger(Context &Ctx, ExecutorBase &Exec, const AnyValue &Dest,
                         uint64_t Value, const IntTarget &Target) {
  if (Target.Bits == 0 || Target.Bits % 8 != 0) {
    Exec.reportError() << "scanf: unsupported destination integer width.";
    return false;
  }
  auto [Obj, Offset] = Exec.verifyMemAccess(Dest.asPointer(), Target.Bits / 8,
                                            Align(Target.Align), true);
  if (!Obj)
    return false;
  Type *Ty = Type::getIntNTy(Ctx.getContext(), Target.Bits);
  // scanf conversions truncate to the destination type, so fold any excess
  // high bits instead of asserting on them.
  Ctx.store(*Obj, Offset,
            AnyValue(APInt(Target.Bits, Value, Target.Signed,
                           /*implicitTrunc=*/true)),
            Ty);
  return true;
}

static bool storeFloat(Context &Ctx, ExecutorBase &Exec, const AnyValue &Dest,
                       long double Value, LengthModifier Len,
                       const TargetABI &ABI) {
  Type *Ty = nullptr;
  APFloat Stored(0.0);
  uint64_t Size = 0;
  uint64_t AlignValue = 1;

  if (Len == LengthModifier::BigL) {
    const fltSemantics &Sem = ABI.getLongDoubleFormat();
    if (!convertHostLongDoubleToAPFloat(Value, Sem, Stored)) {
      Exec.reportError() << "scanf: unsupported target long double ABI.";
      return false;
    }
    if (&Sem == &APFloat::x87DoubleExtended())
      Ty = Type::getX86_FP80Ty(Ctx.getContext());
    else if (&Sem == &APFloat::IEEEquad())
      Ty = Type::getFP128Ty(Ctx.getContext());
    else if (&Sem == &APFloat::IEEEdouble())
      Ty = Type::getDoubleTy(Ctx.getContext());
    else {
      Exec.reportError() << "scanf: unsupported target long double ABI.";
      return false;
    }
    CTypeInfo Info = ABI.getLongDoubleType();
    Size = Info.Size;
    AlignValue = Info.Align;
  } else {
    Ty = Len == LengthModifier::L ? Type::getDoubleTy(Ctx.getContext())
                                  : Type::getFloatTy(Ctx.getContext());
    Stored = Len == LengthModifier::L ? APFloat(static_cast<double>(Value))
                                      : APFloat(static_cast<float>(Value));
    Size = Ctx.getEffectiveTypeStoreSize(Ty);
    AlignValue = Ctx.getDataLayout().getABITypeAlign(Ty).value();
  }

  auto [Obj, Offset] =
      Exec.verifyMemAccess(Dest.asPointer(), Size, Align(AlignValue), true);
  if (!Obj)
    return false;
  Ctx.store(*Obj, Offset, AnyValue(Stored), Ty);
  return true;
}

static bool storePointer(Context &Ctx, ExecutorBase &Exec, const AnyValue &Dest,
                         uint64_t Value) {
  const DataLayout &DL = Ctx.getDataLayout();
  unsigned Bits = DL.getPointerSizeInBits(0);
  uint64_t Size = DL.getPointerSize(0);
  auto [Obj, Offset] = Exec.verifyMemAccess(Dest.asPointer(), Size,
                                            DL.getPointerABIAlignment(0), true);
  if (!Obj)
    return false;
  Type *PtrTy = PointerType::get(Ctx.getContext(), 0);
  Ctx.store(*Obj, Offset,
            AnyValue(Pointer(APInt(Bits, Value, /*isSigned=*/false,
                                   /*implicitTrunc=*/true))),
            PtrTy);
  return true;
}

static bool storeGuestBytes(Context &Ctx, ExecutorBase &Exec,
                            const AnyValue &Dest, ArrayRef<uint8_t> Bytes) {
  if (Bytes.empty())
    return true;
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Dest.asPointer(), Bytes.size(), Align(1), true);
  if (!Obj)
    return false;
  Ctx.storeRawBytes(*Obj, Offset, Bytes.data(), Bytes.size());
  return true;
}

/// Store a C-locale wide string. Each narrow byte maps to one 32-bit wchar_t
/// unit on the supported Linux targets.
static bool storeWideText(Context &Ctx, ExecutorBase &Exec,
                          const AnyValue &Dest, StringRef Text,
                          bool NullTerminate) {
  uint64_t Units = Text.size() + (NullTerminate ? 1 : 0);
  if (Units == 0)
    return true;
  auto [Obj, Offset] =
      Exec.verifyMemAccess(Dest.asPointer(), Units * 4, Align(4), true);
  if (!Obj)
    return false;
  Type *WideTy = Type::getInt32Ty(Ctx.getContext());
  for (size_t I = 0; I != Text.size(); ++I)
    Ctx.store(*Obj, Offset + I * 4,
              AnyValue(APInt(32, static_cast<unsigned char>(Text[I]))), WideTy);
  if (NullTerminate)
    Ctx.store(*Obj, Offset + Text.size() * 4, AnyValue(APInt(32, 0)), WideTy);
  return true;
}

static std::optional<int> runScanf(const TargetABI &ABI, Context &Ctx,
                                   ExecutorBase &Exec, ScanSource &Src,
                                   StringRef Format,
                                   DestinationReader &Destinations, bool C23) {
  unsigned Assigned = 0;
  size_t I = 0;

  auto FinishFailure = [&](ScanResult Result) -> std::optional<int> {
    if (Result == ScanResult::InputFailure)
      return Assigned == 0 ? -1 : static_cast<int>(Assigned);
    return static_cast<int>(Assigned);
  };

  auto Malformed = [&](const char *Message) -> std::optional<int> {
    Exec.reportImmediateUB() << "scanf: " << Message;
    return std::nullopt;
  };

  auto StoreBytes = [&](const AnyValue &Dest, const std::string &Text) {
    std::vector<uint8_t> Bytes(Text.begin(), Text.end());
    return storeGuestBytes(Ctx, Exec, Dest, Bytes);
  };

  while (I != Format.size()) {
    if (isSpace(static_cast<unsigned char>(Format[I]))) {
      while (I != Format.size() &&
             isSpace(static_cast<unsigned char>(Format[I])))
        ++I;
      skipWhitespace(Src);
      continue;
    }

    if (Format[I] != '%') {
      ScanResult Result =
          matchLiteral(Src, static_cast<unsigned char>(Format[I]));
      if (Result != ScanResult::Success)
        return FinishFailure(Result);
      ++I;
      continue;
    }

    ++I;
    if (I == Format.size())
      return Malformed("format string ends with '%'.");

    if (Format[I] == '%') {
      ++I;
      ScanResult Result = matchLiteral(Src, '%');
      if (Result != ScanResult::Success)
        return FinishFailure(Result);
      continue;
    }

    bool Suppress = false;
    if (Format[I] == '*') {
      Suppress = true;
      ++I;
    }

    uint64_t Width = 0;
    bool HasWidth = false;
    while (I != Format.size() &&
           isDigit(static_cast<unsigned char>(Format[I]))) {
      unsigned Digit = Format[I] - '0';
      if (Width > (std::numeric_limits<uint64_t>::max() - Digit) / 10)
        return Malformed("field width is too large.");
      Width = Width * 10 + Digit;
      HasWidth = true;
      ++I;
    }

    LengthModifier Len = LengthModifier::None;
    if (I != Format.size()) {
      switch (Format[I]) {
      case 'h':
        if (I + 1 < Format.size() && Format[I + 1] == 'h') {
          Len = LengthModifier::HH;
          I += 2;
        } else {
          Len = LengthModifier::H;
          ++I;
        }
        break;
      case 'l':
        if (I + 1 < Format.size() && Format[I + 1] == 'l') {
          Len = LengthModifier::LL;
          I += 2;
        } else {
          Len = LengthModifier::L;
          ++I;
        }
        break;
      case 'j':
        Len = LengthModifier::J;
        ++I;
        break;
      case 'z':
        Len = LengthModifier::Z;
        ++I;
        break;
      case 't':
        Len = LengthModifier::T;
        ++I;
        break;
      case 'L':
        Len = LengthModifier::BigL;
        ++I;
        break;
      default:
        break;
      }
    }

    if (I == Format.size())
      return Malformed("format string ends before a conversion specifier.");

    char Conversion = Format[I++];

    switch (Conversion) {
    case 'd':
    case 'i':
    case 'u':
    case 'o':
    case 'x':
    case 'X':
    case 'b': {
      int Base = Conversion == 'i'                        ? 0
                 : Conversion == 'd' || Conversion == 'u' ? 10
                 : Conversion == 'o'                      ? 8
                 : Conversion == 'b'                      ? 2
                                                          : 16;
      uint64_t Value = 0;
      ScanResult Result = scanInteger(Src, Width, Base, Value, C23);
      if (Result != ScanResult::Success)
        return FinishFailure(Result);
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      bool Signed = Conversion == 'd' || Conversion == 'i';
      std::optional<IntTarget> Target =
          getIntTarget(ABI, Ctx.getDataLayout(), Len, Signed);
      if (!Target)
        return Malformed("unsupported length modifier for an integer "
                         "conversion.");
      if (!storeInteger(Ctx, Exec, Dest, Value, *Target))
        return std::nullopt;
      ++Assigned;
      break;
    }
    case 'p': {
      if (Len != LengthModifier::None)
        return Malformed("length modifier is not supported for '%p'.");
      uint64_t Value = 0;
      ScanResult Result = scanInteger(Src, Width, 16, Value, C23);
      if (Result != ScanResult::Success)
        return FinishFailure(Result);
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      if (!storePointer(Ctx, Exec, Dest, Value))
        return std::nullopt;
      ++Assigned;
      break;
    }
    case 'f':
    case 'F':
    case 'e':
    case 'E':
    case 'g':
    case 'G':
    case 'a':
    case 'A': {
      if (Len != LengthModifier::None && Len != LengthModifier::L &&
          Len != LengthModifier::BigL)
        return Malformed("invalid length modifier for a floating-point "
                         "conversion.");
      long double Value = 0;
      ScanResult Result = scanFloat(Src, Width, Len, Value);
      if (Result != ScanResult::Success)
        return FinishFailure(Result);
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      if (!storeFloat(Ctx, Exec, Dest, Value, Len, ABI))
        return std::nullopt;
      ++Assigned;
      break;
    }
    case 'c': {
      bool Wide = Len == LengthModifier::L;
      if (Len != LengthModifier::None && !Wide)
        return Malformed("invalid length modifier for '%c'.");
      uint64_t Count = Width == 0 ? 1 : Width;
      std::string Chars;
      for (uint64_t N = 0; N != Count; ++N) {
        int C = Src.get();
        if (C == EOF)
          return FinishFailure(ScanResult::InputFailure);
        Chars.push_back(static_cast<char>(C));
      }
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      if (Wide) {
        if (!storeWideText(Ctx, Exec, Dest, Chars, false))
          return std::nullopt;
      } else if (!storeGuestBytes(
                     Ctx, Exec, Dest,
                     ArrayRef<uint8_t>(
                         reinterpret_cast<const uint8_t *>(Chars.data()),
                         Chars.size()))) {
        return std::nullopt;
      }
      ++Assigned;
      break;
    }
    case 's': {
      bool Wide = Len == LengthModifier::L;
      if (Len != LengthModifier::None && !Wide)
        return Malformed("invalid length modifier for '%s'.");
      skipWhitespace(Src);
      std::string Text;
      while (Width == 0 || Text.size() < Width) {
        int C = Src.peek();
        if (C == EOF || isSpace(C))
          break;
        Text.push_back(static_cast<char>(Src.get()));
      }
      if (Text.empty())
        return FinishFailure(ScanResult::InputFailure);
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      if (Wide) {
        if (!storeWideText(Ctx, Exec, Dest, Text, true))
          return std::nullopt;
      } else {
        Text.push_back('\0');
        if (!StoreBytes(Dest, Text))
          return std::nullopt;
      }
      ++Assigned;
      break;
    }
    case '[': {
      bool Wide = Len == LengthModifier::L;
      if (Len != LengthModifier::None && !Wide)
        return Malformed("invalid length modifier for '%['.");
      std::array<bool, 256> Set;
      if (!parseScanset(Format, I, Set))
        return Malformed("unterminated scanset.");
      std::string Text;
      while (Width == 0 || Text.size() < Width) {
        int C = Src.peek();
        if (C == EOF || !Set[static_cast<unsigned char>(C)])
          break;
        Text.push_back(static_cast<char>(Src.get()));
      }
      if (Text.empty())
        return FinishFailure(Src.peek() == EOF ? ScanResult::InputFailure
                                               : ScanResult::MatchingFailure);
      if (Suppress)
        break;
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      if (Wide) {
        if (!storeWideText(Ctx, Exec, Dest, Text, true))
          return std::nullopt;
      } else {
        Text.push_back('\0');
        if (!StoreBytes(Dest, Text))
          return std::nullopt;
      }
      ++Assigned;
      break;
    }
    case 'n': {
      if (Suppress)
        return Malformed("suppression is not supported for '%n'.");
      if (HasWidth)
        return Malformed("field width is not supported for '%n'.");
      AnyValue Dest;
      if (!Destinations.take(Dest))
        return std::nullopt;
      std::optional<IntTarget> Target =
          getIntTarget(ABI, Ctx.getDataLayout(), Len, true);
      if (!Target)
        return Malformed("unsupported length modifier for '%n'.");
      if (!storeInteger(Ctx, Exec, Dest, Src.position(), *Target))
        return std::nullopt;
      break;
    }
    default:
      Exec.reportImmediateUB()
          << "scanf: unsupported conversion specifier '" << Conversion << "'.";
      return std::nullopt;
    }
  }

  return static_cast<int>(Assigned);
}

std::optional<AnyValue> Libc::callScanf(Function &Callee, CallBase &CB,
                                        ArrayRef<AnyValue> Args,
                                        ExecutorBase &Exec) {
  (void)CB;

  if (!ABI)
    return std::nullopt;

  std::optional<VaListABI> ABIKind = getVaListABI(Exec.getContext());
  bool AllowArmVAList = ABIKind && *ABIKind == VaListABI::ARM32AAPCS;
  const ScanfProto *Proto = nullptr;
  for (const ScanfProto &Candidate : ScanfProtos) {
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

  bool IsVaListOp = Proto->Op == ScanfOp::VScanf ||
                    Proto->Op == ScanfOp::VFscanf ||
                    Proto->Op == ScanfOp::VSscanf;
  unsigned FormatArg =
      (Proto->Op == ScanfOp::Sscanf || Proto->Op == ScanfOp::Fscanf ||
       Proto->Op == ScanfOp::VSscanf || Proto->Op == ScanfOp::VFscanf)
          ? 1
          : 0;
  if (FormatArg >= Args.size()) {
    Exec.reportImmediateUB() << "scanf: missing format argument.";
    return AnyValue::poison();
  }
  if (!checkNonNullPointer(Args[FormatArg], Proto->Name, "format", Exec,
                           Exec.getContext()))
    return AnyValue::poison();

  std::optional<std::string> Format =
      Exec.readCString(Args[FormatArg].asPointer());
  if (!Format)
    return AnyValue::poison();

  std::unique_ptr<ScanSource> Src;
  switch (Proto->Op) {
  case ScanfOp::Scanf:
  case ScanfOp::VScanf:
    Src = std::make_unique<ScanSource>(stdin);
    break;
  case ScanfOp::Fscanf:
  case ScanfOp::VFscanf: {
    std::FILE *File = getFile(Args[0], Exec);
    if (!File)
      return AnyValue::poison();
    Src = std::make_unique<ScanSource>(File);
    break;
  }
  case ScanfOp::Sscanf:
  case ScanfOp::VSscanf: {
    if (!checkNonNullPointer(Args[0], Proto->Name, "input string", Exec,
                             Exec.getContext()))
      return AnyValue::poison();
    std::optional<std::string> Input = Exec.readCString(Args[0].asPointer());
    if (!Input)
      return AnyValue::poison();
    Src = std::make_unique<ScanSource>(std::move(*Input));
    break;
  }
  }

  std::unique_ptr<VaListReader> VaReader;
  std::unique_ptr<DestinationReader> Destinations;
  if (IsVaListOp) {
    if (!ABIKind) {
      Exec.reportError() << Proto->Name
                         << ": unsupported target ABI for va_list.";
      return AnyValue::poison();
    }
    unsigned ApArg = Proto->Op == ScanfOp::VScanf ? 1 : 2;
    if (ApArg >= Args.size()) {
      Exec.reportImmediateUB() << "scanf: missing va_list argument.";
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
    VaReader = std::make_unique<VaListReader>(Exec, Proto->Name, *ABIKind,
                                              VAPtrArg, DirectValue);
    if (!VaReader->isValid())
      return AnyValue::poison();
    Destinations = std::make_unique<DestinationReader>(*VaReader, Exec);
  } else {
    Destinations =
        std::make_unique<DestinationReader>(Args, FormatArg + 1, Exec);
  }

  std::optional<int> Result =
      runScanf(*ABI, Ctx, Exec, *Src, *Format, *Destinations, Proto->C23);
  Src->flush();
  if (!Result)
    return AnyValue::poison();
  return AnyValue(APInt(Exec.getIntSize(), static_cast<uint64_t>(*Result),
                        /*isSigned=*/true));
}

} // namespace pllvm::ubi
