// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/Config/llvm-config.h"
#include "llvm/IR/ConstantFold.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm::builder {

Handle Builder::constantString(Handle Type, llvm::StringRef Value) {
  llvm::Type *ConstantType = P->Store.type(Type);
  if (!ConstantType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  llvm::Constant *Constant = nullptr;
  if (auto *ArrayType = llvm::dyn_cast<llvm::ArrayType>(ConstantType)) {
    if (ArrayType->getElementType()->isIntegerTy(8)) {
      Constant = llvm::ConstantDataArray::getString(
          Module->getContext(), Value,
          ArrayType->getNumElements() != Value.size());
      if (Constant->getType() != ArrayType) {
        llvm::Type *I8 = llvm::Type::getInt8Ty(Module->getContext());
        llvm::Constant *Zero = llvm::ConstantInt::get(I8, 0);
        llvm::SmallVector<llvm::Constant *, 16> Elements;
        Elements.reserve(ArrayType->getNumElements());
        for (char C : Value)
          Elements.push_back(
              llvm::ConstantInt::get(I8, static_cast<unsigned char>(C)));
        if (Elements.size() < ArrayType->getNumElements())
          Elements.append(ArrayType->getNumElements() - Elements.size(), Zero);
        Constant = llvm::ConstantArray::get(ArrayType, Elements);
      }
    }
  }
  if (!Constant) {
    P->setError("constantString requires an array of i8");
    return InvalidHandle;
  }
  return P->Store.addValue(Constant);
}

Handle Builder::constantArray(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *ArrayType =
      llvm::dyn_cast_or_null<llvm::ArrayType>(P->Store.type(Type));
  if (!ArrayType) {
    P->setError("constantArray requires an array type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant =
        llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Element));
    if (!Constant) {
      P->setError("array elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->Store.addValue(llvm::ConstantArray::get(ArrayType, Values));
}

Handle Builder::constantStruct(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *StructType =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(Type));
  if (!StructType) {
    P->setError("constantStruct requires a struct type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant =
        llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Element));
    if (!Constant) {
      P->setError("struct elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->Store.addValue(llvm::ConstantStruct::get(StructType, Values));
}

Handle Builder::constantVector(Handle Type, llvm::ArrayRef<Handle> Elements) {
  auto *VectorType =
      llvm::dyn_cast_or_null<llvm::VectorType>(P->Store.type(Type));
  if (!VectorType) {
    P->setError("constantVector requires a vector type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 8> Values;
  for (Handle Element : Elements) {
    auto *Constant =
        llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Element));
    if (!Constant) {
      P->setError("vector elements must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  return P->Store.addValue(llvm::ConstantVector::get(Values));
}

Handle Builder::constantInlineAsm(Handle FunctionType,
                                  llvm::StringRef AsmString,
                                  llvm::StringRef Constraints,
                                  bool SideEffects) {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(FunctionType));
  if (!Type) {
    P->setError("inline asm requires a function type");
    return InvalidHandle;
  }
  return P->Store.addValue(
      llvm::InlineAsm::get(Type, AsmString, Constraints, SideEffects));
}

Handle Builder::constantBlockAddress(Handle FunctionHandle,
                                     Handle BlockHandle) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Function || !Block || Block->getParent() != Function) {
    P->setError("block address requires a block owned by the function");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::BlockAddress::get(Function, Block));
}

Handle Builder::constantInteger(Handle Type, uint64_t Value) {
  auto *IntegerType =
      llvm::dyn_cast_or_null<llvm::IntegerType>(P->Store.type(Type));
  if (!IntegerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::ConstantInt::get(
      IntegerType, llvm::APInt(IntegerType->getBitWidth(), Value)));
}
Handle Builder::constantInteger(Handle Type, const llvm::APInt &Value) {
  auto *IntegerType =
      llvm::dyn_cast_or_null<llvm::IntegerType>(P->Store.type(Type));
  if (!IntegerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::ConstantInt::get(
      IntegerType, Value.sextOrTrunc(IntegerType->getBitWidth())));
}

Handle Builder::constantByte(Handle TypeHandle, const llvm::APInt &Value) {
  llvm::Type *Type = P->Store.type(TypeHandle);
  auto *ByteType = llvm::dyn_cast_or_null<llvm::ByteType>(Type);
  if (!ByteType) {
    P->setError("constantByte requires a byte type");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::ConstantByte::get(ByteType, Value));
}

Handle Builder::constantFloat(Handle Type, double Value) {
  llvm::Type *ConstantType = P->Store.type(Type);
  if (!ConstantType || !ConstantType->isFloatingPointTy()) {
    P->setError("constantFloat requires a floating-point type");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::ConstantFP::get(ConstantType, Value));
}

Handle Builder::constantFloatBits(Handle Type, const llvm::APInt &Bits) {
  llvm::Type *ConstantType = P->Store.type(Type);
  if (!ConstantType || !ConstantType->isFloatingPointTy()) {
    P->setError("constantFloatBits requires a floating-point type");
    return InvalidHandle;
  }
  const llvm::fltSemantics &Semantics = ConstantType->getFltSemantics();
  unsigned Width = llvm::APFloat::semanticsSizeInBits(Semantics);
  return P->Store.addValue(llvm::ConstantFP::get(
      Module->getContext(), llvm::APFloat(Semantics, Bits.sextOrTrunc(Width))));
}

Handle Builder::constantGEP(Handle SourceType, Handle Pointer,
                            llvm::ArrayRef<Handle> Indices, bool Inbounds) {
  llvm::Type *Type = P->Store.type(SourceType);
  auto *Base = llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Pointer));
  if (!Type || !Base) {
    P->setError("constant gep requires a source type and pointer");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> Values;
  for (Handle Index : Indices) {
    auto *Constant =
        llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Index));
    if (!Constant) {
      P->setError("constant gep indices must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  llvm::GEPNoWrapFlags Flags = Inbounds ? llvm::GEPNoWrapFlags::inBounds()
                                        : llvm::GEPNoWrapFlags::none();
#if LLVM_VERSION_MAJOR >= 24
  return P->Store.addValue(llvm::ConstantExpr::getGetElementPtr(
      Module->getDataLayout(), Type, Base, Values, Flags));
#else
  return P->Store.addValue(
      llvm::ConstantExpr::getGetElementPtr(Type, Base, Values, Flags));
#endif
}

Handle Builder::constantICmp(unsigned Predicate, Handle Lhs, Handle Rhs) {
  auto *Left = llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Lhs));
  auto *Right = llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Rhs));
  if (!Left || !Right) {
    P->setError("constant icmp requires constants");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::ConstantFoldCompareInstruction(
      static_cast<llvm::CmpInst::Predicate>(Predicate), Left, Right));
}

Handle Builder::constantSelect(Handle Condition, Handle TrueValue,
                               Handle FalseValue) {
  auto *Cond =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Condition));
  auto *IfTrue =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(TrueValue));
  auto *IfFalse =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(FalseValue));
  if (!Cond || !IfTrue || !IfFalse) {
    P->setError("constant select requires constants");
    return InvalidHandle;
  }
  return P->Store.addValue(
      llvm::ConstantFoldSelectInstruction(Cond, IfTrue, IfFalse));
}

Handle Builder::constantZero(Handle Type) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  if (auto *TargetExt = llvm::dyn_cast<llvm::TargetExtType>(ValueType)) {
    if (!TargetExt->hasProperty(llvm::TargetExtType::HasZeroInit)) {
      std::string Spelling;
      llvm::raw_string_ostream Stream(Spelling);
      TargetExt->print(Stream);
      Stream.flush();
      P->setError(("target extension type '" + Spelling +
                   "' does not support zero initialization")
                      .c_str());
      return InvalidHandle;
    }
  }
  return P->Store.addValue(llvm::Constant::getNullValue(ValueType));
}

Handle Builder::constantNull(Handle Type) { return constantZero(Type); }

Handle Builder::undef(Handle Type) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid undef type handle");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::UndefValue::get(ValueType));
}

Handle Builder::poison(Handle Type) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid poison type handle");
    return InvalidHandle;
  }
  return P->Store.addValue(llvm::PoisonValue::get(ValueType));
}

Handle Builder::constantExpr(unsigned Opcode, Handle TypeHandle,
                             llvm::ArrayRef<Handle> Operands,
                             unsigned Predicate) {
  llvm::Type *Type = P->Store.type(TypeHandle);
  if (!Type) {
    P->setError("constant expression requires a result type");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Constant *, 4> Values;
  for (Handle Operand : Operands) {
    auto *Constant =
        llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Operand));
    if (!Constant) {
      P->setError("constant expression operands must be constants");
      return InvalidHandle;
    }
    Values.push_back(Constant);
  }
  llvm::Constant *Result = nullptr;
  switch (Opcode) {
  case llvm::Instruction::Add:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getAdd(Values[0], Values[1]);
    break;
  case llvm::Instruction::Sub:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getSub(Values[0], Values[1]);
    break;
  case llvm::Instruction::Xor:
    if (Values.size() == 2)
      Result = llvm::ConstantExpr::getXor(Values[0], Values[1]);
    break;
  case llvm::Instruction::Trunc:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::FPTrunc:
  case llvm::Instruction::FPExt:
  case llvm::Instruction::FPToUI:
  case llvm::Instruction::FPToSI:
  case llvm::Instruction::UIToFP:
  case llvm::Instruction::SIToFP:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::AddrSpaceCast:
    if (Values.size() == 1)
      Result = llvm::ConstantExpr::getCast(
          static_cast<llvm::Instruction::CastOps>(Opcode), Values[0], Type);
    break;
  case llvm::Instruction::GetElementPtr:
    if (!Values.empty()) {
      llvm::ArrayRef<llvm::Constant *> Indices(Values);
      Indices = Indices.drop_front();
#if LLVM_VERSION_MAJOR >= 24
      Result = llvm::ConstantExpr::getGetElementPtr(
          Module->getDataLayout(), Type, Values[0], Indices,
          llvm::GEPNoWrapFlags::none());
#else
      Result = llvm::ConstantExpr::getGetElementPtr(
          Type, Values[0], Indices, llvm::GEPNoWrapFlags::none());
#endif
    }
    break;
  case llvm::Instruction::ICmp:
    if (Values.size() == 2 &&
        llvm::CmpInst::isIntPredicate(
            static_cast<llvm::CmpInst::Predicate>(Predicate)))
      Result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(Predicate), Values[0],
          Values[1]);
    break;
  case llvm::Instruction::FCmp:
    if (Values.size() == 2 &&
        llvm::CmpInst::isFPPredicate(
            static_cast<llvm::CmpInst::Predicate>(Predicate)))
      Result = llvm::ConstantFoldCompareInstruction(
          static_cast<llvm::CmpInst::Predicate>(Predicate), Values[0],
          Values[1]);
    break;
  case llvm::Instruction::Select:
    if (Values.size() == 3)
      Result =
          llvm::ConstantFoldSelectInstruction(Values[0], Values[1], Values[2]);
    break;
  case llvm::Instruction::ShuffleVector:
    if (Values.size() == 3) {
      auto *Mask = llvm::dyn_cast<llvm::ConstantDataVector>(Values[2]);
      if (Mask) {
        llvm::SmallVector<int, 8> MaskValues;
        for (unsigned I = 0; I != Mask->getNumElements(); ++I)
          MaskValues.push_back(
              static_cast<int>(Mask->getElementAsAPInt(I).getSExtValue()));
        Result = llvm::ConstantExpr::getShuffleVector(Values[0], Values[1],
                                                      MaskValues);
      }
    }
    break;
  default:
    break;
  }
  if (!Result) {
    P->setError("unsupported constant expression opcode or operands");
    return InvalidHandle;
  }
  if (Opcode != llvm::Instruction::GetElementPtr && Result->getType() != Type) {
    P->setError("constant expression result type does not match");
    return InvalidHandle;
  }
  return P->Store.addValue(Result);
}

} // namespace pllvm::builder
