// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

namespace pllvm::builder {

Handle Builder::integerType(unsigned Bits) {
  if (Bits == 0 || Bits > (1u << 23)) {
    P->setError("invalid integer bit width");
    return InvalidHandle;
  }
  return P->Store.addType(llvm::IntegerType::get(Module->getContext(), Bits));
}

Handle Builder::floatType(unsigned Kind) {
  llvm::Type *Type = nullptr;
  switch (Kind) {
  case 0:
    Type = llvm::Type::getHalfTy(Module->getContext());
    break;
  case 1:
    Type = llvm::Type::getBFloatTy(Module->getContext());
    break;
  case 2:
    Type = llvm::Type::getFloatTy(Module->getContext());
    break;
  case 3:
    Type = llvm::Type::getDoubleTy(Module->getContext());
    break;
  case 4:
    Type = llvm::Type::getX86_FP80Ty(Module->getContext());
    break;
  case 5:
    Type = llvm::Type::getFP128Ty(Module->getContext());
    break;
  case 6:
    Type = llvm::Type::getPPC_FP128Ty(Module->getContext());
    break;
  default:
    P->setError("unknown floating-point kind");
    return InvalidHandle;
  }
  return P->Store.addType(Type);
}

Handle Builder::pointerType(unsigned AddressSpace) {
  return P->Store.addType(
      llvm::PointerType::get(Module->getContext(), AddressSpace));
}

Handle Builder::arrayType(Handle Element, uint64_t Count) {
  llvm::Type *Type = P->Store.type(Element);
  if (!Type) {
    P->setError("invalid array element type handle");
    return InvalidHandle;
  }
  return P->Store.addType(llvm::ArrayType::get(Type, Count));
}

Handle Builder::vectorType(Handle Element, uint64_t Count, bool Scalable) {
  llvm::Type *Type = P->Store.type(Element);
  if (!Type) {
    P->setError("invalid vector element type handle");
    return InvalidHandle;
  }
  return P->Store.addType(
      Scalable
          ? static_cast<llvm::Type *>(
                llvm::ScalableVectorType::get(Type, Count))
          : static_cast<llvm::Type *>(llvm::FixedVectorType::get(Type, Count)));
}

Handle Builder::structType(llvm::ArrayRef<Handle> Fields, bool Packed,
                           llvm::StringRef Name) {
  llvm::SmallVector<llvm::Type *, 8> FieldTypes;
  for (Handle Field : Fields) {
    llvm::Type *Type = P->Store.type(Field);
    if (!Type) {
      P->setError("invalid struct field type handle");
      return InvalidHandle;
    }
    FieldTypes.push_back(Type);
  }
  llvm::StructType *Type =
      Name.empty()
          ? llvm::StructType::get(Module->getContext(), FieldTypes, Packed)
          : llvm::StructType::create(Module->getContext(), Name);
  if (!Name.empty())
    Type->setBody(FieldTypes, Packed);
  return P->Store.addType(Type);
}

Handle Builder::functionType(Handle Result, llvm::ArrayRef<Handle> Params,
                             bool VarArg) {
  llvm::Type *ReturnType = P->Store.type(Result);
  if (!ReturnType) {
    P->setError("invalid function result type handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Type *, 8> ParameterTypes;
  for (Handle Parameter : Params) {
    llvm::Type *Type = P->Store.type(Parameter);
    if (!Type) {
      P->setError("invalid function parameter type handle");
      return InvalidHandle;
    }
    ParameterTypes.push_back(Type);
  }
  return P->Store.addType(
      llvm::FunctionType::get(ReturnType, ParameterTypes, VarArg));
}

Handle Builder::voidType() {
  return P->Store.addType(llvm::Type::getVoidTy(Module->getContext()));
}

Handle Builder::labelType() {
  return P->Store.addType(llvm::Type::getLabelTy(Module->getContext()));
}

Handle Builder::tokenType() {
  return P->Store.addType(llvm::Type::getTokenTy(Module->getContext()));
}

Handle Builder::metadataType() {
  return P->Store.addType(llvm::Type::getMetadataTy(Module->getContext()));
}

Handle Builder::x86AmxType() {
  return P->Store.addType(llvm::Type::getX86_AMXTy(Module->getContext()));
}

Handle Builder::byteType(unsigned Bits) {
  if (Bits == 0 || Bits > (1u << 23)) {
    P->setError("invalid byte bit width");
    return InvalidHandle;
  }
  return P->Store.addType(llvm::Type::getByteNTy(Module->getContext(), Bits));
}

Handle Builder::targetExtType(llvm::StringRef Name,
                              llvm::ArrayRef<Handle> Params,
                              llvm::ArrayRef<uint32_t> Integers) {
  llvm::SmallVector<llvm::Type *, 4> ParameterTypes;
  for (Handle Parameter : Params) {
    llvm::Type *Type = P->Store.type(Parameter);
    if (!Type) {
      P->setError("invalid target extension parameter type");
      return InvalidHandle;
    }
    ParameterTypes.push_back(Type);
  }
  auto TargetExt = llvm::TargetExtType::getOrError(Module->getContext(), Name,
                                                   ParameterTypes, Integers);
  if (!TargetExt) {
    P->setError(llvm::toString(TargetExt.takeError()));
    return InvalidHandle;
  }
  return P->Store.addType(*TargetExt);
}

TypeKind Builder::typeKind(Handle TypeHandle) const {
  llvm::Type *Type = P->Store.type(TypeHandle);
  if (!Type)
    return TypeKind::Other;
  switch (Type->getTypeID()) {
  case llvm::Type::VoidTyID:
    return TypeKind::Void;
  case llvm::Type::IntegerTyID:
    return TypeKind::Integer;
  case llvm::Type::HalfTyID:
  case llvm::Type::BFloatTyID:
  case llvm::Type::FloatTyID:
  case llvm::Type::DoubleTyID:
  case llvm::Type::X86_FP80TyID:
  case llvm::Type::FP128TyID:
  case llvm::Type::PPC_FP128TyID:
    return TypeKind::Float;
  case llvm::Type::PointerTyID:
    return TypeKind::Pointer;
  case llvm::Type::ArrayTyID:
    return TypeKind::Array;
  case llvm::Type::FixedVectorTyID:
    return TypeKind::Vector;
  case llvm::Type::ScalableVectorTyID:
    return TypeKind::ScalableVector;
  case llvm::Type::StructTyID:
    return TypeKind::Struct;
  case llvm::Type::FunctionTyID:
    return TypeKind::Function;
  case llvm::Type::LabelTyID:
    return TypeKind::Label;
  case llvm::Type::TokenTyID:
    return TypeKind::Token;
  case llvm::Type::MetadataTyID:
    return TypeKind::Metadata;
  case llvm::Type::X86_AMXTyID:
    return TypeKind::X86AMX;
  case llvm::Type::TargetExtTyID:
    return TypeKind::TargetExt;
  case llvm::Type::ByteTyID:
    return TypeKind::Byte;
  default:
    return TypeKind::Other;
  }
}

uint64_t Builder::typeSize(Handle TypeHandle) const {
  llvm::Type *Type = P->Store.type(TypeHandle);
  if (!Type || !Type->isSized() || !Module)
    return 0;
  return Module->getDataLayout().getTypeAllocSize(Type);
}

uint32_t Builder::typeAlign(Handle TypeHandle) const {
  llvm::Type *Type = P->Store.type(TypeHandle);
  if (!Type || !Type->isSized() || !Module)
    return 1;
  return Module->getDataLayout().getABITypeAlign(Type).value();
}

unsigned Builder::structFieldCount(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(TypeHandle));
  return Type ? Type->getNumElements() : 0;
}

Handle Builder::structField(Handle TypeHandle, unsigned Index) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(TypeHandle));
  if (!Type || Index >= Type->getNumElements())
    return InvalidHandle;
  return P->Store.addType(Type->getElementType(Index));
}

uint64_t Builder::arrayLength(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::ArrayType>(P->Store.type(TypeHandle));
  return Type ? Type->getNumElements() : 0;
}

Handle Builder::arrayElement(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::ArrayType>(P->Store.type(TypeHandle));
  if (!Type)
    return InvalidHandle;
  return P->Store.addType(Type->getElementType());
}

Handle Builder::functionReturn(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(TypeHandle));
  if (!Type)
    return InvalidHandle;
  return P->Store.addType(Type->getReturnType());
}

unsigned Builder::functionParameterCount(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(TypeHandle));
  return Type ? Type->getNumParams() : 0;
}

Handle Builder::functionParameter(Handle TypeHandle, unsigned Index) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(TypeHandle));
  if (!Type || Index >= Type->getNumParams())
    return InvalidHandle;
  return P->Store.addType(Type->getParamType(Index));
}

bool Builder::isFunctionVarArg(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(TypeHandle));
  return Type && Type->isVarArg();
}

llvm::StringRef Builder::typeName(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(TypeHandle));
  return Type && Type->hasName() ? Type->getName() : llvm::StringRef();
}

bool Builder::structIsPacked(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(TypeHandle));
  return Type && Type->isPacked();
}

bool Builder::structIsOpaque(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::StructType>(P->Store.type(TypeHandle));
  return Type && Type->isOpaque();
}

bool Builder::vectorIsScalable(Handle TypeHandle) const {
  auto *Type =
      llvm::dyn_cast_or_null<llvm::VectorType>(P->Store.type(TypeHandle));
  return Type && Type->getElementCount().isScalable();
}

} // namespace pllvm::builder
