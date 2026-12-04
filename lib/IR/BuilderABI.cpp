// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "pllvm/IR/BuilderABI.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/IR/Module.h"

#include <string>

namespace pllvm::builder {

namespace {

thread_local std::string PendingJITError;

} // namespace

static uint64_t copyString(llvm::StringRef Text, char *Buffer,
                           size_t Capacity) {
  if (Buffer && Capacity) {
    size_t Copy = Text.size() < Capacity - 1 ? Text.size() : Capacity - 1;
    llvm::copy(Text.take_front(Copy), Buffer);
    Buffer[Copy] = '\0';
  }
  return Text.size();
}

//===----------------------------------------------------------------------===//
// C ABI for JIT-compiled meta code and external builder clients.
//===----------------------------------------------------------------------===//

extern "C" {

void *pllvmBuilderCreate(const char *Name, size_t NameLength,
                         const char *Triple, size_t TripleLength) {
  Builder *Builder = Builder::createWithOwnedContext(
      llvm::StringRef(Name ? Name : "", NameLength),
      llvm::StringRef(Triple ? Triple : "", TripleLength));
  if (Builder)
    Builder->setCurrent();
  return Builder;
}

void pllvmBuilderDestroy(void *Opaque) {
  delete static_cast<Builder *>(Opaque);
}

void pllvmBuilderSetCurrent(void *Opaque) {
  if (Opaque)
    static_cast<Builder *>(Opaque)->setCurrent();
}

uint64_t pllvmBuilderModule(void *Opaque) {
  return Opaque ? static_cast<Builder *>(Opaque)->module() : InvalidHandle;
}

uint64_t pllvmBuilderIntegerType(void *Opaque, unsigned Bits) {
  return Opaque ? static_cast<Builder *>(Opaque)->integerType(Bits)
                : InvalidHandle;
}

uint64_t pllvmBuilderFloatType(void *Opaque, unsigned Kind) {
  return Opaque ? static_cast<Builder *>(Opaque)->floatType(Kind)
                : InvalidHandle;
}

uint64_t pllvmBuilderPointerType(void *Opaque, unsigned AddressSpace) {
  return Opaque ? static_cast<Builder *>(Opaque)->pointerType(AddressSpace)
                : InvalidHandle;
}

uint64_t pllvmBuilderArrayType(void *Opaque, uint64_t Element, uint64_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->arrayType(Element, Count)
                : InvalidHandle;
}

uint64_t pllvmBuilderVectorType(void *Opaque, uint64_t Element, uint64_t Count,
                                int Scalable) {
  return Opaque ? static_cast<Builder *>(Opaque)->vectorType(Element, Count,
                                                             Scalable != 0)
                : InvalidHandle;
}

uint64_t pllvmBuilderStructType(void *Opaque, const uint64_t *Fields,
                                size_t Count, int Packed) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->structType(
      llvm::ArrayRef<uint64_t>(Fields, Count), Packed != 0);
}

uint64_t pllvmBuilderStructTypeNamed(void *Opaque, const uint64_t *Fields,
                                     size_t Count, int Packed, const char *Name,
                                     size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->structType(
      llvm::ArrayRef<uint64_t>(Fields, Count), Packed != 0,
      llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderFunctionType(void *Opaque, uint64_t Result,
                                  const uint64_t *Params, size_t Count,
                                  int VarArg) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->functionType(
      Result, llvm::ArrayRef<uint64_t>(Params, Count), VarArg != 0);
}

uint64_t pllvmBuilderFunction(void *Opaque, uint64_t Type, const char *Name,
                              size_t NameLength, unsigned Linkage) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->function(
      Type, llvm::StringRef(Name ? Name : "", NameLength), Linkage);
}

uint64_t pllvmBuilderGlobal(void *Opaque, uint64_t Type, const char *Name,
                            size_t NameLength, int IsConstant) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->global(
      Type, llvm::StringRef(Name ? Name : "", NameLength), IsConstant != 0);
}

uint64_t pllvmBuilderBlock(void *Opaque, uint64_t Function, const char *Name,
                           size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->block(
      Function, llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderParam(void *Opaque, uint64_t Block, uint64_t Type,
                           const char *Name, size_t NameLength) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->parameter(
      Block, Type, llvm::StringRef(Name ? Name : "", NameLength));
}

uint64_t pllvmBuilderAlias(void *Opaque, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Aliasee,
                           unsigned Linkage) {
  return Opaque ? static_cast<Builder *>(Opaque)->alias(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      Aliasee, Linkage)
                : InvalidHandle;
}

uint64_t pllvmBuilderIfunc(void *Opaque, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Resolver,
                           unsigned Linkage) {
  return Opaque ? static_cast<Builder *>(Opaque)->ifunc(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      Resolver, Linkage)
                : InvalidHandle;
}

int pllvmBuilderSetFunctionLinkage(void *Opaque, uint64_t Function,
                                   unsigned Linkage) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionLinkage(Function,
                                                                      Linkage)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionVisibility(void *Opaque, uint64_t Function,
                                      unsigned Visibility) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionVisibility(
                       Function, Visibility)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionCallingConv(void *Opaque, uint64_t Function,
                                       unsigned Convention) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionCallingConv(
                       Function, Convention)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionDsoLocal(void *Opaque, uint64_t Function,
                                    int DsoLocal) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionDSOLocal(
                       Function, DsoLocal != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionUnnamedAddr(void *Opaque, uint64_t Function,
                                       unsigned Kind) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionUnnamedAddr(
                       Function, Kind)
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionSection(void *Opaque, uint64_t Function,
                                   const char *Section, size_t SectionLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionSection(
                       Function,
                       llvm::StringRef(Section ? Section : "", SectionLength))
             ? 1
             : 0;
}

int pllvmBuilderSetFunctionComdat(void *Opaque, uint64_t Function,
                                  const char *Name, size_t NameLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setFunctionComdat(
                       Function, llvm::StringRef(Name ? Name : "", NameLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalLinkage(void *Opaque, uint64_t Global,
                                 unsigned Linkage) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalLinkage(Global,
                                                                    Linkage)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalVisibility(void *Opaque, uint64_t Global,
                                    unsigned Visibility) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalVisibility(
                       Global, Visibility)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalThreadLocal(void *Opaque, uint64_t Global,
                                     int ThreadLocal, unsigned Model) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalThreadLocal(
                       Global, ThreadLocal != 0, Model)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalDsoLocal(void *Opaque, uint64_t Global, int DsoLocal) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalDSOLocal(
                       Global, DsoLocal != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalUnnamedAddr(void *Opaque, uint64_t Global,
                                     unsigned Kind) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalUnnamedAddr(Global,
                                                                        Kind)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalSection(void *Opaque, uint64_t Global,
                                 const char *Section, size_t SectionLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalSection(
                       Global,
                       llvm::StringRef(Section ? Section : "", SectionLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalComdat(void *Opaque, uint64_t Global, const char *Name,
                                size_t NameLength) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalComdat(
                       Global, llvm::StringRef(Name ? Name : "", NameLength))
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalAlignment(void *Opaque, uint64_t Global,
                                   uint64_t Alignment) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalAlignment(Global,
                                                                      Alignment)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalExternallyInitialized(void *Opaque, uint64_t Global,
                                               int Value) {
  return Opaque &&
                 static_cast<Builder *>(Opaque)->setGlobalExternallyInitialized(
                     Global, Value != 0)
             ? 1
             : 0;
}

int pllvmBuilderSetGlobalInitializer(void *Opaque, uint64_t Global,
                                     uint64_t Value) {
  return Opaque && static_cast<Builder *>(Opaque)->setGlobalInitializer(Global,
                                                                        Value)
             ? 1
             : 0;
}

int pllvmBuilderAddReturnAttr(void *Opaque, uint64_t Function,
                              uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addReturnAttribute(Function,
                                                                      Attribute)
             ? 1
             : 0;
}

int pllvmBuilderAddParamAttr(void *Opaque, uint64_t Function, unsigned Index,
                             uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addParameterAttribute(
                       Function, Index, Attribute)
             ? 1
             : 0;
}

int pllvmBuilderAddGlobalAttr(void *Opaque, uint64_t Global,
                              uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addGlobalAttribute(Global,
                                                                      Attribute)
             ? 1
             : 0;
}

uint64_t pllvmBuilderConstantFloatBits(void *Opaque, uint64_t Type,
                                       uint64_t Bits, unsigned Width) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->constantFloatBits(
      Type, llvm::APInt(Width ? Width : 64, Bits));
}

uint64_t pllvmBuilderConstantString(void *Opaque, uint64_t Type,
                                    const char *Value, size_t ValueLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantString(
                      Type, llvm::StringRef(Value ? Value : "", ValueLength))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantArray(void *Opaque, uint64_t Type,
                                   const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantArray(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantStruct(void *Opaque, uint64_t Type,
                                    const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantStruct(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantVector(void *Opaque, uint64_t Type,
                                    const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantVector(
                      Type, llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantInlineAsm(void *Opaque, uint64_t FunctionType,
                                       const char *AsmString, size_t AsmLength,
                                       const char *Constraints,
                                       size_t ConstraintsLength,
                                       int SideEffects) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantInlineAsm(
                      FunctionType,
                      llvm::StringRef(AsmString ? AsmString : "", AsmLength),
                      llvm::StringRef(Constraints ? Constraints : "",
                                      ConstraintsLength),
                      SideEffects != 0)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantBlockAddress(void *Opaque, uint64_t Function,
                                          uint64_t Block) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantBlockAddress(Function,
                                                                       Block)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantExpr(void *Opaque, unsigned Opcode, uint64_t Type,
                                  const uint64_t *Operands, size_t Count,
                                  unsigned Predicate) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantExpr(
                      Opcode, Type, llvm::ArrayRef<uint64_t>(Operands, Count),
                      Predicate)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataDistinctNode(void *Opaque,
                                          const uint64_t *Operands,
                                          size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataDistinctNode(
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataFloat(void *Opaque, double Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataFloat(Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataNull(void *Opaque) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataNull()
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataGlobal(void *Opaque, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataGlobal(Value)
                : InvalidHandle;
}

int pllvmBuilderAttachValueMetadata(void *Opaque, uint64_t Value,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata) {
  return Opaque && static_cast<Builder *>(Opaque)->attachValueMetadata(
                       Value, llvm::StringRef(Kind ? Kind : "", KindLength),
                       Metadata)
             ? 1
             : 0;
}

uint64_t pllvmBuilderGlobalInAddressSpace(void *Opaque, uint64_t Type,
                                          const char *Name, size_t NameLength,
                                          int IsConstant,
                                          unsigned AddressSpace) {
  return Opaque ? static_cast<Builder *>(Opaque)->globalInAddressSpace(
                      Type, llvm::StringRef(Name ? Name : "", NameLength),
                      IsConstant != 0, AddressSpace)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantFloat(void *Opaque, uint64_t Type, double Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantFloat(Type, Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderConstantInt(void *Opaque, uint64_t Type, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->constantInteger(Type, Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderInstruction(void *Opaque, unsigned Opcode, uint64_t Block,
                                 const uint64_t *Operands, size_t Count,
                                 uint64_t Type) {
  if (!Opaque)
    return InvalidHandle;
  return static_cast<Builder *>(Opaque)->instruction(
      Opcode, Block, llvm::ArrayRef<uint64_t>(Operands, Count), Type);
}

uint64_t pllvmBuilderAttributeString(void *Opaque, const char *Name,
                                     size_t NameLength, const char *Value,
                                     size_t ValueLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeString(
                      llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::StringRef(Value ? Value : "", ValueLength))
                : InvalidHandle;
}

uint64_t pllvmBuilderAttributeInt(void *Opaque, const char *Name,
                                  size_t NameLength, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeInteger(
                      llvm::StringRef(Name ? Name : "", NameLength), Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderAttributeType(void *Opaque, const char *Name,
                                   size_t NameLength, uint64_t Type) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeType(
                      llvm::StringRef(Name ? Name : "", NameLength), Type)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataNode(void *Opaque, const uint64_t *Operands,
                                  size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataNode(
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderAttachMetadata(void *Opaque, uint64_t Instruction,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata) {
  return Opaque && static_cast<Builder *>(Opaque)->attachMetadata(
                       Instruction,
                       llvm::StringRef(Kind ? Kind : "", KindLength), Metadata)
             ? 1
             : 0;
}

uint64_t pllvmBuilderNamedMetadata(void *Opaque, const char *Name,
                                   size_t NameLength, const uint64_t *Operands,
                                   size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->namedMetadata(
                      llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::ArrayRef<uint64_t>(Operands, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderDiFile(void *Opaque, const char *Filename,
                            size_t FilenameLength, const char *Directory,
                            size_t DirectoryLength) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->diFile(
                   llvm::StringRef(Filename ? Filename : "", FilenameLength),
                   llvm::StringRef(Directory ? Directory : "", DirectoryLength))
             : InvalidHandle;
}

uint64_t pllvmBuilderDiCompileUnit(void *Opaque, uint64_t File,
                                   const char *Producer, size_t ProducerLength,
                                   unsigned Language, int IsOptimized,
                                   const char *Flags, size_t FlagsLength,
                                   unsigned RuntimeVersion,
                                   unsigned EmissionKind) {
  return Opaque ? static_cast<Builder *>(Opaque)->diCompileUnit(
                      File,
                      llvm::StringRef(Producer ? Producer : "", ProducerLength),
                      Language, IsOptimized != 0,
                      llvm::StringRef(Flags ? Flags : "", FlagsLength),
                      RuntimeVersion, EmissionKind)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiBasicType(void *Opaque, const char *Name,
                                 size_t NameLength, uint64_t SizeInBits,
                                 unsigned Encoding, unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diBasicType(
                      llvm::StringRef(Name ? Name : "", NameLength), SizeInBits,
                      Encoding, Flags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiSubroutineType(void *Opaque, const uint64_t *Types,
                                      size_t Count, unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diSubroutineType(
                      llvm::ArrayRef<uint64_t>(Types, Count), Flags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiCompositeType(void *Opaque, unsigned Kind,
                                     uint64_t Scope, const char *Name,
                                     size_t NameLength, uint64_t File,
                                     unsigned Line, uint64_t SizeInBits,
                                     unsigned AlignInBits, unsigned Flags,
                                     const uint64_t *Elements, size_t Count) {
  return Opaque ? static_cast<Builder *>(Opaque)->diCompositeType(
                      static_cast<DICompositeTypeKind>(Kind), Scope,
                      llvm::StringRef(Name ? Name : "", NameLength), File, Line,
                      SizeInBits, AlignInBits, Flags,
                      llvm::ArrayRef<uint64_t>(Elements, Count))
                : InvalidHandle;
}

uint64_t pllvmBuilderDiMemberType(void *Opaque, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  uint64_t File, unsigned Line,
                                  uint64_t SizeInBits, unsigned AlignInBits,
                                  uint64_t OffsetInBits, unsigned Flags,
                                  uint64_t Type) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->diMemberType(
                   Scope, llvm::StringRef(Name ? Name : "", NameLength), File,
                   Line, SizeInBits, AlignInBits, OffsetInBits, Flags, Type)
             : InvalidHandle;
}

uint64_t pllvmBuilderDiDerivedType(void *Opaque, unsigned Kind, uint64_t Base,
                                   const char *Name, size_t NameLength,
                                   uint64_t File, unsigned Line,
                                   uint64_t SizeInBits, unsigned AlignInBits,
                                   unsigned Flags, uint64_t Scope) {
  return Opaque ? static_cast<Builder *>(Opaque)->diDerivedType(
                      static_cast<DIDerivedTypeKind>(Kind), Base,
                      llvm::StringRef(Name ? Name : "", NameLength), File, Line,
                      SizeInBits, AlignInBits, Flags, Scope)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiSubprogram(void *Opaque, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  const char *LinkageName, size_t LinkageLength,
                                  uint64_t File, unsigned Line, uint64_t Type,
                                  unsigned ScopeLine, unsigned Flags,
                                  unsigned SpFlags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diSubprogram(
                      Scope, llvm::StringRef(Name ? Name : "", NameLength),
                      llvm::StringRef(LinkageName ? LinkageName : "",
                                      LinkageLength),
                      File, Line, Type, ScopeLine, Flags, SpFlags)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLocation(void *Opaque, unsigned Line, unsigned Column,
                                uint64_t Scope, uint64_t InlinedAt) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLocation(Line, Column,
                                                             Scope, InlinedAt)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLexicalBlock(void *Opaque, uint64_t Scope, uint64_t File,
                                    unsigned Line, unsigned Column) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLexicalBlock(Scope, File,
                                                                 Line, Column)
                : InvalidHandle;
}

uint64_t pllvmBuilderDiLocalVariable(void *Opaque, uint64_t Scope,
                                     const char *Name, size_t NameLength,
                                     uint64_t File, unsigned Line,
                                     uint64_t Type, unsigned ArgNumber,
                                     unsigned Flags) {
  return Opaque ? static_cast<Builder *>(Opaque)->diLocalVariable(
                      Scope, llvm::StringRef(Name ? Name : "", NameLength),
                      File, Line, Type, ArgNumber, Flags)
                : InvalidHandle;
}

int pllvmBuilderAttachDebugLocation(void *Opaque, uint64_t Instruction,
                                    uint64_t Location) {
  return Opaque && static_cast<Builder *>(Opaque)->attachDebugLocation(
                       Instruction, Location)
             ? 1
             : 0;
}

int pllvmBuilderAttachSubprogram(void *Opaque, uint64_t Function,
                                 uint64_t Subprogram) {
  return Opaque && static_cast<Builder *>(Opaque)->attachSubprogram(Function,
                                                                    Subprogram)
             ? 1
             : 0;
}

int pllvmBuilderFinalizeDebugInfo(void *Opaque) {
  return Opaque && static_cast<Builder *>(Opaque)->finalizeDebugInfo() ? 1 : 0;
}

uint64_t pllvmBuilderMetadataKind(void *Opaque, uint64_t Metadata, char *Buffer,
                                  size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Kind = static_cast<Builder *>(Opaque)->metadataKind(Metadata);
  return copyString(Kind, Buffer, Capacity);
}

uint64_t pllvmBuilderMetadataOperandCount(void *Opaque, uint64_t Metadata) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataOperandCount(Metadata)
                : 0;
}

uint64_t pllvmBuilderMetadataOperand(void *Opaque, uint64_t Metadata,
                                     unsigned Index) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->metadataOperand(Metadata, Index)
             : InvalidHandle;
}

uint64_t pllvmBuilderMetadataStringValue(void *Opaque, uint64_t Metadata,
                                         char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Value =
      static_cast<Builder *>(Opaque)->metadataStringValue(Metadata);
  return copyString(Value, Buffer, Capacity);
}

uint64_t pllvmBuilderMetadataIntValue(void *Opaque, uint64_t Metadata) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataIntegerValue(Metadata)
                : 0;
}

uint64_t pllvmBuilderInstructionMetadata(void *Opaque, uint64_t Instruction,
                                         const char *Kind, size_t KindLength) {
  return Opaque
             ? static_cast<Builder *>(Opaque)->instructionMetadata(
                   Instruction, llvm::StringRef(Kind ? Kind : "", KindLength))
             : InvalidHandle;
}

uint64_t pllvmBuilderRet(void *Opaque, uint64_t Block, uint64_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->ret(Block, Value)
                : InvalidHandle;
}

int pllvmBuilderVerify(void *Opaque) {
  if (!Opaque)
    return 0;
  std::string Error;
  bool Valid = static_cast<Builder *>(Opaque)->verify(Error);
  if (!Valid)
    static_cast<Builder *>(Opaque)->setError(Error);
  return Valid ? 1 : 0;
}

uint64_t pllvmBuilderAttributeEnum(void *Opaque, const char *Name,
                                   size_t NameLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->attributeEnum(
                      llvm::StringRef(Name ? Name : "", NameLength))
                : InvalidHandle;
}

int pllvmBuilderAddFunctionAttr(void *Opaque, uint64_t Function,
                                uint64_t Attribute) {
  return Opaque && static_cast<Builder *>(Opaque)->addFunctionAttribute(
                       Function, Attribute)
             ? 1
             : 0;
}

uint64_t pllvmBuilderMetadataInt(void *Opaque, uint32_t Value) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataInteger(Value)
                : InvalidHandle;
}

uint64_t pllvmBuilderMetadataString(void *Opaque, const char *Text,
                                    size_t TextLength) {
  return Opaque ? static_cast<Builder *>(Opaque)->metadataString(
                      llvm::StringRef(Text ? Text : "", TextLength))
                : InvalidHandle;
}

int pllvmBuilderAddModuleFlag(void *Opaque, uint64_t Metadata, const char *Name,
                              size_t NameLength, unsigned Behavior) {
  return Opaque && static_cast<Builder *>(Opaque)->addModuleFlag(
                       Metadata, llvm::StringRef(Name ? Name : "", NameLength),
                       Behavior)
             ? 1
             : 0;
}

uint64_t pllvmBuilderFunctionName(void *Opaque, uint64_t Function, char *Buffer,
                                  size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Name = static_cast<Builder *>(Opaque)->functionName(Function);
  return copyString(Name, Buffer, Capacity);
}

// JIT-facing functions use the current builder. The JIT registers aliases with
// dots as well, matching the documented @pllvm.* spelling.
uint64_t pllvmCurrentModule() {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->module() : InvalidHandle;
}

uint64_t pllvmIntegerType(unsigned Bits) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->integerType(Bits) : InvalidHandle;
}

uint64_t pllvmFunctionType(uint64_t Result, const uint64_t *Params,
                           size_t Count, int VarArg) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->functionType(
                   Result, llvm::ArrayRef<uint64_t>(Params, Count), VarArg != 0)
             : InvalidHandle;
}

uint64_t pllvmFunction(uint64_t Type, const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->function(
                       Type, llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmGlobal(uint64_t Type, const char *Name, size_t NameLength,
                     int IsConstant) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->global(Type,
                               llvm::StringRef(Name ? Name : "", NameLength),
                               IsConstant != 0)
             : InvalidHandle;
}

uint64_t pllvmBlock(uint64_t Function, const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->block(Function,
                                  llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmParam(uint64_t Block, uint64_t Type, const char *Name,
                    size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->parameter(Block, Type,
                                  llvm::StringRef(Name ? Name : "", NameLength))
             : InvalidHandle;
}

uint64_t pllvmAdd(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->add(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmSub(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->sub(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmMul(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->mul(Block, Lhs, Rhs,
                                llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmAttribute(const char *Name, size_t NameLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeEnum(
                       llvm::StringRef(Name ? Name : "", NameLength))
                 : InvalidHandle;
}

uint64_t pllvmMetadataInt(uint32_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->metadataInteger(Value) : InvalidHandle;
}

uint64_t pllvmMetadataString(const char *Text, size_t TextLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->metadataString(
                       llvm::StringRef(Text ? Text : "", TextLength))
                 : InvalidHandle;
}

uint64_t pllvmInstruction(unsigned Opcode, uint64_t Block,
                          const uint64_t *Operands, size_t Count,
                          uint64_t Type) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->instruction(Opcode, Block,
                                    llvm::ArrayRef<uint64_t>(Operands, Count),
                                    Type)
             : InvalidHandle;
}

uint64_t pllvmAttributeString(const char *Name, size_t NameLength,
                              const char *Value, size_t ValueLength) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeString(
                       llvm::StringRef(Name ? Name : "", NameLength),
                       llvm::StringRef(Value ? Value : "", ValueLength))
                 : InvalidHandle;
}

uint64_t pllvmAttributeInt(const char *Name, size_t NameLength,
                           uint64_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeInteger(
                       llvm::StringRef(Name ? Name : "", NameLength), Value)
                 : InvalidHandle;
}

uint64_t pllvmAttributeType(const char *Name, size_t NameLength,
                            uint64_t Type) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->attributeType(
                       llvm::StringRef(Name ? Name : "", NameLength), Type)
                 : InvalidHandle;
}

uint64_t pllvmMetadataNode(const uint64_t *Operands, size_t Count) {
  Builder *Builder = Builder::getCurrent();
  return Builder
             ? Builder->metadataNode(llvm::ArrayRef<uint64_t>(Operands, Count))
             : InvalidHandle;
}

uint64_t pllvmAttachMetadata(uint64_t Instruction, const char *Kind,
                             size_t KindLength, uint64_t Metadata) {
  Builder *Builder = Builder::getCurrent();
  return Builder && Builder->attachMetadata(
                        Instruction,
                        llvm::StringRef(Kind ? Kind : "", KindLength), Metadata)
             ? 1
             : 0;
}

uint64_t pllvmNamedMetadata(const char *Name, size_t NameLength,
                            const uint64_t *Operands, size_t Count) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->namedMetadata(
                       llvm::StringRef(Name ? Name : "", NameLength),
                       llvm::ArrayRef<uint64_t>(Operands, Count))
                 : InvalidHandle;
}

uint64_t pllvmDiFile(const char *Filename, size_t FilenameLength,
                     const char *Directory, size_t DirectoryLength) {
  return pllvmBuilderDiFile(Builder::getCurrent(), Filename, FilenameLength,
                            Directory, DirectoryLength);
}

uint64_t pllvmDiCompileUnit(uint64_t File, const char *Producer,
                            size_t ProducerLength, unsigned Language,
                            int IsOptimized, const char *Flags,
                            size_t FlagsLength, unsigned RuntimeVersion,
                            unsigned EmissionKind) {
  return pllvmBuilderDiCompileUnit(Builder::getCurrent(), File, Producer,
                                   ProducerLength, Language, IsOptimized, Flags,
                                   FlagsLength, RuntimeVersion, EmissionKind);
}

uint64_t pllvmDiBasicType(const char *Name, size_t NameLength,
                          uint64_t SizeInBits, unsigned Encoding,
                          unsigned Flags) {
  return pllvmBuilderDiBasicType(Builder::getCurrent(), Name, NameLength,
                                 SizeInBits, Encoding, Flags);
}

uint64_t pllvmDiSubroutineType(const uint64_t *Types, size_t Count,
                               unsigned Flags) {
  return pllvmBuilderDiSubroutineType(Builder::getCurrent(), Types, Count,
                                      Flags);
}

uint64_t pllvmDiCompositeType(unsigned Kind, uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t SizeInBits, unsigned AlignInBits,
                              unsigned Flags, const uint64_t *Elements,
                              size_t Count) {
  return pllvmBuilderDiCompositeType(Builder::getCurrent(), Kind, Scope, Name,
                                     NameLength, File, Line, SizeInBits,
                                     AlignInBits, Flags, Elements, Count);
}

uint64_t pllvmDiMemberType(uint64_t Scope, const char *Name, size_t NameLength,
                           uint64_t File, unsigned Line, uint64_t SizeInBits,
                           unsigned AlignInBits, uint64_t OffsetInBits,
                           unsigned Flags, uint64_t Type) {
  return pllvmBuilderDiMemberType(Builder::getCurrent(), Scope, Name,
                                  NameLength, File, Line, SizeInBits,
                                  AlignInBits, OffsetInBits, Flags, Type);
}

uint64_t pllvmDiDerivedType(unsigned Kind, uint64_t Base, const char *Name,
                            size_t NameLength, uint64_t File, unsigned Line,
                            uint64_t SizeInBits, unsigned AlignInBits,
                            unsigned Flags, uint64_t Scope) {
  return pllvmBuilderDiDerivedType(Builder::getCurrent(), Kind, Base, Name,
                                   NameLength, File, Line, SizeInBits,
                                   AlignInBits, Flags, Scope);
}

uint64_t pllvmDiSubprogram(uint64_t Scope, const char *Name, size_t NameLength,
                           const char *LinkageName, size_t LinkageLength,
                           uint64_t File, unsigned Line, uint64_t Type,
                           unsigned ScopeLine, unsigned Flags,
                           unsigned SpFlags) {
  return pllvmBuilderDiSubprogram(Builder::getCurrent(), Scope, Name,
                                  NameLength, LinkageName, LinkageLength, File,
                                  Line, Type, ScopeLine, Flags, SpFlags);
}

uint64_t pllvmDiLocation(unsigned Line, unsigned Column, uint64_t Scope,
                         uint64_t InlinedAt) {
  return pllvmBuilderDiLocation(Builder::getCurrent(), Line, Column, Scope,
                                InlinedAt);
}

uint64_t pllvmDiLexicalBlock(uint64_t Scope, uint64_t File, unsigned Line,
                             unsigned Column) {
  return pllvmBuilderDiLexicalBlock(Builder::getCurrent(), Scope, File, Line,
                                    Column);
}

uint64_t pllvmDiLocalVariable(uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t Type, unsigned ArgNumber,
                              unsigned Flags) {
  return pllvmBuilderDiLocalVariable(Builder::getCurrent(), Scope, Name,
                                     NameLength, File, Line, Type, ArgNumber,
                                     Flags);
}

int pllvmAttachDebugLocation(uint64_t Instruction, uint64_t Location) {
  return pllvmBuilderAttachDebugLocation(Builder::getCurrent(), Instruction,
                                         Location);
}

int pllvmAttachSubprogram(uint64_t Function, uint64_t Subprogram) {
  return pllvmBuilderAttachSubprogram(Builder::getCurrent(), Function,
                                      Subprogram);
}

int pllvmFinalizeDebugInfo() {
  return pllvmBuilderFinalizeDebugInfo(Builder::getCurrent());
}

uint64_t pllvmMetadataKind(uint64_t Metadata, char *Buffer, size_t Capacity) {
  return pllvmBuilderMetadataKind(Builder::getCurrent(), Metadata, Buffer,
                                  Capacity);
}

uint64_t pllvmMetadataOperandCount(uint64_t Metadata) {
  return pllvmBuilderMetadataOperandCount(Builder::getCurrent(), Metadata);
}

uint64_t pllvmMetadataOperand(uint64_t Metadata, unsigned Index) {
  return pllvmBuilderMetadataOperand(Builder::getCurrent(), Metadata, Index);
}

uint64_t pllvmMetadataStringValue(uint64_t Metadata, char *Buffer,
                                  size_t Capacity) {
  return pllvmBuilderMetadataStringValue(Builder::getCurrent(), Metadata,
                                         Buffer, Capacity);
}

uint64_t pllvmMetadataIntValue(uint64_t Metadata) {
  return pllvmBuilderMetadataIntValue(Builder::getCurrent(), Metadata);
}

uint64_t pllvmInstructionMetadata(uint64_t Instruction, const char *Kind,
                                  size_t KindLength) {
  return pllvmBuilderInstructionMetadata(Builder::getCurrent(), Instruction,
                                         Kind, KindLength);
}

uint64_t pllvmRet(uint64_t Block, uint64_t Value) {
  Builder *Builder = Builder::getCurrent();
  return Builder ? Builder->ret(Block, Value) : InvalidHandle;
}

uint64_t pllvmError(const char *Message, size_t Length) {
  Builder *Builder = Builder::getCurrent();
  if (Message && Length != 0) {
    PendingJITError.assign(Message, Length);
    if (Builder)
      Builder->setError(PendingJITError);
  } else {
    PendingJITError.clear();
    if (Builder)
      Builder->clearError();
  }
  return 0;
}

void pllvmResetPendingError(void) { PendingJITError.clear(); }

uint64_t pllvmPendingError(char *Buffer, size_t Capacity) {
  return copyString(PendingJITError, Buffer, Capacity);
}

uint64_t pllvmVerifyModule() {
  Builder *Builder = Builder::getCurrent();
  if (!Builder)
    return 0;
  std::string Error;
  return Builder->verify(Error) ? 1 : 0;
}

int pllvmBuilderEraseFunction(void *Opaque, uint64_t Function) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseFunction(Function) ? 1 : 0;
}

int pllvmBuilderEraseInstruction(void *Opaque, uint64_t Instruction) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseInstruction(Instruction) ? 1 : 0;
}

int pllvmBuilderEraseBlock(void *Opaque, uint64_t Block) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseBlock(Block) ? 1 : 0;
}

int pllvmBuilderEraseGlobal(void *Opaque, uint64_t Global) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseGlobal(Global) ? 1 : 0;
}

int pllvmBuilderEraseMetadata(void *Opaque, uint64_t Metadata) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseMetadata(Metadata) ? 1 : 0;
}

int pllvmBuilderEraseNamedMetadata(void *Opaque, uint64_t Metadata) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->eraseNamedMetadata(Metadata) ? 1 : 0;
}

int pllvmBuilderReplaceAllUses(void *Opaque, uint64_t Value,
                               uint64_t Replacement) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->replaceAllUsesWith(Value, Replacement) ? 1 : 0;
}

uint64_t pllvmBuilderModuleTriple(void *Opaque, char *Buffer, size_t Capacity) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return copyString(B->getModule()->getTargetTriple().str(), Buffer, Capacity);
}

uint64_t pllvmBuilderModuleDataLayout(void *Opaque, char *Buffer,
                                      size_t Capacity) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return copyString(B->getModule()->getDataLayoutStr(), Buffer, Capacity);
}

void pllvmBuilderSetModuleDataLayout(void *Opaque, const char *Layout,
                                     size_t Length) {
  auto *B = static_cast<Builder *>(Opaque);
  if (B)
    B->getModule()->setDataLayout(
        llvm::StringRef(Layout ? Layout : "", Length));
}

int pllvmBuilderAddCallFunctionAttr(void *Opaque, uint64_t Call,
                                    uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallFunctionAttribute(Call, Attribute) ? 1 : 0;
}

int pllvmBuilderAddCallReturnAttr(void *Opaque, uint64_t Call,
                                  uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallReturnAttribute(Call, Attribute) ? 1 : 0;
}

int pllvmBuilderAddCallParamAttr(void *Opaque, uint64_t Call, unsigned Index,
                                 uint64_t Attribute) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->addCallParameterAttribute(Call, Index, Attribute) ? 1 : 0;
}

uint64_t pllvmBuilderAddOperandBundle(void *Opaque, uint64_t Call,
                                      const char *Tag, size_t TagLength,
                                      const uint64_t *Inputs, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  llvm::ArrayRef<uint64_t> InputHandles(
      Inputs ? llvm::ArrayRef<uint64_t>(Inputs, Count)
             : llvm::ArrayRef<uint64_t>());
  return B->addOperandBundle(Call, llvm::StringRef(Tag ? Tag : "", TagLength),
                             InputHandles)
             ? Call
             : InvalidHandle;
}

int pllvmBuilderIsValid(void *Opaque, uint64_t Handle) {
  auto *B = static_cast<Builder *>(Opaque);
  return B && B->isValidHandle(Handle) ? 1 : 0;
}

uint64_t pllvmBuilderPrint(void *Opaque, char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  std::string Text = static_cast<Builder *>(Opaque)->print();
  return copyString(Text, Buffer, Capacity);
}

uint64_t pllvmBuilderLastError(void *Opaque, char *Buffer, size_t Capacity) {
  if (!Opaque)
    return 0;
  return copyString(static_cast<Builder *>(Opaque)->lastError(), Buffer,
                    Capacity);
}

void pllvmBuilderClearError(void *Opaque) {
  if (Opaque)
    static_cast<Builder *>(Opaque)->clearError();
}

uint64_t pllvmBuilderTypeKind(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return static_cast<uint64_t>(B->typeKind(Type));
}

uint64_t pllvmTypeKind(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return static_cast<uint64_t>(B->typeKind(Type));
}

uint64_t pllvmBuilderTypeSize(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->typeSize(Type);
}

uint64_t pllvmTypeSize(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->typeSize(Type);
}

uint64_t pllvmBuilderTypeAlign(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->typeAlign(Type);
}

uint64_t pllvmTypeAlign(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->typeAlign(Type);
}

uint64_t pllvmBuilderStructFieldCount(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->structFieldCount(Type);
}

uint64_t pllvmStructFieldCount(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->structFieldCount(Type);
}

uint64_t pllvmBuilderStructField(void *Opaque, uint64_t Type, unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->structField(Type, Index);
}

uint64_t pllvmStructField(uint64_t Type, unsigned Index) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->structField(Type, Index);
}

uint64_t pllvmBuilderArrayLength(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->arrayLength(Type);
}

uint64_t pllvmArrayLength(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->arrayLength(Type);
}

uint64_t pllvmBuilderArrayElement(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->arrayElement(Type);
}

uint64_t pllvmArrayElement(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->arrayElement(Type);
}

uint64_t pllvmBuilderFunctionReturn(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->functionReturn(Type);
}

uint64_t pllvmFunctionReturn(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->functionReturn(Type);
}

uint64_t pllvmBuilderFunctionParamCount(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->functionParameterCount(Type);
}

uint64_t pllvmFunctionParamCount(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->functionParameterCount(Type);
}

uint64_t pllvmBuilderFunctionParam(void *Opaque, uint64_t Type,
                                   unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return InvalidHandle;
  return B->functionParameter(Type, Index);
}

uint64_t pllvmFunctionParam(uint64_t Type, unsigned Index) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return InvalidHandle;
  return B->functionParameter(Type, Index);
}

uint64_t pllvmBuilderFunctionVararg(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  if (!B)
    return 0;
  return B->isFunctionVarArg(Type) ? 1 : 0;
}

uint64_t pllvmFunctionVararg(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  if (!B)
    return 0;
  return B->isFunctionVarArg(Type) ? 1 : 0;
}

uint64_t pllvmBuilderTypeName(void *Opaque, uint64_t Type, char *Buffer,
                              size_t Capacity) {
  if (!Opaque)
    return 0;
  llvm::StringRef Name = static_cast<Builder *>(Opaque)->typeName(Type);
  return copyString(Name, Buffer, Capacity);
}

uint64_t pllvmTypeName(uint64_t Type, char *Buffer, size_t Capacity) {
  Builder *Builder = Builder::getCurrent();
  if (!Builder)
    return 0;
  llvm::StringRef Name = Builder->typeName(Type);
  return copyString(Name, Buffer, Capacity);
}

uint64_t pllvmBuilderBr(void *Opaque, uint64_t Block, uint64_t Target) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->br(Block, Target) : InvalidHandle;
}

uint64_t pllvmBr(uint64_t Block, uint64_t Target) {
  Builder *B = Builder::getCurrent();
  return B ? B->br(Block, Target) : InvalidHandle;
}

uint64_t pllvmBuilderCondBr(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t TrueBlock, uint64_t FalseBlock) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->condBr(Block, Condition, TrueBlock, FalseBlock) : InvalidHandle;
}

uint64_t pllvmCondBr(uint64_t Block, uint64_t Condition, uint64_t TrueBlock,
                     uint64_t FalseBlock) {
  Builder *B = Builder::getCurrent();
  return B ? B->condBr(Block, Condition, TrueBlock, FalseBlock) : InvalidHandle;
}

uint64_t pllvmBuilderIcmp(void *Opaque, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->icmp(decodeICmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmIcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs) {
  Builder *B = Builder::getCurrent();
  return B ? B->icmp(decodeICmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmBuilderFcmp(void *Opaque, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fcmp(decodeFCmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmFcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs) {
  Builder *B = Builder::getCurrent();
  return B ? B->fcmp(decodeFCmpPredicate(Predicate), Block, Lhs, Rhs)
           : InvalidHandle;
}

uint64_t pllvmBuilderFneg(void *Opaque, uint64_t Block, uint64_t Value,
                          const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fneg(Block, Value,
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmFneg(uint64_t Block, uint64_t Value, const char *Name,
                   size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->fneg(Block, Value,
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCall(void *Opaque, uint64_t Block, uint64_t Callee,
                          const uint64_t *Arguments, size_t Count,
                          const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->call(Block, Callee, llvm::ArrayRef<uint64_t>(Arguments, Count),
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmCall(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                   size_t Count, const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->call(Block, Callee, llvm::ArrayRef<uint64_t>(Arguments, Count),
                     llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderAlloca(void *Opaque, uint64_t Block, uint64_t Type,
                            uint64_t Count, uint32_t Alignment) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->createAlloca(Block, Type, Count, Alignment) : InvalidHandle;
}

uint64_t pllvmAlloca(uint64_t Block, uint64_t Type, uint64_t Count,
                     uint32_t Alignment) {
  Builder *B = Builder::getCurrent();
  return B ? B->createAlloca(Block, Type, Count, Alignment) : InvalidHandle;
}

uint64_t pllvmBuilderLoad(void *Opaque, uint64_t Block, uint64_t Type,
                          uint64_t Pointer, uint32_t Alignment,
                          int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->load(Block, Type, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmLoad(uint64_t Block, uint64_t Type, uint64_t Pointer,
                   uint32_t Alignment, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->load(Block, Type, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderStore(void *Opaque, uint64_t Block, uint64_t Value,
                           uint64_t Pointer, uint32_t Alignment,
                           int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->store(Block, Value, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmStore(uint64_t Block, uint64_t Value, uint64_t Pointer,
                    uint32_t Alignment, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->store(Block, Value, Pointer, Alignment, IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderGep(void *Opaque, uint64_t Block, uint64_t SourceType,
                         uint64_t Pointer, const uint64_t *Indices,
                         size_t Count, int Inbounds) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->gep(Block, SourceType, Pointer,
                    llvm::ArrayRef<uint64_t>(Indices, Count), Inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvmGep(uint64_t Block, uint64_t SourceType, uint64_t Pointer,
                  const uint64_t *Indices, size_t Count, int Inbounds) {
  Builder *B = Builder::getCurrent();
  return B ? B->gep(Block, SourceType, Pointer,
                    llvm::ArrayRef<uint64_t>(Indices, Count), Inbounds != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderCast(void *Opaque, unsigned Opcode, uint64_t Block,
                          uint64_t Value, uint64_t TargetType) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cast(Opcode, Block, Value, TargetType) : InvalidHandle;
}

uint64_t pllvmCast(unsigned Opcode, uint64_t Block, uint64_t Value,
                   uint64_t TargetType) {
  Builder *B = Builder::getCurrent();
  return B ? B->cast(Opcode, Block, Value, TargetType) : InvalidHandle;
}

uint64_t pllvmBuilderSelect(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t TrueValue, uint64_t FalseValue) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->select(Block, Condition, TrueValue, FalseValue) : InvalidHandle;
}

uint64_t pllvmSelect(uint64_t Block, uint64_t Condition, uint64_t TrueValue,
                     uint64_t FalseValue) {
  Builder *B = Builder::getCurrent();
  return B ? B->select(Block, Condition, TrueValue, FalseValue) : InvalidHandle;
}

uint64_t pllvmBuilderPhi(void *Opaque, uint64_t Block, uint64_t Type,
                         const uint64_t *Values, const uint64_t *Blocks,
                         size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->phi(Block, Type, llvm::ArrayRef<uint64_t>(Values, Count),
                    llvm::ArrayRef<uint64_t>(Blocks, Count))
           : InvalidHandle;
}

uint64_t pllvmPhi(uint64_t Block, uint64_t Type, const uint64_t *Values,
                  const uint64_t *Blocks, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->phi(Block, Type, llvm::ArrayRef<uint64_t>(Values, Count),
                    llvm::ArrayRef<uint64_t>(Blocks, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderSwitch(void *Opaque, uint64_t Block, uint64_t Condition,
                            uint64_t DefaultBlock, const uint64_t *CaseValues,
                            const uint64_t *CaseBlocks, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->switchInst(Block, Condition, DefaultBlock,
                           llvm::ArrayRef<uint64_t>(CaseValues, Count),
                           llvm::ArrayRef<uint64_t>(CaseBlocks, Count))
           : InvalidHandle;
}

uint64_t pllvmSwitch(uint64_t Block, uint64_t Condition, uint64_t DefaultBlock,
                     const uint64_t *CaseValues, const uint64_t *CaseBlocks,
                     size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->switchInst(Block, Condition, DefaultBlock,
                           llvm::ArrayRef<uint64_t>(CaseValues, Count),
                           llvm::ArrayRef<uint64_t>(CaseBlocks, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderIndirectBr(void *Opaque, uint64_t Block, uint64_t Address,
                                const uint64_t *Destinations, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->indirectBr(Block, Address,
                           llvm::ArrayRef<uint64_t>(Destinations, Count))
           : InvalidHandle;
}

uint64_t pllvmIndirectBr(uint64_t Block, uint64_t Address,
                         const uint64_t *Destinations, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->indirectBr(Block, Address,
                           llvm::ArrayRef<uint64_t>(Destinations, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderInvoke(void *Opaque, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t NormalBlock, uint64_t UnwindBlock,
                            const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->invoke(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count), NormalBlock,
                       UnwindBlock,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmInvoke(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t NormalBlock, uint64_t UnwindBlock,
                     const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->invoke(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count), NormalBlock,
                       UnwindBlock,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCallbr(void *Opaque, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t FallthroughBlock,
                            const uint64_t *IndirectBlocks,
                            size_t IndirectCount, const char *Name,
                            size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->callBr(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count),
                       FallthroughBlock,
                       llvm::ArrayRef<uint64_t>(IndirectBlocks, IndirectCount),
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmCallbr(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t FallthroughBlock,
                     const uint64_t *IndirectBlocks, size_t IndirectCount,
                     const char *Name, size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->callBr(Block, Callee,
                       llvm::ArrayRef<uint64_t>(Arguments, Count),
                       FallthroughBlock,
                       llvm::ArrayRef<uint64_t>(IndirectBlocks, IndirectCount),
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderResume(void *Opaque, uint64_t Block, uint64_t Value) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->resume(Block, Value) : InvalidHandle;
}

uint64_t pllvmResume(uint64_t Block, uint64_t Value) {
  Builder *B = Builder::getCurrent();
  return B ? B->resume(Block, Value) : InvalidHandle;
}

uint64_t pllvmBuilderUnreachable(void *Opaque, uint64_t Block) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->unreachable(Block) : InvalidHandle;
}

uint64_t pllvmUnreachable(uint64_t Block) {
  Builder *B = Builder::getCurrent();
  return B ? B->unreachable(Block) : InvalidHandle;
}

uint64_t pllvmBuilderFence(void *Opaque, uint64_t Block, unsigned Ordering,
                           const char *SyncScope, size_t ScopeLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->fence(Block, Ordering,
                      llvm::StringRef(SyncScope ? SyncScope : "", ScopeLength))
           : InvalidHandle;
}

uint64_t pllvmFence(uint64_t Block, unsigned Ordering, const char *SyncScope,
                    size_t ScopeLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->fence(Block, Ordering,
                      llvm::StringRef(SyncScope ? SyncScope : "", ScopeLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderCmpxchg(void *Opaque, uint64_t Block, uint64_t Pointer,
                             uint64_t Compare, uint64_t NewValue,
                             unsigned SuccessOrdering, unsigned FailureOrdering,
                             int Weak) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cmpxchg(Block, Pointer, Compare, NewValue, SuccessOrdering,
                        FailureOrdering, Weak != 0)
           : InvalidHandle;
}

uint64_t pllvmCmpxchg(uint64_t Block, uint64_t Pointer, uint64_t Compare,
                      uint64_t NewValue, unsigned SuccessOrdering,
                      unsigned FailureOrdering, int Weak) {
  Builder *B = Builder::getCurrent();
  return B ? B->cmpxchg(Block, Pointer, Compare, NewValue, SuccessOrdering,
                        FailureOrdering, Weak != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderAtomicrmw(void *Opaque, uint64_t Block, unsigned Operation,
                               uint64_t Pointer, uint64_t Value,
                               unsigned Ordering, int IsVolatile) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->atomicrmw(Block, Operation, Pointer, Value, Ordering,
                          IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmAtomicrmw(uint64_t Block, unsigned Operation, uint64_t Pointer,
                        uint64_t Value, unsigned Ordering, int IsVolatile) {
  Builder *B = Builder::getCurrent();
  return B ? B->atomicrmw(Block, Operation, Pointer, Value, Ordering,
                          IsVolatile != 0)
           : InvalidHandle;
}

uint64_t pllvmBuilderExtractElement(void *Opaque, uint64_t Block,
                                    uint64_t Vector, uint64_t Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->extractElement(Block, Vector, Index) : InvalidHandle;
}

uint64_t pllvmExtractElement(uint64_t Block, uint64_t Vector, uint64_t Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->extractElement(Block, Vector, Index) : InvalidHandle;
}

uint64_t pllvmBuilderInsertElement(void *Opaque, uint64_t Block,
                                   uint64_t Vector, uint64_t Value,
                                   uint64_t Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->insertElement(Block, Vector, Value, Index) : InvalidHandle;
}

uint64_t pllvmInsertElement(uint64_t Block, uint64_t Vector, uint64_t Value,
                            uint64_t Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->insertElement(Block, Vector, Value, Index) : InvalidHandle;
}

uint64_t pllvmBuilderShuffleVector(void *Opaque, uint64_t Block, uint64_t First,
                                   uint64_t Second, uint64_t Mask) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->shuffleVector(Block, First, Second, Mask) : InvalidHandle;
}

uint64_t pllvmShuffleVector(uint64_t Block, uint64_t First, uint64_t Second,
                            uint64_t Mask) {
  Builder *B = Builder::getCurrent();
  return B ? B->shuffleVector(Block, First, Second, Mask) : InvalidHandle;
}

uint64_t pllvmBuilderExtractValue(void *Opaque, uint64_t Block,
                                  uint64_t Aggregate, unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->extractValue(Block, Aggregate, Index) : InvalidHandle;
}

uint64_t pllvmExtractValue(uint64_t Block, uint64_t Aggregate, unsigned Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->extractValue(Block, Aggregate, Index) : InvalidHandle;
}

uint64_t pllvmBuilderInsertValue(void *Opaque, uint64_t Block,
                                 uint64_t Aggregate, uint64_t Value,
                                 unsigned Index) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->insertValue(Block, Aggregate, Value, Index) : InvalidHandle;
}

uint64_t pllvmInsertValue(uint64_t Block, uint64_t Aggregate, uint64_t Value,
                          unsigned Index) {
  Builder *B = Builder::getCurrent();
  return B ? B->insertValue(Block, Aggregate, Value, Index) : InvalidHandle;
}

uint64_t pllvmBuilderVaArg(void *Opaque, uint64_t Block, uint64_t List,
                           uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->vaArg(Block, List, Type) : InvalidHandle;
}

uint64_t pllvmVaArg(uint64_t Block, uint64_t List, uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->vaArg(Block, List, Type) : InvalidHandle;
}

uint64_t pllvmBuilderLandingPad(void *Opaque, uint64_t Block, uint64_t Type,
                                uint64_t Personality, uint64_t Clause) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->landingPad(Block, Type, Personality, Clause) : InvalidHandle;
}

uint64_t pllvmLandingPad(uint64_t Block, uint64_t Type, uint64_t Personality,
                         uint64_t Clause) {
  Builder *B = Builder::getCurrent();
  return B ? B->landingPad(Block, Type, Personality, Clause) : InvalidHandle;
}

uint64_t pllvmBuilderCatchPad(void *Opaque, uint64_t Block, uint64_t Type,
                              const uint64_t *Arguments, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchPad(Block, Type,
                         llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmCatchPad(uint64_t Block, uint64_t Type, const uint64_t *Arguments,
                       size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchPad(Block, Type,
                         llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCleanupPad(void *Opaque, uint64_t Block, uint64_t Type,
                                const uint64_t *Arguments, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cleanupPad(Block, Type,
                           llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmCleanupPad(uint64_t Block, uint64_t Type,
                         const uint64_t *Arguments, size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->cleanupPad(Block, Type,
                           llvm::ArrayRef<uint64_t>(Arguments, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCatchSwitch(void *Opaque, uint64_t Block,
                                 uint64_t ParentPad, uint64_t DefaultPad,
                                 const uint64_t *Handlers, size_t Count) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchSwitch(Block, ParentPad, DefaultPad,
                            llvm::ArrayRef<uint64_t>(Handlers, Count))
           : InvalidHandle;
}

uint64_t pllvmCatchSwitch(uint64_t Block, uint64_t ParentPad,
                          uint64_t DefaultPad, const uint64_t *Handlers,
                          size_t Count) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchSwitch(Block, ParentPad, DefaultPad,
                            llvm::ArrayRef<uint64_t>(Handlers, Count))
           : InvalidHandle;
}

uint64_t pllvmBuilderCatchRet(void *Opaque, uint64_t Block, uint64_t CatchPad,
                              uint64_t Target) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->catchRet(Block, CatchPad, Target) : InvalidHandle;
}

uint64_t pllvmCatchRet(uint64_t Block, uint64_t CatchPad, uint64_t Target) {
  Builder *B = Builder::getCurrent();
  return B ? B->catchRet(Block, CatchPad, Target) : InvalidHandle;
}

uint64_t pllvmBuilderCleanupRet(void *Opaque, uint64_t Block,
                                uint64_t CleanupPad, uint64_t UnwindTarget) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->cleanupRet(Block, CleanupPad, UnwindTarget) : InvalidHandle;
}

uint64_t pllvmCleanupRet(uint64_t Block, uint64_t CleanupPad,
                         uint64_t UnwindTarget) {
  Builder *B = Builder::getCurrent();
  return B ? B->cleanupRet(Block, CleanupPad, UnwindTarget) : InvalidHandle;
}

uint64_t pllvmBuilderFreeze(void *Opaque, uint64_t Block, uint64_t Value,
                            const char *Name, size_t NameLength) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->freeze(Block, Value,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmFreeze(uint64_t Block, uint64_t Value, const char *Name,
                     size_t NameLength) {
  Builder *B = Builder::getCurrent();
  return B ? B->freeze(Block, Value,
                       llvm::StringRef(Name ? Name : "", NameLength))
           : InvalidHandle;
}

uint64_t pllvmBuilderConstantZero(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->constantZero(Type) : InvalidHandle;
}

uint64_t pllvmConstantZero(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->constantZero(Type) : InvalidHandle;
}

uint64_t pllvmBuilderConstantNull(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->constantNull(Type) : InvalidHandle;
}

uint64_t pllvmConstantNull(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->constantNull(Type) : InvalidHandle;
}

uint64_t pllvmBuilderUndef(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->undef(Type) : InvalidHandle;
}

uint64_t pllvmUndef(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->undef(Type) : InvalidHandle;
}

uint64_t pllvmBuilderPoison(void *Opaque, uint64_t Type) {
  auto *B = static_cast<Builder *>(Opaque);
  return B ? B->poison(Type) : InvalidHandle;
}

uint64_t pllvmPoison(uint64_t Type) {
  Builder *B = Builder::getCurrent();
  return B ? B->poison(Type) : InvalidHandle;
}

} // extern "C"

} // namespace pllvm::builder
