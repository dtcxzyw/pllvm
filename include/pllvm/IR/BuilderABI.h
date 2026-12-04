// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_IR_BUILDERABI_H
#define PLLVM_IR_BUILDERABI_H

#include <cstddef>
#include <cstdint>

/// C ABI used by JIT-compiled meta code. Handles are opaque 64-bit values.
extern "C" {

void *pllvmBuilderCreate(const char *Name, size_t NameLength,
                         const char *Triple, size_t TripleLength);
void pllvmBuilderDestroy(void *Builder);
void pllvmBuilderSetCurrent(void *Builder);

uint64_t pllvmBuilderModule(void *Builder);
uint64_t pllvmBuilderIntegerType(void *Builder, unsigned Bits);
uint64_t pllvmBuilderFloatType(void *Builder, unsigned Kind);
uint64_t pllvmBuilderPointerType(void *Builder, unsigned AddressSpace);
uint64_t pllvmBuilderArrayType(void *Builder, uint64_t Element, uint64_t Count);
uint64_t pllvmBuilderVectorType(void *Builder, uint64_t Element, uint64_t Count,
                                int Scalable);
uint64_t pllvmBuilderStructType(void *Builder, const uint64_t *Fields,
                                size_t Count, int Packed);
uint64_t pllvmBuilderStructTypeNamed(void *Builder, const uint64_t *Fields,
                                     size_t Count, int Packed, const char *Name,
                                     size_t NameLength);
uint64_t pllvmBuilderFunctionType(void *Builder, uint64_t Result,
                                  const uint64_t *Params, size_t Count,
                                  int VarArg);
uint64_t pllvmBuilderFunction(void *Builder, uint64_t Type, const char *Name,
                              size_t NameLength, unsigned Linkage);
uint64_t pllvmBuilderGlobal(void *Builder, uint64_t Type, const char *Name,
                            size_t NameLength, int IsConstant);
uint64_t pllvmBuilderAlias(void *Builder, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Aliasee,
                           unsigned Linkage);
uint64_t pllvmBuilderIfunc(void *Builder, uint64_t Type, const char *Name,
                           size_t NameLength, uint64_t Resolver,
                           unsigned Linkage);
int pllvmBuilderSetFunctionLinkage(void *Builder, uint64_t Function,
                                   unsigned Linkage);
int pllvmBuilderSetFunctionVisibility(void *Builder, uint64_t Function,
                                      unsigned Visibility);
int pllvmBuilderSetFunctionCallingConv(void *Builder, uint64_t Function,
                                       unsigned Convention);
int pllvmBuilderSetFunctionDsoLocal(void *Builder, uint64_t Function,
                                    int DsoLocal);
int pllvmBuilderSetFunctionUnnamedAddr(void *Builder, uint64_t Function,
                                       unsigned Kind);
int pllvmBuilderSetFunctionSection(void *Builder, uint64_t Function,
                                   const char *Section, size_t SectionLength);
int pllvmBuilderSetFunctionComdat(void *Builder, uint64_t Function,
                                  const char *Name, size_t NameLength);
int pllvmBuilderSetGlobalLinkage(void *Builder, uint64_t Global,
                                 unsigned Linkage);
int pllvmBuilderSetGlobalVisibility(void *Builder, uint64_t Global,
                                    unsigned Visibility);
int pllvmBuilderSetGlobalThreadLocal(void *Builder, uint64_t Global,
                                     int ThreadLocal, unsigned Model);
int pllvmBuilderSetGlobalDsoLocal(void *Builder, uint64_t Global, int DsoLocal);
int pllvmBuilderSetGlobalUnnamedAddr(void *Builder, uint64_t Global,
                                     unsigned Kind);
int pllvmBuilderSetGlobalSection(void *Builder, uint64_t Global,
                                 const char *Section, size_t SectionLength);
int pllvmBuilderSetGlobalComdat(void *Builder, uint64_t Global,
                                const char *Name, size_t NameLength);
int pllvmBuilderSetGlobalAlignment(void *Builder, uint64_t Global,
                                   uint64_t Alignment);
int pllvmBuilderSetGlobalExternallyInitialized(void *Builder, uint64_t Global,
                                               int Value);
int pllvmBuilderSetGlobalInitializer(void *Builder, uint64_t Global,
                                     uint64_t Value);
int pllvmBuilderAddReturnAttr(void *Builder, uint64_t Function,
                              uint64_t Attribute);
int pllvmBuilderAddParamAttr(void *Builder, uint64_t Function, unsigned Index,
                             uint64_t Attribute);
int pllvmBuilderAddGlobalAttr(void *Builder, uint64_t Global,
                              uint64_t Attribute);
uint64_t pllvmBuilderConstantFloat(void *Builder, uint64_t Type, double Value);
uint64_t pllvmBuilderConstantFloatBits(void *Builder, uint64_t Type,
                                       uint64_t Bits, unsigned Width);
uint64_t pllvmBuilderConstantString(void *Builder, uint64_t Type,
                                    const char *Value, size_t ValueLength);
uint64_t pllvmBuilderConstantArray(void *Builder, uint64_t Type,
                                   const uint64_t *Elements, size_t Count);
uint64_t pllvmBuilderConstantStruct(void *Builder, uint64_t Type,
                                    const uint64_t *Elements, size_t Count);
uint64_t pllvmBuilderConstantVector(void *Builder, uint64_t Type,
                                    const uint64_t *Elements, size_t Count);
uint64_t pllvmBuilderConstantInlineAsm(void *Builder, uint64_t FunctionType,
                                       const char *AsmString, size_t AsmLength,
                                       const char *Constraints,
                                       size_t ConstraintsLength,
                                       int SideEffects);
uint64_t pllvmBuilderConstantBlockAddress(void *Builder, uint64_t Function,
                                          uint64_t Block);
uint64_t pllvmBuilderConstantExpr(void *Builder, unsigned Opcode, uint64_t Type,
                                  const uint64_t *Operands, size_t Count,
                                  unsigned Predicate);
uint64_t pllvmBuilderMetadataDistinctNode(void *Builder,
                                          const uint64_t *Operands,
                                          size_t Count);
uint64_t pllvmBuilderMetadataFloat(void *Builder, double Value);
uint64_t pllvmBuilderMetadataNull(void *Builder);
uint64_t pllvmBuilderMetadataGlobal(void *Builder, uint64_t Value);
int pllvmBuilderAttachValueMetadata(void *Builder, uint64_t Value,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata);

uint64_t pllvmBuilderBlock(void *Builder, uint64_t Function, const char *Name,
                           size_t NameLength);
uint64_t pllvmBuilderParam(void *Builder, uint64_t Block, uint64_t Type,
                           const char *Name, size_t NameLength);
uint64_t pllvmBuilderGlobalInAddressSpace(void *Builder, uint64_t Type,
                                          const char *Name, size_t NameLength,
                                          int IsConstant,
                                          unsigned AddressSpace);
uint64_t pllvmBuilderConstantInt(void *Builder, uint64_t Type, uint64_t Value);
uint64_t pllvmBuilderInstruction(void *Builder, unsigned Opcode, uint64_t Block,
                                 const uint64_t *Operands, size_t Count,
                                 uint64_t Type);
uint64_t pllvmBuilderAttributeString(void *Builder, const char *Name,
                                     size_t NameLength, const char *Value,
                                     size_t ValueLength);
uint64_t pllvmBuilderAttributeInt(void *Builder, const char *Name,
                                  size_t NameLength, uint64_t Value);
uint64_t pllvmBuilderAttributeType(void *Builder, const char *Name,
                                   size_t NameLength, uint64_t Type);
uint64_t pllvmBuilderMetadataNode(void *Builder, const uint64_t *Operands,
                                  size_t Count);
uint64_t pllvmBuilderAttachMetadata(void *Builder, uint64_t Instruction,
                                    const char *Kind, size_t KindLength,
                                    uint64_t Metadata);
uint64_t pllvmBuilderNamedMetadata(void *Builder, const char *Name,
                                   size_t NameLength, const uint64_t *Operands,
                                   size_t Count);
uint64_t pllvmBuilderAttributeEnum(void *Builder, const char *Name,
                                   size_t NameLength);
int pllvmBuilderAddFunctionAttr(void *Builder, uint64_t Function,
                                uint64_t Attribute);
uint64_t pllvmBuilderMetadataString(void *Builder, const char *Text,
                                    size_t TextLength);
uint64_t pllvmBuilderMetadataInt(void *Builder, uint32_t Value);
uint64_t pllvmBuilderDiFile(void *Builder, const char *Filename,
                            size_t FilenameLength, const char *Directory,
                            size_t DirectoryLength);
uint64_t pllvmBuilderDiCompileUnit(void *Builder, uint64_t File,
                                   const char *Producer, size_t ProducerLength,
                                   unsigned Language, int IsOptimized,
                                   const char *Flags, size_t FlagsLength,
                                   unsigned RuntimeVersion,
                                   unsigned EmissionKind);
uint64_t pllvmBuilderDiBasicType(void *Builder, const char *Name,
                                 size_t NameLength, uint64_t SizeInBits,
                                 unsigned Encoding, unsigned Flags);
uint64_t pllvmBuilderDiSubroutineType(void *Builder, const uint64_t *Types,
                                      size_t Count, unsigned Flags);
uint64_t pllvmBuilderDiCompositeType(void *Builder, unsigned Kind,
                                     uint64_t Scope, const char *Name,
                                     size_t NameLength, uint64_t File,
                                     unsigned Line, uint64_t SizeInBits,
                                     unsigned AlignInBits, unsigned Flags,
                                     const uint64_t *Elements, size_t Count);
uint64_t pllvmBuilderDiMemberType(void *Builder, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  uint64_t File, unsigned Line,
                                  uint64_t SizeInBits, unsigned AlignInBits,
                                  uint64_t OffsetInBits, unsigned Flags,
                                  uint64_t Type);
uint64_t pllvmBuilderDiDerivedType(void *Builder, unsigned Kind, uint64_t Base,
                                   const char *Name, size_t NameLength,
                                   uint64_t File, unsigned Line,
                                   uint64_t SizeInBits, unsigned AlignInBits,
                                   unsigned Flags, uint64_t Scope);
uint64_t pllvmBuilderDiSubprogram(void *Builder, uint64_t Scope,
                                  const char *Name, size_t NameLength,
                                  const char *LinkageName, size_t LinkageLength,
                                  uint64_t File, unsigned Line, uint64_t Type,
                                  unsigned ScopeLine, unsigned Flags,
                                  unsigned SpFlags);
uint64_t pllvmBuilderDiLocation(void *Builder, unsigned Line, unsigned Column,
                                uint64_t Scope, uint64_t InlinedAt);
uint64_t pllvmBuilderDiLexicalBlock(void *Builder, uint64_t Scope,
                                    uint64_t File, unsigned Line,
                                    unsigned Column);
uint64_t pllvmBuilderDiLocalVariable(void *Builder, uint64_t Scope,
                                     const char *Name, size_t NameLength,
                                     uint64_t File, unsigned Line,
                                     uint64_t Type, unsigned ArgNumber,
                                     unsigned Flags);
int pllvmBuilderAttachDebugLocation(void *Builder, uint64_t Instruction,
                                    uint64_t Location);
int pllvmBuilderAttachSubprogram(void *Builder, uint64_t Function,
                                 uint64_t Subprogram);
int pllvmBuilderFinalizeDebugInfo(void *Builder);
uint64_t pllvmBuilderMetadataKind(void *Builder, uint64_t Metadata,
                                  char *Buffer, size_t Capacity);
uint64_t pllvmBuilderMetadataOperandCount(void *Builder, uint64_t Metadata);
uint64_t pllvmBuilderMetadataOperand(void *Builder, uint64_t Metadata,
                                     unsigned Index);
uint64_t pllvmBuilderMetadataStringValue(void *Builder, uint64_t Metadata,
                                         char *Buffer, size_t Capacity);
uint64_t pllvmBuilderMetadataIntValue(void *Builder, uint64_t Metadata);
uint64_t pllvmBuilderInstructionMetadata(void *Builder, uint64_t Instruction,
                                         const char *Kind, size_t KindLength);
int pllvmBuilderAddModuleFlag(void *Builder, uint64_t Metadata,
                              const char *Name, size_t NameLength,
                              unsigned Behavior);
uint64_t pllvmBuilderFunctionName(void *Builder, uint64_t Function,
                                  char *Buffer, size_t Capacity);
int pllvmBuilderEraseFunction(void *Builder, uint64_t Function);
int pllvmBuilderEraseInstruction(void *Builder, uint64_t Instruction);
int pllvmBuilderEraseBlock(void *Builder, uint64_t Block);
int pllvmBuilderEraseGlobal(void *Builder, uint64_t Global);
int pllvmBuilderEraseMetadata(void *Builder, uint64_t Metadata);
int pllvmBuilderEraseNamedMetadata(void *Builder, uint64_t Metadata);
int pllvmBuilderReplaceAllUses(void *Builder, uint64_t Value,
                               uint64_t Replacement);
uint64_t pllvmBuilderModuleTriple(void *Builder, char *Buffer, size_t Capacity);
uint64_t pllvmBuilderModuleDataLayout(void *Builder, char *Buffer,
                                      size_t Capacity);
void pllvmBuilderSetModuleDataLayout(void *Builder, const char *Layout,
                                     size_t Length);
int pllvmBuilderAddCallFunctionAttr(void *Builder, uint64_t Call,
                                    uint64_t Attribute);
int pllvmBuilderAddCallReturnAttr(void *Builder, uint64_t Call,
                                  uint64_t Attribute);
int pllvmBuilderAddCallParamAttr(void *Builder, uint64_t Call, unsigned Index,
                                 uint64_t Attribute);
uint64_t pllvmBuilderAddOperandBundle(void *Builder, uint64_t Call,
                                      const char *Tag, size_t TagLength,
                                      const uint64_t *Inputs, size_t Count);
int pllvmBuilderIsValid(void *Builder, uint64_t Handle);
uint64_t pllvmBuilderPrint(void *Builder, char *Buffer, size_t Capacity);
uint64_t pllvmBuilderLastError(void *Builder, char *Buffer, size_t Capacity);
void pllvmBuilderClearError(void *Builder);

uint64_t pllvmBuilderTypeKind(void *Builder, uint64_t Type);
uint64_t pllvmBuilderTypeSize(void *Builder, uint64_t Type);
uint64_t pllvmBuilderTypeAlign(void *Builder, uint64_t Type);
uint64_t pllvmBuilderStructFieldCount(void *Builder, uint64_t Type);
uint64_t pllvmBuilderStructField(void *Builder, uint64_t Type, unsigned Index);
uint64_t pllvmBuilderArrayLength(void *Builder, uint64_t Type);
uint64_t pllvmBuilderArrayElement(void *Builder, uint64_t Type);
uint64_t pllvmBuilderFunctionReturn(void *Builder, uint64_t Type);
uint64_t pllvmBuilderFunctionParamCount(void *Builder, uint64_t Type);
uint64_t pllvmBuilderFunctionParam(void *Builder, uint64_t Type,
                                   unsigned Index);
uint64_t pllvmBuilderFunctionVararg(void *Builder, uint64_t Type);
uint64_t pllvmBuilderTypeName(void *Builder, uint64_t Type, char *Buffer,
                              size_t Capacity);
uint64_t pllvmBuilderBr(void *Builder, uint64_t Block, uint64_t Target);
uint64_t pllvmBuilderCondBr(void *Builder, uint64_t Block, uint64_t Condition,
                            uint64_t TrueBlock, uint64_t FalseBlock);
uint64_t pllvmBuilderIcmp(void *Builder, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs);
uint64_t pllvmBuilderFcmp(void *Builder, unsigned Predicate, uint64_t Block,
                          uint64_t Lhs, uint64_t Rhs);
uint64_t pllvmBuilderFneg(void *Builder, uint64_t Block, uint64_t Value,
                          const char *Name, size_t NameLength);
uint64_t pllvmBuilderCall(void *Builder, uint64_t Block, uint64_t Callee,
                          const uint64_t *Arguments, size_t Count,
                          const char *Name, size_t NameLength);
uint64_t pllvmBuilderAlloca(void *Builder, uint64_t Block, uint64_t Type,
                            uint64_t Count, uint32_t Alignment);
uint64_t pllvmBuilderLoad(void *Builder, uint64_t Block, uint64_t Type,
                          uint64_t Pointer, uint32_t Alignment, int IsVolatile);
uint64_t pllvmBuilderStore(void *Builder, uint64_t Block, uint64_t Value,
                           uint64_t Pointer, uint32_t Alignment,
                           int IsVolatile);
uint64_t pllvmBuilderGep(void *Builder, uint64_t Block, uint64_t SourceType,
                         uint64_t Pointer, const uint64_t *Indices,
                         size_t Count, int Inbounds);
uint64_t pllvmBuilderCast(void *Builder, unsigned Opcode, uint64_t Block,
                          uint64_t Value, uint64_t TargetType);
uint64_t pllvmBuilderSelect(void *Builder, uint64_t Block, uint64_t Condition,
                            uint64_t TrueValue, uint64_t FalseValue);
uint64_t pllvmBuilderPhi(void *Builder, uint64_t Block, uint64_t Type,
                         const uint64_t *Values, const uint64_t *Blocks,
                         size_t Count);
uint64_t pllvmBuilderSwitch(void *Builder, uint64_t Block, uint64_t Condition,
                            uint64_t DefaultBlock, const uint64_t *CaseValues,
                            const uint64_t *CaseBlocks, size_t Count);
uint64_t pllvmBuilderIndirectBr(void *Builder, uint64_t Block, uint64_t Address,
                                const uint64_t *Destinations, size_t Count);
uint64_t pllvmBuilderInvoke(void *Builder, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t NormalBlock, uint64_t UnwindBlock,
                            const char *Name, size_t NameLength);
uint64_t pllvmBuilderCallbr(void *Builder, uint64_t Block, uint64_t Callee,
                            const uint64_t *Arguments, size_t Count,
                            uint64_t FallthroughBlock,
                            const uint64_t *IndirectBlocks,
                            size_t IndirectCount, const char *Name,
                            size_t NameLength);
uint64_t pllvmBuilderResume(void *Builder, uint64_t Block, uint64_t Value);
uint64_t pllvmBuilderUnreachable(void *Builder, uint64_t Block);
uint64_t pllvmBuilderFence(void *Builder, uint64_t Block, unsigned Ordering,
                           const char *SyncScope, size_t ScopeLength);
uint64_t pllvmBuilderCmpxchg(void *Builder, uint64_t Block, uint64_t Pointer,
                             uint64_t Compare, uint64_t NewValue,
                             unsigned SuccessOrdering, unsigned FailureOrdering,
                             int Weak);
uint64_t pllvmBuilderAtomicrmw(void *Builder, uint64_t Block,
                               unsigned Operation, uint64_t Pointer,
                               uint64_t Value, unsigned Ordering,
                               int IsVolatile);
uint64_t pllvmBuilderExtractElement(void *Builder, uint64_t Block,
                                    uint64_t Vector, uint64_t Index);
uint64_t pllvmBuilderInsertElement(void *Builder, uint64_t Block,
                                   uint64_t Vector, uint64_t Value,
                                   uint64_t Index);
uint64_t pllvmBuilderShuffleVector(void *Builder, uint64_t Block,
                                   uint64_t First, uint64_t Second,
                                   uint64_t Mask);
uint64_t pllvmBuilderExtractValue(void *Builder, uint64_t Block,
                                  uint64_t Aggregate, unsigned Index);
uint64_t pllvmBuilderInsertValue(void *Builder, uint64_t Block,
                                 uint64_t Aggregate, uint64_t Value,
                                 unsigned Index);
uint64_t pllvmBuilderVaArg(void *Builder, uint64_t Block, uint64_t List,
                           uint64_t Type);
uint64_t pllvmBuilderLandingPad(void *Builder, uint64_t Block, uint64_t Type,
                                uint64_t Personality, uint64_t Clause);
uint64_t pllvmBuilderCatchPad(void *Builder, uint64_t Block, uint64_t Type,
                              const uint64_t *Arguments, size_t Count);
uint64_t pllvmBuilderCleanupPad(void *Builder, uint64_t Block, uint64_t Type,
                                const uint64_t *Arguments, size_t Count);
uint64_t pllvmBuilderCatchSwitch(void *Builder, uint64_t Block,
                                 uint64_t ParentPad, uint64_t DefaultPad,
                                 const uint64_t *Handlers, size_t Count);
uint64_t pllvmBuilderCatchRet(void *Builder, uint64_t Block, uint64_t CatchPad,
                              uint64_t Target);
uint64_t pllvmBuilderCleanupRet(void *Builder, uint64_t Block,
                                uint64_t CleanupPad, uint64_t UnwindTarget);
uint64_t pllvmBuilderFreeze(void *Builder, uint64_t Block, uint64_t Value,
                            const char *Name, size_t NameLength);
uint64_t pllvmBuilderConstantZero(void *Builder, uint64_t Type);
uint64_t pllvmBuilderConstantNull(void *Builder, uint64_t Type);
uint64_t pllvmBuilderUndef(void *Builder, uint64_t Type);
uint64_t pllvmBuilderPoison(void *Builder, uint64_t Type);
uint64_t pllvmBuilderRet(void *Builder, uint64_t Block, uint64_t Value);
int pllvmBuilderVerify(void *Builder);

uint64_t pllvmCurrentModule(void);
uint64_t pllvmIntegerType(unsigned Bits);
uint64_t pllvmFunctionType(uint64_t Result, const uint64_t *Params,
                           size_t Count, int VarArg);
uint64_t pllvmFunction(uint64_t Type, const char *Name, size_t NameLength);
uint64_t pllvmGlobal(uint64_t Type, const char *Name, size_t NameLength,
                     int IsConstant);
uint64_t pllvmBlock(uint64_t Function, const char *Name, size_t NameLength);
uint64_t pllvmParam(uint64_t Block, uint64_t Type, const char *Name,
                    size_t NameLength);
uint64_t pllvmAdd(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength);
uint64_t pllvmSub(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength);
uint64_t pllvmMul(uint64_t Block, uint64_t Lhs, uint64_t Rhs, const char *Name,
                  size_t NameLength);
uint64_t pllvmAttribute(const char *Name, size_t NameLength);
uint64_t pllvmAttributeString(const char *Name, size_t NameLength,
                              const char *Value, size_t ValueLength);
uint64_t pllvmAttributeInt(const char *Name, size_t NameLength, uint64_t Value);
uint64_t pllvmAttributeType(const char *Name, size_t NameLength, uint64_t Type);
uint64_t pllvmInstruction(unsigned Opcode, uint64_t Block,
                          const uint64_t *Operands, size_t Count,
                          uint64_t Type);
uint64_t pllvmMetadataNode(const uint64_t *Operands, size_t Count);
uint64_t pllvmAttachMetadata(uint64_t Instruction, const char *Kind,
                             size_t KindLength, uint64_t Metadata);
uint64_t pllvmNamedMetadata(const char *Name, size_t NameLength,
                            const uint64_t *Operands, size_t Count);
uint64_t pllvmMetadataString(const char *Text, size_t TextLength);
uint64_t pllvmMetadataInt(uint32_t Value);
uint64_t pllvmDiFile(const char *Filename, size_t FilenameLength,
                     const char *Directory, size_t DirectoryLength);
uint64_t pllvmDiCompileUnit(uint64_t File, const char *Producer,
                            size_t ProducerLength, unsigned Language,
                            int IsOptimized, const char *Flags,
                            size_t FlagsLength, unsigned RuntimeVersion,
                            unsigned EmissionKind);
uint64_t pllvmDiBasicType(const char *Name, size_t NameLength,
                          uint64_t SizeInBits, unsigned Encoding,
                          unsigned Flags);
uint64_t pllvmDiSubroutineType(const uint64_t *Types, size_t Count,
                               unsigned Flags);
uint64_t pllvmDiCompositeType(unsigned Kind, uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t SizeInBits, unsigned AlignInBits,
                              unsigned Flags, const uint64_t *Elements,
                              size_t Count);
uint64_t pllvmDiMemberType(uint64_t Scope, const char *Name, size_t NameLength,
                           uint64_t File, unsigned Line, uint64_t SizeInBits,
                           unsigned AlignInBits, uint64_t OffsetInBits,
                           unsigned Flags, uint64_t Type);
uint64_t pllvmDiDerivedType(unsigned Kind, uint64_t Base, const char *Name,
                            size_t NameLength, uint64_t File, unsigned Line,
                            uint64_t SizeInBits, unsigned AlignInBits,
                            unsigned Flags, uint64_t Scope);
uint64_t pllvmDiSubprogram(uint64_t Scope, const char *Name, size_t NameLength,
                           const char *LinkageName, size_t LinkageLength,
                           uint64_t File, unsigned Line, uint64_t Type,
                           unsigned ScopeLine, unsigned Flags,
                           unsigned SpFlags);
uint64_t pllvmDiLocation(unsigned Line, unsigned Column, uint64_t Scope,
                         uint64_t InlinedAt);
uint64_t pllvmDiLexicalBlock(uint64_t Scope, uint64_t File, unsigned Line,
                             unsigned Column);
uint64_t pllvmDiLocalVariable(uint64_t Scope, const char *Name,
                              size_t NameLength, uint64_t File, unsigned Line,
                              uint64_t Type, unsigned ArgNumber,
                              unsigned Flags);
int pllvmAttachDebugLocation(uint64_t Instruction, uint64_t Location);
int pllvmAttachSubprogram(uint64_t Function, uint64_t Subprogram);
int pllvmFinalizeDebugInfo();
uint64_t pllvmMetadataKind(uint64_t Metadata, char *Buffer, size_t Capacity);
uint64_t pllvmMetadataOperandCount(uint64_t Metadata);
uint64_t pllvmMetadataOperand(uint64_t Metadata, unsigned Index);
uint64_t pllvmMetadataStringValue(uint64_t Metadata, char *Buffer,
                                  size_t Capacity);
uint64_t pllvmMetadataIntValue(uint64_t Metadata);
uint64_t pllvmInstructionMetadata(uint64_t Instruction, const char *Kind,
                                  size_t KindLength);
uint64_t pllvmRet(uint64_t Block, uint64_t Value);

uint64_t pllvmTypeKind(uint64_t Type);
uint64_t pllvmTypeSize(uint64_t Type);
uint64_t pllvmTypeAlign(uint64_t Type);
uint64_t pllvmStructFieldCount(uint64_t Type);
uint64_t pllvmStructField(uint64_t Type, unsigned Index);
uint64_t pllvmArrayLength(uint64_t Type);
uint64_t pllvmArrayElement(uint64_t Type);
uint64_t pllvmFunctionReturn(uint64_t Type);
uint64_t pllvmFunctionParamCount(uint64_t Type);
uint64_t pllvmFunctionParam(uint64_t Type, unsigned Index);
uint64_t pllvmFunctionVararg(uint64_t Type);
uint64_t pllvmTypeName(uint64_t Type, char *Buffer, size_t Capacity);
uint64_t pllvmBr(uint64_t Block, uint64_t Target);
uint64_t pllvmCondBr(uint64_t Block, uint64_t Condition, uint64_t TrueBlock,
                     uint64_t FalseBlock);
uint64_t pllvmIcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs);
uint64_t pllvmFcmp(unsigned Predicate, uint64_t Block, uint64_t Lhs,
                   uint64_t Rhs);
uint64_t pllvmFneg(uint64_t Block, uint64_t Value, const char *Name,
                   size_t NameLength);
uint64_t pllvmCall(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                   size_t Count, const char *Name, size_t NameLength);
uint64_t pllvmAlloca(uint64_t Block, uint64_t Type, uint64_t Count,
                     uint32_t Alignment);
uint64_t pllvmLoad(uint64_t Block, uint64_t Type, uint64_t Pointer,
                   uint32_t Alignment, int IsVolatile);
uint64_t pllvmStore(uint64_t Block, uint64_t Value, uint64_t Pointer,
                    uint32_t Alignment, int IsVolatile);
uint64_t pllvmGep(uint64_t Block, uint64_t SourceType, uint64_t Pointer,
                  const uint64_t *Indices, size_t Count, int Inbounds);
uint64_t pllvmCast(unsigned Opcode, uint64_t Block, uint64_t Value,
                   uint64_t TargetType);
uint64_t pllvmSelect(uint64_t Block, uint64_t Condition, uint64_t TrueValue,
                     uint64_t FalseValue);
uint64_t pllvmPhi(uint64_t Block, uint64_t Type, const uint64_t *Values,
                  const uint64_t *Blocks, size_t Count);
uint64_t pllvmSwitch(uint64_t Block, uint64_t Condition, uint64_t DefaultBlock,
                     const uint64_t *CaseValues, const uint64_t *CaseBlocks,
                     size_t Count);
uint64_t pllvmIndirectBr(uint64_t Block, uint64_t Address,
                         const uint64_t *Destinations, size_t Count);
uint64_t pllvmInvoke(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t NormalBlock, uint64_t UnwindBlock,
                     const char *Name, size_t NameLength);
uint64_t pllvmCallbr(uint64_t Block, uint64_t Callee, const uint64_t *Arguments,
                     size_t Count, uint64_t FallthroughBlock,
                     const uint64_t *IndirectBlocks, size_t IndirectCount,
                     const char *Name, size_t NameLength);
uint64_t pllvmResume(uint64_t Block, uint64_t Value);
uint64_t pllvmUnreachable(uint64_t Block);
uint64_t pllvmFence(uint64_t Block, unsigned Ordering, const char *SyncScope,
                    size_t ScopeLength);
uint64_t pllvmCmpxchg(uint64_t Block, uint64_t Pointer, uint64_t Compare,
                      uint64_t NewValue, unsigned SuccessOrdering,
                      unsigned FailureOrdering, int Weak);
uint64_t pllvmAtomicrmw(uint64_t Block, unsigned Operation, uint64_t Pointer,
                        uint64_t Value, unsigned Ordering, int IsVolatile);
uint64_t pllvmExtractElement(uint64_t Block, uint64_t Vector, uint64_t Index);
uint64_t pllvmInsertElement(uint64_t Block, uint64_t Vector, uint64_t Value,
                            uint64_t Index);
uint64_t pllvmShuffleVector(uint64_t Block, uint64_t First, uint64_t Second,
                            uint64_t Mask);
uint64_t pllvmExtractValue(uint64_t Block, uint64_t Aggregate, unsigned Index);
uint64_t pllvmInsertValue(uint64_t Block, uint64_t Aggregate, uint64_t Value,
                          unsigned Index);
uint64_t pllvmVaArg(uint64_t Block, uint64_t List, uint64_t Type);
uint64_t pllvmLandingPad(uint64_t Block, uint64_t Type, uint64_t Personality,
                         uint64_t Clause);
uint64_t pllvmCatchPad(uint64_t Block, uint64_t Type, const uint64_t *Arguments,
                       size_t Count);
uint64_t pllvmCleanupPad(uint64_t Block, uint64_t Type,
                         const uint64_t *Arguments, size_t Count);
uint64_t pllvmCatchSwitch(uint64_t Block, uint64_t ParentPad,
                          uint64_t DefaultPad, const uint64_t *Handlers,
                          size_t Count);
uint64_t pllvmCatchRet(uint64_t Block, uint64_t CatchPad, uint64_t Target);
uint64_t pllvmCleanupRet(uint64_t Block, uint64_t CleanupPad,
                         uint64_t UnwindTarget);
uint64_t pllvmFreeze(uint64_t Block, uint64_t Value, const char *Name,
                     size_t NameLength);
uint64_t pllvmConstantZero(uint64_t Type);
uint64_t pllvmConstantNull(uint64_t Type);
uint64_t pllvmUndef(uint64_t Type);
uint64_t pllvmPoison(uint64_t Type);
uint64_t pllvmError(const char *Message, size_t Length);
void pllvmResetPendingError(void);
uint64_t pllvmPendingError(char *Buffer, size_t Capacity);
uint64_t pllvmVerifyModule(void);

} // extern "C"

#endif // PLLVM_IR_BUILDERABI_H
