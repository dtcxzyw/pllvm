// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Engine.h"

#include "JITRuntime.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/Twine.h"
#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Mangler.h"
#include "llvm/Support/ErrorHandling.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <string>

namespace pllvm::meta {

namespace {

thread_local std::string JITError;
thread_local std::string JITCaughtError;
std::mutex MetaAtomicMutex;

} // namespace

static void setError(llvm::StringRef Message) { JITError = Message.str(); }

static Value *get(uint64_t Handle) { return getValue(Handle); }

static uint64_t box(Value MetaValue) { return boxValue(std::move(MetaValue)); }

static bool valuesEqual(const Value &Lhs, const Value &Rhs) {
  if (Lhs.Kind != Rhs.Kind)
    return false;
  switch (Lhs.Kind) {
  case ValueKind::Void:
  case ValueKind::Null:
    return true;
  case ValueKind::Integer:
    return Lhs.Integer == Rhs.Integer;
  case ValueKind::Float:
    return Lhs.Float.bitcastToAPInt() == Rhs.Float.bitcastToAPInt();
  case ValueKind::String:
  case ValueKind::Symbol:
  case ValueKind::Code:
    return Lhs.Text == Rhs.Text;
  case ValueKind::Aggregate:
  case ValueKind::List:
    if (Lhs.Elements.size() != Rhs.Elements.size())
      return false;
    for (size_t I = 0; I != Lhs.Elements.size(); ++I)
      if (!valuesEqual(Lhs.Elements[I], Rhs.Elements[I]))
        return false;
    return true;
  case ValueKind::Type:
  case ValueKind::InsertionPoint:
  case ValueKind::Module:
  case ValueKind::Function:
  case ValueKind::Global:
  case ValueKind::Block:
  case ValueKind::Value:
  case ValueKind::Attribute:
  case ValueKind::Metadata:
  case ValueKind::DebugMetadata:
  case ValueKind::Alias:
    return Lhs.Handle == Rhs.Handle;
  }
  llvm_unreachable("unknown meta value kind");
}

static bool isValidAtomicOrdering(unsigned Ordering) {
  return Ordering == static_cast<unsigned>(llvm::AtomicOrdering::Unordered) ||
         Ordering == static_cast<unsigned>(llvm::AtomicOrdering::Monotonic) ||
         Ordering == static_cast<unsigned>(llvm::AtomicOrdering::Acquire) ||
         Ordering == static_cast<unsigned>(llvm::AtomicOrdering::Release) ||
         Ordering ==
             static_cast<unsigned>(llvm::AtomicOrdering::AcquireRelease) ||
         Ordering == static_cast<unsigned>(
                         llvm::AtomicOrdering::SequentiallyConsistent);
}

static std::memory_order memoryOrder(unsigned Ordering) {
  switch (static_cast<llvm::AtomicOrdering>(Ordering)) {
  case llvm::AtomicOrdering::NotAtomic:
  case llvm::AtomicOrdering::Unordered:
  case llvm::AtomicOrdering::Monotonic:
    return std::memory_order_relaxed;
  case llvm::AtomicOrdering::Acquire:
    return std::memory_order_acquire;
  case llvm::AtomicOrdering::Release:
    return std::memory_order_release;
  case llvm::AtomicOrdering::AcquireRelease:
    return std::memory_order_acq_rel;
  case llvm::AtomicOrdering::SequentiallyConsistent:
    return std::memory_order_seq_cst;
  }
  llvm_unreachable("unknown atomic ordering");
}

static uint64_t *atomicSlot(uint64_t PointerHandle, uint32_t RawPointer) {
  if (RawPointer)
    return reinterpret_cast<uint64_t *>(PointerHandle);
  Value *Pointer = get(PointerHandle);
  if (!Pointer || Pointer->Kind != ValueKind::Integer) {
    setError("atomic pointer must be an integer address");
    return nullptr;
  }
  return reinterpret_cast<uint64_t *>(Pointer->Integer.getLimitedValue());
}

static bool atomicInteger(const Value &Value, unsigned Width,
                          llvm::StringRef Operation, llvm::APInt &Result) {
  if (Value.Kind != ValueKind::Integer) {
    setError(("atomic " + Operation + " requires integer values").str());
    return false;
  }
  Result = Value.Integer.sextOrTrunc(Width);
  return true;
}

extern "C" {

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
    uint64_t Position = Index.Integer.getLimitedValue();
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
    Address = Base->Integer.getLimitedValue();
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
    Offset += Index->Integer.getLimitedValue() * Scales[I];
  }
  return box(Value::integer(llvm::APInt(64, Address + Offset)));
}

uint64_t pllvmMetaJitFreeze(uint64_t Handle) {
  Value *MetaValue = get(Handle);
  if (!MetaValue) {
    setError("invalid freeze value");
    return 0;
  }
  return box(*MetaValue);
}

uint64_t pllvmMetaJitFneg(uint64_t Handle) {
  Value *MetaValue = get(Handle);
  if (!MetaValue || MetaValue->Kind != ValueKind::Float) {
    setError("fneg requires a floating-point value");
    return 0;
  }
  llvm::APFloat Result = MetaValue->Float;
  Result.changeSign();
  return box(Value::floating(std::move(Result)));
}

void pllvmMetaJitFence(uint32_t Ordering) {
  if (!isValidAtomicOrdering(Ordering)) {
    setError("invalid fence ordering");
    return;
  }
  std::atomic_thread_fence(memoryOrder(Ordering));
}

uint64_t pllvmMetaJitIndirectIndex(uint64_t AddressHandle, uint64_t Count) {
  Value *Address = get(AddressHandle);
  if (!Address) {
    setError("invalid indirectbr address");
    return Count;
  }
  if (Address->Kind == ValueKind::Integer)
    return Address->Integer.getLimitedValue();
  if (Address->Kind == ValueKind::Null)
    return Count;
  setError("indirectbr address must be an integer label index");
  return Count;
}

uint64_t pllvmMetaJitAtomicRMW(uint32_t Opcode, uint64_t PointerHandle,
                               uint64_t ValueHandle, uint32_t Ordering,
                               uint32_t RawPointer) {
  if (Opcode > static_cast<uint32_t>(llvm::AtomicRMWInst::LAST_BINOP) ||
      !isValidAtomicOrdering(Ordering)) {
    setError("invalid atomicrmw operation");
    return 0;
  }
  std::lock_guard<std::mutex> Lock(MetaAtomicMutex);
  uint64_t *Slot = atomicSlot(PointerHandle, RawPointer);
  if (!Slot)
    return 0;
  Value *NewValue = get(ValueHandle);
  if (!NewValue) {
    setError("invalid atomicrmw operand");
    return 0;
  }
  uint64_t OldHandle = *Slot;
  Value *OldValue = get(OldHandle);
  if (!OldValue) {
    setError("atomicrmw slot does not contain a meta value");
    return 0;
  }
  std::atomic_thread_fence(memoryOrder(Ordering));
  Value Result;
  switch (static_cast<llvm::AtomicRMWInst::BinOp>(Opcode)) {
  case llvm::AtomicRMWInst::Xchg:
    Result = *NewValue;
    break;
  case llvm::AtomicRMWInst::Add:
  case llvm::AtomicRMWInst::Sub:
  case llvm::AtomicRMWInst::And:
  case llvm::AtomicRMWInst::Nand:
  case llvm::AtomicRMWInst::Or:
  case llvm::AtomicRMWInst::Xor:
  case llvm::AtomicRMWInst::Max:
  case llvm::AtomicRMWInst::Min:
  case llvm::AtomicRMWInst::UMax:
  case llvm::AtomicRMWInst::UMin:
  case llvm::AtomicRMWInst::UIncWrap:
  case llvm::AtomicRMWInst::UDecWrap:
  case llvm::AtomicRMWInst::USubCond:
  case llvm::AtomicRMWInst::USubSat: {
    unsigned Width = OldValue->Integer.getBitWidth();
    llvm::APInt Old;
    llvm::APInt New;
    if (!atomicInteger(*OldValue, Width, "operation", Old) ||
        !atomicInteger(*NewValue, Width, "operation", New))
      return 0;
    llvm::APInt Updated = Old;
    switch (static_cast<llvm::AtomicRMWInst::BinOp>(Opcode)) {
    case llvm::AtomicRMWInst::Add:
      Updated = Old + New;
      break;
    case llvm::AtomicRMWInst::Sub:
      Updated = Old - New;
      break;
    case llvm::AtomicRMWInst::And:
      Updated = Old & New;
      break;
    case llvm::AtomicRMWInst::Nand:
      Updated = ~(Old & New);
      break;
    case llvm::AtomicRMWInst::Or:
      Updated = Old | New;
      break;
    case llvm::AtomicRMWInst::Xor:
      Updated = Old ^ New;
      break;
    case llvm::AtomicRMWInst::Max:
      Updated = Old.sgt(New) ? Old : New;
      break;
    case llvm::AtomicRMWInst::Min:
      Updated = Old.slt(New) ? Old : New;
      break;
    case llvm::AtomicRMWInst::UMax:
      Updated = Old.ugt(New) ? Old : New;
      break;
    case llvm::AtomicRMWInst::UMin:
      Updated = Old.ult(New) ? Old : New;
      break;
    case llvm::AtomicRMWInst::UIncWrap:
      Updated = Old.uge(New) ? llvm::APInt(Width, 0) : Old + 1;
      break;
    case llvm::AtomicRMWInst::UDecWrap:
      Updated = (Old.isZero() || Old.ugt(New)) ? New : Old - 1;
      break;
    case llvm::AtomicRMWInst::USubCond:
      Updated = Old.uge(New) ? Old - New : Old;
      break;
    case llvm::AtomicRMWInst::USubSat:
      Updated = Old.uge(New) ? Old - New : llvm::APInt(Width, 0);
      break;
    case llvm::AtomicRMWInst::Xchg:
    case llvm::AtomicRMWInst::FAdd:
    case llvm::AtomicRMWInst::FSub:
    case llvm::AtomicRMWInst::FMax:
    case llvm::AtomicRMWInst::FMin:
    case llvm::AtomicRMWInst::FMaximum:
    case llvm::AtomicRMWInst::FMinimum:
    case llvm::AtomicRMWInst::FMaximumNum:
    case llvm::AtomicRMWInst::FMinimumNum:
    case llvm::AtomicRMWInst::BAD_BINOP:
      llvm_unreachable("integer atomicrmw opcode");
    }
    Result = Value::integer(std::move(Updated));
    break;
  }
  case llvm::AtomicRMWInst::FAdd:
  case llvm::AtomicRMWInst::FSub:
  case llvm::AtomicRMWInst::FMax:
  case llvm::AtomicRMWInst::FMin:
  case llvm::AtomicRMWInst::FMaximum:
  case llvm::AtomicRMWInst::FMinimum:
  case llvm::AtomicRMWInst::FMaximumNum:
  case llvm::AtomicRMWInst::FMinimumNum: {
    if (OldValue->Kind != ValueKind::Float ||
        NewValue->Kind != ValueKind::Float) {
      setError("floating atomicrmw requires floating-point values");
      return 0;
    }
    llvm::APFloat Old = OldValue->Float;
    llvm::APFloat New = NewValue->Float;
    bool Ordered = !Old.isNaN() && !New.isNaN();
    llvm::APFloat Updated = Old;
    switch (static_cast<llvm::AtomicRMWInst::BinOp>(Opcode)) {
    case llvm::AtomicRMWInst::FAdd:
      Updated = Old + New;
      break;
    case llvm::AtomicRMWInst::FSub:
      Updated = Old - New;
      break;
    case llvm::AtomicRMWInst::FMax:
      if (Old.isNaN())
        Updated = New;
      else if (New.isNaN())
        Updated = Old;
      else
        Updated = Ordered && New > Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::FMin:
      if (Old.isNaN())
        Updated = New;
      else if (New.isNaN())
        Updated = Old;
      else
        Updated = Ordered && New < Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::FMaximum:
      if (!Ordered)
        Updated = Old.isNaN() ? Old : New;
      else
        Updated = New > Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::FMinimum:
      if (!Ordered)
        Updated = Old.isNaN() ? Old : New;
      else
        Updated = New < Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::FMaximumNum:
      if (Old.isNaN())
        Updated = New;
      else if (New.isNaN())
        Updated = Old;
      else
        Updated = New > Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::FMinimumNum:
      if (Old.isNaN())
        Updated = New;
      else if (New.isNaN())
        Updated = Old;
      else
        Updated = New < Old ? New : Old;
      break;
    case llvm::AtomicRMWInst::Xchg:
    case llvm::AtomicRMWInst::Add:
    case llvm::AtomicRMWInst::Sub:
    case llvm::AtomicRMWInst::And:
    case llvm::AtomicRMWInst::Nand:
    case llvm::AtomicRMWInst::Or:
    case llvm::AtomicRMWInst::Xor:
    case llvm::AtomicRMWInst::Max:
    case llvm::AtomicRMWInst::Min:
    case llvm::AtomicRMWInst::UMax:
    case llvm::AtomicRMWInst::UMin:
    case llvm::AtomicRMWInst::UIncWrap:
    case llvm::AtomicRMWInst::UDecWrap:
    case llvm::AtomicRMWInst::USubCond:
    case llvm::AtomicRMWInst::USubSat:
    case llvm::AtomicRMWInst::BAD_BINOP:
      llvm_unreachable("floating atomicrmw opcode");
    }
    Result = Value::floating(std::move(Updated));
    break;
  }
  case llvm::AtomicRMWInst::BAD_BINOP:
    setError("invalid atomicrmw operation");
    return 0;
  }
  *Slot = box(std::move(Result));
  std::atomic_thread_fence(memoryOrder(Ordering));
  return OldHandle;
}

uint64_t pllvmMetaJitCmpxchg(uint64_t PointerHandle, uint64_t CompareHandle,
                             uint64_t NewHandle, uint32_t SuccessOrdering,
                             uint32_t FailureOrdering, uint32_t Weak,
                             uint32_t RawPointer) {
  if (!isValidAtomicOrdering(SuccessOrdering) ||
      !isValidAtomicOrdering(FailureOrdering)) {
    setError("invalid cmpxchg ordering");
    return 0;
  }
  std::lock_guard<std::mutex> Lock(MetaAtomicMutex);
  uint64_t *Slot = atomicSlot(PointerHandle, RawPointer);
  if (!Slot)
    return 0;
  Value *Compare = get(CompareHandle);
  Value *NewValue = get(NewHandle);
  if (!Compare || !NewValue) {
    setError("invalid cmpxchg operand");
    return 0;
  }
  uint64_t OldHandle = *Slot;
  Value *OldValue = get(OldHandle);
  if (!OldValue) {
    setError("cmpxchg slot does not contain a meta value");
    return 0;
  }
  bool Equal = valuesEqual(*OldValue, *Compare);
  if (Equal) {
    std::atomic_thread_fence(memoryOrder(SuccessOrdering));
    *Slot = box(*NewValue);
    std::atomic_thread_fence(memoryOrder(SuccessOrdering));
  } else {
    (void)Weak;
    std::atomic_thread_fence(memoryOrder(FailureOrdering));
  }
  std::vector<Value> Pair;
  Pair.push_back(*OldValue);
  Pair.push_back(Value::integer(llvm::APInt(1, Equal ? 1 : 0)));
  return box(Value::aggregate(std::move(Pair)));
}

uint64_t pllvmMetaJitHasError() { return JITError.empty() ? 0 : 1; }

uint64_t pllvmMetaJitLandingPad() {
  if (JITError.empty()) {
    Value Null;
    Null.Kind = ValueKind::Null;
    return box(std::move(Null));
  }
  std::string Message = std::move(JITError);
  JITError.clear();
  JITCaughtError = Message;
  return box(Value::text(ValueKind::String, Message));
}

void pllvmMetaJitResume(uint64_t Handle) {
  Value *MetaValue = get(Handle);
  if (MetaValue && (MetaValue->Kind == ValueKind::String ||
                    MetaValue->Kind == ValueKind::Symbol)) {
    setError(MetaValue->Text);
    return;
  }
  setError(JITCaughtError.empty() ? "meta exception resumed" : JITCaughtError);
}

uint64_t pllvmMetaJitVaArg(uint64_t ListHandle, uint64_t Index) {
  Value *List = get(ListHandle);
  if (!List ||
      (List->Kind != ValueKind::List && List->Kind != ValueKind::Aggregate)) {
    setError("va_arg requires a meta list");
    return 0;
  }
  if (Index >= List->Elements.size()) {
    setError("va_arg index out of range");
    return 0;
  }
  return box(List->Elements[Index]);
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

void pllvmMetaJitResetError() {
  JITError.clear();
  JITCaughtError.clear();
}

} // extern "C"

void registerJITRuntimeSymbols(llvm::orc::LLJIT &Jit) {
  llvm::orc::ExecutionSession &Session = Jit.getExecutionSession();
  const llvm::DataLayout &DL = Jit.getDataLayout();
  llvm::orc::SymbolMap Symbols;
  Symbols.reserve(15);
  auto Add = [&](llvm::StringRef Name, auto *Function) {
    llvm::orc::ExecutorAddr Address =
        llvm::orc::ExecutorAddr::fromPtr(Function);
    auto Define = [&](llvm::StringRef Symbol) {
      Symbols[Session.intern(Symbol)] = {Address,
                                         llvm::JITSymbolFlags::Exported};
    };
    Define(Name);
    // Mach-O and 32-bit COFF object files prefix global symbols. JITLink looks
    // up the mangled spelling, so register both names.
    llvm::SmallString<64> Mangled;
    llvm::Mangler::getNameWithPrefix(Mangled, Name, DL);
    if (llvm::StringRef(Mangled) != Name)
      Define(Mangled);
  };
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
  Add("pllvm_meta_jit_type", &pllvmMetaJitType);
  Add("pllvm_meta_jit_freeze", &pllvmMetaJitFreeze);
  Add("pllvm_meta_jit_fneg", &pllvmMetaJitFneg);
  Add("pllvm_meta_jit_fence", &pllvmMetaJitFence);
  Add("pllvm_meta_jit_indirect_index", &pllvmMetaJitIndirectIndex);
  Add("pllvm_meta_jit_atomicrmw", &pllvmMetaJitAtomicRMW);
  Add("pllvm_meta_jit_cmpxchg", &pllvmMetaJitCmpxchg);
  Add("pllvm_meta_jit_has_error", &pllvmMetaJitHasError);
  Add("pllvm_meta_jit_landing_pad", &pllvmMetaJitLandingPad);
  Add("pllvm_meta_jit_resume", &pllvmMetaJitResume);
  Add("pllvm_meta_jit_va_arg", &pllvmMetaJitVaArg);
  Add("pllvm_meta_jit_pending_error", &pllvmMetaJitPendingError);
  Add("pllvm_meta_jit_reset_error", &pllvmMetaJitResetError);
  if (llvm::Error Error = Jit.getMainJITDylib().define(
          llvm::orc::absoluteSymbols(std::move(Symbols)))) {
    llvm::consumeError(std::move(Error));
  }
}

} // namespace pllvm::meta
