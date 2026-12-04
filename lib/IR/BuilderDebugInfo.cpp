// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm::builder {

llvm::DIBuilder &Builder::debugBuilder() {
  if (!DebugBuilder)
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Module);
  return *DebugBuilder;
}

Handle Builder::diFile(llvm::StringRef Filename, llvm::StringRef Directory) {
  return P->Store.addMetadata(debugBuilder().createFile(Filename, Directory));
}

Handle Builder::diCompileUnit(Handle FileHandle, llvm::StringRef Producer,
                              unsigned Language, bool IsOptimized,
                              llvm::StringRef Flags, unsigned RuntimeVersion,
                              unsigned EmissionKind) {
  auto *File = P->Store.metadata(FileHandle);
  auto *DiFile = llvm::dyn_cast_or_null<llvm::DIFile>(File);
  if (!DiFile) {
    P->setError("compile unit requires a DIFile");
    return InvalidHandle;
  }
  if (Language == 0)
    Language = llvm::dwarf::DW_LANG_C11;
  auto Kind = static_cast<llvm::DICompileUnit::DebugEmissionKind>(EmissionKind);
  if (Kind > llvm::DICompileUnit::LastEmissionKind)
    Kind = llvm::DICompileUnit::FullDebug;
  return P->Store.addMetadata(debugBuilder().createCompileUnit(
      llvm::DISourceLanguageName(static_cast<uint16_t>(Language)), DiFile,
      Producer, IsOptimized, Flags, RuntimeVersion, "", Kind));
}

static unsigned toDwarfEncoding(DIBasicTypeEncoding Encoding) {
  switch (Encoding) {
  case DIBasicTypeEncoding::Signed:
    return llvm::dwarf::DW_ATE_signed;
  case DIBasicTypeEncoding::Unsigned:
    return llvm::dwarf::DW_ATE_unsigned;
  case DIBasicTypeEncoding::Float:
    return llvm::dwarf::DW_ATE_float;
  case DIBasicTypeEncoding::Boolean:
    return llvm::dwarf::DW_ATE_boolean;
  case DIBasicTypeEncoding::Address:
    return llvm::dwarf::DW_ATE_address;
  case DIBasicTypeEncoding::UTF:
    return llvm::dwarf::DW_ATE_UTF;
  }
  return llvm::dwarf::DW_ATE_signed;
}

Handle Builder::diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                            DIBasicTypeEncoding Encoding, unsigned Flags) {
  return diBasicType(Name, SizeInBits, toDwarfEncoding(Encoding), Flags);
}

Handle Builder::diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                            unsigned Encoding, unsigned Flags) {
  return P->Store.addMetadata(debugBuilder().createBasicType(
      Name, SizeInBits, Encoding, static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diSubroutineType(llvm::ArrayRef<Handle> Types, unsigned Flags) {
  llvm::SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Types) {
    auto *Metadata = P->Store.metadata(Handle);
    if (!Metadata || !llvm::isa<llvm::DIType>(Metadata)) {
      P->setError("subroutine type requires DI type handles");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  return P->Store.addMetadata(debugBuilder().createSubroutineType(
      debugBuilder().getOrCreateTypeArray(Entries),
      static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diCompositeType(DICompositeTypeKind Kind, Handle ScopeHandle,
                                llvm::StringRef Name, Handle FileHandle,
                                unsigned Line, uint64_t SizeInBits,
                                uint32_t AlignInBits, unsigned Flags,
                                llvm::ArrayRef<Handle> Elements) {
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(
                          P->Store.metadata(ScopeHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  llvm::SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Elements) {
    auto *Metadata = P->Store.metadata(Handle);
    if (!Metadata || !llvm::isa<llvm::DINode>(Metadata)) {
      P->setError("composite type requires DI node elements");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  llvm::DINodeArray Array = debugBuilder().getOrCreateArray(Entries);
  auto Diflags = static_cast<llvm::DINode::DIFlags>(Flags);
  if (Kind == DICompositeTypeKind::Union)
    return P->Store.addMetadata(debugBuilder().createUnionType(
        Scope, Name, File, Line, SizeInBits, AlignInBits, Diflags, Array));
  return P->Store.addMetadata(
      debugBuilder().createStructType(Scope, Name, File, Line, SizeInBits,
                                      AlignInBits, Diflags, nullptr, Array));
}

Handle Builder::diMemberType(Handle ScopeHandle, llvm::StringRef Name,
                             Handle FileHandle, unsigned Line,
                             uint64_t SizeInBits, uint32_t AlignInBits,
                             uint64_t OffsetInBits, unsigned Flags,
                             Handle TypeHandle) {
  auto *Scope =
      llvm::dyn_cast_or_null<llvm::DIScope>(P->Store.metadata(ScopeHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  auto *Type =
      llvm::dyn_cast_or_null<llvm::DIType>(P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("member type requires a scope, file, and DI type");
    return InvalidHandle;
  }
  return P->Store.addMetadata(debugBuilder().createMemberType(
      Scope, Name, File, Line, SizeInBits, AlignInBits, OffsetInBits,
      static_cast<llvm::DINode::DIFlags>(Flags), Type));
}

Handle Builder::diDerivedType(DIDerivedTypeKind Kind, Handle BaseHandle,
                              llvm::StringRef Name, Handle FileHandle,
                              unsigned Line, uint64_t SizeInBits,
                              uint32_t AlignInBits, unsigned Flags,
                              Handle ScopeHandle) {
  auto *Base =
      llvm::dyn_cast_or_null<llvm::DIType>(P->Store.metadata(BaseHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : llvm::dyn_cast_or_null<llvm::DIScope>(
                          P->Store.metadata(ScopeHandle));
  if (!Base) {
    P->setError("derived type requires a DI base type");
    return InvalidHandle;
  }
  if (Kind == DIDerivedTypeKind::Pointer)
    return P->Store.addMetadata(debugBuilder().createPointerType(
        Base, SizeInBits, AlignInBits, std::nullopt, Name));
  if (!File) {
    P->setError("typedef requires a DIFile");
    return InvalidHandle;
  }
  return P->Store.addMetadata(
      debugBuilder().createTypedef(Base, Name, File, Line, Scope, AlignInBits,
                                   static_cast<llvm::DINode::DIFlags>(Flags)));
}

Handle Builder::diSubprogram(Handle ScopeHandle, llvm::StringRef Name,
                             llvm::StringRef LinkageName, Handle FileHandle,
                             unsigned Line, Handle TypeHandle,
                             unsigned ScopeLine, unsigned Flags,
                             unsigned SpFlags) {
  auto *Scope =
      llvm::dyn_cast_or_null<llvm::DIScope>(P->Store.metadata(ScopeHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  auto *Type = llvm::dyn_cast_or_null<llvm::DISubroutineType>(
      P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("subprogram requires a scope, file, and subroutine type");
    return InvalidHandle;
  }
  return P->Store.addMetadata(debugBuilder().createFunction(
      Scope, Name, LinkageName, File, Line, Type, ScopeLine,
      static_cast<llvm::DINode::DIFlags>(Flags),
      static_cast<llvm::DISubprogram::DISPFlags>(SpFlags)));
}

Handle Builder::diLocation(unsigned Line, unsigned Column, Handle ScopeHandle,
                           Handle InlinedAtHandle) {
  auto *Scope = llvm::dyn_cast_or_null<llvm::DILocalScope>(
      P->Store.metadata(ScopeHandle));
  auto *InlinedAt = InlinedAtHandle == InvalidHandle
                        ? nullptr
                        : llvm::dyn_cast_or_null<llvm::DILocation>(
                              P->Store.metadata(InlinedAtHandle));
  if (!Scope || (InlinedAtHandle != InvalidHandle && !InlinedAt)) {
    P->setError("location requires a local scope");
    return InvalidHandle;
  }
  return P->Store.addMetadata(llvm::DILocation::get(Module->getContext(), Line,
                                                    Column, Scope, InlinedAt));
}

Handle Builder::diLexicalBlock(Handle ScopeHandle, Handle FileHandle,
                               unsigned Line, unsigned Column) {
  auto *Scope =
      llvm::dyn_cast_or_null<llvm::DIScope>(P->Store.metadata(ScopeHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  if (!Scope || !File) {
    P->setError("lexical block requires a scope and file");
    return InvalidHandle;
  }
  return P->Store.addMetadata(
      debugBuilder().createLexicalBlock(Scope, File, Line, Column));
}

Handle Builder::diLocalVariable(Handle ScopeHandle, llvm::StringRef Name,
                                Handle FileHandle, unsigned Line,
                                Handle TypeHandle, unsigned ArgNumber,
                                unsigned Flags) {
  auto *Scope =
      llvm::dyn_cast_or_null<llvm::DIScope>(P->Store.metadata(ScopeHandle));
  auto *File =
      llvm::dyn_cast_or_null<llvm::DIFile>(P->Store.metadata(FileHandle));
  auto *Type =
      llvm::dyn_cast_or_null<llvm::DIType>(P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("local variable requires a scope, file, and DI type");
    return InvalidHandle;
  }
  auto Diflags = static_cast<llvm::DINode::DIFlags>(Flags);
  if (ArgNumber != 0)
    return P->Store.addMetadata(debugBuilder().createParameterVariable(
        Scope, Name, ArgNumber, File, Line, Type, true, Diflags));
  return P->Store.addMetadata(debugBuilder().createAutoVariable(
      Scope, Name, File, Line, Type, true, Diflags));
}

bool Builder::attachDebugLocation(Handle InstructionHandle,
                                  Handle LocationHandle) {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
  auto *Location = llvm::dyn_cast_or_null<llvm::DILocation>(
      P->Store.metadata(LocationHandle));
  if (!Instruction || !Location) {
    P->setError("debug location attachment requires an instruction and a "
                "DILocation");
    return false;
  }
  Instruction->setDebugLoc(llvm::DebugLoc(Location));
  return true;
}

bool Builder::attachSubprogram(Handle FunctionHandle, Handle SubprogramHandle) {
  auto *Function = P->Store.function(FunctionHandle);
  auto *Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
      P->Store.metadata(SubprogramHandle));
  if (!Function || !Subprogram) {
    P->setError("subprogram attachment requires a function and a "
                "DISubprogram");
    return false;
  }
  Function->setSubprogram(Subprogram);
  return true;
}

bool Builder::finalizeDebugInfoImpl() {
  if (DebugInfoFinalized)
    return true;
  DebugInfoFinalized = true;
  if (!DebugBuilder)
    return true;
  DebugBuilder->finalize();
  Module->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                        llvm::DEBUG_METADATA_VERSION);
  return true;
}

bool Builder::finalizeDebugInfo() { return finalizeDebugInfoImpl(); }

} // namespace pllvm::builder
