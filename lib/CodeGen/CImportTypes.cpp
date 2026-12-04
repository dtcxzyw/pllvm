// SPDX-License-Identifier: Apache-2.0
#include "CImportInternal.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/Type.h"
#include "clang/Basic/TargetInfo.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/MathExtras.h"

#include <algorithm>
#include <optional>

namespace pllvm::codegen {

void setQualifiedName(llvm::SmallVectorImpl<char> &Out,
                      llvm::StringRef NameSpace, llvm::StringRef Name,
                      bool AlwaysSeparate) {
  Out.clear();
  Out.append(NameSpace.begin(), NameSpace.end());
  if (AlwaysSeparate || !NameSpace.empty())
    Out.push_back('.');
  Out.append(Name.begin(), Name.end());
}

uint64_t CImporter::Impl::getTypeSize(semir::TypeId Type) const {
  return semir::getTypeSize(Module, Type, PointerWidth);
}

const llvm::DataLayout &CImporter::Impl::dataLayout() {
  if (!TargetDataLayout)
    TargetDataLayout.emplace(AST->getTargetInfo().getDataLayoutString());
  return *TargetDataLayout;
}

void CImporter::Impl::makeStorageFields(
    uint64_t Size, uint64_t Align,
    llvm::SmallVectorImpl<semir::TypeId> &Fields) {
  if (Size == 0)
    Size = 1;
  semir::TypeId Byte = Module.Types.addInteger(8);
  Fields.push_back(Module.Types.addArray(Byte, Size));
  if (Align <= 1 || (Align & (Align - 1)) != 0)
    return;
  semir::TypeId Unit;
  if (Align <= 16) {
    Unit = Module.Types.addInteger(static_cast<unsigned>(Align * 8));
  } else {
    // Integer types stop at 128 bits; a vector of bytes gives the data layout
    // a zero-length field with an alignment above 16 bytes. LLVM vectors are
    // limited to 2^23 elements.
    if (Align > (1u << 23))
      return;
    Unit = Module.Types.addVector(Byte, static_cast<unsigned>(Align), false);
  }
  Fields.push_back(Module.Types.addArray(Unit, 0));
}

semir::TypeId CImporter::Impl::convertLLVMType(llvm::Type *Type) {
  if (Type->isVoidTy())
    return Module.VoidType;
  if (auto *Int = llvm::dyn_cast<llvm::IntegerType>(Type))
    return Module.Types.addInteger(Int->getBitWidth());
  if (Type->isHalfTy())
    return Module.Types.addFloat(semir::FloatKind::Half);
  if (Type->isBFloatTy())
    return Module.Types.addFloat(semir::FloatKind::BFloat);
  if (Type->isFloatTy())
    return Module.Types.addFloat(semir::FloatKind::Float);
  if (Type->isDoubleTy())
    return Module.Types.addFloat(semir::FloatKind::Double);
  if (Type->isX86_FP80Ty())
    return Module.Types.addFloat(semir::FloatKind::X86_FP80);
  if (Type->isFP128Ty())
    return Module.Types.addFloat(semir::FloatKind::FP128);
  if (Type->isPPC_FP128Ty())
    return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
  if (Type->isPointerTy())
    return Module.Types.addPointer(0);
  if (auto *Array = llvm::dyn_cast<llvm::ArrayType>(Type))
    return Module.Types.addArray(convertLLVMType(Array->getElementType()),
                                 Array->getNumElements());
  if (auto *Vector = llvm::dyn_cast<llvm::VectorType>(Type)) {
    llvm::ElementCount Count = Vector->getElementCount();
    return Module.Types.addVector(convertLLVMType(Vector->getElementType()),
                                  Count.getKnownMinValue(), Count.isScalable());
  }
  if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Type)) {
    llvm::SmallVector<semir::TypeId, 8> Fields;
    Fields.reserve(Struct->getNumElements());
    for (llvm::Type *Element : Struct->elements())
      Fields.push_back(convertLLVMType(Element));
    return Module.Types.addStruct(Fields, Struct->isPacked(), semir::NameId());
  }
  return semir::TypeId();
}

semir::TypeId CImporter::Impl::getRecordType(clang::RecordDecl *Decl) {
  llvm::StringMap<semir::TypeId> &ByNamespace = RecordTypes[Decl];
  auto [Existing, Inserted] = ByNamespace.try_emplace(CRecordNamespace);
  if (!Inserted)
    return Existing->second;
  llvm::StringRef Name = Decl->getName();
  llvm::SmallString<64> Qualified;
  semir::NameId QualifiedName;
  if (!Name.empty()) {
    setQualifiedName(Qualified, CRecordNamespace, Name,
                     /*AlwaysSeparate=*/true);
    QualifiedName = Module.Names.add(Qualified);
  }
  semir::TypeId Type = Module.Types.addNamedStruct(QualifiedName);
  Existing->second = Type;
  if (!Name.empty())
    Hooks.addNamedType(Qualified, Type);
  return Type;
}

semir::TypeId CImporter::Impl::getEnumType(clang::EnumDecl *Decl) {
  llvm::StringMap<semir::TypeId> &ByNamespace = EnumTypes[Decl];
  auto [Existing, Inserted] = ByNamespace.try_emplace(CRecordNamespace);
  if (!Inserted)
    return Existing->second;
  clang::QualType Underlying = Decl->getIntegerType();
  semir::TypeId Type = Underlying.isNull() ? Module.Types.addInteger(32)
                                           : convertCType(Underlying);
  Existing->second = Type;
  llvm::StringRef Name = Decl->getName();
  if (!Name.empty()) {
    llvm::SmallString<64> Qualified;
    setQualifiedName(Qualified, CRecordNamespace, Name,
                     /*AlwaysSeparate=*/true);
    Hooks.addNamedType(Qualified, Type);
  }
  return Type;
}

void CImporter::Impl::fillRecordType(clang::RecordDecl *Decl,
                                     semir::TypeId Type) {
  if (!Decl->isCompleteDefinition() || !FilledRecords.insert(Decl).second)
    return;
  CRecordLayout Layout = buildCRecordLayout(Decl);
  Module.Types.setStructBody(Type, Layout.Fields, Layout.Packed,
                             Layout.FieldNames);
  Module.Types.setStructOpaque(Type, false);
}

semir::TypeId CImporter::Impl::convertCType(clang::QualType Type) {
  Type = Type.getCanonicalType();
  if (Type.isNull()) {
    UnsupportedCType = true;
    return Module.Types.addInteger(32);
  }
  if (Type->isVoidType())
    return Module.VoidType;
  if (Type->isBooleanType())
    return Module.Types.addInteger(1);
  // Atomic types have the same representation and ABI as their value type.
  if (auto *Atomic = Type->getAs<clang::AtomicType>())
    return convertCType(Atomic->getValueType());
  // C complex values are two adjacent real components. Clang's ABI
  // classification still sees the original C type, so an anonymous struct
  // keeps the logical size and alignment without losing ABI information.
  if (auto *Complex = Type->getAs<clang::ComplexType>()) {
    semir::TypeId Element = convertCType(Complex->getElementType());
    if (UnsupportedCType)
      return Element;
    return Module.Types.addStruct({Element, Element}, false, semir::NameId());
  }
  if (Type->isIntegerType()) {
    if (Type->isEnumeralType()) {
      auto *Enum = llvm::cast<clang::EnumType>(Type)->getDecl();
      return getEnumType(Enum);
    }
    unsigned Width = AST->getIntWidth(Type);
    if (Width == 0)
      Width = static_cast<unsigned>(
          AST->getTypeSizeInChars(Type).getQuantity() * 8);
    return Module.Types.addInteger(Width);
  }
  if (Type->isRealFloatingType()) {
    const llvm::fltSemantics *Semantics = nullptr;
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Half) ||
        Type->isSpecificBuiltinType(clang::BuiltinType::Float16))
      return Module.Types.addFloat(semir::FloatKind::Half);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::BFloat16))
      return Module.Types.addFloat(semir::FloatKind::BFloat);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Float))
      return Module.Types.addFloat(semir::FloatKind::Float);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Double))
      return Module.Types.addFloat(semir::FloatKind::Double);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::Float128))
      return Module.Types.addFloat(semir::FloatKind::FP128);
    if (Type->isSpecificBuiltinType(clang::BuiltinType::LongDouble))
      Semantics = &AST->getTargetInfo().getLongDoubleFormat();
    else if (Type->isSpecificBuiltinType(clang::BuiltinType::Ibm128))
      Semantics = &AST->getTargetInfo().getIbm128Format();
    if (Semantics == &llvm::APFloat::x87DoubleExtended())
      return Module.Types.addFloat(semir::FloatKind::X86_FP80);
    if (Semantics == &llvm::APFloat::IEEEquad())
      return Module.Types.addFloat(semir::FloatKind::FP128);
    if (Semantics == &llvm::APFloat::PPCDoubleDouble())
      return Module.Types.addFloat(semir::FloatKind::PPC_FP128);
    return Module.Types.addFloat(
        Type->isSpecificBuiltinType(clang::BuiltinType::LongDouble)
            ? semir::FloatKind::Double
            : semir::FloatKind::Float);
  }
  if (Type->isPointerType() || Type->isBlockPointerType() ||
      Type->isMemberPointerType() || Type->isObjCObjectPointerType())
    return Module.Types.addPointer(0);
  if (auto *Record = Type->getAs<clang::RecordType>()) {
    clang::RecordDecl *Decl = Record->getDecl();
    if (Decl->getName().empty()) {
      CRecordLayout Layout = buildCRecordLayout(Decl);
      return Module.Types.addStruct(Layout.Fields, Layout.Packed,
                                    semir::NameId());
    }
    semir::TypeId Named = getRecordType(Decl);
    fillRecordType(Decl, Named);
    return Named;
  }
  if (auto *Enum = Type->getAs<clang::EnumType>())
    return getEnumType(Enum->getDecl());
  if (auto *Array = Type->getAsArrayTypeUnsafe()) {
    if (auto *Constant = llvm::dyn_cast<clang::ConstantArrayType>(Array))
      return Module.Types.addArray(convertCType(Constant->getElementType()),
                                   Constant->getSize().getZExtValue());
    return Module.Types.addPointer(0);
  }
  if (auto *Vector = Type->getAs<clang::VectorType>()) {
    return Module.Types.addVector(convertCType(Vector->getElementType()),
                                  Vector->getNumElements(), false);
  }
  if (auto *Function = Type->getAs<clang::FunctionProtoType>()) {
    llvm::SmallVector<semir::TypeId, 8> Params;
    Params.reserve(Function->getNumParams());
    for (clang::QualType Param : Function->getParamTypes())
      Params.push_back(convertCType(Param));
    return Module.Types.addFunction(convertCType(Function->getReturnType()),
                                    Params, Function->isVariadic());
  }
  if (auto *Function = Type->getAs<clang::FunctionNoProtoType>())
    return Module.Types.addFunction(convertCType(Function->getReturnType()), {},
                                    true);
  UnsupportedCType = true;
  return Module.Types.addInteger(32);
}

CImporter::Impl::CRecordLayout
CImporter::Impl::buildCRecordLayout(clang::RecordDecl *Decl) {
  CRecordLayout Layout;
  const clang::ASTRecordLayout &RecordLayout =
      AST->getASTRecordLayout(Decl->getDefinition());
  uint64_t Size = RecordLayout.getSize().getQuantity();
  uint64_t Align = RecordLayout.getAlignment().getQuantity();
  struct Field {
    semir::TypeId Type;
    semir::NameId Name;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    uint64_t Align = 1;
    bool BitField = false;
  };
  llvm::SmallVector<Field, 8> Fields;
  Fields.reserve(Decl->getNumFields());
  bool Unsupported = false;
  for (clang::FieldDecl *FieldDecl : Decl->fields()) {
    clang::QualType FieldType = FieldDecl->getType();
    Field Field;
    UnsupportedCType = false;
    Field.Type = convertCType(FieldType);
    Unsupported |= UnsupportedCType;
    if (!FieldDecl->getName().empty())
      Field.Name = Module.Names.add(FieldDecl->getName());
    Field.Size = AST->getTypeSizeInChars(FieldType).getQuantity();
    Field.Align = AST->getTypeAlignInChars(FieldType).getQuantity();
    Field.Offset = RecordLayout.getFieldOffset(FieldDecl->getFieldIndex()) / 8;
    Field.BitField = FieldDecl->isBitField();
    Fields.push_back(Field);
  }
  bool IsUnion = Decl->isUnion();
  bool HasBitField = false;
  bool HasFlexible = false;
  for (const Field &Field : Fields) {
    HasBitField |= Field.BitField;
    if (Field.Size == 0)
      HasFlexible = true;
  }
  if (Unsupported || IsUnion || HasBitField || Fields.empty() || Size == 0 ||
      HasFlexible) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    // The record itself is representable: its bytes and alignment are kept.
    UnsupportedCType = false;
    return Layout;
  }

  uint64_t PackedOffset = 0;
  uint64_t NaturalOffset = 0;
  uint64_t MaxAlign = 1;
  bool PackedMatches = true;
  bool NaturalMatches = true;
  uint64_t PackedSize = 0;
  uint64_t NaturalSize = 0;
  for (const Field &Field : Fields) {
    PackedMatches &= Field.Offset == PackedOffset;
    NaturalOffset =
        llvm::alignTo(NaturalOffset, std::max<uint64_t>(Field.Align, 1));
    NaturalMatches &= Field.Offset == NaturalOffset;
    PackedOffset += Field.Size;
    NaturalOffset += Field.Size;
    PackedSize = PackedOffset;
    NaturalSize = NaturalOffset;
    MaxAlign = std::max(MaxAlign, Field.Align);
  }
  NaturalSize = llvm::alignTo(NaturalSize, MaxAlign);
  if (PackedMatches && Size == PackedSize && Align == 1) {
    Layout.Packed = true;
  } else if (!(NaturalMatches && Size == NaturalSize && Align == MaxAlign)) {
    makeStorageFields(Size, Align, Layout.Fields);
    Layout.Packed = false;
    UnsupportedCType = false;
    return Layout;
  }
  Layout.Fields.reserve(Fields.size());
  Layout.FieldNames.reserve(Fields.size());
  for (const Field &Field : Fields) {
    Layout.Fields.push_back(Field.Type);
    Layout.FieldNames.push_back(Field.Name);
  }
  UnsupportedCType = false;
  return Layout;
}

} // namespace pllvm::codegen
