// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_LAYOUT_H
#define PLLVM_META_LAYOUT_H

#include "pllvm/SemIR/SemIR.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <vector>

namespace pllvm::meta {

/// Layout description for a type spelled in meta code. Layouts are complete
/// only when the type was written as an explicit aggregate; named types have
/// no layout information available to the meta engines.
struct MetaType {
  enum class Kind { Integer, Float, Void, Aggregate } Kind = Kind::Integer;
  unsigned Bits = 64;
  semir::FloatKind FloatKind = semir::FloatKind::Double;
  bool Complete = false;
  bool Packed = false;
  uint64_t ArrayCount = 0;
  std::vector<MetaType> Elements;

  bool isInteger() const { return Kind == Kind::Integer; }
  bool isFloat() const { return Kind == Kind::Float; }
  bool isVoid() const { return Kind == Kind::Void; }
  bool isAggregate() const { return Kind == Kind::Aggregate; }
};

inline uint64_t alignTo(uint64_t Value, uint64_t Alignment) {
  return (Value + Alignment - 1) / Alignment * Alignment;
}

inline std::optional<uint64_t> typeAlign(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return 1;
  case MetaType::Kind::Integer: {
    uint64_t Size = (Type.Bits + 7) / 8;
    uint64_t Alignment = 1;
    while (Alignment < Size)
      Alignment <<= 1;
    return Alignment;
  }
  case MetaType::Kind::Float:
    switch (Type.FloatKind) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return std::nullopt;
  case MetaType::Kind::Aggregate:
    if (!Type.Complete)
      return std::nullopt;
    if (Type.Packed)
      return 1;
    if (Type.ArrayCount != 0 && Type.Elements.size() == 1)
      return typeAlign(Type.Elements[0]);
    {
      uint64_t Alignment = 1;
      for (const MetaType &Element : Type.Elements) {
        auto ElementAlign = typeAlign(Element);
        if (!ElementAlign)
          return std::nullopt;
        Alignment = std::max(Alignment, *ElementAlign);
      }
      return Alignment;
    }
  }
  return std::nullopt;
}

inline std::optional<uint64_t> typeSize(const MetaType &Type) {
  switch (Type.Kind) {
  case MetaType::Kind::Void:
    return 0;
  case MetaType::Kind::Integer:
    return (Type.Bits + 7) / 8;
  case MetaType::Kind::Float:
    switch (Type.FloatKind) {
    case semir::FloatKind::Half:
    case semir::FloatKind::BFloat:
      return 2;
    case semir::FloatKind::Float:
      return 4;
    case semir::FloatKind::Double:
      return 8;
    case semir::FloatKind::X86_FP80:
    case semir::FloatKind::FP128:
    case semir::FloatKind::PPC_FP128:
      return 16;
    }
    return std::nullopt;
  case MetaType::Kind::Aggregate:
    if (!Type.Complete)
      return std::nullopt;
    if (Type.ArrayCount != 0 && Type.Elements.size() == 1) {
      auto ElementSize = typeSize(Type.Elements[0]);
      auto ElementAlign = typeAlign(Type.Elements[0]);
      if (!ElementSize || !ElementAlign)
        return std::nullopt;
      return Type.ArrayCount * alignTo(*ElementSize, *ElementAlign);
    }
    {
      uint64_t Size = 0;
      for (const MetaType &Element : Type.Elements) {
        auto ElementSize = typeSize(Element);
        auto ElementAlign = typeAlign(Element);
        if (!ElementSize || !ElementAlign)
          return std::nullopt;
        if (!Type.Packed)
          Size = alignTo(Size, *ElementAlign);
        Size += *ElementSize;
      }
      if (!Type.Packed) {
        auto Alignment = typeAlign(Type);
        if (!Alignment)
          return std::nullopt;
        Size = alignTo(Size, *Alignment);
      }
      return Size;
    }
  }
  return std::nullopt;
}

/// Returns the byte offset of field \p Index in \p Type, including padding for
/// unpacked structures.
inline std::optional<uint64_t> structFieldOffset(const MetaType &Type,
                                                 uint64_t Index) {
  if (Type.Kind != MetaType::Kind::Aggregate || !Type.Complete ||
      Index >= Type.Elements.size())
    return std::nullopt;
  uint64_t Offset = 0;
  for (uint64_t Field = 0; Field != Index; ++Field) {
    auto Size = typeSize(Type.Elements[Field]);
    auto Alignment = typeAlign(Type.Elements[Field]);
    if (!Size || !Alignment)
      return std::nullopt;
    if (!Type.Packed)
      Offset = alignTo(Offset, *Alignment);
    Offset += *Size;
  }
  if (!Type.Packed) {
    auto Alignment = typeAlign(Type.Elements[Index]);
    if (!Alignment)
      return std::nullopt;
    Offset = alignTo(Offset, *Alignment);
  }
  return Offset;
}

} // namespace pllvm::meta

#endif // PLLVM_META_LAYOUT_H
