// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_LAYOUT_H
#define PLLVM_META_LAYOUT_H

#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/TypeSize.h"

#include <cstdint>
#include <optional>
#include <vector>

namespace pllvm::meta {

/// Type description for a type spelled in meta code. Aggregate layouts are
/// complete only when the type was written explicitly; named types carry no
/// layout information here.
struct MetaType {
  enum class Kind { Integer, Float, Void, Pointer, Aggregate };
  Kind Kind = Kind::Integer;
  unsigned Bits = 64;
  semir::FloatKind FloatKind = semir::FloatKind::Double;
  unsigned AddressSpace = 0;
  bool Complete = false;
  bool Packed = false;
  bool IsArray = false;
  bool IsVector = false;
  uint64_t ArrayCount = 0;
  std::vector<MetaType> Elements;

  bool isInteger() const { return Kind == Kind::Integer; }
  bool isFloat() const { return Kind == Kind::Float; }
  bool isVoid() const { return Kind == Kind::Void; }
  bool isPointer() const { return Kind == Kind::Pointer; }
  bool isAggregate() const { return Kind == Kind::Aggregate; }
};

/// Computes type sizes and alignments with the compile target's DataLayout.
/// The LLVM types built here are only used for layout queries, so they live in
/// a private context and never cross into the module being compiled.
class MetaLayout {
public:
  explicit MetaLayout(llvm::StringRef Description) : Layout(Description) {}

  std::optional<uint64_t> typeSize(const MetaType &Type);
  std::optional<uint64_t> typeAlign(const MetaType &Type);
  std::optional<uint64_t> structFieldOffset(const MetaType &Type,
                                            uint64_t Index);

private:
  llvm::Type *toType(const MetaType &Type);

  llvm::LLVMContext Context;
  llvm::DataLayout Layout;
};

inline llvm::Type *MetaLayout::toType(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return llvm::Type::getVoidTy(Context);
  case MetaType::Kind::Pointer:
    return llvm::PointerType::get(Context, Type.AddressSpace);
  case MetaType::Kind::Integer:
    return llvm::IntegerType::get(Context, Type.Bits ? Type.Bits : 1);
  case MetaType::Kind::Float:
    switch (Type.FloatKind) {
    case semir::FloatKind::Half:
      return llvm::Type::getHalfTy(Context);
    case semir::FloatKind::BFloat:
      return llvm::Type::getBFloatTy(Context);
    case semir::FloatKind::Float:
      return llvm::Type::getFloatTy(Context);
    case semir::FloatKind::Double:
      return llvm::Type::getDoubleTy(Context);
    case semir::FloatKind::X86_FP80:
      return llvm::Type::getX86_FP80Ty(Context);
    case semir::FloatKind::FP128:
      return llvm::Type::getFP128Ty(Context);
    case semir::FloatKind::PPC_FP128:
      return llvm::Type::getPPC_FP128Ty(Context);
    }
    llvm_unreachable("unknown meta floating-point kind");
  case MetaType::Kind::Aggregate:
    if (!Type.Complete)
      return nullptr;
    if (Type.IsArray || Type.IsVector) {
      if (Type.Elements.size() != 1)
        return nullptr;
      llvm::Type *Element = toType(Type.Elements[0]);
      if (!Element)
        return nullptr;
      if (Type.IsVector) {
        if (Type.ArrayCount == 0)
          return nullptr;
        return llvm::FixedVectorType::get(Element, Type.ArrayCount);
      }
      return llvm::ArrayType::get(Element, Type.ArrayCount);
    }
    {
      llvm::SmallVector<llvm::Type *, 4> Elements;
      for (const MetaType &Element : Type.Elements) {
        llvm::Type *ElementType = toType(Element);
        if (!ElementType)
          return nullptr;
        Elements.push_back(ElementType);
      }
      return llvm::StructType::get(Context, Elements, Type.Packed);
    }
  }
  llvm_unreachable("unknown meta type kind");
}

inline std::optional<uint64_t> MetaLayout::typeSize(const MetaType &Type) {
  if (Type.Kind == MetaType::Kind::Void)
    return 0;
  llvm::Type *LlvmType = toType(Type);
  if (!LlvmType)
    return std::nullopt;
  llvm::TypeSize Size = Layout.getTypeAllocSize(LlvmType);
  if (Size.isScalable())
    return std::nullopt;
  return Size.getFixedValue();
}

inline std::optional<uint64_t> MetaLayout::typeAlign(const MetaType &Type) {
  if (Type.Kind == MetaType::Kind::Void)
    return 1;
  llvm::Type *LlvmType = toType(Type);
  if (!LlvmType)
    return std::nullopt;
  return Layout.getABITypeAlign(LlvmType).value();
}

inline std::optional<uint64_t>
MetaLayout::structFieldOffset(const MetaType &Type, uint64_t Index) {
  if (Type.Kind != MetaType::Kind::Aggregate || !Type.Complete ||
      Type.IsArray || Type.IsVector)
    return std::nullopt;
  auto *Struct = llvm::dyn_cast_or_null<llvm::StructType>(toType(Type));
  if (!Struct || Index >= Struct->getNumElements())
    return std::nullopt;
  return Layout.getStructLayout(Struct)->getElementOffset(Index);
}

} // namespace pllvm::meta

#endif // PLLVM_META_LAYOUT_H
