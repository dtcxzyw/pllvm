// SPDX-License-Identifier: Apache-2.0
#include "JITExecutorInternal.h"

#include "llvm/ADT/SmallString.h"

#include <string>
#include <vector>

namespace pllvm::meta {

BuilderEmitter::BuilderEmitter(Runtime &Runtime, builder::Builder &Builder,
                               builder::Handle I64Type, builder::Handle PtrType,
                               builder::Handle I8Type, builder::Handle I1Type,
                               llvm::StringRef FunctionName)
    : RuntimeRef(Runtime), Builder(Builder), I64(I64Type), Ptr(PtrType),
      I8(I8Type), I1(I1Type), FunctionName(FunctionName) {}

builder::Handle BuilderEmitter::makeString(llvm::StringRef Text) {
  auto Existing = StringGlobals.find(Text);
  if (Existing != StringGlobals.end())
    return Existing->second;
  builder::Handle ArrayType = Builder.arrayType(I8, Text.size() + 1);
  if (ArrayType == builder::InvalidHandle)
    return builder::InvalidHandle;
  std::string Name =
      FunctionName.str() + "_str_" + std::to_string(StringCounter++);
  builder::Handle Global = Builder.global(ArrayType, Name);
  if (Global == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle Initializer = Builder.constantString(ArrayType, Text);
  if (Initializer == builder::InvalidHandle ||
      !Builder.setGlobalInitializer(Global, Initializer))
    return builder::InvalidHandle;
  StringGlobals[Text] = Global;
  return Global;
}

builder::Handle BuilderEmitter::boxConstant(Value MetaValue) {
  return Builder.constantInteger(I64, boxValue(std::move(MetaValue)));
}

builder::Handle
BuilderEmitter::declareHost(llvm::StringRef Name, builder::Handle Result,
                            llvm::ArrayRef<builder::Handle> Params) {
  auto Existing = Declarations.find(Name);
  if (Existing != Declarations.end())
    return Existing->second;
  builder::Handle Type = Builder.functionType(Result, Params);
  if (Type == builder::InvalidHandle)
    return builder::InvalidHandle;
  builder::Handle Function = Builder.function(Type, Name);
  if (Function == builder::InvalidHandle)
    return builder::InvalidHandle;
  Declarations[Name] = Function;
  return Function;
}

builder::Handle
BuilderEmitter::emitHostCall(builder::Handle Block, llvm::StringRef Name,
                             builder::Handle Result,
                             llvm::ArrayRef<builder::Handle> Params,
                             llvm::ArrayRef<builder::Handle> Args) {
  builder::Handle Function = declareHost(Name, Result, Params);
  if (Function == builder::InvalidHandle)
    return builder::InvalidHandle;
  return Builder.call(Block, Function, Args);
}

builder::Handle BuilderEmitter::emitTruthy(builder::Handle Block,
                                           builder::Handle Value) {
  return emitHostCall(Block, "pllvm_meta_jit_truthy", I1, {I64}, {Value});
}

builder::Handle BuilderEmitter::emitIntegerData(builder::Handle Block,
                                                builder::Handle Value) {
  return emitHostCall(Block, "pllvm_meta_value_integer_data", I64, {I64},
                      {Value});
}

builder::Handle BuilderEmitter::emitFloatData(builder::Handle Block,
                                              builder::Handle Value) {
  builder::Handle Double =
      Builder.floatType(static_cast<unsigned>(semir::FloatKind::Double));
  return emitHostCall(Block, "pllvm_meta_value_float_data", Double, {I64},
                      {Value});
}

builder::Handle BuilderEmitter::emitBoxInteger(builder::Handle Block,
                                               builder::Handle Value) {
  return emitHostCall(Block, "pllvm_meta_value_integer", I64, {I64}, {Value});
}

builder::Handle BuilderEmitter::emitBoxIntegerWidth(builder::Handle Block,
                                                    unsigned Bits,
                                                    builder::Handle Value) {
  builder::Handle Width = Builder.constantInteger(I64, Bits);
  return emitHostCall(Block, "pllvm_meta_value_integer_width", I64, {I64, I64},
                      {Width, Value});
}

builder::Handle BuilderEmitter::emitBoxFloat(builder::Handle Block,
                                             builder::Handle Value) {
  builder::Handle Double =
      Builder.floatType(static_cast<unsigned>(semir::FloatKind::Double));
  return emitHostCall(Block, "pllvm_meta_value_float", I64, {Double}, {Value});
}

builder::Handle BuilderEmitter::emitFneg(builder::Handle Block,
                                         builder::Handle Value) {
  return emitHostCall(Block, "pllvm_meta_jit_fneg", I64, {I64}, {Value});
}

builder::Handle BuilderEmitter::emitFence(builder::Handle Block,
                                          unsigned Ordering) {
  builder::Handle OrderingValue = Builder.constantInteger(I64, Ordering);
  return emitHostCall(Block, "pllvm_meta_jit_fence", Builder.voidType(), {I64},
                      {OrderingValue});
}

builder::Handle BuilderEmitter::emitHasError(builder::Handle Block) {
  return emitHostCall(Block, "pllvm_meta_jit_has_error", I1,
                      llvm::ArrayRef<builder::Handle>(),
                      llvm::ArrayRef<builder::Handle>());
}

builder::Handle BuilderEmitter::emitLandingPad(builder::Handle Block) {
  return emitHostCall(Block, "pllvm_meta_jit_landing_pad", I64,
                      llvm::ArrayRef<builder::Handle>(),
                      llvm::ArrayRef<builder::Handle>());
}

builder::Handle BuilderEmitter::emitResume(builder::Handle Block,
                                           builder::Handle Value) {
  return emitHostCall(Block, "pllvm_meta_jit_resume", Builder.voidType(), {I64},
                      {Value});
}

builder::Handle BuilderEmitter::emitIndirectIndex(builder::Handle Block,
                                                  builder::Handle Address,
                                                  uint64_t Count) {
  builder::Handle CountValue = Builder.constantInteger(I64, Count);
  return emitHostCall(Block, "pllvm_meta_jit_indirect_index", I64, {I64, I64},
                      {Address, CountValue});
}

builder::Handle
BuilderEmitter::emitAtomicRMW(builder::Handle Block, unsigned Operation,
                              builder::Handle Pointer, builder::Handle Value,
                              unsigned Ordering, bool RawPointer) {
  builder::Handle OperationValue = Builder.constantInteger(I64, Operation);
  builder::Handle OrderingValue = Builder.constantInteger(I64, Ordering);
  builder::Handle RawValue = Builder.constantInteger(I64, RawPointer ? 1 : 0);
  return emitHostCall(
      Block, "pllvm_meta_jit_atomicrmw", I64, {I64, I64, I64, I64, I64},
      {OperationValue, Pointer, Value, OrderingValue, RawValue});
}

builder::Handle
BuilderEmitter::emitCmpxchg(builder::Handle Block, builder::Handle Pointer,
                            builder::Handle Compare, builder::Handle NewValue,
                            unsigned SuccessOrdering, unsigned FailureOrdering,
                            bool Weak, bool RawPointer) {
  builder::Handle SuccessValue = Builder.constantInteger(I64, SuccessOrdering);
  builder::Handle FailureValue = Builder.constantInteger(I64, FailureOrdering);
  builder::Handle WeakValue = Builder.constantInteger(I64, Weak ? 1 : 0);
  builder::Handle RawValue = Builder.constantInteger(I64, RawPointer ? 1 : 0);
  return emitHostCall(Block, "pllvm_meta_jit_cmpxchg", I64,
                      {I64, I64, I64, I64, I64, I64, I64},
                      {Pointer, Compare, NewValue, SuccessValue, FailureValue,
                       WeakValue, RawValue});
}

builder::Handle BuilderEmitter::emitVaArg(builder::Handle Block,
                                          builder::Handle List,
                                          builder::Handle Index) {
  return emitHostCall(Block, "pllvm_meta_jit_va_arg", I64, {I64, I64},
                      {List, Index});
}

builder::Handle BuilderEmitter::emitBinary(builder::Handle Block,
                                           unsigned Opcode, builder::Handle Lhs,
                                           builder::Handle Rhs) {
  builder::Handle Op = Builder.constantInteger(I64, Opcode);
  return emitHostCall(Block, "pllvm_meta_jit_binary", I64, {I64, I64, I64},
                      {Op, Lhs, Rhs});
}

builder::Handle BuilderEmitter::emitICmp(builder::Handle Block,
                                         unsigned Predicate,
                                         builder::Handle Lhs,
                                         builder::Handle Rhs) {
  builder::Handle Pred = Builder.constantInteger(I64, Predicate);
  return emitHostCall(Block, "pllvm_meta_jit_icmp", I64, {I64, I64, I64},
                      {Pred, Lhs, Rhs});
}

builder::Handle BuilderEmitter::emitFCmp(builder::Handle Block,
                                         unsigned Predicate,
                                         builder::Handle Lhs,
                                         builder::Handle Rhs) {
  builder::Handle Pred = Builder.constantInteger(I64, Predicate);
  return emitHostCall(Block, "pllvm_meta_jit_fcmp", I64, {I64, I64, I64},
                      {Pred, Lhs, Rhs});
}

builder::Handle BuilderEmitter::emitSelect(builder::Handle Block,
                                           builder::Handle Condition,
                                           builder::Handle Yes,
                                           builder::Handle No) {
  return emitHostCall(Block, "pllvm_meta_jit_select", I64, {I64, I64, I64},
                      {Condition, Yes, No});
}

builder::Handle BuilderEmitter::emitCast(builder::Handle Block, unsigned Opcode,
                                         builder::Handle Value, unsigned Kind,
                                         unsigned Bits, unsigned SourceFloat,
                                         unsigned TargetFloat) {
  builder::Handle Op = Builder.constantInteger(I64, Opcode);
  builder::Handle KindValue = Builder.constantInteger(I64, Kind);
  builder::Handle BitsValue = Builder.constantInteger(I64, Bits);
  builder::Handle SourceFloatValue = Builder.constantInteger(I64, SourceFloat);
  builder::Handle TargetFloatValue = Builder.constantInteger(I64, TargetFloat);
  return emitHostCall(
      Block, "pllvm_meta_jit_cast", I64, {I64, I64, I64, I64, I64, I64},
      {Op, Value, KindValue, BitsValue, SourceFloatValue, TargetFloatValue});
}

builder::Handle
BuilderEmitter::emitList(builder::Handle Block,
                         llvm::ArrayRef<builder::Handle> Elements) {
  builder::Handle Count = Builder.constantInteger(I64, Elements.size());
  builder::Handle Array = builder::InvalidHandle;
  if (Elements.empty()) {
    Array = Builder.constantNull(Ptr);
  } else {
    Array = Builder.createAlloca(Block, I64, Count);
    for (size_t I = 0; I != Elements.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Block, I64, Array, {Index});
      Builder.store(Block, Elements[I], Slot);
    }
  }
  return emitHostCall(Block, "pllvm_meta_jit_list", I64, {Ptr, I64},
                      {Array, Count});
}

builder::Handle BuilderEmitter::emitInsert(builder::Handle Block,
                                           builder::Handle Aggregate,
                                           builder::Handle Value,
                                           unsigned Index) {
  builder::Handle IndexValue = Builder.constantInteger(I64, Index);
  return emitHostCall(Block, "pllvm_meta_jit_insert", I64, {I64, I64, I64},
                      {Aggregate, Value, IndexValue});
}

builder::Handle BuilderEmitter::emitExtract(builder::Handle Block,
                                            builder::Handle Aggregate,
                                            unsigned Index) {
  builder::Handle IndexValue = Builder.constantInteger(I64, Index);
  return emitHostCall(Block, "pllvm_meta_jit_extract", I64, {I64, I64},
                      {Aggregate, IndexValue});
}

builder::Handle BuilderEmitter::emitShuffle(builder::Handle Block,
                                            builder::Handle First,
                                            builder::Handle Second,
                                            builder::Handle Mask) {
  return emitHostCall(Block, "pllvm_meta_jit_shuffle", I64, {I64, I64, I64},
                      {First, Second, Mask});
}

builder::Handle BuilderEmitter::emitGep(builder::Handle Block,
                                        builder::Handle Base,
                                        llvm::ArrayRef<builder::Handle> Indices,
                                        llvm::ArrayRef<uint64_t> Scales,
                                        uint64_t ConstantOffset) {
  builder::Handle IndicesArray = builder::InvalidHandle;
  builder::Handle ScalesArray = builder::InvalidHandle;
  if (!Indices.empty()) {
    builder::Handle Count = Builder.constantInteger(I64, Indices.size());
    IndicesArray = Builder.createAlloca(Block, I64, Count);
    ScalesArray = Builder.createAlloca(Block, I64, Count);
    if (IndicesArray == builder::InvalidHandle ||
        ScalesArray == builder::InvalidHandle)
      return builder::InvalidHandle;
    for (size_t I = 0; I != Indices.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle IndexSlot =
          Builder.gep(Block, I64, IndicesArray, {Index});
      Builder.store(Block, Indices[I], IndexSlot);
      builder::Handle ScaleSlot = Builder.gep(Block, I64, ScalesArray, {Index});
      builder::Handle Scale = Builder.constantInteger(I64, Scales[I]);
      Builder.store(Block, Scale, ScaleSlot);
    }
  } else {
    IndicesArray = Builder.constantNull(Ptr);
    ScalesArray = Builder.constantNull(Ptr);
  }
  builder::Handle Count = Builder.constantInteger(I64, Indices.size());
  builder::Handle Constant = Builder.constantInteger(I64, ConstantOffset);
  return emitHostCall(Block, "pllvm_meta_jit_gep", I64,
                      {I64, Ptr, Ptr, I64, I64},
                      {Base, IndicesArray, ScalesArray, Count, Constant});
}

builder::Handle BuilderEmitter::zeroVector(uint64_t Count, bool IsFloat,
                                           unsigned Bits) {
  std::vector<Value> Elements;
  Elements.reserve(Count);
  for (uint64_t I = 0; I != Count; ++I) {
    if (IsFloat)
      Elements.push_back(Value::floating(llvm::APFloat(0.0)));
    else
      Elements.push_back(Value::integer(llvm::APInt(Bits ? Bits : 64, 0)));
  }
  return boxConstant(Value::list(std::move(Elements)));
}

builder::Handle
BuilderEmitter::emitRuntimeCall(builder::Handle Block, llvm::StringRef Callee,
                                llvm::ArrayRef<builder::Handle> Arguments,
                                TokenIndex Location) {
  builder::Handle CalleeString = makeString(Callee);
  builder::Handle Length = Builder.constantInteger(I64, Callee.size());
  builder::Handle Count = Builder.constantInteger(I64, Arguments.size());
  builder::Handle Array = builder::InvalidHandle;
  if (Arguments.empty()) {
    Array = Builder.constantNull(Ptr);
  } else {
    Array = Builder.createAlloca(Block, I64, Count);
    for (size_t I = 0; I != Arguments.size(); ++I) {
      builder::Handle Index = Builder.constantInteger(I64, I);
      builder::Handle Slot = Builder.gep(Block, I64, Array, {Index});
      Builder.store(Block, Arguments[I], Slot);
    }
  }
  builder::Handle Runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle LocationValue =
      Builder.constantInteger(I64, Location.getRawEncoding());
  return emitHostCall(
      Block, "pllvm_meta_jit_call", I64, {I64, Ptr, I64, Ptr, I64, I64},
      {Runtime, CalleeString, Length, Array, Count, LocationValue});
}

builder::Handle BuilderEmitter::emitType(builder::Handle Block,
                                         llvm::StringRef Text,
                                         TokenIndex Location) {
  builder::Handle TextString = makeString(Text);
  builder::Handle Length = Builder.constantInteger(I64, Text.size());
  builder::Handle Runtime =
      Builder.constantInteger(I64, reinterpret_cast<uint64_t>(&RuntimeRef));
  builder::Handle LocationValue =
      Builder.constantInteger(I64, Location.getRawEncoding());
  return emitHostCall(Block, "pllvm_meta_jit_type", I64, {I64, Ptr, I64, I64},
                      {Runtime, TextString, Length, LocationValue});
}

} // namespace pllvm::meta
