// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_IR_BUILDER_H
#define PLLVM_IR_BUILDER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include <cstdint>
#include <memory>
#include <string>

namespace llvm {
class DIBuilder;
} // namespace llvm

namespace pllvm::builder {

/// Opaque handles are 64-bit values. The high 32 bits identify the object
/// family and the low 32 bits identify the slot in the builder's object store.
using Handle = uint64_t;
inline constexpr Handle InvalidHandle = 0;

/// DWARF basic-type encodings exposed by the builder. LLVM's raw DWARF
/// encoding values remain available through the integer overloads.
enum class DIBasicTypeEncoding : uint32_t {
  Signed,
  Unsigned,
  Float,
  Boolean,
  Address,
  UTF,
};

/// Composite debug-info types the builder can construct.
enum class DICompositeTypeKind : uint32_t { Struct, Union };

/// Derived debug-info types the builder can construct.
enum class DIDerivedTypeKind : uint32_t { Pointer, Typedef };

/// Reflected LLVM type categories exposed to compile-time code.
enum class TypeKind : uint32_t {
  Void = 0,
  Integer = 1,
  Float = 2,
  Pointer = 3,
  Array = 4,
  Vector = 5,
  Struct = 6,
  Function = 7,
  Other = 8,
  Byte = 9,
  Label = 10,
  Token = 11,
  Metadata = 12,
  TargetExt = 13,
  X86AMX = 14,
  ScalableVector = 15,
};

/// Instruction facts that do not change the opcode or operand list.
struct InstructionFacts {
  uint16_t Flags = 0;
  uint16_t FastMathFlags = 0;
  uint16_t Predicate = 0;
  uint16_t CallingConv = 0;
  uint8_t TailCallKind = 0;
  uint32_t Alignment = 0;
  uint32_t AddressSpace = ~0u;
  uint32_t Extra0 = 0;
  uint32_t Extra1 = 0;
  uint32_t Extra2 = 0;
  uint32_t SyncScope = ~0u;
};

enum class ObjectKind : uint32_t {
  Module = 1,
  Type = 2,
  Function = 3,
  Global = 4,
  Block = 5,
  Value = 6,
  Attribute = 7,
  Metadata = 8,
  NamedMetadata = 9,
};

/// A builder owns an in-memory LLVM module and all handles into it. Handles are
/// valid until the builder is destroyed; erased objects invalidate their
/// handles.
class Builder {
public:
  Builder(llvm::LLVMContext &Context, llvm::StringRef ModuleName,
          llvm::StringRef Triple = {});
  /// Creates a builder that owns a private LLVM context. This is the entry
  /// point used by the C ABI.
  static Builder *createWithOwnedContext(llvm::StringRef ModuleName,
                                         llvm::StringRef Triple = {});
  ~Builder();

  Builder(const Builder &) = delete;
  Builder &operator=(const Builder &) = delete;

  Handle module() const;
  Handle integerType(unsigned Bits);
  Handle floatType(unsigned Kind);
  Handle pointerType(unsigned AddressSpace = 0);
  Handle arrayType(Handle Element, uint64_t Count);
  Handle vectorType(Handle Element, uint64_t Count, bool Scalable = false);
  Handle structType(llvm::ArrayRef<Handle> Fields, bool Packed,
                    llvm::StringRef Name = {});
  Handle functionType(Handle Result, llvm::ArrayRef<Handle> Params,
                      bool VarArg = false);
  Handle voidType();
  Handle labelType();
  Handle tokenType();
  Handle metadataType();
  Handle x86AmxType();
  Handle byteType(unsigned Bits);
  Handle targetExtType(llvm::StringRef Name, llvm::ArrayRef<Handle> Params,
                       llvm::ArrayRef<uint32_t> Integers = {});
  Handle function(Handle Type, llvm::StringRef Name, unsigned Linkage = 0);
  Handle functionInAddressSpace(Handle Type, llvm::StringRef Name,
                                unsigned Linkage, unsigned AddressSpace);
  Handle global(Handle Type, llvm::StringRef Name, bool IsConstant = false);
  /// Creates a global in an explicit address space. LLVM has no address-space
  /// setter for existing globals or functions, so the address space is chosen
  /// at construction time.
  Handle globalInAddressSpace(Handle Type, llvm::StringRef Name,
                              bool IsConstant, unsigned AddressSpace);
  Handle alias(Handle Type, llvm::StringRef Name, Handle Aliasee,
               unsigned Linkage = 0);
  Handle ifunc(Handle Type, llvm::StringRef Name, Handle Resolver,
               unsigned Linkage = 0);
  bool setFunctionLinkage(Handle Function, unsigned Linkage);
  bool setFunctionVisibility(Handle Function, unsigned Visibility);
  bool setFunctionCallingConv(Handle Function, unsigned Convention);
  bool setFunctionDSOLocal(Handle Function, bool DsoLocal);
  bool setFunctionUnnamedAddr(Handle Function, unsigned Kind);
  bool setFunctionSection(Handle Function, llvm::StringRef Section);
  bool setFunctionComdat(Handle Function, llvm::StringRef Name);
  bool setFunctionPartition(Handle Function, llvm::StringRef Partition);
  bool setFunctionDLLStorage(Handle Function, unsigned Storage);
  bool setFunctionPersonality(Handle Function, Handle Personality);
  bool setFunctionGC(Handle Function, llvm::StringRef Gc);
  bool setFunctionPrefixData(Handle Function, Handle Data);
  bool setFunctionPrologueData(Handle Function, Handle Data);
  bool setFunctionAlignment(Handle Function, uint64_t Alignment);
  bool setFunctionPreferredAlignment(Handle Function, uint64_t Alignment);
  bool setFunctionTargetCPU(Handle Function, llvm::StringRef Cpu);
  bool setFunctionTargetFeatures(Handle Function, llvm::StringRef Features);
  bool setFunctionTuneCPU(Handle Function, llvm::StringRef Cpu);
  bool setGlobalLinkage(Handle Global, unsigned Linkage);
  bool setGlobalVisibility(Handle Global, unsigned Visibility);
  bool setGlobalThreadLocal(Handle Global, bool ThreadLocal,
                            unsigned Model = 0);
  bool setGlobalDSOLocal(Handle Global, bool DsoLocal);
  bool setGlobalUnnamedAddr(Handle Global, unsigned Kind);
  bool setGlobalSection(Handle Global, llvm::StringRef Section);
  bool setGlobalComdat(Handle Global, llvm::StringRef Name);
  bool setGlobalAlignment(Handle Global, uint64_t Alignment);
  bool setGlobalExternallyInitialized(Handle Global, bool Value);
  bool setGlobalInitializer(Handle Global, Handle Value);
  bool setGlobalPartition(Handle Global, llvm::StringRef Partition);
  bool setGlobalDLLStorage(Handle Global, unsigned Storage);
  bool setAliasLinkage(Handle Alias, unsigned Linkage);
  bool setAliasVisibility(Handle Alias, unsigned Visibility);
  bool setAliasDSOLocal(Handle Alias, bool DsoLocal);
  bool setAliasUnnamedAddr(Handle Alias, unsigned Kind);
  bool setAliasPartition(Handle Alias, llvm::StringRef Partition);
  bool setAliasThreadLocal(Handle Alias, bool ThreadLocal, unsigned Model = 0);
  Handle block(Handle Function, llvm::StringRef Name);
  Handle parameter(Handle Block, Handle Type, llvm::StringRef Name = {});

  Handle attributeEnum(llvm::StringRef Name);
  Handle attributeString(llvm::StringRef Name, llvm::StringRef Value);
  Handle attributeInteger(llvm::StringRef Name, uint64_t Value);
  Handle attributeType(llvm::StringRef Name, Handle Type);
  Handle attributeAlignment(uint64_t Alignment);
  Handle attributeMemory(unsigned Kind);
  Handle attributeCaptures(unsigned Captures);
  Handle attributeAllocSize(llvm::ArrayRef<uint32_t> Sizes);
  Handle attributeAllocFamily(llvm::StringRef Family);
  Handle attributeRange(uint64_t Start, uint64_t End);
  Handle attributeVScaleRange(uint32_t Min, uint32_t Max);
  Handle attributeUWTable(unsigned Kind);
  Handle attributeNoFPClass(uint64_t Mask);
  Handle attributeDenormal(llvm::StringRef Mode);
  Handle attributeAllocKind(uint64_t Mask);
  bool addFunctionAttribute(Handle Function, Handle Attribute);
  bool addReturnAttribute(Handle Function, Handle Attribute);
  bool addParameterAttribute(Handle Function, unsigned Index, Handle Attribute);
  bool addGlobalAttribute(Handle Global, Handle Attribute);
  bool addCallSiteAttribute(Handle Call, Handle Attribute);
  bool addOperandBundle(Handle Call, llvm::StringRef Tag,
                        llvm::ArrayRef<Handle> Inputs);
  Handle metadataString(llvm::StringRef Text);
  Handle metadataInteger(uint32_t Value);
  Handle metadataIntegerWidth(unsigned Bits, uint64_t Value);
  Handle metadataNode(llvm::ArrayRef<Handle> Operands);
  Handle metadataDistinctNode(llvm::ArrayRef<Handle> Operands);
  Handle metadataFloat(double Value);
  Handle metadataNull();
  Handle metadataGlobal(Handle Value);
  bool attachValueMetadata(Handle Value, llvm::StringRef Kind, Handle Metadata);
  bool attachMetadata(Handle Instruction, llvm::StringRef Kind,
                      Handle Metadata);
  Handle namedMetadata(llvm::StringRef Name, llvm::ArrayRef<Handle> Operands);
  bool addModuleFlag(Handle Metadata, llvm::StringRef Name, unsigned Behavior);

  Handle diFile(llvm::StringRef Filename, llvm::StringRef Directory);
  Handle diCompileUnit(Handle File, llvm::StringRef Producer, unsigned Language,
                       bool IsOptimized, llvm::StringRef Flags,
                       unsigned RuntimeVersion = 0, unsigned EmissionKind = 1);
  Handle diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                     DIBasicTypeEncoding Encoding, unsigned Flags = 0);
  Handle diBasicType(llvm::StringRef Name, uint64_t SizeInBits,
                     unsigned Encoding, unsigned Flags = 0);
  Handle diSubroutineType(llvm::ArrayRef<Handle> Types, unsigned Flags = 0);
  Handle diCompositeType(DICompositeTypeKind Kind, Handle Scope,
                         llvm::StringRef Name, Handle File, unsigned Line,
                         uint64_t SizeInBits, uint32_t AlignInBits,
                         unsigned Flags, llvm::ArrayRef<Handle> Elements);
  Handle diMemberType(Handle Scope, llvm::StringRef Name, Handle File,
                      unsigned Line, uint64_t SizeInBits, uint32_t AlignInBits,
                      uint64_t OffsetInBits, unsigned Flags, Handle Type);
  Handle diDerivedType(DIDerivedTypeKind Kind, Handle Base,
                       llvm::StringRef Name, Handle File, unsigned Line,
                       uint64_t SizeInBits, uint32_t AlignInBits,
                       unsigned Flags, Handle Scope);
  Handle diSubprogram(Handle Scope, llvm::StringRef Name,
                      llvm::StringRef LinkageName, Handle File, unsigned Line,
                      Handle Type, unsigned ScopeLine, unsigned Flags = 0,
                      unsigned SpFlags = 0);
  Handle diLocation(unsigned Line, unsigned Column, Handle Scope,
                    Handle InlinedAt = InvalidHandle);
  Handle diLexicalBlock(Handle Scope, Handle File, unsigned Line,
                        unsigned Column);
  Handle diLocalVariable(Handle Scope, llvm::StringRef Name, Handle File,
                         unsigned Line, Handle Type, unsigned ArgNumber = 0,
                         unsigned Flags = 0);
  bool attachDebugLocation(Handle Instruction, Handle Location);
  bool attachSubprogram(Handle Function, Handle Subprogram);
  bool finalizeDebugInfo();

  llvm::StringRef metadataKind(Handle Metadata) const;
  unsigned metadataOperandCount(Handle Metadata) const;
  Handle metadataOperand(Handle Metadata, unsigned Index) const;
  llvm::StringRef metadataStringValue(Handle Metadata) const;
  uint64_t metadataIntegerValue(Handle Metadata) const;
  Handle instructionMetadata(Handle Instruction, llvm::StringRef Kind) const;
  llvm::StringRef functionName(Handle Function) const;
  TypeKind typeKind(Handle Type) const;
  uint64_t typeSize(Handle Type) const;
  uint32_t typeAlign(Handle Type) const;
  unsigned structFieldCount(Handle Type) const;
  Handle structField(Handle Type, unsigned Index) const;
  uint64_t arrayLength(Handle Type) const;
  Handle arrayElement(Handle Type) const;
  Handle functionReturn(Handle Type) const;
  unsigned functionParameterCount(Handle Type) const;
  Handle functionParameter(Handle Type, unsigned Index) const;
  bool isFunctionVarArg(Handle Type) const;
  llvm::StringRef typeName(Handle Type) const;
  bool eraseFunction(Handle Function);
  bool eraseInstruction(Handle Instruction);
  bool eraseBlock(Handle Block);
  bool eraseGlobal(Handle Global);
  bool eraseMetadata(Handle Metadata);
  bool eraseNamedMetadata(Handle Metadata);
  bool replaceAllUsesWith(Handle Value, Handle Replacement);
  bool addCallFunctionAttribute(Handle Call, Handle Attribute);
  bool addCallReturnAttribute(Handle Call, Handle Attribute);
  bool addCallParameterAttribute(Handle Call, unsigned Index, Handle Attribute);
  bool isValidHandle(Handle Handle) const;
  unsigned functionArgumentCount(Handle Function) const;
  Handle functionArgument(Handle Function, unsigned Index) const;
  unsigned functionBlockCount(Handle Function) const;
  Handle functionBlock(Handle Function, unsigned Index) const;
  unsigned blockInstructionCount(Handle Block) const;
  Handle blockInstruction(Handle Block, unsigned Index) const;
  unsigned instructionOperandCount(Handle Instruction) const;
  Handle instructionOperand(Handle Instruction, unsigned Index) const;
  unsigned instructionOpcode(Handle Instruction) const;
  uint16_t instructionFlags(Handle Instruction) const;
  Handle instructionResultType(Handle Instruction) const;
  unsigned valueUseCount(Handle Value) const;
  Handle valueUse(Handle Value, unsigned Index) const;
  unsigned functionAttributeCount(Handle Function) const;
  Handle functionAttribute(Handle Function, unsigned Index) const;
  unsigned returnAttributeCount(Handle Function) const;
  Handle returnAttribute(Handle Function, unsigned Index) const;
  unsigned parameterAttributeCount(Handle Function, unsigned Parameter) const;
  Handle parameterAttribute(Handle Function, unsigned Parameter,
                            unsigned Index) const;
  unsigned globalAttributeCount(Handle Global) const;
  Handle globalAttribute(Handle Global, unsigned Index) const;
  unsigned instructionAttributeCount(Handle Instruction) const;
  Handle instructionAttribute(Handle Instruction, unsigned Index) const;
  Handle lookupFunction(llvm::StringRef Name) const;
  Handle lookupGlobal(llvm::StringRef Name) const;
  bool structIsPacked(Handle Type) const;
  bool structIsOpaque(Handle Type) const;
  bool vectorIsScalable(Handle Type) const;

  Handle constantInteger(Handle Type, uint64_t Value);
  Handle constantInteger(Handle Type, const llvm::APInt &Value);
  Handle constantByte(Handle Type, const llvm::APInt &Value);
  Handle constantFloat(Handle Type, double Value);
  Handle constantFloatBits(Handle Type, const llvm::APInt &Bits);
  Handle constantString(Handle Type, llvm::StringRef Value);
  Handle constantArray(Handle Type, llvm::ArrayRef<Handle> Elements);
  Handle constantStruct(Handle Type, llvm::ArrayRef<Handle> Elements);
  Handle constantVector(Handle Type, llvm::ArrayRef<Handle> Elements);
  Handle constantInlineAsm(Handle FunctionType, llvm::StringRef AsmString,
                           llvm::StringRef Constraints, bool SideEffects);
  Handle constantBlockAddress(Handle Function, Handle Block);
  /// Builds a constant expression. `predicate` is required for ICmp and FCmp
  /// and must be an integer or floating-point predicate respectively; it is
  /// ignored for all other opcodes.
  Handle constantExpr(unsigned Opcode, Handle Type,
                      llvm::ArrayRef<Handle> Operands, unsigned Predicate = 0);
  Handle constantGEP(Handle SourceType, Handle Pointer,
                     llvm::ArrayRef<Handle> Indices, bool Inbounds = false);
  Handle constantICmp(unsigned Predicate, Handle Lhs, Handle Rhs);
  Handle constantSelect(Handle Condition, Handle TrueValue, Handle FalseValue);
  Handle constantZero(Handle Type);
  Handle constantNull(Handle Type);
  Handle undef(Handle Type);
  Handle poison(Handle Type);

  /// Creates one instruction. `opcode` uses LLVM's Instruction::BinaryOps /
  /// Instruction::OtherOps numbering where the builder supports the opcode.
  Handle instruction(unsigned Opcode, Handle Block,
                     llvm::ArrayRef<Handle> Operands, Handle ResultType,
                     llvm::StringRef Name = {});
  Handle instruction(unsigned Opcode, Handle Block,
                     llvm::ArrayRef<Handle> Operands, Handle ResultType,
                     llvm::StringRef Name, const InstructionFacts &Facts);
  Handle ret(Handle Block, Handle Value = InvalidHandle);
  Handle br(Handle Block, Handle Target);
  Handle condBr(Handle Block, Handle Condition, Handle TrueTarget,
                Handle FalseTarget);
  Handle add(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name = {},
             uint16_t Flags = 0);
  Handle sub(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name = {},
             uint16_t Flags = 0);
  Handle mul(Handle Block, Handle Lhs, Handle Rhs, llvm::StringRef Name = {},
             uint16_t Flags = 0);
  Handle icmp(unsigned Predicate, Handle Block, Handle Lhs, Handle Rhs);
  Handle fcmp(unsigned Predicate, Handle Block, Handle Lhs, Handle Rhs);
  Handle fneg(Handle Block, Handle Value, llvm::StringRef Name = {});
  Handle call(Handle Block, Handle Callee, llvm::ArrayRef<Handle> Arguments,
              llvm::StringRef Name = {});
  Handle callWithFacts(Handle Block, Handle Callee,
                       llvm::ArrayRef<Handle> Arguments,
                       const InstructionFacts &Facts,
                       llvm::StringRef Name = {});

  Handle createAlloca(Handle Block, Handle AllocatedType,
                      Handle Count = InvalidHandle, uint32_t Alignment = 0,
                      uint32_t AddressSpace = 0, uint16_t Flags = 0);
  Handle load(Handle Block, Handle Type, Handle Pointer, uint32_t Alignment = 0,
              bool IsVolatile = false);
  Handle loadWithFacts(Handle Block, Handle Type, Handle Pointer,
                       const InstructionFacts &Facts);
  Handle store(Handle Block, Handle Value, Handle Pointer,
               uint32_t Alignment = 0, bool IsVolatile = false);
  Handle storeWithFacts(Handle Block, Handle Value, Handle Pointer,
                        const InstructionFacts &Facts);
  Handle gep(Handle Block, Handle SourceType, Handle Pointer,
             llvm::ArrayRef<Handle> Indices, bool Inbounds = false);
  Handle gepWithFacts(Handle Block, Handle SourceType, Handle Pointer,
                      llvm::ArrayRef<Handle> Indices,
                      const InstructionFacts &Facts);
  Handle cast(unsigned Opcode, Handle Block, Handle Value, Handle TargetType);
  Handle select(Handle Block, Handle Condition, Handle TrueValue,
                Handle FalseValue);
  Handle phi(Handle Block, Handle Type, llvm::ArrayRef<Handle> IncomingValues,
             llvm::ArrayRef<Handle> IncomingBlocks);
  /// Replaces one incoming value of a phi node. Used by the compile-time JIT
  /// to resolve forward references in loop headers.
  bool setPhiIncoming(Handle Phi, unsigned Index, Handle Value);
  Handle switchInst(Handle Block, Handle Condition, Handle DefaultBlock,
                    llvm::ArrayRef<Handle> CaseValues,
                    llvm::ArrayRef<Handle> CaseBlocks);
  Handle indirectBr(Handle Block, Handle Address,
                    llvm::ArrayRef<Handle> Destinations);
  Handle invoke(Handle Block, Handle Callee, llvm::ArrayRef<Handle> Arguments,
                Handle NormalBlock, Handle UnwindBlock,
                llvm::StringRef Name = {}, Handle FunctionType = InvalidHandle);
  Handle callBr(Handle Block, Handle Callee, llvm::ArrayRef<Handle> Arguments,
                Handle FallthroughBlock, llvm::ArrayRef<Handle> IndirectBlocks,
                llvm::StringRef Name = {}, Handle FunctionType = InvalidHandle);
  Handle resume(Handle Block, Handle Value);
  Handle unreachable(Handle Block);
  Handle fence(Handle Block, unsigned Ordering, llvm::StringRef SyncScope = {});
  Handle cmpxchg(Handle Block, Handle Pointer, Handle Compare, Handle NewValue,
                 unsigned SuccessOrdering, unsigned FailureOrdering,
                 bool Weak = false);
  Handle cmpxchgWithFacts(Handle Block, Handle Pointer, Handle Compare,
                          Handle NewValue, unsigned SuccessOrdering,
                          unsigned FailureOrdering, bool Weak,
                          const InstructionFacts &Facts);
  Handle atomicrmw(Handle Block, unsigned Operation, Handle Pointer,
                   Handle Value, unsigned Ordering, bool VolatileFlag = false);
  Handle atomicrmwWithFacts(Handle Block, unsigned Operation, Handle Pointer,
                            Handle Value, const InstructionFacts &Facts);
  Handle extractElement(Handle Block, Handle Vector, Handle Index);
  Handle insertElement(Handle Block, Handle Vector, Handle Value, Handle Index);
  Handle bitExtract(Handle Block, Handle Type, Handle Source, Handle Offset);
  Handle bitInsert(Handle Block, Handle Base, Handle Value, Handle Offset);
  Handle shuffleVector(Handle Block, Handle First, Handle Second, Handle Mask);
  Handle extractValue(Handle Block, Handle Aggregate, unsigned Index);
  Handle insertValue(Handle Block, Handle Aggregate, Handle Value,
                     unsigned Index);
  Handle vaArg(Handle Block, Handle List, Handle Type);
  Handle landingPad(Handle Block, Handle Type, Handle Personality,
                    Handle Clause);
  Handle catchPad(Handle Block, Handle Type, llvm::ArrayRef<Handle> Args);
  Handle cleanupPad(Handle Block, Handle Type, llvm::ArrayRef<Handle> Args);
  Handle catchSwitch(Handle Block, Handle ParentPad, Handle DefaultPad,
                     llvm::ArrayRef<Handle> Handlers);
  Handle catchRet(Handle Block, Handle CatchPad, Handle Target);
  Handle cleanupRet(Handle Block, Handle CleanupPad,
                    Handle UnwindTarget = InvalidHandle);
  Handle freeze(Handle Block, Handle Value, llvm::StringRef Name = {});

  bool verify(std::string &Error);
  std::string print();
  llvm::StringRef lastError() const;
  void setError(llvm::StringRef Message);
  void clearError();

  llvm::Module *getModule() { return Module.get(); }
  const llvm::Module *getModule() const { return Module.get(); }
  std::unique_ptr<llvm::Module> takeModule();

  /// Sets this builder as the target of the `pllvm.*` JIT ABI. The previous
  /// builder is returned so callers can restore it.
  Builder *setCurrent();
  static Builder *getCurrent();

private:
  struct Impl;
  llvm::DIBuilder &debugBuilder();
  bool finalizeDebugInfoImpl();

  std::unique_ptr<Impl> P;
  std::unique_ptr<llvm::LLVMContext> OwnedContext;
  std::unique_ptr<llvm::Module> Module;
  std::unique_ptr<llvm::DIBuilder> DebugBuilder;
  bool DebugInfoFinalized = false;
};

} // namespace pllvm::builder

#endif // PLLVM_IR_BUILDER_H
