// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Ubi/Ubi.h"

#include "Libc.h"
#include "Runtime.h"
#include "VaList.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/APSInt.h"
#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsX86.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"

#include <chrono>
#include <csignal>
#include <cstdint>
#include <ctime>
#include <optional>
#include <system_error>
#include <utility>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

std::chrono::nanoseconds
NativeHostEnvironment::clockGetTime(int ClockId) const {
  (void)ClockId;
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch());
}

std::chrono::nanoseconds NativeHostEnvironment::clock() const {
  std::clock_t Ticks = std::clock();
  if (Ticks == static_cast<std::clock_t>(-1))
    return std::chrono::nanoseconds(0);
  return std::chrono::nanoseconds(static_cast<uint64_t>(Ticks) * 1'000'000'000 /
                                  CLOCKS_PER_SEC);
}

DeterministicHostEnvironment::DeterministicHostEnvironment(uint64_t Step)
    : Step(Step) {}

std::chrono::nanoseconds
DeterministicHostEnvironment::clockGetTime(int ClockId) const {
  (void)ClockId;
  uint64_t Result = Now;
  Now += Step;
  return std::chrono::nanoseconds(Result);
}

static AnyValue poisonResult(ExecutorBase &Exec, CallBase &CB) {
  return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
}

static std::optional<std::pair<unsigned, Type *>> getVectorTypeInfo(Type *Ty) {
  auto *VT = dyn_cast<FixedVectorType>(Ty);
  if (!VT)
    return std::nullopt;
  return std::pair<unsigned, Type *>{VT->getNumElements(),
                                     VT->getElementType()};
}

static std::optional<SmallVector<APInt, 16>>
getIntegerVectorLanes(ExecutorBase &Exec, StringRef Name, const AnyValue &Value,
                      unsigned Lanes, unsigned Width) {
  if (Value.isPoison())
    return std::nullopt;
  if (!Value.isAggregate() || Value.asAggregate().size() != Lanes) {
    Exec.reportError() << Name << ": expected a " << Lanes
                       << "-lane vector operand.";
    return std::nullopt;
  }
  SmallVector<APInt, 16> Result;
  Result.reserve(Lanes);
  for (const AnyValue &Lane : Value.asAggregate()) {
    if (Lane.isPoison())
      return std::nullopt;
    if (!Lane.isInteger() || Lane.asInteger().getBitWidth() != Width) {
      Exec.reportError() << Name << ": vector lane is not an i" << Width << ".";
      return std::nullopt;
    }
    Result.push_back(Lane.asInteger());
  }
  return Result;
}

static std::optional<SmallVector<APFloat, 8>>
getFloatVectorLanes(ExecutorBase &Exec, StringRef Name, const AnyValue &Value,
                    unsigned Lanes, const fltSemantics &Semantics) {
  if (Value.isPoison())
    return std::nullopt;
  if (!Value.isAggregate() || Value.asAggregate().size() != Lanes) {
    Exec.reportError() << Name << ": expected a " << Lanes
                       << "-lane vector operand.";
    return std::nullopt;
  }
  SmallVector<APFloat, 8> Result;
  Result.reserve(Lanes);
  for (const AnyValue &Lane : Value.asAggregate()) {
    if (Lane.isPoison())
      return std::nullopt;
    if (!Lane.isFloat() || &Lane.asFloat().getSemantics() != &Semantics) {
      Exec.reportError() << Name << ": vector lane has the wrong float type.";
      return std::nullopt;
    }
    Result.push_back(Lane.asFloat());
  }
  return Result;
}

static std::optional<APFloat>
getScalarFloatLane(ExecutorBase &Exec, StringRef Name, const AnyValue &Value,
                   unsigned Lanes, const fltSemantics &Semantics) {
  if (Value.isPoison())
    return std::nullopt;
  if (!Value.isAggregate() || Value.asAggregate().size() != Lanes) {
    Exec.reportError() << Name << ": expected a " << Lanes
                       << "-lane vector operand.";
    return std::nullopt;
  }
  const AnyValue &Lane = Value.asAggregate()[0];
  if (Lane.isPoison())
    return std::nullopt;
  if (!Lane.isFloat() || &Lane.asFloat().getSemantics() != &Semantics) {
    Exec.reportError() << Name << ": scalar lane has the wrong float type.";
    return std::nullopt;
  }
  return Lane.asFloat();
}

static AnyValue makeIntegerVector(SmallVectorImpl<APInt> &Lanes) {
  std::vector<AnyValue> Result;
  Result.reserve(Lanes.size());
  for (APInt &Lane : Lanes)
    Result.emplace_back(std::move(Lane));
  return AnyValue(std::move(Result));
}

static AnyValue makeFloatVector(SmallVectorImpl<APFloat> &Lanes) {
  std::vector<AnyValue> Result;
  Result.reserve(Lanes.size());
  for (APFloat &Lane : Lanes)
    Result.emplace_back(std::move(Lane));
  return AnyValue(std::move(Result));
}

static AnyValue shiftIntegerVector(ExecutorBase &Exec, CallBase &CB,
                                   StringRef Name, ArrayRef<AnyValue> Args,
                                   bool IsLeft, bool IsArithmetic,
                                   bool Immediate) {
  if (Args.size() < 2) {
    Exec.reportError() << Name << ": missing shift operands.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isIntegerTy()) {
    Exec.reportError() << Name << ": result is not an integer vector.";
    return poisonResult(Exec, CB);
  }
  unsigned Lanes = Info->first;
  unsigned Width = Info->second->getIntegerBitWidth();
  auto LaneValues = getIntegerVectorLanes(Exec, Name, Args[0], Lanes, Width);
  if (!LaneValues)
    return poisonResult(Exec, CB);

  unsigned Shift = 0;
  if (Immediate) {
    if (Args[1].isPoison())
      return poisonResult(Exec, CB);
    if (!Args[1].isInteger()) {
      Exec.reportError() << Name << ": shift count is not an integer.";
      return poisonResult(Exec, CB);
    }
    const APInt &Count = Args[1].asInteger();
    if (Count.uge(Width))
      Shift = Width;
    else
      Shift = Count.getZExtValue();
  } else {
    auto CountLanes = getIntegerVectorLanes(Exec, Name, Args[1], Lanes, Width);
    if (!CountLanes)
      return poisonResult(Exec, CB);
    APInt Count(64, 0);
    unsigned CountLanesNeeded = std::min<unsigned>(Lanes, 64 / Width);
    for (unsigned I = 0; I != CountLanesNeeded; ++I)
      Count |= (*CountLanes)[I].zextOrTrunc(64).shl(I * Width);
    if (Count.uge(Width))
      Shift = Width;
    else
      Shift = Count.getZExtValue();
  }

  for (APInt &Lane : *LaneValues) {
    if (IsLeft)
      Lane = Lane.shl(Shift);
    else if (IsArithmetic)
      Lane = Lane.ashr(Shift);
    else
      Lane = Lane.lshr(Shift);
  }
  return makeIntegerVector(*LaneValues);
}

static APInt convertFloatToSignedInt(const APFloat &Value, unsigned Width,
                                     RoundingMode RM) {
  APSInt Converted(APInt(Width, 0), /*IsUnsigned=*/false);
  bool IsExact = false;
  APFloat::opStatus Status = Value.convertToInteger(Converted, RM, &IsExact);
  if (Status & (APFloat::opInvalidOp | APFloat::opOverflow))
    return APInt::getSignedMinValue(Width);
  return APInt(Converted);
}

static AnyValue convertScalarFloatToInt(ExecutorBase &Exec, CallBase &CB,
                                        StringRef Name, ArrayRef<AnyValue> Args,
                                        unsigned SrcLanes,
                                        const fltSemantics &SrcSemantics,
                                        bool Truncate) {
  if (Args.size() < 1) {
    Exec.reportError() << Name << ": missing float operand.";
    return poisonResult(Exec, CB);
  }
  auto *RetTy = dyn_cast<IntegerType>(CB.getType());
  if (!RetTy) {
    Exec.reportError() << Name << ": result is not an integer.";
    return poisonResult(Exec, CB);
  }
  auto Src = getScalarFloatLane(Exec, Name, Args[0], SrcLanes, SrcSemantics);
  if (!Src)
    return poisonResult(Exec, CB);
  RoundingMode RM = Truncate ? RoundingMode::TowardZero
                             : Exec.getContext().getCurrentRoundingMode();
  return AnyValue(convertFloatToSignedInt(*Src, RetTy->getBitWidth(), RM));
}

static AnyValue convertFloatVectorToInt(ExecutorBase &Exec, CallBase &CB,
                                        StringRef Name, ArrayRef<AnyValue> Args,
                                        unsigned SrcLanes,
                                        const fltSemantics &SrcSemantics,
                                        bool Truncate) {
  if (Args.size() < 1) {
    Exec.reportError() << Name << ": missing float vector operand.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isIntegerTy()) {
    Exec.reportError() << Name << ": result is not an integer vector.";
    return poisonResult(Exec, CB);
  }
  unsigned DstLanes = Info->first;
  unsigned DstWidth = Info->second->getIntegerBitWidth();
  if (SrcLanes > DstLanes) {
    Exec.reportError() << Name << ": source does not fit in result vector.";
    return poisonResult(Exec, CB);
  }
  auto Src = getFloatVectorLanes(Exec, Name, Args[0], SrcLanes, SrcSemantics);
  if (!Src)
    return poisonResult(Exec, CB);
  RoundingMode RM = Truncate ? RoundingMode::TowardZero
                             : Exec.getContext().getCurrentRoundingMode();
  SmallVector<APInt, 8> Result;
  Result.reserve(DstLanes);
  for (const APFloat &Value : *Src)
    Result.push_back(convertFloatToSignedInt(Value, DstWidth, RM));
  while (Result.size() < DstLanes)
    Result.push_back(APInt(DstWidth, 0));
  return makeIntegerVector(Result);
}

static AnyValue convertDoubleVectorToFloatVector(ExecutorBase &Exec,
                                                 CallBase &CB, StringRef Name,
                                                 ArrayRef<AnyValue> Args) {
  if (Args.size() < 1) {
    Exec.reportError() << Name << ": missing double vector operand.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isFloatTy()) {
    Exec.reportError() << Name << ": result is not a float vector.";
    return poisonResult(Exec, CB);
  }
  unsigned DstLanes = Info->first;
  if (DstLanes < 2) {
    Exec.reportError() << Name << ": result vector is too short.";
    return poisonResult(Exec, CB);
  }
  auto Src = getFloatVectorLanes(Exec, Name, Args[0], 2, APFloat::IEEEdouble());
  if (!Src)
    return poisonResult(Exec, CB);
  RoundingMode RM = Exec.getContext().getCurrentRoundingMode();
  SmallVector<APFloat, 8> Result;
  Result.reserve(DstLanes);
  for (const APFloat &Value : *Src) {
    APFloat Converted(Value);
    bool LosesInfo = false;
    Converted.convert(APFloat::IEEEsingle(), RM, &LosesInfo);
    Result.push_back(std::move(Converted));
  }
  while (Result.size() < DstLanes)
    Result.push_back(APFloat::getZero(APFloat::IEEEsingle()));
  return makeFloatVector(Result);
}

static AnyValue convertDoubleScalarToFloatVector(ExecutorBase &Exec,
                                                 CallBase &CB, StringRef Name,
                                                 ArrayRef<AnyValue> Args) {
  if (Args.size() < 2) {
    Exec.reportError() << Name << ": missing conversion operands.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isFloatTy()) {
    Exec.reportError() << Name << ": result is not a float vector.";
    return poisonResult(Exec, CB);
  }
  auto Dst = getFloatVectorLanes(Exec, Name, Args[0], Info->first,
                                 APFloat::IEEEsingle());
  if (!Dst)
    return poisonResult(Exec, CB);
  auto Src = getScalarFloatLane(Exec, Name, Args[1], 2, APFloat::IEEEdouble());
  if (!Src)
    return poisonResult(Exec, CB);
  APFloat Converted(*Src);
  bool LosesInfo = false;
  Converted.convert(APFloat::IEEEsingle(),
                    Exec.getContext().getCurrentRoundingMode(), &LosesInfo);
  (*Dst)[0] = std::move(Converted);
  return makeFloatVector(*Dst);
}

static AnyValue movemaskFloatVector(ExecutorBase &Exec, CallBase &CB,
                                    StringRef Name, ArrayRef<AnyValue> Args,
                                    unsigned Lanes,
                                    const fltSemantics &Semantics) {
  if (Args.size() < 1) {
    Exec.reportError() << Name << ": missing vector operand.";
    return poisonResult(Exec, CB);
  }
  auto Src = getFloatVectorLanes(Exec, Name, Args[0], Lanes, Semantics);
  if (!Src)
    return poisonResult(Exec, CB);
  uint64_t Mask = 0;
  for (auto [Index, Lane] : enumerate(*Src)) {
    if (Lane.isNegative())
      Mask |= uint64_t{1} << Index;
  }
  return AnyValue(APInt(32, Mask));
}

static AnyValue packIntegerVector(ExecutorBase &Exec, CallBase &CB,
                                  StringRef Name, ArrayRef<AnyValue> Args,
                                  unsigned SrcLanes, unsigned SrcWidth,
                                  unsigned DstWidth, bool Signed) {
  if (Args.size() < 2) {
    Exec.reportError() << Name << ": missing vector operands.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isIntegerTy() || Info->first != 2 * SrcLanes ||
      Info->second->getIntegerBitWidth() != DstWidth) {
    Exec.reportError() << Name << ": result has the wrong integer vector type.";
    return poisonResult(Exec, CB);
  }
  auto Low = getIntegerVectorLanes(Exec, Name, Args[0], SrcLanes, SrcWidth);
  auto High = getIntegerVectorLanes(Exec, Name, Args[1], SrcLanes, SrcWidth);
  if (!Low || !High)
    return poisonResult(Exec, CB);

  APInt MinSigned = APInt::getSignedMinValue(DstWidth).sext(SrcWidth);
  APInt MaxSigned = APInt::getSignedMaxValue(DstWidth).sext(SrcWidth);
  APInt Zero(SrcWidth, 0);
  APInt MaxUnsigned(SrcWidth, APInt::getMaxValue(DstWidth).getZExtValue());
  SmallVector<APInt, 16> Result;
  Result.reserve(2 * SrcLanes);
  auto Append = [&](SmallVectorImpl<APInt> &Src) {
    for (APInt Lane : Src) {
      if (Signed) {
        if (Lane.slt(MinSigned))
          Lane = MinSigned;
        else if (Lane.sgt(MaxSigned))
          Lane = MaxSigned;
      } else {
        if (Lane.isNegative())
          Lane = Zero;
        else if (Lane.sgt(MaxUnsigned))
          Lane = MaxUnsigned;
      }
      Result.push_back(Lane.trunc(DstWidth));
    }
  };
  Append(*Low);
  Append(*High);
  return makeIntegerVector(Result);
}

static AnyValue multiplyAddWords(ExecutorBase &Exec, CallBase &CB,
                                 StringRef Name, ArrayRef<AnyValue> Args) {
  if (Args.size() < 2) {
    Exec.reportError() << Name << ": missing vector operands.";
    return poisonResult(Exec, CB);
  }
  auto Info = getVectorTypeInfo(CB.getType());
  if (!Info || !Info->second->isIntegerTy() || Info->first != 4 ||
      Info->second->getIntegerBitWidth() != 32) {
    Exec.reportError() << Name << ": result is not a 4-lane i32 vector.";
    return poisonResult(Exec, CB);
  }
  auto LHS = getIntegerVectorLanes(Exec, Name, Args[0], 8, 16);
  auto RHS = getIntegerVectorLanes(Exec, Name, Args[1], 8, 16);
  if (!LHS || !RHS)
    return poisonResult(Exec, CB);
  SmallVector<APInt, 4> Result;
  Result.reserve(4);
  for (unsigned I = 0; I != 4; ++I) {
    APInt A0 = (*LHS)[2 * I].sext(32);
    APInt A1 = (*LHS)[2 * I + 1].sext(32);
    APInt B0 = (*RHS)[2 * I].sext(32);
    APInt B1 = (*RHS)[2 * I + 1].sext(32);
    Result.push_back(A0 * B0 + A1 * B1);
  }
  return makeIntegerVector(Result);
}

static std::optional<StringRef> getMetadataString(ExecutorBase &Exec,
                                                  CallBase &CB, StringRef Name,
                                                  unsigned ArgIndex) {
  if (ArgIndex >= CB.arg_size()) {
    Exec.reportError() << Name << ": missing metadata operand.";
    return std::nullopt;
  }
  auto *MAV = dyn_cast<MetadataAsValue>(CB.getArgOperand(ArgIndex));
  if (!MAV) {
    Exec.reportError() << Name << ": operand is not metadata.";
    return std::nullopt;
  }
  auto *MD = dyn_cast<MDString>(MAV->getMetadata());
  if (!MD) {
    Exec.reportError() << Name << ": metadata operand is not a string.";
    return std::nullopt;
  }
  return MD->getString();
}

static std::optional<RoundingMode>
getConstrainedRoundingMode(ExecutorBase &Exec, CallBase &CB, StringRef Name,
                           unsigned ArgIndex) {
  auto Mode = getMetadataString(Exec, CB, Name, ArgIndex);
  if (!Mode)
    return std::nullopt;
  if (*Mode == "round.dynamic")
    return Exec.getContext().getCurrentRoundingMode();
  if (*Mode == "round.tonearest")
    return RoundingMode::NearestTiesToEven;
  if (*Mode == "round.towardzero")
    return RoundingMode::TowardZero;
  if (*Mode == "round.upward")
    return RoundingMode::TowardPositive;
  if (*Mode == "round.downward")
    return RoundingMode::TowardNegative;
  if (*Mode == "round.tonearestaway")
    return RoundingMode::NearestTiesToAway;
  Exec.reportError() << Name << ": unsupported rounding mode '" << *Mode
                     << "'.";
  return std::nullopt;
}

static std::optional<APFloat> getFloatOperand(ExecutorBase &Exec,
                                              StringRef Name,
                                              ArrayRef<AnyValue> Args,
                                              unsigned Index) {
  if (Index >= Args.size()) {
    Exec.reportError() << Name << ": missing float operand.";
    return std::nullopt;
  }
  if (Args[Index].isPoison())
    return std::nullopt;
  if (!Args[Index].isFloat()) {
    Exec.reportError() << Name << ": operand is not floating-point.";
    return std::nullopt;
  }
  return Args[Index].asFloat();
}

static std::optional<APInt> getIntegerOperand(ExecutorBase &Exec,
                                              StringRef Name,
                                              ArrayRef<AnyValue> Args,
                                              unsigned Index) {
  if (Index >= Args.size()) {
    Exec.reportError() << Name << ": missing integer operand.";
    return std::nullopt;
  }
  if (Args[Index].isPoison())
    return std::nullopt;
  if (!Args[Index].isInteger()) {
    Exec.reportError() << Name << ": operand is not an integer.";
    return std::nullopt;
  }
  return Args[Index].asInteger();
}

static AnyValue constrainedFloatBinary(ExecutorBase &Exec, CallBase &CB,
                                       StringRef Name, ArrayRef<AnyValue> Args,
                                       unsigned Op) {
  auto LHS = getFloatOperand(Exec, Name, Args, 0);
  auto RHS = getFloatOperand(Exec, Name, Args, 1);
  auto RM = getConstrainedRoundingMode(Exec, CB, Name, 2);
  if (!LHS || !RHS || !RM)
    return poisonResult(Exec, CB);
  if (&LHS->getSemantics() != &RHS->getSemantics()) {
    Exec.reportError() << Name << ": operands have different FP semantics.";
    return poisonResult(Exec, CB);
  }
  APFloat Result(*LHS);
  switch (Op) {
  case 0:
    Result.add(*RHS, *RM);
    break;
  case 1:
    Result.subtract(*RHS, *RM);
    break;
  case 2:
    Result.multiply(*RHS, *RM);
    break;
  case 3:
    Result.divide(*RHS, *RM);
    break;
  case 4:
    Result.mod(*RHS);
    break;
  default:
    llvm_unreachable("unknown constrained float binary operation");
  }
  return AnyValue(std::move(Result));
}

static AnyValue constrainedFloatFMA(ExecutorBase &Exec, CallBase &CB,
                                    StringRef Name, ArrayRef<AnyValue> Args,
                                    bool Fused) {
  auto A = getFloatOperand(Exec, Name, Args, 0);
  auto B = getFloatOperand(Exec, Name, Args, 1);
  auto C = getFloatOperand(Exec, Name, Args, 2);
  auto RM = getConstrainedRoundingMode(Exec, CB, Name, 3);
  if (!A || !B || !C || !RM)
    return poisonResult(Exec, CB);
  if (&A->getSemantics() != &B->getSemantics() ||
      &A->getSemantics() != &C->getSemantics()) {
    Exec.reportError() << Name << ": operands have different FP semantics.";
    return poisonResult(Exec, CB);
  }
  APFloat Result(*A);
  if (Fused) {
    Result.fusedMultiplyAdd(*B, *C, *RM);
  } else {
    Result.multiply(*B, *RM);
    Result.add(*C, *RM);
  }
  return AnyValue(std::move(Result));
}

static AnyValue constrainedFloatToInt(ExecutorBase &Exec, CallBase &CB,
                                      StringRef Name, ArrayRef<AnyValue> Args,
                                      bool IsSigned) {
  auto *RetTy = dyn_cast<IntegerType>(CB.getType());
  if (!RetTy) {
    Exec.reportError() << Name << ": result is not an integer.";
    return poisonResult(Exec, CB);
  }
  auto Src = getFloatOperand(Exec, Name, Args, 0);
  if (!Src)
    return poisonResult(Exec, CB);
  APSInt Converted(APInt(RetTy->getBitWidth(), 0), !IsSigned);
  bool IsExact = false;
  // C and LLVM floating-point to integer conversions truncate toward zero.
  APFloat::opStatus Status =
      Src->convertToInteger(Converted, RoundingMode::TowardZero, &IsExact);
  if (Status & (APFloat::opInvalidOp | APFloat::opOverflow))
    return poisonResult(Exec, CB);
  return AnyValue(APInt(Converted));
}

static AnyValue constrainedIntToFloat(ExecutorBase &Exec, CallBase &CB,
                                      StringRef Name, ArrayRef<AnyValue> Args,
                                      bool IsSigned) {
  if (!CB.getType()->isFloatingPointTy()) {
    Exec.reportError() << Name << ": result is not floating-point.";
    return poisonResult(Exec, CB);
  }
  auto Src = getIntegerOperand(Exec, Name, Args, 0);
  auto RM = getConstrainedRoundingMode(Exec, CB, Name, 1);
  if (!Src || !RM)
    return poisonResult(Exec, CB);
  const fltSemantics &Sem = CB.getType()->getFltSemantics();
  APFloat Result = APFloat::getZero(Sem);
  Result.convertFromAPInt(*Src, IsSigned, *RM);
  return AnyValue(std::move(Result));
}

static AnyValue constrainedFloatConvert(ExecutorBase &Exec, CallBase &CB,
                                        StringRef Name, ArrayRef<AnyValue> Args,
                                        bool Truncate) {
  if (!CB.getType()->isFloatingPointTy()) {
    Exec.reportError() << Name << ": result is not floating-point.";
    return poisonResult(Exec, CB);
  }
  auto Src = getFloatOperand(Exec, Name, Args, 0);
  if (!Src)
    return poisonResult(Exec, CB);
  RoundingMode RM = Exec.getContext().getCurrentRoundingMode();
  if (Truncate) {
    auto ParsedRM = getConstrainedRoundingMode(Exec, CB, Name, 1);
    if (!ParsedRM)
      return poisonResult(Exec, CB);
    RM = *ParsedRM;
  }
  APFloat Result(*Src);
  bool LosesInfo = false;
  Result.convert(CB.getType()->getFltSemantics(), RM, &LosesInfo);
  return AnyValue(std::move(Result));
}

static AnyValue constrainedRoundToIntegral(ExecutorBase &Exec, CallBase &CB,
                                           StringRef Name,
                                           ArrayRef<AnyValue> Args,
                                           RoundingMode RM) {
  auto Src = getFloatOperand(Exec, Name, Args, 0);
  if (!Src)
    return poisonResult(Exec, CB);
  APFloat Result(*Src);
  Result.roundToIntegral(RM);
  return AnyValue(std::move(Result));
}

static AnyValue constrainedFCmp(ExecutorBase &Exec, CallBase &CB,
                                StringRef Name, ArrayRef<AnyValue> Args) {
  auto LHS = getFloatOperand(Exec, Name, Args, 0);
  auto RHS = getFloatOperand(Exec, Name, Args, 1);
  auto Pred = getMetadataString(Exec, CB, Name, 2);
  if (!LHS || !RHS || !Pred)
    return poisonResult(Exec, CB);
  if (&LHS->getSemantics() != &RHS->getSemantics()) {
    Exec.reportError() << Name << ": operands have different FP semantics.";
    return poisonResult(Exec, CB);
  }
  APFloat::cmpResult Cmp = LHS->compare(*RHS);
  bool Unordered = Cmp == APFloat::cmpUnordered;
  bool Result = false;
  if (*Pred == "false")
    Result = false;
  else if (*Pred == "true" || *Pred == "always")
    Result = true;
  else if (*Pred == "oeq")
    Result = Cmp == APFloat::cmpEqual;
  else if (*Pred == "ogt")
    Result = Cmp == APFloat::cmpGreaterThan;
  else if (*Pred == "oge")
    Result = Cmp == APFloat::cmpGreaterThan || Cmp == APFloat::cmpEqual;
  else if (*Pred == "olt")
    Result = Cmp == APFloat::cmpLessThan;
  else if (*Pred == "ole")
    Result = Cmp == APFloat::cmpLessThan || Cmp == APFloat::cmpEqual;
  else if (*Pred == "one")
    Result = Cmp == APFloat::cmpLessThan || Cmp == APFloat::cmpGreaterThan;
  else if (*Pred == "ord")
    Result = !Unordered;
  else if (*Pred == "ueq")
    Result = Cmp == APFloat::cmpEqual || Unordered;
  else if (*Pred == "ugt")
    Result = Cmp == APFloat::cmpGreaterThan || Unordered;
  else if (*Pred == "uge")
    Result =
        Cmp == APFloat::cmpGreaterThan || Cmp == APFloat::cmpEqual || Unordered;
  else if (*Pred == "ult")
    Result = Cmp == APFloat::cmpLessThan || Unordered;
  else if (*Pred == "ule")
    Result =
        Cmp == APFloat::cmpLessThan || Cmp == APFloat::cmpEqual || Unordered;
  else if (*Pred == "une")
    Result = Cmp != APFloat::cmpEqual;
  else if (*Pred == "uno")
    Result = Unordered;
  else {
    Exec.reportError() << Name << ": unsupported comparison predicate '"
                       << *Pred << "'.";
    return poisonResult(Exec, CB);
  }
  return AnyValue(APInt(1, Result));
}

namespace {

class HandlerImpl final : public EventHandler {
public:
  HandlerImpl(Libc &Runtime, Context &C, raw_ostream &Out, raw_ostream &Err,
              bool Verbose)
      : Runtime(Runtime), C(C), Out(Out), Err(Err), Verbose(Verbose) {}

  bool onInstructionExecuted(Instruction &I, const AnyValue &Result) override {
    if (!Verbose)
      return true;
    Err << I;
    if (!Result.isNone()) {
      Err << " => ";
      Result.print(C, Err);
    }
    Err << '\n';
    return true;
  }

  bool onBBJump(Instruction &I, BasicBlock &To) override {
    if (!Verbose)
      return true;
    Err << I << " jump to ";
    To.printAsOperand(Err, /*PrintType=*/false);
    Err << '\n';
    return true;
  }

  bool onFunctionEntry(Function &F, ArrayRef<AnyValue> Args, CallBase *,
                       ExecutorBase &) override {
    if (!Verbose)
      return true;
    Err << "Entering function: " << F.getName() << '\n';
    size_t ArgSize = F.arg_size();
    for (auto &&[Idx, Arg] : enumerate(Args)) {
      if (Idx >= ArgSize)
        Err << "  vaarg[" << (Idx - ArgSize) << "] = ";
      else
        Err << "  " << *F.getArg(Idx) << " = ";
      Arg.print(C, Err);
      Err << '\n';
    }
    return true;
  }

  bool onFunctionExit(Function &F, const AnyValue &, ExecutorBase &) override {
    if (Verbose)
      Err << "Exiting function: " << F.getName() << '\n';
    return true;
  }

  void onProgramExit(const ProgramExitInfo &Exit) override {
    if (!Verbose)
      return;
    switch (Exit.Kind) {
    case ProgramExitInfo::ProgramExitKind::Returned:
    case ProgramExitInfo::ProgramExitKind::Failed:
      return;
    case ProgramExitInfo::ProgramExitKind::Exited:
      Err << "Program exited with code " << Exit.ExitCode << '\n';
      return;
    case ProgramExitInfo::ProgramExitKind::Aborted:
      Err << "Program aborted.\n";
      return;
    case ProgramExitInfo::ProgramExitKind::Terminated:
      Err << "Program terminated.\n";
      return;
    }
    llvm_unreachable("unknown program exit kind");
  }

  bool onPrint(StringRef Msg) override {
    Out << Msg;
    return true;
  }

  void onError(StringRef Msg) override { Err << "error: " << Msg << '\n'; }

  void onImmediateUB(StringRef Msg) override { Err << "UB: " << Msg << '\n'; }

  void onUnrecognizedInstruction(Instruction &I) override {
    Err << "unsupported instruction: " << I << '\n';
  }

  std::optional<AnyValue> onExternalCall(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) override {
    return Runtime.call(Callee, CB, Args, Exec);
  }

  std::optional<AnyValue> onVAArg(VAArgInst &I, const AnyValue &VAPtr,
                                  ExecutorBase &Exec) override {
    if (std::optional<AnyValue> Result = readVaArg(I, VAPtr, Exec))
      return Result;
    return AnyValue::getPoisonValue(Exec.getContext(), I.getType());
  }

  std::optional<AnyValue> onUnsupportedIntrinsic(CallBase &CB,
                                                 ArrayRef<AnyValue> Args,
                                                 ExecutorBase &Exec) override {
    switch (CB.getIntrinsicID()) {
    case Intrinsic::vastart:
      if (Args.empty()) {
        Exec.reportError() << "va_start: missing va_list pointer argument.";
        return AnyValue();
      }
      initializeVaList(Exec, Args[0]);
      return AnyValue();
    case Intrinsic::vaend:
      if (Args.empty()) {
        Exec.reportError() << "va_end: missing va_list pointer argument.";
        return AnyValue();
      }
      endVaList(Exec, Args[0]);
      return AnyValue();
    case Intrinsic::vacopy:
      if (Args.size() < 2) {
        Exec.reportError() << "va_copy: missing va_list pointer argument.";
        return AnyValue();
      }
      copyVaList(Exec, Args[0], Args[1]);
      return AnyValue();
    case Intrinsic::prefetch:
      // Prefetch is only a performance hint and has no observable effect.
      return AnyValue();
    case Intrinsic::modf: {
      if (Args.empty() || Args[0].isPoison()) {
        Exec.reportError() << "modf: missing or poison operand.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      if (!Args[0].isFloat()) {
        Exec.reportError() << "modf: operand is not floating-point.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      APFloat Value = Args[0].asFloat();
      APFloat IntPart = Value;
      APFloat FracPart = Value;
      if (Value.isInfinity()) {
        FracPart = APFloat::getZero(Value.getSemantics(), Value.isNegative());
      } else if (Value.isFinite() && !Value.isZero()) {
        IntPart.roundToIntegral(RoundingMode::TowardZero);
        FracPart = Value;
        FracPart.subtract(IntPart, RoundingMode::NearestTiesToEven);
        if (FracPart.isZero())
          FracPart = APFloat::getZero(Value.getSemantics(), Value.isNegative());
      }
      std::vector<AnyValue> Parts;
      Parts.push_back(AnyValue(std::move(FracPart)));
      Parts.push_back(AnyValue(std::move(IntPart)));
      return AnyValue(std::move(Parts));
    }
    case Intrinsic::is_constant: {
      if (CB.arg_empty()) {
        Exec.reportError() << "is.constant: missing operand.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      bool IsConstant = isa<Constant>(CB.getArgOperand(0));
      return AnyValue(APInt(1, IsConstant));
    }
    case Intrinsic::get_rounding:
      return AnyValue(APInt(
          32, static_cast<int>(Exec.getContext().getCurrentRoundingMode()),
          /*isSigned=*/true));
    case Intrinsic::set_rounding: {
      if (Args.empty()) {
        Exec.reportError() << "set_rounding: missing rounding mode argument.";
        return AnyValue();
      }
      if (Args[0].isPoison()) {
        Exec.reportImmediateUB() << "set_rounding: poison rounding mode.";
        return AnyValue();
      }
      if (!Args[0].isInteger() || Args[0].asInteger().getBitWidth() > 64) {
        Exec.reportError() << "set_rounding: invalid rounding mode argument.";
        return AnyValue();
      }
      RoundingMode Mode;
      switch (Args[0].asInteger().getSExtValue()) {
      case 0:
        Mode = RoundingMode::TowardZero;
        break;
      case 1:
        Mode = RoundingMode::NearestTiesToEven;
        break;
      case 2:
        Mode = RoundingMode::TowardPositive;
        break;
      case 3:
        Mode = RoundingMode::TowardNegative;
        break;
      case 4:
        Mode = RoundingMode::NearestTiesToAway;
        break;
      default:
        Exec.reportImmediateUB() << "set_rounding: invalid rounding mode.";
        return AnyValue();
      }
      Exec.getContext().setCurrentRoundingMode(Mode);
      return AnyValue();
    }
    case Intrinsic::stacksave: {
      Frame *F = Exec.getCurrentFrame();
      if (!F) {
        Exec.reportError() << "stacksave: no active function frame.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      auto Token = C.allocate(1, 1, "stacksave", /*AS=*/0, MemInitKind::Zeroed,
                              MemAllocKind::Stack);
      if (!Token) {
        Exec.reportError() << "stacksave: cannot allocate stack token.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      F->Allocas.push_back(Token);
      return AnyValue(C.deriveFromMemoryObject(Token));
    }
    case Intrinsic::stackrestore: {
      if (Args.empty()) {
        Exec.reportError() << "stackrestore: missing stack pointer argument.";
        return AnyValue();
      }
      if (Args[0].isPoison()) {
        Exec.reportImmediateUB() << "stackrestore: poison stack pointer.";
        return AnyValue();
      }
      if (!Args[0].isPointer()) {
        Exec.reportError() << "stackrestore: argument is not a pointer.";
        return AnyValue();
      }
      Frame *F = Exec.getCurrentFrame();
      if (!F) {
        Exec.reportError() << "stackrestore: no active function frame.";
        return AnyValue();
      }
      auto [Obj, Offset] = Exec.verifyMemAccess(Args[0].asPointer(), 1,
                                                Align(1), /*IsStore=*/false);
      if (!Obj)
        return AnyValue();
      MemoryObject *Token = Obj;
      if (Offset != 0 || Token->getAllocKind() != MemAllocKind::Stack ||
          Token->getName() != "stacksave") {
        Exec.reportImmediateUB()
            << "stackrestore: pointer was not produced by stacksave.";
        return AnyValue();
      }
      auto *It = llvm::find_if(F->Allocas, [&](const auto &Candidate) {
        return Candidate.get() == Token;
      });
      if (It == F->Allocas.end()) {
        Exec.reportImmediateUB()
            << "stackrestore: saved stack pointer belongs to another frame.";
        return AnyValue();
      }
      size_t Keep = static_cast<size_t>(It - F->Allocas.begin()) + 1;
      for (size_t I = Keep; I != F->Allocas.size(); ++I)
        F->Allocas[I]->setState(MemoryObjectState::Dead);
      F->Allocas.resize(Keep);
      return AnyValue();
    }
    case Intrinsic::frameaddress: {
      if (Args.size() < 1) {
        Exec.reportError() << "frameaddress: missing level argument.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      if (Args[0].isPoison()) {
        Exec.reportImmediateUB() << "frameaddress: poison level.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      if (!Args[0].isInteger()) {
        Exec.reportError() << "frameaddress: level is not an integer.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      Frame *Target = Exec.getCurrentFrame();
      if (!Target) {
        Exec.reportError() << "frameaddress: no active function frame.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      uint64_t Level = Args[0].asInteger().getZExtValue();
      for (uint64_t I = 0; I != Level; ++I) {
        if (!Target->LastFrame)
          return AnyValue::getNullValue(C, CB.getType());
        Target = Target->LastFrame;
      }

      // Model stack frames as a downward-growing range of synthetic addresses.
      // Recursion deepens the chain and decreases the frame address, which is
      // the direction stack-limit checks such as QuickJS's expect.
      uint64_t Depth = 1;
      for (Frame *P = Target; P->LastFrame; P = P->LastFrame)
        ++Depth;
      Type *RetTy = CB.getType();
      unsigned AS = RetTy->getPointerAddressSpace();
      const DataLayout &DL = C.getDataLayout();
      unsigned Bits = DL.getPointerSizeInBits(AS);
      constexpr uint64_t Stride = 4096;
      APInt Base = APInt::getOneBitSet(Bits, Bits - 2);
      APInt Offset(Bits, Depth);
      bool Overflow = false;
      Offset = Offset.umul_ov(APInt(Bits, Stride), Overflow);
      if (Overflow || Offset.uge(Base))
        return AnyValue::getNullValue(C, RetTy);
      return AnyValue(Pointer(Base - Offset));
    }
    case Intrinsic::threadlocal_address: {
      if (Args.empty()) {
        Exec.reportError() << "threadlocal.address: missing pointer operand.";
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      }
      if (Args[0].isPoison())
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      if (!Args[0].isPointer()) {
        Exec.reportError() << "threadlocal.address: operand is not a pointer.";
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      }
      // UBI executes one guest thread, so a thread-local global has the same
      // address as the underlying global object.
      return Args[0];
    }
    case Intrinsic::x86_sse2_pmovmskb_128: {
      if (Args.size() != 1) {
        Exec.reportError() << "pmovmskb: expected one vector operand.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      if (Args[0].isPoison())
        return AnyValue::getPoisonValue(C, CB.getType());
      if (!Args[0].isAggregate() || Args[0].asAggregate().size() != 16) {
        Exec.reportError() << "pmovmskb: operand is not a 16-lane vector.";
        return AnyValue::getPoisonValue(C, CB.getType());
      }
      uint64_t Mask = 0;
      for (auto [Index, Lane] : enumerate(Args[0].asAggregate())) {
        if (Lane.isPoison())
          return AnyValue::getPoisonValue(C, CB.getType());
        if (!Lane.isInteger() || Lane.asInteger().getBitWidth() != 8) {
          Exec.reportError() << "pmovmskb: vector lane is not an i8.";
          return AnyValue::getPoisonValue(C, CB.getType());
        }
        if (Lane.asInteger().isNegative())
          Mask |= uint64_t{1} << Index;
      }
      return AnyValue(APInt(32, Mask));
    }
    case Intrinsic::experimental_constrained_fadd:
      return constrainedFloatBinary(Exec, CB, "fadd", Args, 0);
    case Intrinsic::experimental_constrained_fsub:
      return constrainedFloatBinary(Exec, CB, "fsub", Args, 1);
    case Intrinsic::experimental_constrained_fmul:
      return constrainedFloatBinary(Exec, CB, "fmul", Args, 2);
    case Intrinsic::experimental_constrained_fdiv:
      return constrainedFloatBinary(Exec, CB, "fdiv", Args, 3);
    case Intrinsic::experimental_constrained_frem:
      return constrainedFloatBinary(Exec, CB, "frem", Args, 4);
    case Intrinsic::experimental_constrained_fma:
      return constrainedFloatFMA(Exec, CB, "fma", Args, /*Fused=*/true);
    case Intrinsic::experimental_constrained_fmuladd:
      return constrainedFloatFMA(Exec, CB, "fmuladd", Args, /*Fused=*/false);
    case Intrinsic::experimental_constrained_fptosi:
      return constrainedFloatToInt(Exec, CB, "fptosi", Args,
                                   /*IsSigned=*/true);
    case Intrinsic::experimental_constrained_fptoui:
      return constrainedFloatToInt(Exec, CB, "fptoui", Args,
                                   /*IsSigned=*/false);
    case Intrinsic::experimental_constrained_sitofp:
      return constrainedIntToFloat(Exec, CB, "sitofp", Args,
                                   /*IsSigned=*/true);
    case Intrinsic::experimental_constrained_uitofp:
      return constrainedIntToFloat(Exec, CB, "uitofp", Args,
                                   /*IsSigned=*/false);
    case Intrinsic::experimental_constrained_fptrunc:
      return constrainedFloatConvert(Exec, CB, "fptrunc", Args,
                                     /*Truncate=*/true);
    case Intrinsic::experimental_constrained_fpext:
      return constrainedFloatConvert(Exec, CB, "fpext", Args,
                                     /*Truncate=*/false);
    case Intrinsic::experimental_constrained_ceil:
      return constrainedRoundToIntegral(Exec, CB, "ceil", Args,
                                        RoundingMode::TowardPositive);
    case Intrinsic::experimental_constrained_floor:
      return constrainedRoundToIntegral(Exec, CB, "floor", Args,
                                        RoundingMode::TowardNegative);
    case Intrinsic::experimental_constrained_fcmp:
    case Intrinsic::experimental_constrained_fcmps:
      return constrainedFCmp(Exec, CB, "fcmp", Args);
    case Intrinsic::x86_sse2_packsswb_128:
      return packIntegerVector(Exec, CB, "packsswb", Args, 8, 16, 8,
                               /*Signed=*/true);
    case Intrinsic::x86_sse2_packssdw_128:
      return packIntegerVector(Exec, CB, "packssdw", Args, 4, 32, 16,
                               /*Signed=*/true);
    case Intrinsic::x86_sse2_packuswb_128:
      return packIntegerVector(Exec, CB, "packuswb", Args, 8, 16, 8,
                               /*Signed=*/false);
    case Intrinsic::x86_sse2_pmadd_wd:
      return multiplyAddWords(Exec, CB, "pmadd.wd", Args);
    case Intrinsic::x86_sse2_pslli_w:
      return shiftIntegerVector(Exec, CB, "pslli.w", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_pslli_d:
      return shiftIntegerVector(Exec, CB, "pslli.d", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_pslli_q:
      return shiftIntegerVector(Exec, CB, "pslli.q", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psrli_w:
      return shiftIntegerVector(Exec, CB, "psrli.w", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psrli_d:
      return shiftIntegerVector(Exec, CB, "psrli.d", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psrli_q:
      return shiftIntegerVector(Exec, CB, "psrli.q", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psrai_w:
      return shiftIntegerVector(Exec, CB, "psrai.w", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/true, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psrai_d:
      return shiftIntegerVector(Exec, CB, "psrai.d", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/true, /*Immediate=*/true);
    case Intrinsic::x86_sse2_psll_w:
      return shiftIntegerVector(Exec, CB, "psll.w", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psll_d:
      return shiftIntegerVector(Exec, CB, "psll.d", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psll_q:
      return shiftIntegerVector(Exec, CB, "psll.q", Args, /*IsLeft=*/true,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psrl_w:
      return shiftIntegerVector(Exec, CB, "psrl.w", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psrl_d:
      return shiftIntegerVector(Exec, CB, "psrl.d", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psrl_q:
      return shiftIntegerVector(Exec, CB, "psrl.q", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/false, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psra_w:
      return shiftIntegerVector(Exec, CB, "psra.w", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/true, /*Immediate=*/false);
    case Intrinsic::x86_sse2_psra_d:
      return shiftIntegerVector(Exec, CB, "psra.d", Args, /*IsLeft=*/false,
                                /*IsArithmetic=*/true, /*Immediate=*/false);
    case Intrinsic::x86_sse_cvtss2si:
    case Intrinsic::x86_sse_cvtss2si64:
      return convertScalarFloatToInt(Exec, CB, "cvtss2si", Args, 4,
                                     APFloat::IEEEsingle(), /*Truncate=*/false);
    case Intrinsic::x86_sse_cvttss2si:
    case Intrinsic::x86_sse_cvttss2si64:
      return convertScalarFloatToInt(Exec, CB, "cvttss2si", Args, 4,
                                     APFloat::IEEEsingle(), /*Truncate=*/true);
    case Intrinsic::x86_sse2_cvtsd2si:
    case Intrinsic::x86_sse2_cvtsd2si64:
      return convertScalarFloatToInt(Exec, CB, "cvtsd2si", Args, 2,
                                     APFloat::IEEEdouble(), /*Truncate=*/false);
    case Intrinsic::x86_sse2_cvttsd2si:
    case Intrinsic::x86_sse2_cvttsd2si64:
      return convertScalarFloatToInt(Exec, CB, "cvttsd2si", Args, 2,
                                     APFloat::IEEEdouble(), /*Truncate=*/true);
    case Intrinsic::x86_sse2_cvtps2dq:
      return convertFloatVectorToInt(Exec, CB, "cvtps2dq", Args, 4,
                                     APFloat::IEEEsingle(), /*Truncate=*/false);
    case Intrinsic::x86_sse2_cvttps2dq:
      return convertFloatVectorToInt(Exec, CB, "cvttps2dq", Args, 4,
                                     APFloat::IEEEsingle(), /*Truncate=*/true);
    case Intrinsic::x86_sse2_cvtpd2dq:
      return convertFloatVectorToInt(Exec, CB, "cvtpd2dq", Args, 2,
                                     APFloat::IEEEdouble(), /*Truncate=*/false);
    case Intrinsic::x86_sse2_cvttpd2dq:
      return convertFloatVectorToInt(Exec, CB, "cvttpd2dq", Args, 2,
                                     APFloat::IEEEdouble(), /*Truncate=*/true);
    case Intrinsic::x86_sse2_cvtpd2ps:
      return convertDoubleVectorToFloatVector(Exec, CB, "cvtpd2ps", Args);
    case Intrinsic::x86_sse2_cvtsd2ss:
      return convertDoubleScalarToFloatVector(Exec, CB, "cvtsd2ss", Args);
    case Intrinsic::x86_sse_movmsk_ps:
      return movemaskFloatVector(Exec, CB, "movmsk.ps", Args, 4,
                                 APFloat::IEEEsingle());
    case Intrinsic::x86_sse2_movmsk_pd:
      return movemaskFloatVector(Exec, CB, "movmsk.pd", Args, 2,
                                 APFloat::IEEEdouble());
    case Intrinsic::x86_sse_sfence:
    case Intrinsic::x86_sse2_lfence:
    case Intrinsic::x86_sse2_mfence:
    case Intrinsic::x86_sse2_pause:
      return AnyValue();
    case Intrinsic::ptrmask: {
      if (Args.size() < 2) {
        Exec.reportError() << "ptrmask: missing operands.";
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      }
      if (Args[0].isPoison() || Args[1].isPoison())
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      if (!Args[0].isPointer() || !Args[1].isInteger()) {
        Exec.reportError() << "ptrmask: invalid operands.";
        return AnyValue::getPoisonValue(Exec.getContext(), CB.getType());
      }
      const Pointer &Ptr = Args[0].asPointer();
      APInt Mask = Args[1].asInteger();
      const APInt &Address = Ptr.address();
      if (Mask.getBitWidth() != Address.getBitWidth())
        Mask = Mask.zextOrTrunc(Address.getBitWidth());
      return AnyValue(Ptr.getWithNewAddr(Address & Mask));
    }
    default:
      return std::nullopt;
    }
  }

private:
  Libc &Runtime;
  Context &C;
  raw_ostream &Out;
  raw_ostream &Err;
  bool Verbose;
};

} // namespace

static Expected<AnyValue> buildArgv(Context &C, ArrayRef<std::string> Args,
                                    unsigned AddressSpace) {
  const DataLayout &DL = C.getDataLayout();
  Type *PtrTy = PointerType::get(C.getContext(), AddressSpace);
  uint64_t PtrSize = DL.getPointerSize(AddressSpace);
  Align PtrAlign = DL.getPointerABIAlignment(AddressSpace);

  SmallVector<AnyValue, 8> Strings;
  Strings.reserve(Args.size());
  for (const std::string &Arg : Args) {
    auto Obj = C.allocate(Arg.size() + 1, 1, "argv", AddressSpace,
                          MemInitKind::Zeroed, MemAllocKind::Malloc);
    if (!Obj)
      return createStringError(inconvertibleErrorCode(),
                               "cannot allocate guest argv string");
    C.storeRawBytes(*Obj, 0, Arg.data(), Arg.size());
    Strings.push_back(AnyValue(C.deriveFromMemoryObject(Obj)));
  }

  auto ArrayObj =
      C.allocate((Strings.size() + 1) * PtrSize, PtrAlign.value(), "argv",
                 AddressSpace, MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!ArrayObj)
    return createStringError(inconvertibleErrorCode(),
                             "cannot allocate guest argv array");

  for (size_t I = 0; I != Strings.size(); ++I)
    C.store(*ArrayObj, I * PtrSize, Strings[I], PtrTy);
  C.store(*ArrayObj, Strings.size() * PtrSize, AnyValue::getNullValue(C, PtrTy),
          PtrTy);
  return AnyValue(C.deriveFromMemoryObject(ArrayObj));
}

static Expected<AnyValue> buildEmptyEnvp(Context &C, unsigned AddressSpace) {
  const DataLayout &DL = C.getDataLayout();
  Type *PtrTy = PointerType::get(C.getContext(), AddressSpace);
  uint64_t PtrSize = DL.getPointerSize(AddressSpace);
  Align PtrAlign = DL.getPointerABIAlignment(AddressSpace);

  auto ArrayObj = C.allocate(PtrSize, PtrAlign.value(), "envp", AddressSpace,
                             MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!ArrayObj)
    return createStringError(inconvertibleErrorCode(),
                             "cannot allocate guest envp array");
  C.store(*ArrayObj, 0, AnyValue::getNullValue(C, PtrTy), PtrTy);
  return AnyValue(C.deriveFromMemoryObject(ArrayObj));
}

static Expected<SmallVector<AnyValue, 3>>
buildArguments(Context &C, Function &F, ArrayRef<std::string> Args,
               raw_ostream &Err) {
  FunctionType *FT = F.getFunctionType();
  SmallVector<AnyValue, 3> CallArgs;
  unsigned NumParams = FT->getNumParams();

  if (NumParams == 0)
    return CallArgs;

  TargetLibraryInfo TLI(C.getTLIImpl());
  Type *IntTy = IntegerType::get(C.getContext(), TLI.getIntSize());
  bool IsMain = !FT->isVarArg() && NumParams >= 2 && NumParams <= 3 &&
                FT->getParamType(0) == IntTy &&
                FT->getParamType(1)->isPointerTy() &&
                (NumParams == 2 || FT->getParamType(2)->isPointerTy());
  if (!IsMain) {
    Err << "warning: The signature of function '" << F.getName()
        << "' does not match 'int main(int, char**)', passing null values for "
           "all arguments.\n";
    for (Argument &Arg : F.args())
      CallArgs.push_back(AnyValue::getNullValue(C, Arg.getType()));
    return CallArgs;
  }

  CallArgs.push_back(AnyValue(APInt(TLI.getIntSize(), Args.size())));
  auto ArgvOrErr =
      buildArgv(C, Args, FT->getParamType(1)->getPointerAddressSpace());
  if (!ArgvOrErr)
    return ArgvOrErr.takeError();
  CallArgs.push_back(std::move(*ArgvOrErr));

  if (NumParams == 3) {
    auto EnvpOrErr =
        buildEmptyEnvp(C, FT->getParamType(2)->getPointerAddressSpace());
    if (!EnvpOrErr)
      return EnvpOrErr.takeError();
    CallArgs.push_back(std::move(*EnvpOrErr));
  }

  return CallArgs;
}

namespace {

/// Guest signal handlers are stubbed, so host SIGPIPE must not terminate the
/// interpreter when a guest writes to a closed socket or pipe. Ignoring the
/// signal makes those calls return EPIPE instead.
class ScopedSigpipeIgnore {
#if !defined(_WIN32)
  void (*OldAction)(int) = SIG_ERR;

public:
  ScopedSigpipeIgnore() { OldAction = ::signal(SIGPIPE, SIG_IGN); }
  ~ScopedSigpipeIgnore() {
    if (OldAction != SIG_ERR)
      ::signal(SIGPIPE, OldAction);
  }
#else
public:
  ScopedSigpipeIgnore() = default;
#endif
};

} // namespace

namespace {

struct GlobalHook {
  uint64_t Priority;
  unsigned Index;
  Function *Func;
};

} // namespace

static SmallVector<GlobalHook, 8> getGlobalHooks(Module &M, StringRef Name,
                                                 bool Reverse) {
  SmallVector<GlobalHook, 8> Hooks;
  GlobalVariable *GV = M.getNamedGlobal(Name);
  if (!GV || !GV->hasInitializer())
    return Hooks;
  Constant *Init = GV->getInitializer();
  if (Init->isNullValue())
    return Hooks;
  auto *Array = dyn_cast<ConstantArray>(Init);
  if (!Array)
    return Hooks;
  for (unsigned I = 0; I != Array->getNumOperands(); ++I) {
    auto *Entry = dyn_cast<ConstantStruct>(Array->getOperand(I));
    if (!Entry || Entry->getNumOperands() < 2)
      continue;
    auto *Priority = dyn_cast<ConstantInt>(Entry->getOperand(0));
    if (!Priority)
      continue;
    auto *Func = dyn_cast<Function>(Entry->getOperand(1)->stripPointerCasts());
    if (!Func || Func->isDeclaration())
      continue;
    Hooks.push_back({Priority->getZExtValue(), I, Func});
  }
  llvm::sort(Hooks, [Reverse](const GlobalHook &A, const GlobalHook &B) {
    if (A.Priority != B.Priority)
      return Reverse ? A.Priority > B.Priority : A.Priority < B.Priority;
    return Reverse ? A.Index > B.Index : A.Index < B.Index;
  });
  return Hooks;
}

static int getExitCode(const ProgramExitInfo &Exit, const AnyValue &RetVal) {
  switch (Exit.Kind) {
  case ProgramExitInfo::ProgramExitKind::Returned:
    if (RetVal.isInteger())
      return static_cast<int>(RetVal.asInteger().getZExtValue());
    return 0;
  case ProgramExitInfo::ProgramExitKind::Failed:
    return 1;
  case ProgramExitInfo::ProgramExitKind::Exited:
    return static_cast<int>(Exit.ExitCode);
  case ProgramExitInfo::ProgramExitKind::Aborted:
    return 134;
  case ProgramExitInfo::ProgramExitKind::Terminated:
    return 143;
  }
  llvm_unreachable("unknown program exit kind");
}

Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                           const Options &Opts, HostEnvironment &Env,
                           raw_ostream &Out, raw_ostream &Err) {
  Function *Entry = M.getFunction(Opts.Entry);
  if (!Entry)
    return createStringError(inconvertibleErrorCode(),
                             "entry function '%s' not found",
                             Opts.Entry.c_str());
  if (Entry->isDeclaration())
    return createStringError(inconvertibleErrorCode(),
                             "entry function '%s' has no body",
                             Opts.Entry.c_str());

  installRuntime(M, *Entry);

  Context C(M, Opts.ParserContext);
  C.setMemoryLimit(Opts.MaxMemory);
  C.setVScale(Opts.VScale);
  C.setMaxSteps(Opts.MaxSteps);
  C.setMaxStackDepth(Opts.MaxStackDepth);
  C.setFusedMultiplyAdd(Opts.FuseFMulAdd);
  C.setDeterministic(Opts.Deterministic);
  C.setUndefValueBehavior(Opts.UndefBehavior);
  C.setNaNPropagationBehavior(Opts.NaNBehavior);
  C.reseed(Opts.Seed);
  if (!C.initGlobalValues())
    return createStringError(inconvertibleErrorCode(),
                             "failed to initialize global values");

  auto CallArgsOrErr = buildArguments(C, *Entry, Args, Err);
  if (!CallArgsOrErr)
    return CallArgsOrErr.takeError();

  Libc Runtime(Env, C, Args.empty() ? StringRef() : StringRef(Args.front()));
  if (Error E = Runtime.initializeGlobals())
    return E;
  HandlerImpl Handler(Runtime, C, Out, Err, Opts.Verbose);
  ScopedSigpipeIgnore SigpipeGuard;
  auto RunHooks = [&](StringRef Name, bool Reverse) -> std::optional<Result> {
    for (const GlobalHook &Hook : getGlobalHooks(M, Name, Reverse)) {
      AnyValue HookRet;
      ProgramExitInfo HookExit =
          C.runFunction(*Hook.Func, ArrayRef<AnyValue>(), HookRet, Handler);
      if (HookExit.Kind != ProgramExitInfo::ProgramExitKind::Returned)
        return Result(HookExit, std::move(HookRet),
                      getExitCode(HookExit, HookRet));
    }
    return std::nullopt;
  };
  if (std::optional<Result> Early = RunHooks("llvm.global_ctors", false))
    return std::move(*Early);
  AnyValue RetVal;
  ProgramExitInfo Exit = C.runFunction(*Entry, *CallArgsOrErr, RetVal, Handler);
  int ExitCode = getExitCode(Exit, RetVal);
  if (Exit.Kind == ProgramExitInfo::ProgramExitKind::Returned ||
      Exit.Kind == ProgramExitInfo::ProgramExitKind::Exited)
    if (std::optional<Result> Early = RunHooks("llvm.global_dtors", true))
      return std::move(*Early);
  return Result(Exit, std::move(RetVal), ExitCode);
}

Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                           const Options &Opts, raw_ostream &Out,
                           raw_ostream &Err) {
  NativeHostEnvironment Env;
  return runModule(M, Args, Opts, Env, Out, Err);
}

} // namespace pllvm::ubi
