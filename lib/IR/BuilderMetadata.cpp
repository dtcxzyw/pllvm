// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"

using namespace llvm;

namespace pllvm::builder {

Handle Builder::metadataString(StringRef Text) {
  return P->Store.pushMetadata(MDString::get(Module->getContext(), Text));
}

Handle Builder::metadataInteger(uint32_t Value) {
  llvm::Metadata *Metadata = ConstantAsMetadata::get(
      ConstantInt::get(llvm::Type::getInt32Ty(Module->getContext()), Value));
  return P->Store.pushMetadata(Metadata);
}

StringRef Builder::metadataKind(Handle MetadataHandle) const {
  auto *Metadata = P->Store.metadata(MetadataHandle);
  if (!Metadata)
    return {};
  if (isa<DIFile>(Metadata))
    return "di_file";
  if (isa<DICompileUnit>(Metadata))
    return "di_compile_unit";
  if (isa<DISubroutineType>(Metadata))
    return "di_subroutine_type";
  if (isa<DISubprogram>(Metadata))
    return "di_subprogram";
  if (isa<DICompositeType>(Metadata))
    return "di_composite_type";
  if (isa<DIBasicType>(Metadata))
    return "di_basic_type";
  if (isa<DIDerivedType>(Metadata))
    return "di_derived_type";
  if (isa<DILocalVariable>(Metadata))
    return "di_local_variable";
  if (isa<DILexicalBlock>(Metadata))
    return "di_lexical_block";
  if (isa<DILocation>(Metadata))
    return "di_location";
  if (isa<DIType>(Metadata))
    return "di_type";
  if (isa<DINode>(Metadata))
    return "di_node";
  if (isa<MDString>(Metadata))
    return "md_string";
  if (isa<ValueAsMetadata>(Metadata))
    return "value";
  if (isa<MDNode>(Metadata))
    return "md_node";
  return "metadata";
}

unsigned Builder::metadataOperandCount(Handle MetadataHandle) const {
  auto *Node = dyn_cast_or_null<MDNode>(P->Store.metadata(MetadataHandle));
  return Node ? Node->getNumOperands() : 0;
}

Handle Builder::metadataOperand(Handle MetadataHandle, unsigned Index) const {
  auto *Node = dyn_cast_or_null<MDNode>(P->Store.metadata(MetadataHandle));
  if (!Node || Index >= Node->getNumOperands())
    return InvalidHandle;
  return P->Store.addMetadata(Node->getOperand(Index).get());
}

StringRef Builder::metadataStringValue(Handle MetadataHandle) const {
  auto *String = dyn_cast_or_null<MDString>(P->Store.metadata(MetadataHandle));
  return String ? String->getString() : StringRef();
}

uint64_t Builder::metadataIntegerValue(Handle MetadataHandle) const {
  auto *Value =
      dyn_cast_or_null<ValueAsMetadata>(P->Store.metadata(MetadataHandle));
  auto *Integer = Value ? dyn_cast<ConstantInt>(Value->getValue()) : nullptr;
  return Integer ? Integer->getZExtValue() : 0;
}

Handle Builder::instructionMetadata(Handle InstructionHandle,
                                    StringRef Kind) const {
  auto *Instruction =
      dyn_cast_or_null<llvm::Instruction>(P->Store.value(InstructionHandle));
  if (!Instruction)
    return InvalidHandle;
  return P->Store.addMetadata(Instruction->getMetadata(Kind));
}

bool Builder::addModuleFlag(Handle Metadata, StringRef Name,
                            unsigned Behavior) {
  if (!P->Store.hasMetadata(Metadata)) {
    P->setError("invalid metadata handle");
    return false;
  }
  Module->addModuleFlag(static_cast<llvm::Module::ModFlagBehavior>(Behavior),
                        Name, P->Store.metadata(Metadata));
  return true;
}

bool Builder::eraseMetadata(Handle MetadataHandle) {
  llvm::Metadata *Metadata = P->Store.metadata(MetadataHandle);
  if (!Metadata) {
    P->setError("invalid metadata handle");
    return false;
  }
  P->Store.eraseMetadataSlot(MetadataHandle);
  return true;
}

bool Builder::eraseNamedMetadata(Handle MetadataHandle) {
  NamedMDNode *Node = P->Store.namedMetadata(MetadataHandle);
  if (!Node) {
    P->setError("invalid named metadata handle");
    return false;
  }
  P->Store.namedMetadataNodes()[slotOf(MetadataHandle)] = nullptr;
  Node->eraseFromParent();
  return true;
}

Handle Builder::metadataIntegerWidth(unsigned Bits, uint64_t Value) {
  return P->Store.pushMetadata(ConstantAsMetadata::get(ConstantInt::get(
      llvm::IntegerType::get(Module->getContext(), Bits ? Bits : 1), Value)));
}

Handle Builder::metadataNode(ArrayRef<Handle> Operands) {
  SmallVector<llvm::Metadata *, 8> Metadata;
  for (Handle Operand : Operands) {
    if (!P->Store.hasMetadata(Operand)) {
      P->setError("invalid metadata operand handle");
      return InvalidHandle;
    }
    Metadata.push_back(P->Store.metadata(Operand));
  }
  return P->Store.pushMetadata(MDNode::get(Module->getContext(), Metadata));
}

Handle Builder::metadataDistinctNode(ArrayRef<Handle> Operands) {
  SmallVector<llvm::Metadata *, 8> Values;
  for (Handle Operand : Operands) {
    llvm::Metadata *Metadata = P->Store.metadata(Operand);
    if (!Metadata) {
      P->setError("invalid metadata operand");
      return InvalidHandle;
    }
    Values.push_back(Metadata);
  }
  return P->Store.addMetadata(
      MDNode::getDistinct(Module->getContext(), Values));
}

Handle Builder::metadataFloat(double Value) {
  return P->Store.addMetadata(ConstantAsMetadata::get(
      ConstantFP::get(Module->getContext(), APFloat(Value))));
}

Handle Builder::metadataNull() {
  return P->Store.addMetadata(ConstantAsMetadata::get(ConstantPointerNull::get(
      llvm::PointerType::get(Module->getContext(), 0))));
}

Handle Builder::metadataGlobal(Handle ValueHandle) {
  llvm::Value *Value = P->Store.value(ValueHandle);
  if (!Value || !isa<llvm::GlobalValue>(Value)) {
    P->setError("metadataGlobal requires a global value");
    return InvalidHandle;
  }
  return P->Store.addMetadata(ValueAsMetadata::get(Value));
}

bool Builder::attachValueMetadata(Handle ValueHandle, StringRef Kind,
                                  Handle MetadataHandle) {
  llvm::Value *Value = P->Store.value(ValueHandle);
  auto *Metadata = P->Store.metadata(MetadataHandle);
  auto *Node = dyn_cast_or_null<MDNode>(Metadata);
  if (!Value || !Node) {
    P->setError("attachValueMetadata requires a value and an MDNode");
    return false;
  }
  if (auto *Instruction = dyn_cast<llvm::Instruction>(Value))
    Instruction->setMetadata(Kind, Node);
  else if (auto *Global = dyn_cast<GlobalObject>(Value))
    Global->setMetadata(Kind, Node);
  else {
    P->setError("attachValueMetadata requires an instruction or global value");
    return false;
  }
  return true;
}

bool Builder::attachMetadata(Handle Instruction, StringRef Kind,
                             Handle Metadata) {
  llvm::Value *Value = P->Store.value(Instruction);
  auto *Inst = dyn_cast_or_null<llvm::Instruction>(Value);
  if (!Inst || !P->Store.hasMetadata(Metadata)) {
    P->setError("invalid metadata attachment");
    return false;
  }
  auto *Node = dyn_cast<MDNode>(P->Store.metadata(Metadata));
  if (!Node) {
    P->setError("metadata attachment requires an MDNode");
    return false;
  }
  Inst->setMetadata(Kind, Node);
  return true;
}

Handle Builder::namedMetadata(StringRef Name, ArrayRef<Handle> Operands) {
  NamedMDNode *Named = Module->getOrInsertNamedMetadata(Name);
  for (Handle Operand : Operands) {
    if (!P->Store.hasMetadata(Operand)) {
      P->setError("invalid named metadata operand");
      return InvalidHandle;
    }
    auto *Node = dyn_cast<MDNode>(P->Store.metadata(Operand));
    if (!Node) {
      P->setError("named metadata requires MDNode operands");
      return InvalidHandle;
    }
    Named->addOperand(Node);
  }
  if (P->Store.namedMetadataNodes().empty() ||
      P->Store.namedMetadataNodes().back() != Named)
    P->Store.addNamedMetadata(Named);
  for (size_t I = 0; I < P->Store.namedMetadataNodes().size(); ++I)
    if (P->Store.namedMetadataNodes()[I] == Named)
      return makeHandle(ObjectKind::NamedMetadata, static_cast<uint32_t>(I));
  return InvalidHandle;
}

} // namespace pllvm::builder
