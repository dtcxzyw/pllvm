// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

namespace pllvm::builder {

DIBuilder &Builder::debugBuilder() {
  if (!DebugBuilder)
    DebugBuilder = std::make_unique<DIBuilder>(*Module);
  return *DebugBuilder;
}

Handle Builder::diFile(StringRef Filename, StringRef Directory) {
  return P->Store.addMetadata(debugBuilder().createFile(Filename, Directory));
}

Handle Builder::diCompileUnit(Handle FileHandle, StringRef Producer,
                              unsigned Language, bool IsOptimized,
                              StringRef Flags, unsigned RuntimeVersion,
                              unsigned EmissionKind) {
  auto *File = P->Store.metadata(FileHandle);
  auto *DiFile = dyn_cast_or_null<DIFile>(File);
  if (!DiFile) {
    P->setError("compile unit requires a DIFile");
    return InvalidHandle;
  }
  if (Language == 0)
    Language = dwarf::DW_LANG_C11;
  auto Kind = static_cast<DICompileUnit::DebugEmissionKind>(EmissionKind);
  if (Kind > DICompileUnit::LastEmissionKind)
    Kind = DICompileUnit::FullDebug;
  return P->Store.addMetadata(debugBuilder().createCompileUnit(
      DISourceLanguageName(static_cast<uint16_t>(Language)), DiFile, Producer,
      IsOptimized, Flags, RuntimeVersion, "", Kind));
}

static unsigned toDwarfEncoding(DIBasicTypeEncoding Encoding) {
  switch (Encoding) {
  case DIBasicTypeEncoding::Signed:
    return dwarf::DW_ATE_signed;
  case DIBasicTypeEncoding::Unsigned:
    return dwarf::DW_ATE_unsigned;
  case DIBasicTypeEncoding::Float:
    return dwarf::DW_ATE_float;
  case DIBasicTypeEncoding::Boolean:
    return dwarf::DW_ATE_boolean;
  case DIBasicTypeEncoding::Address:
    return dwarf::DW_ATE_address;
  case DIBasicTypeEncoding::UTF:
    return dwarf::DW_ATE_UTF;
  }
  return dwarf::DW_ATE_signed;
}

Handle Builder::diBasicType(StringRef Name, uint64_t SizeInBits,
                            DIBasicTypeEncoding Encoding, unsigned Flags) {
  return diBasicType(Name, SizeInBits, toDwarfEncoding(Encoding), Flags);
}

Handle Builder::diBasicType(StringRef Name, uint64_t SizeInBits,
                            unsigned Encoding, unsigned Flags) {
  return P->Store.addMetadata(debugBuilder().createBasicType(
      Name, SizeInBits, Encoding, static_cast<DINode::DIFlags>(Flags)));
}

Handle Builder::diSubroutineType(ArrayRef<Handle> Types, unsigned Flags) {
  SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Types) {
    auto *Metadata = P->Store.metadata(Handle);
    if (!Metadata || !isa<DIType>(Metadata)) {
      P->setError("subroutine type requires DI type handles");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  return P->Store.addMetadata(debugBuilder().createSubroutineType(
      debugBuilder().getOrCreateTypeArray(Entries),
      static_cast<DINode::DIFlags>(Flags)));
}

Handle Builder::diCompositeType(DICompositeTypeKind Kind, Handle ScopeHandle,
                                StringRef Name, Handle FileHandle,
                                unsigned Line, uint64_t SizeInBits,
                                uint32_t AlignInBits, unsigned Flags,
                                ArrayRef<Handle> Elements) {
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  SmallVector<llvm::Metadata *, 8> Entries;
  for (Handle Handle : Elements) {
    auto *Metadata = P->Store.metadata(Handle);
    if (!Metadata || !isa<DINode>(Metadata)) {
      P->setError("composite type requires DI node elements");
      return InvalidHandle;
    }
    Entries.push_back(Metadata);
  }
  DINodeArray Array = debugBuilder().getOrCreateArray(Entries);
  auto Diflags = static_cast<DINode::DIFlags>(Flags);
  if (Kind == DICompositeTypeKind::Union)
    return P->Store.addMetadata(debugBuilder().createUnionType(
        Scope, Name, File, Line, SizeInBits, AlignInBits, Diflags, Array));
  return P->Store.addMetadata(
      debugBuilder().createStructType(Scope, Name, File, Line, SizeInBits,
                                      AlignInBits, Diflags, nullptr, Array));
}

Handle Builder::diMemberType(Handle ScopeHandle, StringRef Name,
                             Handle FileHandle, unsigned Line,
                             uint64_t SizeInBits, uint32_t AlignInBits,
                             uint64_t OffsetInBits, unsigned Flags,
                             Handle TypeHandle) {
  auto *Scope = dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  auto *Type = dyn_cast_or_null<DIType>(P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("member type requires a scope, file, and DI type");
    return InvalidHandle;
  }
  return P->Store.addMetadata(debugBuilder().createMemberType(
      Scope, Name, File, Line, SizeInBits, AlignInBits, OffsetInBits,
      static_cast<DINode::DIFlags>(Flags), Type));
}

Handle Builder::diDerivedType(DIDerivedTypeKind Kind, Handle BaseHandle,
                              StringRef Name, Handle FileHandle, unsigned Line,
                              uint64_t SizeInBits, uint32_t AlignInBits,
                              unsigned Flags, Handle ScopeHandle) {
  auto *Base = dyn_cast_or_null<DIType>(P->Store.metadata(BaseHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  auto *Scope = ScopeHandle == InvalidHandle
                    ? nullptr
                    : dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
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
                                   static_cast<DINode::DIFlags>(Flags)));
}

Handle Builder::diSubprogram(Handle ScopeHandle, StringRef Name,
                             StringRef LinkageName, Handle FileHandle,
                             unsigned Line, Handle TypeHandle,
                             unsigned ScopeLine, unsigned Flags,
                             unsigned SpFlags) {
  auto *Scope = dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  auto *Type =
      dyn_cast_or_null<DISubroutineType>(P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("subprogram requires a scope, file, and subroutine type");
    return InvalidHandle;
  }
  return P->Store.addMetadata(debugBuilder().createFunction(
      Scope, Name, LinkageName, File, Line, Type, ScopeLine,
      static_cast<DINode::DIFlags>(Flags),
      static_cast<DISubprogram::DISPFlags>(SpFlags)));
}

Handle Builder::diLocation(unsigned Line, unsigned Column, Handle ScopeHandle,
                           Handle InlinedAtHandle) {
  auto *Scope = dyn_cast_or_null<DILocalScope>(P->Store.metadata(ScopeHandle));
  auto *InlinedAt =
      InlinedAtHandle == InvalidHandle
          ? nullptr
          : dyn_cast_or_null<DILocation>(P->Store.metadata(InlinedAtHandle));
  if (!Scope || (InlinedAtHandle != InvalidHandle && !InlinedAt)) {
    P->setError("location requires a local scope");
    return InvalidHandle;
  }
  return P->Store.addMetadata(
      DILocation::get(Module->getContext(), Line, Column, Scope, InlinedAt));
}

Handle Builder::diLexicalBlock(Handle ScopeHandle, Handle FileHandle,
                               unsigned Line, unsigned Column) {
  auto *Scope = dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  if (!Scope || !File) {
    P->setError("lexical block requires a scope and file");
    return InvalidHandle;
  }
  return P->Store.addMetadata(
      debugBuilder().createLexicalBlock(Scope, File, Line, Column));
}

Handle Builder::diLocalVariable(Handle ScopeHandle, StringRef Name,
                                Handle FileHandle, unsigned Line,
                                Handle TypeHandle, unsigned ArgNumber,
                                unsigned Flags) {
  auto *Scope = dyn_cast_or_null<DIScope>(P->Store.metadata(ScopeHandle));
  auto *File = dyn_cast_or_null<DIFile>(P->Store.metadata(FileHandle));
  auto *Type = dyn_cast_or_null<DIType>(P->Store.metadata(TypeHandle));
  if (!Scope || !File || !Type) {
    P->setError("local variable requires a scope, file, and DI type");
    return InvalidHandle;
  }
  auto Diflags = static_cast<DINode::DIFlags>(Flags);
  if (ArgNumber != 0)
    return P->Store.addMetadata(debugBuilder().createParameterVariable(
        Scope, Name, ArgNumber, File, Line, Type, true, Diflags));
  return P->Store.addMetadata(debugBuilder().createAutoVariable(
      Scope, Name, File, Line, Type, true, Diflags));
}

bool Builder::attachDebugLocation(Handle InstructionHandle,
                                  Handle LocationHandle) {
  auto *Instruction =
      dyn_cast_or_null<llvm::Instruction>(P->Store.value(InstructionHandle));
  auto *Location =
      dyn_cast_or_null<DILocation>(P->Store.metadata(LocationHandle));
  if (!Instruction || !Location) {
    P->setError("debug location attachment requires an instruction and a "
                "DILocation");
    return false;
  }
  Instruction->setDebugLoc(DebugLoc(Location));
  return true;
}

bool Builder::attachSubprogram(Handle FunctionHandle, Handle SubprogramHandle) {
  auto *Function = P->Store.function(FunctionHandle);
  auto *Subprogram =
      dyn_cast_or_null<DISubprogram>(P->Store.metadata(SubprogramHandle));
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
                        DEBUG_METADATA_VERSION);
  return true;
}

bool Builder::finalizeDebugInfo() { return finalizeDebugInfoImpl(); }

} // namespace pllvm::builder
