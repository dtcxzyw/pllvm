// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Engine.h"

#include "JITRuntime.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace pllvm::meta {

namespace {

thread_local std::string JITError;

} // namespace

static void setError(llvm::StringRef Message) { JITError = Message.str(); }

static Value *get(uint64_t Handle) { return getValue(Handle); }

static uint64_t box(Value MetaValue) { return boxValue(std::move(MetaValue)); }

extern "C" {

uint64_t pllvmMetaJitBoxInt(uint64_t Value) {
  return box(Value::integer(llvm::APInt(64, Value)));
}

uint64_t pllvmMetaJitBoxFloat(double Value) {
  return box(Value::floating(llvm::APFloat(Value)));
}

uint64_t pllvmMetaJitBoxString(const char *Data, size_t Length) {
  return box(
      Value::text(ValueKind::String, std::string(Data ? Data : "", Length)));
}

uint64_t pllvmMetaJitBoxSymbol(const char *Data, size_t Length) {
  return box(
      Value::text(ValueKind::Symbol, std::string(Data ? Data : "", Length)));
}

uint64_t pllvmMetaJitBoxNull() {
  Value NullValue;
  NullValue.Kind = ValueKind::Null;
  return box(std::move(NullValue));
}

uint64_t pllvmMetaJitTruthy(uint64_t Handle) {
  Value *MetaValue = get(Handle);
  if (!MetaValue)
    return 0;
  if (MetaValue->Kind == ValueKind::Integer)
    return MetaValue->Integer != 0 ? 1 : 0;
  if (MetaValue->Kind == ValueKind::Null)
    return 0;
  return 1;
}

uint64_t pllvmMetaJitBinary(uint32_t Opcode, uint64_t LhsHandle,
                            uint64_t RhsHandle) {
  Value *Lhs = get(LhsHandle);
  Value *Rhs = get(RhsHandle);
  if (!Lhs || !Rhs) {
    setError("invalid meta value");
    return 0;
  }
  if (Lhs->Kind == ValueKind::Integer && Rhs->Kind == ValueKind::Integer) {
    const llvm::APInt &A = Lhs->Integer;
    const llvm::APInt &B = Rhs->Integer;
    llvm::APInt Result;
    switch (Opcode) {
    case llvm::Instruction::Add:
      Result = A + B;
      break;
    case llvm::Instruction::Sub:
      Result = A - B;
      break;
    case llvm::Instruction::Mul:
      Result = A * B;
      break;
    case llvm::Instruction::UDiv:
      if (B.isZero()) {
        setError("integer division by zero");
        return 0;
      }
      Result = A.udiv(B);
      break;
    case llvm::Instruction::SDiv:
      if (B.isZero()) {
        setError("integer division by zero");
        return 0;
      }
      Result = A.sdiv(B);
      break;
    case llvm::Instruction::URem:
      if (B.isZero()) {
        setError("integer remainder by zero");
        return 0;
      }
      Result = A.urem(B);
      break;
    case llvm::Instruction::SRem:
      if (B.isZero()) {
        setError("integer remainder by zero");
        return 0;
      }
      Result = A.srem(B);
      break;
    case llvm::Instruction::And:
      Result = A & B;
      break;
    case llvm::Instruction::Or:
      Result = A | B;
      break;
    case llvm::Instruction::Xor:
      Result = A ^ B;
      break;
    case llvm::Instruction::Shl:
      Result = A.shl(B.getLimitedValue(A.getBitWidth() - 1));
      break;
    case llvm::Instruction::LShr:
      Result = A.lshr(B.getLimitedValue(A.getBitWidth() - 1));
      break;
    case llvm::Instruction::AShr:
      Result = A.ashr(B.getLimitedValue(A.getBitWidth() - 1));
      break;
    default:
      setError("unsupported integer operation");
      return 0;
    }
    return box(Value::integer(std::move(Result)));
  }
  if (Lhs->Kind == ValueKind::Float && Rhs->Kind == ValueKind::Float) {
    const llvm::APFloat &A = Lhs->Float;
    const llvm::APFloat &B = Rhs->Float;
    llvm::APFloat Result = A;
    switch (Opcode) {
    case llvm::Instruction::FAdd:
      Result.add(B, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FSub:
      Result.subtract(B, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FMul:
      Result.multiply(B, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FDiv:
      Result.divide(B, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FRem:
      Result.mod(B);
      break;
    default:
      setError("unsupported floating-point operation");
      return 0;
    }
    return box(Value::floating(std::move(Result)));
  }
  if (Lhs->Kind == ValueKind::String && Rhs->Kind == ValueKind::String &&
      Opcode == llvm::Instruction::Add) {
    return box(Value::text(ValueKind::String, Lhs->Text + Rhs->Text));
  }
  if ((Lhs->Kind == ValueKind::List || Lhs->Kind == ValueKind::Aggregate) &&
      Rhs->Kind == Lhs->Kind && Opcode == llvm::Instruction::Add) {
    std::vector<Value> Elements;
    Elements.reserve(Lhs->Elements.size() + Rhs->Elements.size());
    Elements.insert(Elements.end(), Lhs->Elements.begin(), Lhs->Elements.end());
    Elements.insert(Elements.end(), Rhs->Elements.begin(), Rhs->Elements.end());
    return box(Value::list(std::move(Elements)));
  }
  setError("unsupported binary operation");
  return 0;
}

uint64_t pllvmMetaJitIcmp(uint32_t Predicate, uint64_t LhsHandle,
                          uint64_t RhsHandle) {
  Value *Lhs = get(LhsHandle);
  Value *Rhs = get(RhsHandle);
  if (!Lhs || !Rhs || Lhs->Kind != ValueKind::Integer ||
      Rhs->Kind != ValueKind::Integer) {
    setError("icmp requires integer values");
    return 0;
  }
  const llvm::APInt &A = Lhs->Integer;
  const llvm::APInt &B = Rhs->Integer;
  bool Result = false;
  switch (Predicate) {
  case llvm::CmpInst::ICMP_EQ:
    Result = A == B;
    break;
  case llvm::CmpInst::ICMP_NE:
    Result = A != B;
    break;
  case llvm::CmpInst::ICMP_SLT:
    Result = A.slt(B);
    break;
  case llvm::CmpInst::ICMP_SLE:
    Result = A.sle(B);
    break;
  case llvm::CmpInst::ICMP_SGT:
    Result = A.sgt(B);
    break;
  case llvm::CmpInst::ICMP_SGE:
    Result = A.sge(B);
    break;
  case llvm::CmpInst::ICMP_ULT:
    Result = A.ult(B);
    break;
  case llvm::CmpInst::ICMP_ULE:
    Result = A.ule(B);
    break;
  case llvm::CmpInst::ICMP_UGT:
    Result = A.ugt(B);
    break;
  case llvm::CmpInst::ICMP_UGE:
    Result = A.uge(B);
    break;
  default:
    setError("unsupported icmp predicate");
    return 0;
  }
  return box(Value::integer(llvm::APInt(1, Result ? 1 : 0)));
}

uint64_t pllvmMetaJitFcmp(uint32_t Predicate, uint64_t LhsHandle,
                          uint64_t RhsHandle) {
  Value *Lhs = get(LhsHandle);
  Value *Rhs = get(RhsHandle);
  if (!Lhs || !Rhs || Lhs->Kind != ValueKind::Float ||
      Rhs->Kind != ValueKind::Float) {
    setError("fcmp requires floating-point values");
    return 0;
  }
  llvm::APFloat::cmpResult Comparison = Lhs->Float.compare(Rhs->Float);
  bool Result = false;
  switch (Predicate) {
  case llvm::CmpInst::FCMP_OEQ:
    Result = Comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_UNE:
    Result = Comparison != llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_OLT:
    Result = Comparison == llvm::APFloat::cmpLessThan;
    break;
  case llvm::CmpInst::FCMP_OLE:
    Result = Comparison == llvm::APFloat::cmpLessThan ||
             Comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_OGT:
    Result = Comparison == llvm::APFloat::cmpGreaterThan;
    break;
  case llvm::CmpInst::FCMP_OGE:
    Result = Comparison == llvm::APFloat::cmpGreaterThan ||
             Comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_ONE:
    Result = Comparison == llvm::APFloat::cmpLessThan ||
             Comparison == llvm::APFloat::cmpGreaterThan;
    break;
  case llvm::CmpInst::FCMP_UEQ:
    Result = Comparison == llvm::APFloat::cmpEqual ||
             Comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_ULT:
    Result = Comparison == llvm::APFloat::cmpLessThan ||
             Comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_ULE:
    Result = Comparison == llvm::APFloat::cmpLessThan ||
             Comparison == llvm::APFloat::cmpEqual ||
             Comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_UGT:
    Result = Comparison == llvm::APFloat::cmpGreaterThan ||
             Comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_UGE:
    Result = Comparison == llvm::APFloat::cmpGreaterThan ||
             Comparison == llvm::APFloat::cmpEqual ||
             Comparison == llvm::APFloat::cmpUnordered;
    break;
  default:
    setError("unsupported fcmp predicate");
    return 0;
  }
  return box(Value::integer(llvm::APInt(1, Result ? 1 : 0)));
}

uint64_t pllvmMetaJitSelect(uint64_t ConditionHandle, uint64_t TrueHandle,
                            uint64_t FalseHandle) {
  Value *Condition = get(ConditionHandle);
  if (!Condition || Condition->Kind != ValueKind::Integer) {
    setError("select requires an integer condition");
    return 0;
  }
  Value *Selected =
      Condition->Integer != 0 ? get(TrueHandle) : get(FalseHandle);
  if (!Selected) {
    setError("invalid select value");
    return 0;
  }
  return box(*Selected);
}

static const llvm::fltSemantics &metaFloatSemantics(uint32_t Kind) {
  switch (static_cast<FloatKind>(Kind)) {
  case FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown meta floating-point kind");
}

static bool isValidFloatKind(uint32_t Kind) {
  return Kind <= static_cast<uint32_t>(FloatKind::PPC_FP128);
}

static llvm::APFloat convertFloat(llvm::APFloat Value,
                                  const llvm::fltSemantics &Semantics) {
  bool LosesInfo = false;
  Value.convert(Semantics, llvm::APFloat::rmNearestTiesToEven, &LosesInfo);
  return Value;
}

/// Meta floating-point values are canonically stored as doubles. Round a
/// value through a declared format and back so casts observe its precision.
static llvm::APFloat roundThroughFloat(llvm::APFloat Value, uint32_t Kind) {
  if (!isValidFloatKind(Kind))
    return Value;
  Value = convertFloat(std::move(Value), metaFloatSemantics(Kind));
  return convertFloat(std::move(Value), llvm::APFloat::IEEEdouble());
}

uint64_t pllvmMetaJitCast(uint32_t Opcode, uint64_t Handle, uint32_t Kind,
                          uint32_t Bits, uint32_t SourceFloat,
                          uint32_t TargetFloat) {
  Value *MetaValue = get(Handle);
  if (!MetaValue) {
    setError("invalid cast value");
    return 0;
  }
  switch (static_cast<CastKind>(Kind)) {
  case CastKind::Integer: {
    if (MetaValue->Kind != ValueKind::Integer) {
      setError("integer cast requires an integer value");
      return 0;
    }
    llvm::APInt Result = MetaValue->Integer;
    unsigned Width = Bits == 0 ? 64 : Bits;
    switch (Opcode) {
    case llvm::Instruction::Trunc:
      if (Width >= Result.getBitWidth()) {
        setError("trunc destination type is not narrower than its source");
        return 0;
      }
      Result = Result.trunc(Width);
      break;
    case llvm::Instruction::ZExt:
      if (Width <= Result.getBitWidth()) {
        setError("zext destination type is not wider than its source");
        return 0;
      }
      Result = Result.zext(Width);
      break;
    case llvm::Instruction::SExt:
      if (Width <= Result.getBitWidth()) {
        setError("sext destination type is not wider than its source");
        return 0;
      }
      Result = Result.sext(Width);
      break;
    case llvm::Instruction::BitCast:
      Result = Result.zextOrTrunc(Width);
      break;
    default:
      setError("unsupported integer cast");
      return 0;
    }
    return box(Value::integer(std::move(Result)));
  }
  case CastKind::FloatToSignedInteger:
  case CastKind::FloatToUnsignedInteger: {
    if (MetaValue->Kind != ValueKind::Float) {
      setError("floating-point cast requires a floating-point value");
      return 0;
    }
    if (!isValidFloatKind(SourceFloat)) {
      setError("unsupported source floating-point type");
      return 0;
    }
    llvm::APFloat Source = roundThroughFloat(MetaValue->Float, SourceFloat);
    llvm::APSInt Integer(
        Bits == 0 ? 64 : Bits,
        Kind == static_cast<uint32_t>(CastKind::FloatToUnsignedInteger));
    bool Exact = false;
    Source.convertToInteger(Integer, llvm::APFloat::rmTowardZero, &Exact);
    return box(Value::integer(llvm::APInt(Integer)));
  }
  case CastKind::SignedIntegerToFloat:
  case CastKind::UnsignedIntegerToFloat: {
    if (MetaValue->Kind != ValueKind::Integer) {
      setError("integer-to-float cast requires an integer value");
      return 0;
    }
    if (!isValidFloatKind(TargetFloat)) {
      setError("unsupported destination floating-point type");
      return 0;
    }
    llvm::APFloat Floating(metaFloatSemantics(TargetFloat));
    Floating.convertFromAPInt(
        MetaValue->Integer,
        Kind == static_cast<uint32_t>(CastKind::SignedIntegerToFloat),
        llvm::APFloat::rmNearestTiesToEven);
    return box(Value::floating(
        convertFloat(std::move(Floating), llvm::APFloat::IEEEdouble())));
  }
  case CastKind::FloatToFloat: {
    if (MetaValue->Kind != ValueKind::Float) {
      setError("floating-point cast requires a floating-point value");
      return 0;
    }
    if (!isValidFloatKind(SourceFloat) || !isValidFloatKind(TargetFloat)) {
      setError("unsupported floating-point cast");
      return 0;
    }
    llvm::APFloat Result = roundThroughFloat(MetaValue->Float, SourceFloat);
    return box(
        Value::floating(roundThroughFloat(std::move(Result), TargetFloat)));
  }
  case CastKind::IntegerToFloatBits: {
    if (MetaValue->Kind != ValueKind::Integer) {
      setError("bitcast requires an integer value");
      return 0;
    }
    if (!isValidFloatKind(TargetFloat)) {
      setError("unsupported destination floating-point type");
      return 0;
    }
    const llvm::fltSemantics &Semantics = metaFloatSemantics(TargetFloat);
    unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
    llvm::APInt Pattern = MetaValue->Integer.zextOrTrunc(Width);
    llvm::APFloat Floating(Semantics, Pattern);
    return box(Value::floating(
        convertFloat(std::move(Floating), llvm::APFloat::IEEEdouble())));
  }
  case CastKind::FloatToIntegerBits: {
    if (MetaValue->Kind != ValueKind::Float) {
      setError("bitcast requires a floating-point value");
      return 0;
    }
    if (!isValidFloatKind(SourceFloat)) {
      setError("unsupported source floating-point type");
      return 0;
    }
    llvm::APFloat Source =
        convertFloat(MetaValue->Float, metaFloatSemantics(SourceFloat));
    llvm::APInt Pattern = Source.bitcastToAPInt();
    return box(Value::integer(Pattern.zextOrTrunc(Bits == 0 ? 64 : Bits)));
  }
  }
  setError("unsupported cast");
  return 0;
}

uint64_t pllvmMetaJitList(const uint64_t *Elements, size_t Count) {
  std::vector<Value> Values;
  Values.reserve(Count);
  for (size_t I = 0; I != Count; ++I) {
    Value *Element = get(Elements ? Elements[I] : 0);
    if (!Element) {
      setError("invalid list element");
      return 0;
    }
    Values.push_back(*Element);
  }
  return box(Value::list(std::move(Values)));
}

uint64_t pllvmMetaJitInsert(uint64_t AggregateHandle, uint64_t ValueHandle,
                            uint32_t Index) {
  Value *Aggregate = get(AggregateHandle);
  Value *MetaValue = get(ValueHandle);
  if (!Aggregate || !MetaValue ||
      (Aggregate->Kind != ValueKind::Aggregate &&
       Aggregate->Kind != ValueKind::List) ||
      Index >= Aggregate->Elements.size()) {
    setError("invalid aggregate insert");
    return 0;
  }
  Value Result = *Aggregate;
  Result.Elements[Index] = *MetaValue;
  return box(std::move(Result));
}

uint64_t pllvmMetaJitExtract(uint64_t AggregateHandle, uint32_t Index) {
  Value *Aggregate = get(AggregateHandle);
  if (!Aggregate ||
      (Aggregate->Kind != ValueKind::Aggregate &&
       Aggregate->Kind != ValueKind::List) ||
      Index >= Aggregate->Elements.size()) {
    setError("invalid aggregate extract");
    return 0;
  }
  return box(Aggregate->Elements[Index]);
}

uint64_t pllvmMetaJitShuffle(uint64_t FirstHandle, uint64_t SecondHandle,
                             uint64_t MaskHandle) {
  Value *First = get(FirstHandle);
  Value *Second = get(SecondHandle);
  Value *Mask = get(MaskHandle);
  if (!First || !Second || !Mask ||
      (First->Kind != ValueKind::List && First->Kind != ValueKind::Aggregate) ||
      (Second->Kind != ValueKind::List &&
       Second->Kind != ValueKind::Aggregate) ||
      (Mask->Kind != ValueKind::List && Mask->Kind != ValueKind::Aggregate)) {
    setError("invalid shufflevector operands");
    return 0;
  }
  size_t FirstCount = First->Elements.size();
  size_t CombinedCount = FirstCount + Second->Elements.size();
  std::vector<Value> Result;
  Result.reserve(Mask->Elements.size());
  for (const Value &Index : Mask->Elements) {
    if (Index.Kind != ValueKind::Integer) {
      setError("invalid shufflevector mask");
      return 0;
    }
    // An all-ones mask element selects poison. The interpreter picks a
    // deterministic zero for it, so use a zero of the element's kind here
    // instead of rejecting the instruction.
    if (Index.Integer.isAllOnes()) {
      const Value *Front =
          FirstCount != 0
              ? &First->Elements[0]
              : (CombinedCount != 0 ? &Second->Elements[0] : nullptr);
      if (!Front || Front->Kind == ValueKind::Integer)
        Result.push_back(Value::integer(
            llvm::APInt(Front ? Front->Integer.getBitWidth() : 64, 0)));
      else if (Front->Kind == ValueKind::Float)
        Result.push_back(Value::floating(
            llvm::APFloat::getZero(Front->Float.getSemantics())));
      else
        Result.push_back(Value::aggregate({}));
      continue;
    }
    uint64_t Position = Index.Integer.getZExtValue();
    if (Position >= CombinedCount) {
      setError("invalid shufflevector mask");
      return 0;
    }
    Result.push_back(Position < FirstCount
                         ? First->Elements[Position]
                         : Second->Elements[Position - FirstCount]);
  }
  return box(Value::list(std::move(Result)));
}

uint64_t pllvmMetaJitGep(uint64_t BaseHandle, const uint64_t *Indices,
                         const uint64_t *Scales, size_t Count,
                         uint64_t ConstantOffset) {
  Value *Base = get(BaseHandle);
  if (!Base) {
    setError("invalid getelementptr base");
    return 0;
  }
  uint64_t Address = 0;
  if (Base->Kind == ValueKind::Integer)
    Address = Base->Integer.getZExtValue();
  else if (Base->Kind != ValueKind::Null) {
    setError("getelementptr base must be an integer address");
    return 0;
  }
  uint64_t Offset = ConstantOffset;
  if (Count != 0 && !Scales) {
    setError("invalid getelementptr scales");
    return 0;
  }
  for (size_t I = 0; I != Count; ++I) {
    Value *Index = get(Indices ? Indices[I] : 0);
    if (!Index || Index->Kind != ValueKind::Integer) {
      setError("invalid getelementptr index");
      return 0;
    }
    Offset += Index->Integer.getZExtValue() * Scales[I];
  }
  return box(Value::integer(llvm::APInt(64, Address + Offset)));
}

uint64_t pllvmMetaJitCall(uint64_t RuntimeHandle, const char *Callee,
                          size_t Length, const uint64_t *Arguments,
                          size_t Count, uint64_t Location) {
  auto *RuntimePointer = reinterpret_cast<Runtime *>(RuntimeHandle);
  if (!RuntimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  llvm::SmallVector<Value, 4> Values;
  Values.reserve(Count);
  for (size_t I = 0; I != Count; ++I) {
    Value *MetaValue = get(Arguments ? Arguments[I] : 0);
    if (!MetaValue) {
      setError("invalid call argument");
      return 0;
    }
    Values.push_back(*MetaValue);
  }
  auto Result =
      RuntimePointer->call(llvm::StringRef(Callee ? Callee : "", Length),
                           Values, TokenIndex(static_cast<uint32_t>(Location)));
  if (!Result) {
    setError(llvm::toString(Result.takeError()));
    return 0;
  }
  return box(std::move(*Result));
}

uint64_t pllvmMetaJitLookup(uint64_t RuntimeHandle, const char *Name,
                            size_t Length, uint64_t Location) {
  (void)Location;
  auto *RuntimePointer = reinterpret_cast<Runtime *>(RuntimeHandle);
  if (!RuntimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  auto Result =
      RuntimePointer->findConstant(llvm::StringRef(Name ? Name : "", Length));
  if (!Result) {
    setError(llvm::toString(Result.takeError()));
    return 0;
  }
  return box(std::move(*Result));
}

uint64_t pllvmMetaJitType(uint64_t RuntimeHandle, const char *Text,
                          size_t Length, uint64_t Location) {
  auto *RuntimePointer = reinterpret_cast<Runtime *>(RuntimeHandle);
  if (!RuntimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  auto Result =
      RuntimePointer->resolveType(llvm::StringRef(Text ? Text : "", Length),
                                  TokenIndex(static_cast<uint32_t>(Location)));
  if (!Result) {
    setError(llvm::toString(Result.takeError()));
    return 0;
  }
  return box(std::move(*Result));
}

uint64_t pllvmMetaJitPendingError(char *Buffer, size_t Capacity) {
  size_t Copy = Capacity ? std::min(Capacity - 1, JITError.size()) : 0;
  if (Buffer && Capacity) {
    if (Copy)
      std::memcpy(Buffer, JITError.data(), Copy);
    Buffer[Copy] = '\0';
  }
  return JITError.size();
}

void pllvmMetaJitResetError() { JITError.clear(); }

} // extern "C"

void registerJITRuntimeSymbols(llvm::orc::LLJIT &Jit) {
  llvm::orc::ExecutionSession &Session = Jit.getExecutionSession();
  llvm::orc::SymbolMap Symbols;
  Symbols.reserve(21);
  auto Add = [&](llvm::StringRef Name, auto *Function) {
    llvm::orc::ExecutorAddr Address =
        llvm::orc::ExecutorAddr::fromPtr(Function);
    Symbols[Session.intern(Name)] = {Address, llvm::JITSymbolFlags::Exported};
  };
  Add("pllvm_meta_jit_box_int", &pllvmMetaJitBoxInt);
  Add("pllvm_meta_jit_box_float", &pllvmMetaJitBoxFloat);
  Add("pllvm_meta_jit_box_string", &pllvmMetaJitBoxString);
  Add("pllvm_meta_jit_box_symbol", &pllvmMetaJitBoxSymbol);
  Add("pllvm_meta_jit_box_null", &pllvmMetaJitBoxNull);
  Add("pllvm_meta_jit_truthy", &pllvmMetaJitTruthy);
  Add("pllvm_meta_jit_binary", &pllvmMetaJitBinary);
  Add("pllvm_meta_jit_icmp", &pllvmMetaJitIcmp);
  Add("pllvm_meta_jit_fcmp", &pllvmMetaJitFcmp);
  Add("pllvm_meta_jit_select", &pllvmMetaJitSelect);
  Add("pllvm_meta_jit_cast", &pllvmMetaJitCast);
  Add("pllvm_meta_jit_list", &pllvmMetaJitList);
  Add("pllvm_meta_jit_insert", &pllvmMetaJitInsert);
  Add("pllvm_meta_jit_extract", &pllvmMetaJitExtract);
  Add("pllvm_meta_jit_shuffle", &pllvmMetaJitShuffle);
  Add("pllvm_meta_jit_gep", &pllvmMetaJitGep);
  Add("pllvm_meta_jit_call", &pllvmMetaJitCall);
  Add("pllvm_meta_jit_lookup", &pllvmMetaJitLookup);
  Add("pllvm_meta_jit_type", &pllvmMetaJitType);
  Add("pllvm_meta_jit_pending_error", &pllvmMetaJitPendingError);
  Add("pllvm_meta_jit_reset_error", &pllvmMetaJitResetError);
  if (llvm::Error Error = Jit.getMainJITDylib().define(
          llvm::orc::absoluteSymbols(std::move(Symbols)))) {
    llvm::consumeError(std::move(Error));
  }
}

} // namespace pllvm::meta
