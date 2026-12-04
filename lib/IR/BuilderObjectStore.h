// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_IR_BUILDEROBJECTSTORE_H
#define PLLVM_LIB_IR_BUILDEROBJECTSTORE_H

#include "pllvm/IR/Builder.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Type.h"

namespace pllvm::builder {

constexpr uint32_t kindOf(Handle Handle) {
  return static_cast<uint32_t>(Handle >> 32);
}

constexpr uint32_t slotOf(Handle Handle) {
  return static_cast<uint32_t>(Handle & 0xffffffffu) - 1;
}

inline Handle makeHandle(ObjectKind Kind, uint32_t Index) {
  return (static_cast<uint64_t>(Kind) << 32) | (Index + 1);
}

/// Owns every object reachable through a builder handle. The store assigns
/// dense slots per object family and resolves encoded handles back to the
/// objects. Erased objects leave null slots so that existing handles cannot
/// alias objects created later.
class ObjectStore {
public:
  template <typename T>
  static T *lookup(const llvm::SmallVectorImpl<T *> &Objects, Handle Handle,
                   ObjectKind Kind) {
    if (Handle == InvalidHandle ||
        kindOf(Handle) != static_cast<uint32_t>(Kind))
      return nullptr;
    uint32_t Index = slotOf(Handle);
    if (Index >= Objects.size())
      return nullptr;
    return Objects[Index];
  }

  llvm::Type *type(Handle Handle) const {
    return lookup(Types, Handle, ObjectKind::Type);
  }
  llvm::Function *function(Handle Handle) const {
    return lookup(Functions, Handle, ObjectKind::Function);
  }
  llvm::GlobalVariable *global(Handle Handle) const {
    return lookup(Globals, Handle, ObjectKind::Global);
  }
  llvm::BasicBlock *block(Handle Handle) const {
    return lookup(Blocks, Handle, ObjectKind::Block);
  }
  llvm::NamedMDNode *namedMetadata(Handle Handle) const {
    return lookup(NamedMetadata, Handle, ObjectKind::NamedMetadata);
  }

  /// Resolves values as well as the object families that are also LLVM values.
  llvm::Value *value(Handle Handle) const {
    llvm::Value *Value = lookup(Values, Handle, ObjectKind::Value);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Function))
      Value = function(Handle);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Block))
      Value = block(Handle);
    if (!Value && kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Global))
      Value = global(Handle);
    return Value;
  }

  bool hasAttribute(Handle Handle) const {
    return kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Attribute) &&
           slotOf(Handle) < Attributes.size();
  }
  llvm::Attribute attribute(Handle Handle) const {
    if (!hasAttribute(Handle))
      return {};
    return Attributes[slotOf(Handle)];
  }

  bool hasMetadata(Handle Handle) const {
    return kindOf(Handle) == static_cast<uint32_t>(ObjectKind::Metadata) &&
           slotOf(Handle) < Metadata.size();
  }
  llvm::Metadata *metadata(Handle Handle) const {
    if (!hasMetadata(Handle))
      return nullptr;
    return Metadata[slotOf(Handle)];
  }

  Handle addType(llvm::Type *Value) {
    Types.push_back(Value);
    return makeHandle(ObjectKind::Type, Types.size() - 1);
  }
  Handle addFunction(llvm::Function *Value) {
    Functions.push_back(Value);
    return makeHandle(ObjectKind::Function, Functions.size() - 1);
  }
  Handle addGlobal(llvm::GlobalVariable *Value) {
    Globals.push_back(Value);
    return makeHandle(ObjectKind::Global, Globals.size() - 1);
  }
  Handle addBlock(llvm::BasicBlock *Value) {
    Blocks.push_back(Value);
    return makeHandle(ObjectKind::Block, Blocks.size() - 1);
  }
  Handle addValue(llvm::Value *Value) {
    if (!Value)
      return InvalidHandle;
    Values.push_back(Value);
    return makeHandle(ObjectKind::Value, Values.size() - 1);
  }
  Handle addAttribute(llvm::Attribute Value) {
    Attributes.push_back(Value);
    return makeHandle(ObjectKind::Attribute, Attributes.size() - 1);
  }
  Handle addNamedMetadata(llvm::NamedMDNode *Value) {
    NamedMetadata.push_back(Value);
    return makeHandle(ObjectKind::NamedMetadata, NamedMetadata.size() - 1);
  }

  /// Appends a slot for `Value` without checking whether the node is already
  /// present.
  Handle pushMetadata(llvm::Metadata *Value) {
    Metadata.push_back(Value);
    MetadataSlots.try_emplace(Value, Metadata.size() - 1);
    return makeHandle(ObjectKind::Metadata, Metadata.size() - 1);
  }

  /// Returns the handle of the first slot that already holds `Value`, or
  /// appends a new slot.
  Handle addMetadata(llvm::Metadata *Value) {
    if (!Value)
      return InvalidHandle;
    auto Inserted = MetadataSlots.try_emplace(Value, Metadata.size());
    if (Inserted.second)
      Metadata.push_back(Value);
    return makeHandle(ObjectKind::Metadata, Inserted.first->second);
  }

  /// Invalidates `Handle` and makes the first remaining slot for the same node
  /// authoritative again.
  void eraseMetadataSlot(Handle Handle) {
    llvm::Metadata *Value = Metadata[slotOf(Handle)];
    Metadata[slotOf(Handle)] = nullptr;
    MetadataSlots.erase(Value);
    for (size_t I = 0; I != Metadata.size(); ++I)
      if (Metadata[I] == Value) {
        MetadataSlots[Value] = I;
        break;
      }
  }

  bool isValid(Handle Handle) const {
    switch (static_cast<ObjectKind>(kindOf(Handle))) {
    case ObjectKind::Module:
      return slotOf(Handle) == 0;
    case ObjectKind::Type:
      return slotOf(Handle) < Types.size();
    case ObjectKind::Function:
      return slotOf(Handle) < Functions.size() &&
             Functions[slotOf(Handle)] != nullptr;
    case ObjectKind::Global:
      return slotOf(Handle) < Globals.size() &&
             Globals[slotOf(Handle)] != nullptr;
    case ObjectKind::Block:
      return slotOf(Handle) < Blocks.size() &&
             Blocks[slotOf(Handle)] != nullptr;
    case ObjectKind::Value:
      return slotOf(Handle) < Values.size() &&
             Values[slotOf(Handle)] != nullptr;
    case ObjectKind::Attribute:
      return slotOf(Handle) < Attributes.size();
    case ObjectKind::Metadata:
      return slotOf(Handle) < Metadata.size() &&
             Metadata[slotOf(Handle)] != nullptr;
    case ObjectKind::NamedMetadata:
      return slotOf(Handle) < NamedMetadata.size() &&
             NamedMetadata[slotOf(Handle)] != nullptr;
    }
    return false;
  }

  llvm::MutableArrayRef<llvm::Type *> types() { return Types; }
  llvm::MutableArrayRef<llvm::Function *> functions() { return Functions; }
  llvm::MutableArrayRef<llvm::GlobalVariable *> globals() { return Globals; }
  llvm::MutableArrayRef<llvm::BasicBlock *> blocks() { return Blocks; }
  llvm::MutableArrayRef<llvm::Value *> values() { return Values; }
  llvm::MutableArrayRef<llvm::Attribute> attributes() { return Attributes; }
  llvm::MutableArrayRef<llvm::Metadata *> metadataNodes() { return Metadata; }
  llvm::MutableArrayRef<llvm::NamedMDNode *> namedMetadataNodes() {
    return NamedMetadata;
  }

private:
  llvm::SmallVector<llvm::Type *, 0> Types;
  llvm::SmallVector<llvm::Function *, 0> Functions;
  llvm::SmallVector<llvm::GlobalVariable *, 0> Globals;
  llvm::SmallVector<llvm::BasicBlock *, 0> Blocks;
  llvm::SmallVector<llvm::Value *, 0> Values;
  llvm::SmallVector<llvm::Attribute, 0> Attributes;
  llvm::SmallVector<llvm::Metadata *, 0> Metadata;
  llvm::SmallVector<llvm::NamedMDNode *, 0> NamedMetadata;

  /// Slot of the first appearance of every metadata node. Lookups by pointer
  /// would otherwise scan the whole table, which is quadratic for clients that
  /// build many debug-info nodes.
  llvm::DenseMap<llvm::Metadata *, uint32_t> MetadataSlots;
};

} // namespace pllvm::builder

#endif // PLLVM_LIB_IR_BUILDEROBJECTSTORE_H
