// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "LibcUB.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/ErrorHandling.h"

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <optional>
#include <utility>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

namespace {

/// Linux C library errno values for math domain and range errors.
constexpr int GuestEDOM = 33;
constexpr int GuestERANGE = 34;

/// The host sign of Gamma for negative non-integer arguments follows the sign
/// of sin(pi * x). Pi is spelled out to avoid a host libm dependency for M_PI.
constexpr double Pi = 3.141592653589793238462643383279502884;

/// The guest value produced by a host math call together with the host errno
/// captured immediately after the call.
struct MathOutcome {
  AnyValue Value;
  int HostErrno = 0;
};

} // namespace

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

static bool matchesSignature(const TargetABI &ABI, FunctionType *FT,
                             CType Return, ArrayRef<CType> Params) {
  if (FT->isVarArg() || FT->getNumParams() != Params.size())
    return false;
  if (!ABI.matches(Return, FT->getReturnType()))
    return false;
  for (unsigned I = 0; I != Params.size(); ++I)
    if (!ABI.matches(Params[I], FT->getParamType(I)))
      return false;
  return true;
}

static bool checkIntegerResult(double X, bool IsRound, unsigned Bits,
                               StringRef Name, ExecutorBase &Exec) {
  double Rounded = IsRound ? std::round(X) : std::nearbyint(X);
  double Limit = std::ldexp(1.0, static_cast<int>(Bits) - 1);
  if (std::isfinite(Rounded) && Rounded >= -Limit && Rounded < Limit)
    return true;

  Exec.reportImmediateUB()
      << Name << ": result is not representable in the return type.";
  return false;
}

static AnyValue makeIntegerResult(const TargetABI &ABI, ExecutorBase &Exec,
                                  StringRef Name, CType ResultType,
                                  int64_t Value) {
  std::optional<CTypeInfo> Info = ABI.getCType(ResultType);
  if (!Info || Info->Size == 0 || Info->Size > 8) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return AnyValue::poison();
  }
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  return AnyValue(APInt(Bits, static_cast<uint64_t>(Value), /*isSigned=*/true));
}

static bool storeIntegerOutput(const TargetABI &ABI, ExecutorBase &Exec,
                               StringRef Name, const AnyValue &Ptr,
                               int64_t Value) {
  std::optional<CTypeInfo> Info = ABI.getCType(CType::Int);
  if (!Info || Info->Size == 0 || Info->Size > 8) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return false;
  }
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Ptr.asPointer(), Info->Size, Align(Info->Align), /*IsStore=*/true);
  if (!Obj)
    return false;

  auto &Ctx = Exec.getContext();
  unsigned Bits = static_cast<unsigned>(Info->Size * 8);
  Ctx.store(*Obj, Offset,
            AnyValue(APInt(Bits, static_cast<uint64_t>(Value),
                           /*isSigned=*/true)),
            Type::getIntNTy(Ctx.getContext(), Bits));
  return true;
}

static bool storeFloatingOutput(const TargetABI &ABI, ExecutorBase &Exec,
                                StringRef Name, const AnyValue &Ptr,
                                CType ValueType, APFloat Value) {
  std::optional<CTypeInfo> Info = ABI.getCType(ValueType);
  if (!Info) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return false;
  }
  auto [Obj, Offset] = Exec.verifyMemAccess(
      Ptr.asPointer(), Info->Size, Align(Info->Align), /*IsStore=*/true);
  if (!Obj)
    return false;

  auto &Ctx = Exec.getContext();
  Type *Ty = nullptr;
  switch (ValueType) {
  case CType::Float:
    Ty = Type::getFloatTy(Ctx.getContext());
    break;
  case CType::Double:
    Ty = Type::getDoubleTy(Ctx.getContext());
    break;
  default:
    llvm_unreachable("unexpected floating-point type");
  }
  Ctx.store(*Obj, Offset, AnyValue(std::move(Value)), Ty);
  return true;
}

static MathOutcome callFrexp(const TargetABI &ABI, ArrayRef<AnyValue> Args,
                             ExecutorBase &Exec, bool IsFloat) {
  if (!checkNonNullPointer(Args[1], IsFloat ? "frexpf" : "frexp", "exponent",
                           Exec, Exec.getContext()))
    return {AnyValue::poison(), 0};
  int Exp = 0;
  if (IsFloat) {
    errno = 0;
    float Value = std::frexp(Args[0].asFloat().convertToFloat(), &Exp);
    int HostErrno = errno;
    if (!storeIntegerOutput(ABI, Exec, "frexpf", Args[1], Exp))
      return {AnyValue::poison(), 0};
    return {AnyValue(APFloat(Value)), HostErrno};
  }

  errno = 0;
  double Value = std::frexp(Args[0].asFloat().convertToDouble(), &Exp);
  int HostErrno = errno;
  if (!storeIntegerOutput(ABI, Exec, "frexp", Args[1], Exp))
    return {AnyValue::poison(), 0};
  return {AnyValue(APFloat(Value)), HostErrno};
}

static MathOutcome callModf(const TargetABI &ABI, ArrayRef<AnyValue> Args,
                            ExecutorBase &Exec, bool IsFloat) {
  if (!checkNonNullPointer(Args[1], IsFloat ? "modff" : "modf", "integer", Exec,
                           Exec.getContext()))
    return {AnyValue::poison(), 0};
  if (IsFloat) {
    float IntPart = 0;
    errno = 0;
    float FracPart = std::modf(Args[0].asFloat().convertToFloat(), &IntPart);
    int HostErrno = errno;
    if (!storeFloatingOutput(ABI, Exec, "modff", Args[1], CType::Float,
                             APFloat(IntPart)))
      return {AnyValue::poison(), 0};
    return {AnyValue(APFloat(FracPart)), HostErrno};
  }

  double IntPart = 0;
  errno = 0;
  double FracPart = std::modf(Args[0].asFloat().convertToDouble(), &IntPart);
  int HostErrno = errno;
  if (!storeFloatingOutput(ABI, Exec, "modf", Args[1], CType::Double,
                           APFloat(IntPart)))
    return {AnyValue::poison(), 0};
  return {AnyValue(APFloat(FracPart)), HostErrno};
}

/// Evaluates lgamma and determines the sign of Gamma the same way glibc's
/// lgamma_r does for the common cases.
template <typename FloatT> static FloatT hostLogGamma(FloatT X, int &Sign) {
  double XD = static_cast<double>(X);
  if (!std::isfinite(XD)) {
    Sign = 1;
  } else if (XD < 0) {
    if (XD == std::floor(XD))
      Sign = -1;
    else
      Sign = std::sin(Pi * XD) < 0 ? -1 : 1;
  } else if (XD == 0) {
    Sign = std::signbit(XD) ? -1 : 1;
  } else {
    Sign = 1;
  }
  return std::lgamma(X);
}

static MathOutcome callLogGammaR(const TargetABI &ABI, ArrayRef<AnyValue> Args,
                                 ExecutorBase &Exec, bool IsFloat) {
  if (!checkNonNullPointer(Args[1], IsFloat ? "lgammaf_r" : "lgamma_r", "sign",
                           Exec, Exec.getContext()))
    return {AnyValue::poison(), 0};
  int Sign = 1;
  if (IsFloat) {
    errno = 0;
    float Value = hostLogGamma(Args[0].asFloat().convertToFloat(), Sign);
    int HostErrno = errno;
    if (!storeIntegerOutput(ABI, Exec, "lgammaf_r", Args[1], Sign))
      return {AnyValue::poison(), 0};
    return {AnyValue(APFloat(Value)), HostErrno};
  }

  errno = 0;
  double Value = hostLogGamma(Args[0].asFloat().convertToDouble(), Sign);
  int HostErrno = errno;
  if (!storeIntegerOutput(ABI, Exec, "lgamma_r", Args[1], Sign))
    return {AnyValue::poison(), 0};
  return {AnyValue(APFloat(Value)), HostErrno};
}

static MathOutcome callRemquo(const TargetABI &ABI, ArrayRef<AnyValue> Args,
                              ExecutorBase &Exec, bool IsFloat) {
  if (!checkNonNullPointer(Args[2], IsFloat ? "remquof" : "remquo", "quotient",
                           Exec, Exec.getContext()))
    return {AnyValue::poison(), 0};
  int Quot = 0;
  if (IsFloat) {
    errno = 0;
    float Value = std::remquo(Args[0].asFloat().convertToFloat(),
                              Args[1].asFloat().convertToFloat(), &Quot);
    int HostErrno = errno;
    if (!storeIntegerOutput(ABI, Exec, "remquof", Args[2], Quot))
      return {AnyValue::poison(), 0};
    return {AnyValue(APFloat(Value)), HostErrno};
  }

  errno = 0;
  double Value = std::remquo(Args[0].asFloat().convertToDouble(),
                             Args[1].asFloat().convertToDouble(), &Quot);
  int HostErrno = errno;
  if (!storeIntegerOutput(ABI, Exec, "remquo", Args[2], Quot))
    return {AnyValue::poison(), 0};
  return {AnyValue(APFloat(Value)), HostErrno};
}

static MathOutcome callSincos(const TargetABI &ABI, ArrayRef<AnyValue> Args,
                              ExecutorBase &Exec, bool IsFloat) {
  CType ValueType = IsFloat ? CType::Float : CType::Double;
  StringRef Name = IsFloat ? "sincosf" : "sincos";
  if (!checkNonNullPointer(Args[1], Name, "sine", Exec, Exec.getContext()) ||
      !checkNonNullPointer(Args[2], Name, "cosine", Exec, Exec.getContext()))
    return {AnyValue::poison(), 0};
  std::optional<CTypeInfo> Info = ABI.getCType(ValueType);
  if (!Info) {
    Exec.reportError() << Name << ": unsupported target ABI.";
    return {AnyValue::poison(), 0};
  }

  // Validate both outputs before writing either one.
  auto [SinObj, SinOffset] = Exec.verifyMemAccess(
      Args[1].asPointer(), Info->Size, Align(Info->Align), /*IsStore=*/true);
  if (!SinObj)
    return {AnyValue::poison(), 0};
  auto [CosObj, CosOffset] = Exec.verifyMemAccess(
      Args[2].asPointer(), Info->Size, Align(Info->Align), /*IsStore=*/true);
  if (!CosObj)
    return {AnyValue::poison(), 0};

  auto &Ctx = Exec.getContext();
  if (IsFloat) {
    errno = 0;
    float Sin = std::sin(Args[0].asFloat().convertToFloat());
    float Cos = std::cos(Args[0].asFloat().convertToFloat());
    int HostErrno = errno;
    Type *Ty = Type::getFloatTy(Ctx.getContext());
    Ctx.store(*SinObj, SinOffset, AnyValue(APFloat(Sin)), Ty);
    Ctx.store(*CosObj, CosOffset, AnyValue(APFloat(Cos)), Ty);
    return {AnyValue(), HostErrno};
  }

  errno = 0;
  double Sin = std::sin(Args[0].asFloat().convertToDouble());
  double Cos = std::cos(Args[0].asFloat().convertToDouble());
  int HostErrno = errno;
  Type *Ty = Type::getDoubleTy(Ctx.getContext());
  Ctx.store(*SinObj, SinOffset, AnyValue(APFloat(Sin)), Ty);
  Ctx.store(*CosObj, CosOffset, AnyValue(APFloat(Cos)), Ty);
  return {AnyValue(), HostErrno};
}

namespace {

struct UnaryOp {
  StringLiteral DoubleName;
  StringLiteral FloatName;
  double (*DoubleFn)(double);
  float (*FloatFn)(float);
};

#define PLLVM_UNARY_MATH(NAME)                                                 \
  {#NAME, #NAME "f", [](double X) { return std::NAME(X); },                    \
   [](float X) { return std::NAME(X); }}

const UnaryOp UnaryOps[] = {
    PLLVM_UNARY_MATH(acos),  PLLVM_UNARY_MATH(acosh),
    PLLVM_UNARY_MATH(asin),  PLLVM_UNARY_MATH(asinh),
    PLLVM_UNARY_MATH(atan),  PLLVM_UNARY_MATH(atanh),
    PLLVM_UNARY_MATH(cbrt),  PLLVM_UNARY_MATH(ceil),
    PLLVM_UNARY_MATH(cos),   PLLVM_UNARY_MATH(cosh),
    PLLVM_UNARY_MATH(erf),   PLLVM_UNARY_MATH(erfc),
    PLLVM_UNARY_MATH(exp),   PLLVM_UNARY_MATH(exp2),
    PLLVM_UNARY_MATH(expm1), PLLVM_UNARY_MATH(fabs),
    PLLVM_UNARY_MATH(floor), PLLVM_UNARY_MATH(lgamma),
    PLLVM_UNARY_MATH(log),   PLLVM_UNARY_MATH(log10),
    PLLVM_UNARY_MATH(log1p), PLLVM_UNARY_MATH(log2),
    PLLVM_UNARY_MATH(logb),  PLLVM_UNARY_MATH(nearbyint),
    PLLVM_UNARY_MATH(rint),  PLLVM_UNARY_MATH(round),
    PLLVM_UNARY_MATH(sin),   PLLVM_UNARY_MATH(sinh),
    PLLVM_UNARY_MATH(sqrt),  PLLVM_UNARY_MATH(tan),
    PLLVM_UNARY_MATH(tanh),  PLLVM_UNARY_MATH(tgamma),
    PLLVM_UNARY_MATH(trunc),
};

#undef PLLVM_UNARY_MATH

struct BinaryOp {
  StringLiteral DoubleName;
  StringLiteral FloatName;
  double (*DoubleFn)(double, double);
  float (*FloatFn)(float, float);
};

#define PLLVM_BINARY_MATH(NAME)                                                \
  {#NAME, #NAME "f", [](double X, double Y) { return std::NAME(X, Y); },       \
   [](float X, float Y) { return std::NAME(X, Y); }}

const BinaryOp BinaryOps[] = {
    PLLVM_BINARY_MATH(atan2), PLLVM_BINARY_MATH(copysign),
    PLLVM_BINARY_MATH(fdim),  PLLVM_BINARY_MATH(fmax),
    PLLVM_BINARY_MATH(fmin),  PLLVM_BINARY_MATH(fmod),
    PLLVM_BINARY_MATH(hypot), PLLVM_BINARY_MATH(nextafter),
    PLLVM_BINARY_MATH(pow),   PLLVM_BINARY_MATH(remainder),
};

#undef PLLVM_BINARY_MATH

struct IntUnaryOp {
  StringLiteral DoubleName;
  StringLiteral FloatName;
  int (*DoubleFn)(double);
  int (*FloatFn)(float);
};

const IntUnaryOp IntUnaryOps[] = {
    {"fpclassify", "fpclassifyf", [](double X) { return std::fpclassify(X); },
     [](float X) { return std::fpclassify(X); }},
    {"isfinite", "isfinitef", [](double X) { return std::isfinite(X) ? 1 : 0; },
     [](float X) { return std::isfinite(X) ? 1 : 0; }},
    {"isinf", "isinff", [](double X) { return std::isinf(X) ? 1 : 0; },
     [](float X) { return std::isinf(X) ? 1 : 0; }},
    {"isnan", "isnanf", [](double X) { return std::isnan(X) ? 1 : 0; },
     [](float X) { return std::isnan(X) ? 1 : 0; }},
    {"isnormal", "isnormalf", [](double X) { return std::isnormal(X) ? 1 : 0; },
     [](float X) { return std::isnormal(X) ? 1 : 0; }},
    {"signbit", "signbitf", [](double X) { return std::signbit(X) ? 1 : 0; },
     [](float X) { return std::signbit(X) ? 1 : 0; }},
    {"ilogb", "ilogbf", [](double X) { return std::ilogb(X); },
     [](float X) { return std::ilogb(X); }},
};

struct IntegerResultOp {
  StringLiteral DoubleName;
  StringLiteral FloatName;
  CType ResultType;
  long long (*DoubleFn)(double);
  long long (*FloatFn)(float);
};

const IntegerResultOp IntegerResultOps[] = {
    {"lrint", "lrintf", CType::Long,
     [](double X) -> long long { return std::lrint(X); },
     [](float X) -> long long { return std::lrint(X); }},
    {"llrint", "llrintf", CType::LongLong,
     [](double X) -> long long { return std::llrint(X); },
     [](float X) -> long long { return std::llrint(X); }},
    {"lround", "lroundf", CType::Long,
     [](double X) -> long long { return std::lround(X); },
     [](float X) -> long long { return std::lround(X); }},
    {"llround", "llroundf", CType::LongLong,
     [](double X) -> long long { return std::llround(X); },
     [](float X) -> long long { return std::llround(X); }},
};

struct ScaleOp {
  StringLiteral DoubleName;
  StringLiteral FloatName;
  enum class Kind { Ldexp, Scalbn, Scalbln } Op;
  CType ExponentType;
};

const ScaleOp ScaleOps[] = {
    {"ldexp", "ldexpf", ScaleOp::Kind::Ldexp, CType::Int},
    {"scalbn", "scalbnf", ScaleOp::Kind::Scalbn, CType::Int},
    {"scalbln", "scalblnf", ScaleOp::Kind::Scalbln, CType::Long},
};

} // namespace

std::optional<AnyValue> Libc::callMath(Function &Callee, CallBase &CB,
                                       ArrayRef<AnyValue> Args,
                                       ExecutorBase &Exec) {
  if (!ABI)
    return std::nullopt;

  StringRef Name = Callee.getName();
  FunctionType *FT = CB.getFunctionType();

  auto ApplyErrno = [&](int HostErrno) {
    if (HostErrno == EDOM)
      setErrno(GuestEDOM);
    else if (HostErrno == ERANGE)
      setErrno(GuestERANGE);
  };

  auto Finish = [&](MathOutcome Outcome) {
    ApplyErrno(Outcome.HostErrno);
    return std::move(Outcome.Value);
  };

  if (Name == "frexp" || Name == "frexpf") {
    bool IsFloat = Name == "frexpf";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType, {ValueType, CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Finish(callFrexp(*ABI, Args, Exec, IsFloat));
  }

  if (Name == "modf" || Name == "modff") {
    bool IsFloat = Name == "modff";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType, {ValueType, CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Finish(callModf(*ABI, Args, Exec, IsFloat));
  }

  if (Name == "lgamma_r" || Name == "lgammaf_r") {
    bool IsFloat = Name == "lgammaf_r";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType, {ValueType, CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Finish(callLogGammaR(*ABI, Args, Exec, IsFloat));
  }

  if (Name == "remquo" || Name == "remquof") {
    bool IsFloat = Name == "remquof";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType,
                          {ValueType, ValueType, CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Finish(callRemquo(*ABI, Args, Exec, IsFloat));
  }

  if (Name == "sincos" || Name == "sincosf") {
    bool IsFloat = Name == "sincosf";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, CType::Void,
                          {ValueType, CType::Ptr, CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return Finish(callSincos(*ABI, Args, Exec, IsFloat));
  }

  for (const ScaleOp &Op : ScaleOps) {
    bool IsFloat;
    if (Name == Op.DoubleName)
      IsFloat = false;
    else if (Name == Op.FloatName)
      IsFloat = true;
    else
      continue;

    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType, {ValueType, Op.ExponentType}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;

    int64_t Exponent = Args[1].asInteger().getSExtValue();
    auto CallScale = [&](auto X) {
      switch (Op.Op) {
      case ScaleOp::Kind::Ldexp:
        return std::ldexp(X, static_cast<int>(Exponent));
      case ScaleOp::Kind::Scalbn:
        return std::scalbn(X, static_cast<int>(Exponent));
      case ScaleOp::Kind::Scalbln:
        return std::scalbln(X, static_cast<long>(Exponent));
      }
      llvm_unreachable("unknown scale operation");
    };

    errno = 0;
    if (IsFloat) {
      float Value = CallScale(Args[0].asFloat().convertToFloat());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
    double Value = CallScale(Args[0].asFloat().convertToDouble());
    int HostErrno = errno;
    ApplyErrno(HostErrno);
    return AnyValue(APFloat(Value));
  }

  if (Name == "nan" || Name == "nanf") {
    bool IsFloat = Name == "nanf";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType, {CType::Ptr}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    if (!checkNonNullPointer(Args[0], Name, "tag", Exec, Exec.getContext()))
      return AnyValue::poison();

    auto Tag = Exec.readCString(Args[0].asPointer());
    if (!Tag)
      return AnyValue::poison();
    if (IsFloat)
      return AnyValue(APFloat(std::nanf(Tag->c_str())));
    return AnyValue(APFloat(std::nan(Tag->c_str())));
  }

  for (const IntegerResultOp &Op : IntegerResultOps) {
    bool IsFloat;
    if (Name == Op.DoubleName)
      IsFloat = false;
    else if (Name == Op.FloatName)
      IsFloat = true;
    else
      continue;

    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, Op.ResultType, {ValueType}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;

    std::optional<CTypeInfo> ResultInfo = ABI->getCType(Op.ResultType);
    if (!ResultInfo) {
      Exec.reportError() << Name << ": unsupported target ABI.";
      return AnyValue::poison();
    }
    unsigned Bits = static_cast<unsigned>(ResultInfo->Size * 8);
    double Input = IsFloat
                       ? static_cast<double>(Args[0].asFloat().convertToFloat())
                       : Args[0].asFloat().convertToDouble();
    if (!checkIntegerResult(Input, Name.contains("round"), Bits, Name, Exec))
      return AnyValue::poison();

    errno = 0;
    long long Value = IsFloat
                          ? Op.FloatFn(Args[0].asFloat().convertToFloat())
                          : Op.DoubleFn(Args[0].asFloat().convertToDouble());
    int HostErrno = errno;
    ApplyErrno(HostErrno);
    return makeIntegerResult(*ABI, Exec, Name, Op.ResultType, Value);
  }

  for (const IntUnaryOp &Op : IntUnaryOps) {
    bool IsFloat;
    if (Name == Op.DoubleName)
      IsFloat = false;
    else if (Name == Op.FloatName)
      IsFloat = true;
    else
      continue;

    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, CType::Int, {ValueType}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;

    errno = 0;
    int Value = IsFloat ? Op.FloatFn(Args[0].asFloat().convertToFloat())
                        : Op.DoubleFn(Args[0].asFloat().convertToDouble());
    int HostErrno = errno;
    ApplyErrno(HostErrno);
    return makeIntegerResult(*ABI, Exec, Name, CType::Int, Value);
  }

  for (const UnaryOp &Op : UnaryOps) {
    if (Name == Op.DoubleName) {
      if (!matchesSignature(*ABI, FT, CType::Double, {CType::Double}))
        return std::nullopt;
      if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
        return Poison;

      errno = 0;
      double Value = Op.DoubleFn(Args[0].asFloat().convertToDouble());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
    if (Name == Op.FloatName) {
      if (!matchesSignature(*ABI, FT, CType::Float, {CType::Float}))
        return std::nullopt;
      if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
        return Poison;

      errno = 0;
      float Value = Op.FloatFn(Args[0].asFloat().convertToFloat());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
  }

  for (const BinaryOp &Op : BinaryOps) {
    if (Name == Op.DoubleName) {
      if (!matchesSignature(*ABI, FT, CType::Double,
                            {CType::Double, CType::Double}))
        return std::nullopt;
      if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
        return Poison;

      errno = 0;
      double Value = Op.DoubleFn(Args[0].asFloat().convertToDouble(),
                                 Args[1].asFloat().convertToDouble());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
    if (Name == Op.FloatName) {
      if (!matchesSignature(*ABI, FT, CType::Float,
                            {CType::Float, CType::Float}))
        return std::nullopt;
      if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
        return Poison;

      errno = 0;
      float Value = Op.FloatFn(Args[0].asFloat().convertToFloat(),
                               Args[1].asFloat().convertToFloat());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
  }

  if (Name == "feenableexcept" || Name == "fedisableexcept") {
    if (!matchesSignature(*ABI, FT, CType::Int, {CType::Int}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;
    return makeIntegerResult(*ABI, Exec, Name, CType::Int, 0);
  }

  if (Name == "fegetexcept") {
    if (!matchesSignature(*ABI, FT, CType::Int, ArrayRef<CType>()))
      return std::nullopt;
    return makeIntegerResult(*ABI, Exec, Name, CType::Int, 0);
  }

  if (Name == "fma" || Name == "fmaf") {
    bool IsFloat = Name == "fmaf";
    CType ValueType = IsFloat ? CType::Float : CType::Double;
    if (!matchesSignature(*ABI, FT, ValueType,
                          {ValueType, ValueType, ValueType}))
      return std::nullopt;
    if (std::optional<AnyValue> Poison = checkPoisonArgs(Args, Exec))
      return Poison;

    errno = 0;
    if (IsFloat) {
      float Value = std::fma(Args[0].asFloat().convertToFloat(),
                             Args[1].asFloat().convertToFloat(),
                             Args[2].asFloat().convertToFloat());
      int HostErrno = errno;
      ApplyErrno(HostErrno);
      return AnyValue(APFloat(Value));
    }
    double Value = std::fma(Args[0].asFloat().convertToDouble(),
                            Args[1].asFloat().convertToDouble(),
                            Args[2].asFloat().convertToDouble());
    int HostErrno = errno;
    ApplyErrno(HostErrno);
    return AnyValue(APFloat(Value));
  }

  return std::nullopt;
}

} // namespace pllvm::ubi
