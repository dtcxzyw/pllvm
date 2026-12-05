// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include <optional>

namespace pllvm::lowering {

llvm::Constant *Lowering::getConstant(semir::ConstantId Id) {
  if (!Id.isValid())
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Constants.size()) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(), "constant id " + llvm::Twine(Index) +
                                            " is outside the constant table"));
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  }
  if (Index < Constants.size() && Constants[Index])
    return Constants[Index];
  if (Constants.size() <= Index)
    Constants.resize(Index + 1, nullptr);
  const semir::Constant &Constant = Sem.Constants.get(Id);
  if (static_cast<uint8_t>(Constant.Kind) >
      static_cast<uint8_t>(semir::ConstantKind::List)) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "malformed constant record: unknown constant kind"));
    return llvm::Constant::getNullValue(llvm::Type::getInt8Ty(Context));
  }
  llvm::Type *Type = getType(Constant.Type);
  llvm::Constant *Result = nullptr;
  switch (Constant.Kind) {
  case semir::ConstantKind::Integer:
    if (auto *ByteType = llvm::dyn_cast<llvm::ByteType>(Type))
      Result = llvm::ConstantByte::get(ByteType, Sem.Constants.getInteger(Id));
    else
      Result = llvm::ConstantInt::get(llvm::cast<llvm::IntegerType>(Type),
                                      Sem.Constants.getInteger(Id));
    break;
  case semir::ConstantKind::Float:
    Result = llvm::ConstantFP::get(Context, Sem.Constants.getFloat(Id));
    break;
  case semir::ConstantKind::Null:
  case semir::ConstantKind::Zero: {
    // LLVM's parser rejects a zero or null constant for a target extension type
    // that does not have the zero-initialization property, but the verifier
    // does not, so reject it before emitting unassemblable IR.
    if (auto *TargetExt = llvm::dyn_cast<llvm::TargetExtType>(Type)) {
      bool IsNull = Constant.Kind == semir::ConstantKind::Null;
      if (IsNull || !TargetExt->hasProperty(llvm::TargetExtType::HasZeroInit)) {
        std::string Spelling;
        llvm::raw_string_ostream Stream(Spelling);
        TargetExt->print(Stream);
        Stream.flush();
        setPendingError(llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            IsNull ? "null constant is not valid for target extension type '" +
                         Spelling + "'"
                   : "target extension type '" + Spelling +
                         "' does not support zero initialization"));
        Result = llvm::PoisonValue::get(Type);
        break;
      }
    }
    Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Undef:
    Result = llvm::UndefValue::get(Type);
    break;
  case semir::ConstantKind::Poison:
    Result = llvm::PoisonValue::get(Type);
    break;
  case semir::ConstantKind::TokenNone:
    Result = llvm::ConstantTokenNone::get(Context);
    break;
  case semir::ConstantKind::String: {
    llvm::StringRef Text = Sem.Constants.getString(Id);
    llvm::ArrayType *ArrayType = llvm::dyn_cast<llvm::ArrayType>(Type);
    if (ArrayType && ArrayType->getElementType()->isIntegerTy(8)) {
      Result = llvm::ConstantDataArray::getString(
          Context, Text, ArrayType->getNumElements() != Text.size());
      if (Result->getType() != ArrayType) {
        llvm::Type *I8 = llvm::Type::getInt8Ty(Context);
        llvm::Constant *Zero = llvm::ConstantInt::get(I8, 0);
        llvm::SmallVector<llvm::Constant *, 16> Elements;
        Elements.reserve(ArrayType->getNumElements());
        for (char C : Text)
          Elements.push_back(
              llvm::ConstantInt::get(I8, static_cast<unsigned char>(C)));
        if (Elements.size() < ArrayType->getNumElements())
          Elements.append(ArrayType->getNumElements() - Elements.size(), Zero);
        Result = llvm::ConstantArray::get(ArrayType, Elements);
      }
    } else {
      Result = llvm::ConstantDataArray::getString(Context, Text, false);
    }
    break;
  }
  case semir::ConstantKind::Array:
  case semir::ConstantKind::Vector: {
    llvm::SmallVector<llvm::Constant *, 0> Elements;
    for (semir::ConstantId Element : Sem.Constants.getElements(Id))
      Elements.push_back(getConstant(Element));
    if (auto *ArrayType = llvm::dyn_cast<llvm::ArrayType>(Type))
      Result = llvm::ConstantArray::get(ArrayType, Elements);
    else
      Result = llvm::ConstantVector::get(Elements);
    break;
  }
  case semir::ConstantKind::Splat: {
    llvm::ArrayRef<semir::ConstantId> Elements = Sem.Constants.getElements(Id);
    auto *VectorType = llvm::dyn_cast<llvm::VectorType>(Type);
    if (Elements.size() == 1 && VectorType)
      Result = llvm::ConstantVector::getSplat(VectorType->getElementCount(),
                                              getConstant(Elements[0]));
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Struct: {
    llvm::SmallVector<llvm::Constant *, 0> Elements;
    for (semir::ConstantId Element : Sem.Constants.getElements(Id))
      Elements.push_back(getConstant(Element));
    auto *StructType = llvm::cast<llvm::StructType>(Type);
    Result = llvm::ConstantStruct::get(StructType, Elements);
    break;
  }
  case semir::ConstantKind::Global:
    Result = getGlobal(semir::GlobalId(Constant.Data0));
    break;
  case semir::ConstantKind::Function:
    Result = getFunction(semir::FunctionId(Constant.Data0));
    break;
  case semir::ConstantKind::Alias:
    if (Constant.Data0 < Aliases.size())
      Result = Aliases[Constant.Data0];
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  case semir::ConstantKind::List:
  case semir::ConstantKind::InlineAsm:
    break;
  case semir::ConstantKind::BlockAddress: {
    llvm::StringRef FunctionName = Sem.Names.get(semir::NameId(Constant.Data0));
    llvm::StringRef BlockName = Sem.Names.get(semir::NameId(Constant.Data1));
    for (size_t I = 0; I != Sem.Functions.size(); ++I) {
      const semir::Function &Function = Sem.Functions[I];
      if (Function.IsPlaceholder ||
          Sem.Names.get(Function.Name) != FunctionName)
        continue;
      for (semir::BlockId BlockId : Function.Blocks) {
        const semir::Block &Block = Sem.Blocks.get(BlockId);
        if (Sem.Names.get(Block.Name) == BlockName) {
          Result = llvm::BlockAddress::get(
              getFunction(semir::FunctionId(static_cast<uint32_t>(I))),
              getBlock(BlockId));
          break;
        }
      }
      break;
    }
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  case semir::ConstantKind::Expr: {
    llvm::SmallVector<llvm::Constant *, 0> Operands;
    for (semir::ConstantId Operand : Sem.Constants.getElements(Id))
      Operands.push_back(getConstant(Operand));
    auto Opcode = static_cast<semir::Opcode>(Constant.Data0);
    auto Binary = [&](bool Arithmetic) -> llvm::Constant * {
      if (Operands.size() != 2)
        return nullptr;
      bool Nuw = (Constant.Data4 & 1) != 0;
      bool Nsw = (Constant.Data4 & 2) != 0;
      switch (Opcode) {
      case semir::Opcode::Add:
        return llvm::ConstantExpr::getAdd(Operands[0], Operands[1], Nuw, Nsw);
      case semir::Opcode::Sub:
        return llvm::ConstantExpr::getSub(Operands[0], Operands[1], Nuw, Nsw);
      case semir::Opcode::Xor:
        return llvm::ConstantExpr::getXor(Operands[0], Operands[1]);
      default:
        (void)Arithmetic;
        return nullptr;
      }
    };
    switch (Opcode) {
    case semir::Opcode::Add:
    case semir::Opcode::Sub:
    case semir::Opcode::Xor:
      Result = Binary(true);
      break;
    case semir::Opcode::InsertElement:
      if (Operands.size() == 3)
        Result = llvm::ConstantExpr::getInsertElement(Operands[0], Operands[1],
                                                      Operands[2]);
      break;
    case semir::Opcode::ExtractElement:
      if (Operands.size() == 2)
        Result =
            llvm::ConstantExpr::getExtractElement(Operands[0], Operands[1]);
      break;
    case semir::Opcode::Trunc:
    case semir::Opcode::ZExt:
    case semir::Opcode::SExt:
    case semir::Opcode::FPTrunc:
    case semir::Opcode::FPExt:
    case semir::Opcode::FPToUI:
    case semir::Opcode::FPToSI:
    case semir::Opcode::UIToFP:
    case semir::Opcode::SIToFP:
    case semir::Opcode::PtrToInt:
    case semir::Opcode::PtrToAddr:
    case semir::Opcode::IntToPtr:
    case semir::Opcode::BitCast:
    case semir::Opcode::AddrSpaceCast: {
      if (Operands.size() != 1)
        break;
      if (Opcode == semir::Opcode::PtrToAddr) {
        Result = llvm::ConstantExpr::getPtrToAddr(Operands[0], Type);
        break;
      }
      llvm::Instruction::CastOps CastOp = llvm::Instruction::BitCast;
      switch (Opcode) {
      case semir::Opcode::Trunc:
        CastOp = llvm::Instruction::Trunc;
        break;
      case semir::Opcode::ZExt:
        CastOp = llvm::Instruction::ZExt;
        break;
      case semir::Opcode::SExt:
        CastOp = llvm::Instruction::SExt;
        break;
      case semir::Opcode::FPTrunc:
        CastOp = llvm::Instruction::FPTrunc;
        break;
      case semir::Opcode::FPExt:
        CastOp = llvm::Instruction::FPExt;
        break;
      case semir::Opcode::FPToUI:
        CastOp = llvm::Instruction::FPToUI;
        break;
      case semir::Opcode::FPToSI:
        CastOp = llvm::Instruction::FPToSI;
        break;
      case semir::Opcode::UIToFP:
        CastOp = llvm::Instruction::UIToFP;
        break;
      case semir::Opcode::SIToFP:
        CastOp = llvm::Instruction::SIToFP;
        break;
      case semir::Opcode::PtrToInt:
        CastOp = llvm::Instruction::PtrToInt;
        break;
      case semir::Opcode::IntToPtr:
        CastOp = llvm::Instruction::IntToPtr;
        break;
      case semir::Opcode::AddrSpaceCast:
        CastOp = llvm::Instruction::AddrSpaceCast;
        break;
      default:
        break;
      }
      Result = llvm::ConstantExpr::getCast(CastOp, Operands[0], Type);
      break;
    }
    case semir::Opcode::GetElementPtr: {
      if (Operands.size() < 2)
        break;
      llvm::Type *SourceType =
          getTypeKind(semir::TypeId(Constant.Data3)) == semir::TypeKind::Void
              ? llvm::Type::getInt8Ty(Context)
              : getType(semir::TypeId(Constant.Data3));
      unsigned RawFlags = 0;
      if ((Constant.Data4 & 1) != 0)
        RawFlags |= 1 | 2;
      if ((Constant.Data4 & 2) != 0)
        RawFlags |= 4;
      if ((Constant.Data4 & 4) != 0)
        RawFlags |= 2;
      llvm::GEPNoWrapFlags GepFlags =
          RawFlags ? llvm::GEPNoWrapFlags::fromRaw(RawFlags)
                   : llvm::GEPNoWrapFlags::none();
      std::optional<llvm::ConstantRange> InRange;
      if (Constant.HasRange)
        InRange.emplace(llvm::APInt(64, Constant.RangeStart),
                        llvm::APInt(64, Constant.RangeEnd));
      llvm::ArrayRef<llvm::Constant *> Indices(Operands);
      Indices = Indices.drop_front();
#if LLVM_VERSION_MAJOR >= 24
      Result = llvm::ConstantExpr::getGetElementPtr(Out->getDataLayout(),
                                                    SourceType, Operands[0],
                                                    Indices, GepFlags, InRange);
#else
      Result = llvm::ConstantExpr::getGetElementPtr(SourceType, Operands[0],
                                                    Indices, GepFlags, InRange);
#endif
      break;
    }
    case semir::Opcode::ShuffleVector: {
      if (Operands.size() != 3)
        break;
      auto *MaskType =
          llvm::dyn_cast<llvm::FixedVectorType>(Operands[2]->getType());
      if (!MaskType)
        break;
      llvm::SmallVector<int, 8> MaskValues;
      bool ValidMask = true;
      for (unsigned I = 0; I != MaskType->getNumElements(); ++I) {
        llvm::Constant *Element = Operands[2]->getAggregateElement(I);
        if (auto *Index = llvm::dyn_cast_or_null<llvm::ConstantInt>(Element))
          MaskValues.push_back(static_cast<int>(Index->getSExtValue()));
        else if (llvm::isa_and_nonnull<llvm::UndefValue>(Element))
          MaskValues.push_back(-1);
        else {
          ValidMask = false;
          break;
        }
      }
      if (ValidMask)
        Result = llvm::ConstantExpr::getShuffleVector(Operands[0], Operands[1],
                                                      MaskValues);
      break;
    }
    case semir::Opcode::DsoLocalEquivalent:
      if (Operands.size() == 1)
        if (auto *GlobalValue = llvm::dyn_cast<llvm::GlobalValue>(Operands[0]))
          Result = llvm::DSOLocalEquivalent::get(GlobalValue);
      break;
    case semir::Opcode::NoCFI:
      if (Operands.size() == 1)
        if (auto *GlobalValue = llvm::dyn_cast<llvm::GlobalValue>(Operands[0]))
          Result = llvm::NoCFIValue::get(GlobalValue);
      break;
    case semir::Opcode::PtrAuth:
      if (Operands.size() >= 3)
        Result = llvm::ConstantPtrAuth::get(
            Operands[0], llvm::cast<llvm::ConstantInt>(Operands[1]),
            llvm::cast<llvm::ConstantInt>(Operands[2]),
            Operands.size() > 3 ? Operands[3]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)),
            Operands.size() > 4 ? Operands[4]
                                : llvm::ConstantPointerNull::get(
                                      llvm::PointerType::get(Context, 0)));
      break;
    default:
      break;
    }
    if (!Result)
      Result = llvm::Constant::getNullValue(Type);
    break;
  }
  }
  Constants[Index] = Result;
  return Result;
}

} // namespace pllvm::lowering
