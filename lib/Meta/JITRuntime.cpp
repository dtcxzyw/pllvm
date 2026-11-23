// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instruction.h"

#include <algorithm>
#include <cstring>
#include <string>

namespace pllvm::meta {

namespace {

thread_local std::string JITError;

void setError(llvm::StringRef message) { JITError = message.str(); }

Value *get(uint64_t handle) { return getValue(handle); }

uint64_t box(Value value) { return boxValue(std::move(value)); }

} // namespace

extern "C" {

uint64_t pllvm_meta_jit_box_int(uint64_t value) {
  return box(Value::integer(llvm::APInt(64, value)));
}

uint64_t pllvm_meta_jit_box_float(double value) {
  return box(Value::floating(llvm::APFloat(value)));
}

uint64_t pllvm_meta_jit_box_string(const char *data, size_t length) {
  return box(
      Value::text(ValueKind::String, std::string(data ? data : "", length)));
}

uint64_t pllvm_meta_jit_box_symbol(const char *data, size_t length) {
  return box(
      Value::text(ValueKind::Symbol, std::string(data ? data : "", length)));
}

uint64_t pllvm_meta_jit_box_null() {
  Value value;
  value.Kind = ValueKind::Null;
  return box(std::move(value));
}

uint64_t pllvm_meta_jit_truthy(uint64_t handle) {
  Value *value = get(handle);
  if (!value)
    return 0;
  if (value->Kind == ValueKind::Integer)
    return value->Integer != 0 ? 1 : 0;
  if (value->Kind == ValueKind::Null)
    return 0;
  return 1;
}

uint64_t pllvm_meta_jit_binary(uint32_t opcode, uint64_t lhsHandle,
                               uint64_t rhsHandle) {
  Value *lhs = get(lhsHandle);
  Value *rhs = get(rhsHandle);
  if (!lhs || !rhs) {
    setError("invalid meta value");
    return 0;
  }
  if (lhs->Kind == ValueKind::Integer && rhs->Kind == ValueKind::Integer) {
    const llvm::APInt &a = lhs->Integer;
    const llvm::APInt &b = rhs->Integer;
    llvm::APInt result;
    switch (opcode) {
    case llvm::Instruction::Add:
      result = a + b;
      break;
    case llvm::Instruction::Sub:
      result = a - b;
      break;
    case llvm::Instruction::Mul:
      result = a * b;
      break;
    case llvm::Instruction::UDiv:
      if (b.isZero()) {
        setError("integer division by zero");
        return 0;
      }
      result = a.udiv(b);
      break;
    case llvm::Instruction::SDiv:
      if (b.isZero()) {
        setError("integer division by zero");
        return 0;
      }
      result = a.sdiv(b);
      break;
    case llvm::Instruction::URem:
      if (b.isZero()) {
        setError("integer remainder by zero");
        return 0;
      }
      result = a.urem(b);
      break;
    case llvm::Instruction::SRem:
      if (b.isZero()) {
        setError("integer remainder by zero");
        return 0;
      }
      result = a.srem(b);
      break;
    case llvm::Instruction::And:
      result = a & b;
      break;
    case llvm::Instruction::Or:
      result = a | b;
      break;
    case llvm::Instruction::Xor:
      result = a ^ b;
      break;
    case llvm::Instruction::Shl:
      result = a.shl(b.getLimitedValue());
      break;
    case llvm::Instruction::LShr:
      result = a.lshr(b.getLimitedValue());
      break;
    case llvm::Instruction::AShr:
      result = a.ashr(b.getLimitedValue());
      break;
    default:
      setError("unsupported integer operation");
      return 0;
    }
    return box(Value::integer(std::move(result)));
  }
  if (lhs->Kind == ValueKind::Float && rhs->Kind == ValueKind::Float) {
    const llvm::APFloat &a = lhs->Float;
    const llvm::APFloat &b = rhs->Float;
    llvm::APFloat result = a;
    switch (opcode) {
    case llvm::Instruction::FAdd:
      result.add(b, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FSub:
      result.subtract(b, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FMul:
      result.multiply(b, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FDiv:
      result.divide(b, llvm::APFloat::rmNearestTiesToEven);
      break;
    case llvm::Instruction::FRem:
      result.mod(b);
      break;
    default:
      setError("unsupported floating-point operation");
      return 0;
    }
    return box(Value::floating(std::move(result)));
  }
  if (lhs->Kind == ValueKind::String && rhs->Kind == ValueKind::String &&
      opcode == llvm::Instruction::Add) {
    return box(Value::text(ValueKind::String, lhs->Text + rhs->Text));
  }
  if ((lhs->Kind == ValueKind::List || lhs->Kind == ValueKind::Aggregate) &&
      rhs->Kind == lhs->Kind && opcode == llvm::Instruction::Add) {
    std::vector<Value> elements = lhs->Elements;
    elements.insert(elements.end(), rhs->Elements.begin(), rhs->Elements.end());
    return box(Value::list(std::move(elements)));
  }
  setError("unsupported binary operation");
  return 0;
}

uint64_t pllvm_meta_jit_icmp(uint32_t predicate, uint64_t lhsHandle,
                             uint64_t rhsHandle) {
  Value *lhs = get(lhsHandle);
  Value *rhs = get(rhsHandle);
  if (!lhs || !rhs || lhs->Kind != ValueKind::Integer ||
      rhs->Kind != ValueKind::Integer) {
    setError("icmp requires integer values");
    return 0;
  }
  const llvm::APInt &a = lhs->Integer;
  const llvm::APInt &b = rhs->Integer;
  bool result = false;
  switch (predicate) {
  case llvm::CmpInst::ICMP_EQ:
    result = a == b;
    break;
  case llvm::CmpInst::ICMP_NE:
    result = a != b;
    break;
  case llvm::CmpInst::ICMP_SLT:
    result = a.slt(b);
    break;
  case llvm::CmpInst::ICMP_SLE:
    result = a.sle(b);
    break;
  case llvm::CmpInst::ICMP_SGT:
    result = a.sgt(b);
    break;
  case llvm::CmpInst::ICMP_SGE:
    result = a.sge(b);
    break;
  case llvm::CmpInst::ICMP_ULT:
    result = a.ult(b);
    break;
  case llvm::CmpInst::ICMP_ULE:
    result = a.ule(b);
    break;
  case llvm::CmpInst::ICMP_UGT:
    result = a.ugt(b);
    break;
  case llvm::CmpInst::ICMP_UGE:
    result = a.uge(b);
    break;
  default:
    setError("unsupported icmp predicate");
    return 0;
  }
  return box(Value::integer(llvm::APInt(1, result ? 1 : 0)));
}

uint64_t pllvm_meta_jit_fcmp(uint32_t predicate, uint64_t lhsHandle,
                             uint64_t rhsHandle) {
  Value *lhs = get(lhsHandle);
  Value *rhs = get(rhsHandle);
  if (!lhs || !rhs || lhs->Kind != ValueKind::Float ||
      rhs->Kind != ValueKind::Float) {
    setError("fcmp requires floating-point values");
    return 0;
  }
  llvm::APFloat::cmpResult comparison = lhs->Float.compare(rhs->Float);
  bool result = false;
  switch (predicate) {
  case llvm::CmpInst::FCMP_OEQ:
    result = comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_UNE:
    result = comparison != llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_OLT:
    result = comparison == llvm::APFloat::cmpLessThan;
    break;
  case llvm::CmpInst::FCMP_OLE:
    result = comparison == llvm::APFloat::cmpLessThan ||
             comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_OGT:
    result = comparison == llvm::APFloat::cmpGreaterThan;
    break;
  case llvm::CmpInst::FCMP_OGE:
    result = comparison == llvm::APFloat::cmpGreaterThan ||
             comparison == llvm::APFloat::cmpEqual;
    break;
  case llvm::CmpInst::FCMP_ONE:
    result = comparison == llvm::APFloat::cmpLessThan ||
             comparison == llvm::APFloat::cmpGreaterThan;
    break;
  case llvm::CmpInst::FCMP_UEQ:
    result = comparison == llvm::APFloat::cmpEqual ||
             comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_ULT:
    result = comparison == llvm::APFloat::cmpLessThan ||
             comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_ULE:
    result = comparison == llvm::APFloat::cmpLessThan ||
             comparison == llvm::APFloat::cmpEqual ||
             comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_UGT:
    result = comparison == llvm::APFloat::cmpGreaterThan ||
             comparison == llvm::APFloat::cmpUnordered;
    break;
  case llvm::CmpInst::FCMP_UGE:
    result = comparison == llvm::APFloat::cmpGreaterThan ||
             comparison == llvm::APFloat::cmpEqual ||
             comparison == llvm::APFloat::cmpUnordered;
    break;
  default:
    setError("unsupported fcmp predicate");
    return 0;
  }
  return box(Value::integer(llvm::APInt(1, result ? 1 : 0)));
}

uint64_t pllvm_meta_jit_select(uint64_t conditionHandle, uint64_t trueHandle,
                               uint64_t falseHandle) {
  Value *condition = get(conditionHandle);
  if (!condition || condition->Kind != ValueKind::Integer) {
    setError("select requires an integer condition");
    return 0;
  }
  Value *selected =
      condition->Integer != 0 ? get(trueHandle) : get(falseHandle);
  if (!selected) {
    setError("invalid select value");
    return 0;
  }
  return box(*selected);
}

uint64_t pllvm_meta_jit_cast(uint32_t opcode, uint64_t handle, uint32_t kind,
                             uint32_t bits) {
  Value *value = get(handle);
  if (!value) {
    setError("invalid cast value");
    return 0;
  }
  if (kind == 0 && value->Kind == ValueKind::Integer) {
    llvm::APInt result = value->Integer;
    unsigned width = bits == 0 ? 64 : bits;
    switch (opcode) {
    case llvm::Instruction::Trunc:
      result = result.trunc(width);
      break;
    case llvm::Instruction::ZExt:
      result = result.zext(width);
      break;
    case llvm::Instruction::SExt:
      result = result.sext(width);
      break;
    case llvm::Instruction::BitCast:
      result = result.zextOrTrunc(width);
      break;
    default:
      setError("unsupported integer cast");
      return 0;
    }
    return box(Value::integer(std::move(result)));
  }
  if (kind == 1 && value->Kind == ValueKind::Float) {
    llvm::APSInt integer(bits == 0 ? 64 : bits, false);
    bool exact = false;
    value->Float.convertToInteger(integer, llvm::APFloat::rmTowardZero, &exact);
    return box(Value::integer(llvm::APInt(integer)));
  }
  if (kind == 2 && value->Kind == ValueKind::Integer) {
    llvm::APFloat floating(llvm::APFloat::IEEEdouble());
    floating.convertFromAPInt(value->Integer, true,
                              llvm::APFloat::rmNearestTiesToEven);
    return box(Value::floating(std::move(floating)));
  }
  setError("unsupported cast");
  return 0;
}

uint64_t pllvm_meta_jit_list(const uint64_t *elements, size_t count) {
  std::vector<Value> values;
  values.reserve(count);
  for (size_t i = 0; i != count; ++i) {
    Value *element = get(elements ? elements[i] : 0);
    if (!element) {
      setError("invalid list element");
      return 0;
    }
    values.push_back(*element);
  }
  return box(Value::list(std::move(values)));
}

uint64_t pllvm_meta_jit_insert(uint64_t aggregateHandle, uint64_t valueHandle,
                               uint32_t index) {
  Value *aggregate = get(aggregateHandle);
  Value *value = get(valueHandle);
  if (!aggregate || !value ||
      (aggregate->Kind != ValueKind::Aggregate &&
       aggregate->Kind != ValueKind::List) ||
      index >= aggregate->Elements.size()) {
    setError("invalid aggregate insert");
    return 0;
  }
  Value result = *aggregate;
  result.Elements[index] = *value;
  return box(std::move(result));
}

uint64_t pllvm_meta_jit_extract(uint64_t aggregateHandle, uint32_t index) {
  Value *aggregate = get(aggregateHandle);
  if (!aggregate ||
      (aggregate->Kind != ValueKind::Aggregate &&
       aggregate->Kind != ValueKind::List) ||
      index >= aggregate->Elements.size()) {
    setError("invalid aggregate extract");
    return 0;
  }
  return box(aggregate->Elements[index]);
}

uint64_t pllvm_meta_jit_shuffle(uint64_t firstHandle, uint64_t secondHandle,
                                uint64_t maskHandle) {
  Value *first = get(firstHandle);
  Value *second = get(secondHandle);
  Value *mask = get(maskHandle);
  if (!first || !second || !mask ||
      (first->Kind != ValueKind::List && first->Kind != ValueKind::Aggregate) ||
      (second->Kind != ValueKind::List &&
       second->Kind != ValueKind::Aggregate) ||
      (mask->Kind != ValueKind::List && mask->Kind != ValueKind::Aggregate)) {
    setError("invalid shufflevector operands");
    return 0;
  }
  std::vector<Value> combined = first->Elements;
  combined.insert(combined.end(), second->Elements.begin(),
                  second->Elements.end());
  std::vector<Value> result;
  for (const Value &index : mask->Elements) {
    if (index.Kind != ValueKind::Integer ||
        index.Integer.getZExtValue() >= combined.size()) {
      setError("invalid shufflevector mask");
      return 0;
    }
    result.push_back(combined[index.Integer.getZExtValue()]);
  }
  return box(Value::list(std::move(result)));
}

uint64_t pllvm_meta_jit_call(uint64_t runtime, const char *callee,
                             size_t length, const uint64_t *arguments,
                             size_t count, uint64_t location) {
  auto *runtimePointer = reinterpret_cast<Runtime *>(runtime);
  if (!runtimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  llvm::SmallVector<Value, 4> values;
  values.reserve(count);
  for (size_t i = 0; i != count; ++i) {
    Value *value = get(arguments ? arguments[i] : 0);
    if (!value) {
      setError("invalid call argument");
      return 0;
    }
    values.push_back(*value);
  }
  auto result =
      runtimePointer->call(llvm::StringRef(callee ? callee : "", length),
                           values, TokenIndex(static_cast<uint32_t>(location)));
  if (!result) {
    setError(llvm::toString(result.takeError()));
    return 0;
  }
  return box(std::move(*result));
}

uint64_t pllvm_meta_jit_lookup(uint64_t runtime, const char *name,
                               size_t length, uint64_t location) {
  (void)location;
  auto *runtimePointer = reinterpret_cast<Runtime *>(runtime);
  if (!runtimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  auto result =
      runtimePointer->findConstant(llvm::StringRef(name ? name : "", length));
  if (!result) {
    setError(llvm::toString(result.takeError()));
    return 0;
  }
  return box(std::move(*result));
}

uint64_t pllvm_meta_jit_type(uint64_t runtime, const char *text, size_t length,
                             uint64_t location) {
  auto *runtimePointer = reinterpret_cast<Runtime *>(runtime);
  if (!runtimePointer) {
    setError("missing meta runtime");
    return 0;
  }
  auto result =
      runtimePointer->resolveType(llvm::StringRef(text ? text : "", length),
                                  TokenIndex(static_cast<uint32_t>(location)));
  if (!result) {
    setError(llvm::toString(result.takeError()));
    return 0;
  }
  return box(std::move(*result));
}

uint64_t pllvm_meta_jit_pending_error(char *buffer, size_t capacity) {
  if (JITError.empty())
    return 0;
  size_t copied = std::min(capacity, JITError.size());
  if (buffer && copied)
    std::memcpy(buffer, JITError.data(), copied);
  return JITError.size();
}

void pllvm_meta_jit_reset_error() { JITError.clear(); }

} // extern "C"

void registerJITRuntimeSymbols(llvm::orc::LLJIT &jit) {
  llvm::orc::ExecutionSession &session = jit.getExecutionSession();
  llvm::orc::SymbolMap symbols;
  auto add = [&](llvm::StringRef name, auto *function) {
    llvm::orc::ExecutorAddr address =
        llvm::orc::ExecutorAddr::fromPtr(function);
    symbols[session.intern(name)] = {address, llvm::JITSymbolFlags::Exported};
  };
  add("pllvm_meta_jit_box_int", &pllvm_meta_jit_box_int);
  add("pllvm_meta_jit_box_float", &pllvm_meta_jit_box_float);
  add("pllvm_meta_jit_box_string", &pllvm_meta_jit_box_string);
  add("pllvm_meta_jit_box_symbol", &pllvm_meta_jit_box_symbol);
  add("pllvm_meta_jit_box_null", &pllvm_meta_jit_box_null);
  add("pllvm_meta_jit_truthy", &pllvm_meta_jit_truthy);
  add("pllvm_meta_jit_binary", &pllvm_meta_jit_binary);
  add("pllvm_meta_jit_icmp", &pllvm_meta_jit_icmp);
  add("pllvm_meta_jit_fcmp", &pllvm_meta_jit_fcmp);
  add("pllvm_meta_jit_select", &pllvm_meta_jit_select);
  add("pllvm_meta_jit_cast", &pllvm_meta_jit_cast);
  add("pllvm_meta_jit_list", &pllvm_meta_jit_list);
  add("pllvm_meta_jit_insert", &pllvm_meta_jit_insert);
  add("pllvm_meta_jit_extract", &pllvm_meta_jit_extract);
  add("pllvm_meta_jit_shuffle", &pllvm_meta_jit_shuffle);
  add("pllvm_meta_jit_call", &pllvm_meta_jit_call);
  add("pllvm_meta_jit_lookup", &pllvm_meta_jit_lookup);
  add("pllvm_meta_jit_type", &pllvm_meta_jit_type);
  add("pllvm_meta_jit_pending_error", &pllvm_meta_jit_pending_error);
  add("pllvm_meta_jit_reset_error", &pllvm_meta_jit_reset_error);
  if (llvm::Error error = jit.getMainJITDylib().define(
          llvm::orc::absoluteSymbols(std::move(symbols)))) {
    llvm::consumeError(std::move(error));
  }
}

} // namespace pllvm::meta
