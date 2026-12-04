// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/Twine.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

namespace pllvm::lowering {

llvm::ArrayRef<semir::TypeId>
Lowering::getTypeList(uint32_t Start, uint32_t Count, llvm::StringRef What) {
  if (Start > Sem.Types.typeListSize() ||
      Count > Sem.Types.typeListSize() - Start) {
    setPendingError(llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "malformed type record: " + What.str() + " list is out of range"));
    return {};
  }
  return Sem.Types.getTypeList(Start, Count);
}

semir::TypeKind Lowering::getTypeKind(semir::TypeId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Sem.Types.size()) {
    if (Id.isValid())
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(), "type id " +
                                              llvm::Twine(Id.getRawEncoding()) +
                                              " is outside the type table"));
    return semir::TypeKind::Void;
  }
  return Sem.Types.get(Id).Kind;
}

llvm::Type *Lowering::getType(semir::TypeId Id) {
  if (!Id.isValid())
    return llvm::Type::getVoidTy(Context);
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Types.size()) {
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "type id " + llvm::Twine(Index) +
                                                " is outside the type table"));
    return llvm::Type::getInt8Ty(Context);
  }
  if (Index < Types.size() && Types[Index])
    return Types[Index];
  if (Types.size() <= Index)
    Types.resize(Index + 1, nullptr);
  const semir::Type &Type = Sem.Types.get(Id);
  if (static_cast<uint8_t>(Type.Kind) >
      static_cast<uint8_t>(semir::TypeKind::X86AMX)) {
    setPendingError(
        llvm::createStringError(llvm::inconvertibleErrorCode(),
                                "malformed type record: unknown type kind"));
    Types[Index] = llvm::Type::getInt8Ty(Context);
    return Types[Index];
  }
  llvm::Type *Result = nullptr;
  switch (Type.Kind) {
  case semir::TypeKind::Void:
    Result = llvm::Type::getVoidTy(Context);
    break;
  case semir::TypeKind::Integer:
    Result = llvm::IntegerType::get(Context, Type.Data0);
    break;
  case semir::TypeKind::Byte:
    Result = llvm::Type::getByteNTy(Context, Type.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Type.Data0)) {
    case semir::FloatKind::Half:
      Result = llvm::Type::getHalfTy(Context);
      break;
    case semir::FloatKind::BFloat:
      Result = llvm::Type::getBFloatTy(Context);
      break;
    case semir::FloatKind::Float:
      Result = llvm::Type::getFloatTy(Context);
      break;
    case semir::FloatKind::Double:
      Result = llvm::Type::getDoubleTy(Context);
      break;
    case semir::FloatKind::X86_FP80:
      Result = llvm::Type::getX86_FP80Ty(Context);
      break;
    case semir::FloatKind::FP128:
      Result = llvm::Type::getFP128Ty(Context);
      break;
    case semir::FloatKind::PPC_FP128:
      Result = llvm::Type::getPPC_FP128Ty(Context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    Result = llvm::PointerType::get(Context, Type.Data1);
    break;
  case semir::TypeKind::Array:
    Result =
        llvm::ArrayType::get(getType(semir::TypeId(Type.Data0)), Type.Data1);
    break;
  case semir::TypeKind::Vector: {
    llvm::Type *Element = getType(semir::TypeId(Type.Data0));
    Result = (Type.Flags & 1)
                 ? static_cast<llvm::Type *>(
                       llvm::ScalableVectorType::get(Element, Type.Data1))
                 : static_cast<llvm::Type *>(
                       llvm::FixedVectorType::get(Element, Type.Data1));
    break;
  }
  case semir::TypeKind::Struct: {
    if (semir::NameId(Type.Data2).isValid() &&
        !Sem.Names.get(semir::NameId(Type.Data2)).empty()) {
      Result = llvm::StructType::create(
          Context, Sem.Names.get(semir::NameId(Type.Data2)));
      Types[Index] = Result;
      if ((Type.Flags & 2) != 0)
        return Result;
      llvm::SmallVector<llvm::Type *, 0> Fields;
      for (semir::TypeId Field : getTypeList(Type.Data0, Type.Data1, "struct"))
        Fields.push_back(getType(Field));
      llvm::cast<llvm::StructType>(Result)->setBody(Fields,
                                                    (Type.Flags & 1) != 0);
    } else {
      llvm::SmallVector<llvm::Type *, 0> Fields;
      for (semir::TypeId Field : getTypeList(Type.Data0, Type.Data1, "struct"))
        Fields.push_back(getType(Field));
      Result = llvm::StructType::get(Context, Fields, (Type.Flags & 1) != 0);
    }
    break;
  }
  case semir::TypeKind::Function: {
    llvm::SmallVector<llvm::Type *, 0> Params;
    for (semir::TypeId Param :
         getTypeList(Type.Data1, Type.Data2, "function parameter"))
      Params.push_back(getType(Param));
    Result = llvm::FunctionType::get(getType(semir::TypeId(Type.Data0)), Params,
                                     (Type.Flags & 1) != 0);
    break;
  }
  case semir::TypeKind::Label:
    Result = llvm::Type::getLabelTy(Context);
    break;
  case semir::TypeKind::Token:
    Result = llvm::Type::getTokenTy(Context);
    break;
  case semir::TypeKind::Metadata:
    Result = llvm::Type::getMetadataTy(Context);
    break;
  case semir::TypeKind::X86AMX:
    Result = llvm::Type::getX86_AMXTy(Context);
    break;
  case semir::TypeKind::TargetExt: {
    llvm::SmallVector<llvm::Type *, 0> Parameters;
    for (semir::TypeId Parameter :
         getTypeList(Type.Data1, Type.Data2, "target extension parameter"))
      Parameters.push_back(getType(Parameter));
    llvm::SmallVector<unsigned, 0> Integers;
    if (Type.Data3 > Sem.Types.targetExtIntegerCount() ||
        Type.Reserved > Sem.Types.targetExtIntegerCount() - Type.Data3) {
      setPendingError(llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "malformed type record: target extension integer list is out of "
          "range"));
    } else {
      for (uint32_t Value : Sem.Types.getTargetExtIntegers(Id))
        Integers.push_back(Value);
    }
    auto TargetExt = llvm::TargetExtType::getOrError(
        Context, Sem.Names.get(semir::NameId(Type.Data0)), Parameters,
        Integers);
    if (!TargetExt) {
      setPendingError(TargetExt.takeError());
      Result = llvm::Type::getInt8Ty(Context);
      break;
    }
    Result = *TargetExt;
    break;
  }
  }
  Types[Index] = Result;
  return Result;
}

llvm::InlineAsm *Lowering::getInlineAsm(semir::ConstantId Id) {
  auto Cached = InlineAsms.find(Id.getRawEncoding());
  if (Cached != InlineAsms.end())
    return Cached->second;
  const semir::Constant &Constant = Sem.Constants.get(Id);
  auto *FunctionType =
      llvm::dyn_cast<llvm::FunctionType>(getType(Constant.Type));
  if (!FunctionType)
    return nullptr;
  llvm::InlineAsm *Result =
      llvm::InlineAsm::get(FunctionType, Sem.Constants.getString(Id),
                           Sem.Constants.getInlineAsmConstraints(Id),
                           (Constant.Data2 & 1) != 0, (Constant.Data2 & 2) != 0,
                           (Constant.Data2 & 4) != 0 ? llvm::InlineAsm::AD_Intel
                                                     : llvm::InlineAsm::AD_ATT,
                           (Constant.Data2 & 8) != 0);
  InlineAsms[Id.getRawEncoding()] = Result;
  return Result;
}

llvm::Function *Lowering::getFunction(semir::FunctionId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Functions.size())
    return nullptr;
  return Functions[Id.getRawEncoding()];
}

llvm::GlobalVariable *Lowering::getGlobal(semir::GlobalId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Globals.size())
    return nullptr;
  return Globals[Id.getRawEncoding()];
}

llvm::BasicBlock *Lowering::getBlock(semir::BlockId Id) {
  if (!Id.isValid() || Id.getRawEncoding() >= Blocks.size())
    return nullptr;
  return Blocks[Id.getRawEncoding()];
}

llvm::Value *Lowering::getValue(semir::ValueId Id) {
  if (!Id.isValid())
    return nullptr;
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.Values.size()) {
    setPendingError(llvm::createStringError(llvm::inconvertibleErrorCode(),
                                            "value id " + llvm::Twine(Index) +
                                                " is outside the value table"));
    return nullptr;
  }
  if (Index < Values.size() && Values[Index])
    return Values[Index];
  if (Values.size() <= Index)
    Values.resize(Index + 1, nullptr);
  const semir::Value &Value = Sem.Values.get(Id);
  llvm::Value *Result = nullptr;
  switch (Value.Kind) {
  case semir::ValueKind::Metadata:
    Result = llvm::MetadataAsValue::get(
        Context, getMetadata(semir::MetadataId(Value.Data)));
    break;
  case semir::ValueKind::Constant: {
    semir::ConstantId ConstantId(Value.Data);
    const semir::Constant &Constant = Sem.Constants.get(ConstantId);
    Result = Constant.Kind == semir::ConstantKind::InlineAsm
                 ? static_cast<llvm::Value *>(getInlineAsm(ConstantId))
                 : static_cast<llvm::Value *>(getConstant(ConstantId));
    break;
  }
  case semir::ValueKind::Global:
    Result = getGlobal(semir::GlobalId(Value.Data));
    break;
  case semir::ValueKind::Function:
    Result = getFunction(semir::FunctionId(Value.Data));
    break;
  case semir::ValueKind::BasicBlock:
    Result = getBlock(semir::BlockId(Value.Data));
    break;
  case semir::ValueKind::Instruction:
  case semir::ValueKind::Argument:
  case semir::ValueKind::BlockAddress:
    break;
  }
  Values[Index] = Result;
  return Result;
}

} // namespace pllvm::lowering
