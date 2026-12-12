// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

#include <optional>

using namespace llvm;

namespace pllvm::lowering {

bool MetadataCache::lookup(uint32_t Index, llvm::Metadata *&Node) const {
  auto It = Nodes.find(Index);
  if (It == Nodes.end())
    return false;
  Node = It->second;
  return true;
}

unsigned MetadataCache::getKindID(LLVMContext &Context, uint32_t Index,
                                  StringRef Name) {
  auto It = KindIDs.find(Index);
  if (It != KindIDs.end())
    return It->second;
  unsigned ID = Context.getMDKindID(Name);
  KindIDs.try_emplace(Index, ID);
  return ID;
}

MDNode *MetadataCache::lookupTemporary(uint32_t Index) const {
  auto It = Temporaries.find(Index);
  return It == Temporaries.end() ? nullptr : It->second;
}

MDNode *MetadataCache::createTemporary(LLVMContext &Context, uint32_t Index,
                                       unsigned OperandCount) {
  SmallVector<llvm::Metadata *, 8> Placeholders(OperandCount, nullptr);
  MDNode *Placeholder = MDNode::getTemporary(Context, Placeholders).release();
  Temporaries[Index] = Placeholder;
  return Placeholder;
}

void MetadataCache::finish(uint32_t Index, llvm::Metadata *Node) {
  InProgress.erase(Index);
  Nodes[Index] = Node;
  auto Seeded = Temporaries.find(Index);
  if (Seeded != Temporaries.end()) {
    if (Node)
      Seeded->second->replaceAllUsesWith(Node);
    MDNode::deleteTemporary(Seeded->second);
    Temporaries.erase(Seeded);
  }
  if (auto *Resolved = dyn_cast_or_null<MDNode>(Node))
    if (!Resolved->isResolved())
      Unresolved.push_back(Resolved);
  if (!InProgress.empty())
    return;
  for (MDNode *Pending : Unresolved)
    if (!Pending->isResolved())
      Pending->resolveCycles();
  Unresolved.clear();
}

unsigned Lowering::getMetadataKindID(semir::NameId Kind) {
  return Metadata.getKindID(Context, Kind.getRawEncoding(),
                            Sem.Names.get(Kind));
}

llvm::Metadata *Lowering::getMetadata(semir::MetadataId Id) {
  if (!Id.isValid())
    return nullptr;
  if (Id.getRawEncoding() >= Sem.Metadata.size()) {
    setPendingError(createStringError(
        inconvertibleErrorCode(), "metadata id " + Twine(Id.getRawEncoding()) +
                                      " is outside the metadata table"));
    return nullptr;
  }
  uint32_t Index = Id.getRawEncoding();
  llvm::Metadata *Cached = nullptr;
  if (Metadata.lookup(Index, Cached))
    return Cached;
  const semir::Metadata &Node = Sem.Metadata.get(Id);
  if (static_cast<uint8_t>(Node.Kind) >
      static_cast<uint8_t>(semir::MetadataKind::Debug)) {
    setPendingError(
        createStringError(inconvertibleErrorCode(),
                          "malformed metadata record: unknown metadata kind"));
    return nullptr;
  }
  // Metadata may be cyclic (for example `!0 = distinct !{!0}` for loop
  // hints).  When a node is revisited before it is finished, hand out a
  // temporary placeholder and replace it with the final node afterwards.
  if (Metadata.isInProgress(Index)) {
    if (MDNode *Existing = Metadata.lookupTemporary(Index))
      return Existing;
    if (Node.Kind != semir::MetadataKind::Node &&
        Node.Kind != semir::MetadataKind::DistinctNode &&
        Node.Kind != semir::MetadataKind::Named)
      return nullptr;
    return Metadata.createTemporary(Context, Index, Node.Operands.size());
  }
  Metadata.begin(Index);
  llvm::Metadata *Result = nullptr;
  switch (Node.Kind) {
  case semir::MetadataKind::String:
    Result = MDString::get(Context, Sem.Names.get(Node.Name));
    break;
  case semir::MetadataKind::Integer: {
    unsigned Width = Node.Data0 ? Node.Data0 : 32;
    APInt Value = Node.IntValue.zextOrTrunc(Width);
    Result = ConstantAsMetadata::get(ConstantInt::get(Context, Value));
    break;
  }
  case semir::MetadataKind::Float: {
    semir::FloatKind Kind = static_cast<semir::FloatKind>(Node.Data0);
    const fltSemantics &Semantics = getFloatSemantics(Kind);
    unsigned Width = APFloat::semanticsSizeInBits(Semantics);
    APInt Bits = Node.IntValue.zextOrTrunc(Width);
    APFloat Value(Semantics, Bits);
    Result = ConstantAsMetadata::get(ConstantFP::get(Context, Value));
    break;
  }
  case semir::MetadataKind::Null:
    Result = ConstantAsMetadata::get(
        ConstantPointerNull::get(llvm::PointerType::get(Context, 0)));
    break;
  case semir::MetadataKind::Global:
    if (GlobalVariable *Global = Out->getNamedGlobal(Sem.Names.get(Node.Name)))
      Result = ValueAsMetadata::get(Global);
    else if (llvm::Function *Function =
                 Out->getFunction(Sem.Names.get(Node.Name)))
      Result = ValueAsMetadata::get(Function);
    else if (GlobalAlias *Alias = Out->getNamedAlias(Sem.Names.get(Node.Name)))
      Result = ValueAsMetadata::get(Alias);
    else if (GlobalIFunc *IFunc = Out->getNamedIFunc(Sem.Names.get(Node.Name)))
      Result = ValueAsMetadata::get(IFunc);
    break;
  case semir::MetadataKind::FunctionValue:
    if (llvm::Function *Function = Out->getFunction(Sem.Names.get(Node.Name)))
      Result = ValueAsMetadata::get(Function);
    break;
  case semir::MetadataKind::Value: {
    llvm::Value *Value = getValue(semir::ValueId(Node.Data0));
    if (Value)
      Result = ValueAsMetadata::get(Value);
    break;
  }
  case semir::MetadataKind::DIExpression:
    Result = DIExpression::get(Context, Node.IntOperands);
    break;
  case semir::MetadataKind::Debug:
    Result = getDebugNode(semir::DebugMetadataId(Node.Data0));
    break;
  case semir::MetadataKind::Node:
  case semir::MetadataKind::DistinctNode:
  case semir::MetadataKind::Named: {
    SmallVector<llvm::Metadata *, 8> Operands;
    for (semir::MetadataId Operand : Node.Operands) {
      if (llvm::Metadata *Value = getMetadata(Operand))
        Operands.push_back(Value);
    }
    Result = Node.Kind == semir::MetadataKind::DistinctNode
                 ? MDNode::getDistinct(Context, Operands)
                 : MDNode::get(Context, Operands);
    break;
  }
  }
  Metadata.finish(Index, Result);
  return Result;
}

llvm::Metadata *Lowering::getDebugNode(semir::DebugMetadataId Id) {
  if (!Id.isValid() || !DebugBuilder)
    return nullptr;
  uint32_t Index = Id.getRawEncoding();
  if (Index >= Sem.DebugMetadata.size()) {
    setPendingError(createStringError(
        inconvertibleErrorCode(), "debug metadata id " + Twine(Index) +
                                      " is outside the debug metadata table"));
    return nullptr;
  }
  if (Index < DebugNodes.size() && DebugNodes[Index])
    return DebugNodes[Index];
  if (DebugNodes.size() <= Index)
    DebugNodes.resize(Index + 1, nullptr);
  const semir::DebugMetadata &Node = Sem.DebugMetadata.get(Id);
  // A composite type can contain a member whose type points back to the
  // composite. Seed the cache with a forward declaration before building the
  // elements so recursive references resolve to it.
  DICompositeType *Forward = nullptr;
  unsigned CompositeTag = 0;
  if (Node.Kind == semir::DebugMetadataKind::CompositeType) {
    CompositeTag =
        Node.FromSource
            ? Node.Tag
            : (Node.Tag == 1
                   ? static_cast<unsigned>(dwarf::DW_TAG_union_type)
                   : static_cast<unsigned>(dwarf::DW_TAG_structure_type));
    Forward = DebugBuilder->createReplaceableCompositeType(
        CompositeTag, Sem.Names.get(Node.Name), getDebugScope(Node.Scope),
        getDebugFile(Node.File), Node.Line, Node.Language, Node.SizeInBits,
        Node.AlignInBits);
    DebugNodes[Index] = Forward;
  }
  auto AppendMetadataElements = [&](SmallVectorImpl<llvm::Metadata *> &Out,
                                    semir::MetadataId TupleId) {
    if (!TupleId.isValid())
      return;
    const semir::Metadata &Tuple = Sem.Metadata.get(TupleId);
    for (semir::MetadataId Operand : Tuple.Operands) {
      const semir::Metadata &Record = Sem.Metadata.get(Operand);
      Out.push_back(Record.Kind == semir::MetadataKind::Null
                        ? nullptr
                        : getMetadata(Operand));
    }
  };
  llvm::Metadata *Result = nullptr;
  switch (Node.Kind) {
  case semir::DebugMetadataKind::File: {
    std::optional<DIFile::ChecksumInfo<StringRef>> Checksum;
    if (Node.Checksum.isValid()) {
      DIFile::ChecksumKind Kind = DIFile::CSK_MD5;
      StringRef KindName = Sem.Names.get(Node.ChecksumKind);
      if (KindName == "CSK_SHA1")
        Kind = DIFile::CSK_SHA1;
      else if (KindName == "CSK_SHA256")
        Kind = DIFile::CSK_SHA256;
      Checksum.emplace(Kind, Sem.Names.get(Node.Checksum));
    }
    std::optional<StringRef> Source;
    if (Node.SourceFile.isValid())
      Source = Sem.Names.get(Node.SourceFile);
    Result = DebugBuilder->createFile(Sem.Names.get(Node.Name),
                                      Sem.Names.get(Node.Directory), Checksum,
                                      Source);
    break;
  }
  case semir::DebugMetadataKind::CompileUnit:
    Result = DebugBuilder->createCompileUnit(
        Node.Language ? Node.Language
                      : static_cast<unsigned>(dwarf::DW_LANG_C_plus_plus_14),
        getDebugFile(Node.File), Sem.Names.get(Node.Producer), Node.IsOptimized,
        Sem.Names.get(Node.Flags), Node.RuntimeVersion, {},
        static_cast<DICompileUnit::DebugEmissionKind>(Node.EmissionKind));
    break;
  case semir::DebugMetadataKind::BasicType:
    Result = DebugBuilder->createBasicType(
        Sem.Names.get(Node.Name), Node.SizeInBits, Node.Encoding,
        static_cast<DINode::DIFlags>(Node.FlagsBits));
    break;
  case semir::DebugMetadataKind::SubroutineType: {
    SmallVector<llvm::Metadata *, 8> Types;
    for (semir::DebugMetadataId Element : Node.Elements)
      Types.push_back(getDebugNode(Element));
    for (semir::MetadataId Element : Node.MetadataElements) {
      const semir::Metadata &Record = Sem.Metadata.get(Element);
      Types.push_back(Record.Kind == semir::MetadataKind::Null
                          ? nullptr
                          : getMetadata(Element));
    }
    AppendMetadataElements(Types, Node.ElementsMetadata);
    Result = DebugBuilder->createSubroutineType(
        DebugBuilder->getOrCreateTypeArray(Types),
        static_cast<DINode::DIFlags>(Node.FlagsBits));
    break;
  }
  case semir::DebugMetadataKind::CompositeType: {
    SmallVector<llvm::Metadata *, 8> Elements;
    for (semir::DebugMetadataId Element : Node.Elements)
      Elements.push_back(getDebugNode(Element));
    for (semir::MetadataId Element : Node.MetadataElements) {
      const semir::Metadata &Record = Sem.Metadata.get(Element);
      Elements.push_back(Record.Kind == semir::MetadataKind::Null
                             ? nullptr
                             : getMetadata(Element));
    }
    AppendMetadataElements(Elements, Node.ElementsMetadata);
    DINodeArray ElementArray = DebugBuilder->getOrCreateArray(Elements);
    unsigned Tag = CompositeTag;
    if (Tag == dwarf::DW_TAG_union_type) {
      Result = DebugBuilder->createUnionType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          static_cast<DINode::DIFlags>(Node.FlagsBits), ElementArray,
          Node.Language, {}, {});
    } else if (Tag == dwarf::DW_TAG_class_type) {
      Result = DebugBuilder->createClassType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          Node.OffsetInBits, static_cast<DINode::DIFlags>(Node.FlagsBits),
          getDebugType(Node.Base), ElementArray, Node.Language, nullptr,
          nullptr, {}, {});
    } else if (Tag == dwarf::DW_TAG_enumeration_type) {
      Result = DebugBuilder->createEnumerationType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          ElementArray, getDebugType(Node.Base), Node.Language, {}, false);
    } else if (Tag == dwarf::DW_TAG_array_type) {
      Result = DebugBuilder->createArrayType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          getDebugType(Node.Base), ElementArray);
    } else {
      Result = DebugBuilder->createStructType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          static_cast<DINode::DIFlags>(Node.FlagsBits), getDebugType(Node.Base),
          ElementArray, Node.Language, nullptr, {});
    }
    break;
  }
  case semir::DebugMetadataKind::MemberType:
    Result = DebugBuilder->createMemberType(
        getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
        Node.OffsetInBits, static_cast<DINode::DIFlags>(Node.FlagsBits),
        getDebugType(Node.Type));
    break;
  case semir::DebugMetadataKind::DerivedType: {
    unsigned Tag = Node.FromSource
                       ? Node.Tag
                       : static_cast<unsigned>(dwarf::DW_TAG_typedef);
    if (Tag == dwarf::DW_TAG_typedef || (!Node.FromSource && Node.Tag == 1))
      Result = DebugBuilder->createTypedef(
          getDebugType(Node.Base), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, getDebugScope(Node.Scope),
          Node.AlignInBits);
    else if (Tag == dwarf::DW_TAG_pointer_type)
      Result = DebugBuilder->createPointerType(
          getDebugType(Node.Base), Node.SizeInBits, Node.AlignInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt,
          Sem.Names.get(Node.Name));
    else if (Tag == dwarf::DW_TAG_reference_type ||
             Tag == dwarf::DW_TAG_rvalue_reference_type)
      Result = DebugBuilder->createReferenceType(
          Tag, getDebugType(Node.Base), Node.SizeInBits, Node.AlignInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt);
    else if (Tag == dwarf::DW_TAG_member)
      Result = DebugBuilder->createMemberType(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, Node.SizeInBits, Node.AlignInBits,
          Node.OffsetInBits, static_cast<DINode::DIFlags>(Node.FlagsBits),
          getDebugType(Node.Base));
    else
      Result = DIDerivedType::getDistinct(
          Context, Tag, Sem.Names.get(Node.Name), getDebugFile(Node.File),
          Node.Line, getDebugScope(Node.Scope), getDebugType(Node.Base),
          Node.SizeInBits, Node.AlignInBits, Node.OffsetInBits,
          Node.DwarfAddressSpace
              ? std::optional<unsigned>(Node.DwarfAddressSpace)
              : std::nullopt,
          std::nullopt, static_cast<DINode::DIFlags>(Node.FlagsBits), nullptr,
          nullptr);
    break;
  }
  case semir::DebugMetadataKind::Subprogram:
    Result = DebugBuilder->createFunction(
        getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        Sem.Names.get(Node.LinkageName), getDebugFile(Node.File), Node.Line,
        dyn_cast_or_null<DISubroutineType>(getDebugNode(Node.Type)),
        Node.ScopeLine ? Node.ScopeLine : Node.Line,
        static_cast<DINode::DIFlags>(Node.FlagsBits),
        static_cast<DISubprogram::DISPFlags>(Node.SubprogramFlags));
    DebugBuilder->finalizeSubprogram(llvm::cast<DISubprogram>(Result));
    break;
  case semir::DebugMetadataKind::Location:
    Result = DILocation::get(
        Context, Node.Line, Node.Column, getDebugScope(Node.Scope),
        dyn_cast_or_null<DILocation>(getDebugNode(Node.InlinedAt)),
        Node.IsImplicitCode);
    break;
  case semir::DebugMetadataKind::LexicalBlock:
    if (Node.Discriminator)
      Result = DebugBuilder->createLexicalBlockFile(getDebugScope(Node.Scope),
                                                    getDebugFile(Node.File),
                                                    Node.Discriminator);
    else
      Result = DebugBuilder->createLexicalBlock(getDebugScope(Node.Scope),
                                                getDebugFile(Node.File),
                                                Node.Line, Node.Column);
    break;
  case semir::DebugMetadataKind::LocalVariable:
    if (Node.ArgNumber != 0)
      Result = DebugBuilder->createParameterVariable(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name), Node.ArgNumber,
          getDebugFile(Node.File), Node.Line, getDebugType(Node.Type), true,
          static_cast<DINode::DIFlags>(Node.FlagsBits));
    else
      Result = DebugBuilder->createAutoVariable(
          getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
          getDebugFile(Node.File), Node.Line, getDebugType(Node.Type), true,
          static_cast<DINode::DIFlags>(Node.FlagsBits));
    break;
  case semir::DebugMetadataKind::Expression:
    Result = DIExpression::get(Context, {});
    break;
  case semir::DebugMetadataKind::Namespace:
    Result = DebugBuilder->createNameSpace(getDebugScope(Node.Scope),
                                           Sem.Names.get(Node.Name),
                                           (Node.FlagsBits & 1) != 0);
    break;
  case semir::DebugMetadataKind::GlobalVariable:
    Result = DIGlobalVariable::getDistinct(
        Context, getDebugScope(Node.Scope), Sem.Names.get(Node.Name),
        Sem.Names.get(Node.LinkageName), getDebugFile(Node.File), Node.Line,
        getDebugType(Node.Type), Node.IsLocal, Node.IsDefinition, nullptr,
        nullptr, Node.AlignInBits, nullptr);
    break;
  case semir::DebugMetadataKind::GlobalVariableExpression: {
    auto *Expression = dyn_cast_or_null<DIExpression>(
        Node.Expr.isValid() ? getMetadata(Node.Expr) : nullptr);
    Result = DIGlobalVariableExpression::get(Context, getDebugNode(Node.Var),
                                             Expression);
    break;
  }
  case semir::DebugMetadataKind::Label:
    Result = DILabel::get(
        Context, dyn_cast_or_null<DILocalScope>(getDebugScope(Node.Scope)),
        Sem.Names.get(Node.Name), getDebugFile(Node.File), Node.Line,
        Node.Column, false, std::nullopt);
    break;
  }
  if (Forward && Result) {
    Forward->replaceAllUsesWith(llvm::cast<DICompositeType>(Result));
    MDNode::deleteTemporary(Forward);
  }
  DebugNodes[Index] = Result;
  return Result;
}

DIType *Lowering::getDebugType(semir::DebugMetadataId Id) {
  return dyn_cast_or_null<DIType>(getDebugNode(Id));
}

DIScope *Lowering::getDebugScope(semir::DebugMetadataId Id) {
  return dyn_cast_or_null<DIScope>(getDebugNode(Id));
}

DIFile *Lowering::getDebugFile(semir::DebugMetadataId Id) {
  return dyn_cast_or_null<DIFile>(getDebugNode(Id));
}

} // namespace pllvm::lowering
