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
}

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
};

/// A builder owns an in-memory LLVM module and all handles into it. Handles are
/// valid until the builder is destroyed; erased objects invalidate their
/// handles.
class Builder {
public:
  Builder(llvm::LLVMContext &context, llvm::StringRef moduleName,
          llvm::StringRef triple = {});
  /// Creates a builder that owns a private LLVM context. This is the entry
  /// point used by the C ABI.
  static Builder *createWithOwnedContext(llvm::StringRef moduleName,
                                         llvm::StringRef triple = {});
  ~Builder();

  Builder(const Builder &) = delete;
  Builder &operator=(const Builder &) = delete;

  Handle module() const;
  Handle integerType(unsigned bits);
  Handle floatType(unsigned kind);
  Handle pointerType(unsigned addressSpace = 0);
  Handle arrayType(Handle element, uint64_t count);
  Handle vectorType(Handle element, uint64_t count, bool scalable = false);
  Handle structType(llvm::ArrayRef<Handle> fields, bool packed,
                    llvm::StringRef name = {});
  Handle functionType(Handle result, llvm::ArrayRef<Handle> params,
                      bool varArg = false);
  Handle function(Handle type, llvm::StringRef name, unsigned linkage = 0);
  Handle global(Handle type, llvm::StringRef name, bool isConstant = false);
  /// Creates a global in an explicit address space. LLVM has no address-space
  /// setter for existing globals or functions, so the address space is chosen
  /// at construction time.
  Handle globalInAddressSpace(Handle type, llvm::StringRef name,
                              bool isConstant, unsigned addressSpace);
  Handle alias(Handle type, llvm::StringRef name, Handle aliasee,
               unsigned linkage = 0);
  Handle ifunc(Handle type, llvm::StringRef name, Handle resolver,
               unsigned linkage = 0);
  bool setFunctionLinkage(Handle function, unsigned linkage);
  bool setFunctionVisibility(Handle function, unsigned visibility);
  bool setFunctionCallingConv(Handle function, unsigned convention);
  bool setFunctionDSOLocal(Handle function, bool dsoLocal);
  bool setFunctionUnnamedAddr(Handle function, unsigned kind);
  bool setFunctionSection(Handle function, llvm::StringRef section);
  bool setFunctionComdat(Handle function, llvm::StringRef name);
  bool setGlobalLinkage(Handle global, unsigned linkage);
  bool setGlobalVisibility(Handle global, unsigned visibility);
  bool setGlobalThreadLocal(Handle global, bool threadLocal,
                            unsigned model = 0);
  bool setGlobalDSOLocal(Handle global, bool dsoLocal);
  bool setGlobalUnnamedAddr(Handle global, unsigned kind);
  bool setGlobalSection(Handle global, llvm::StringRef section);
  bool setGlobalComdat(Handle global, llvm::StringRef name);
  bool setGlobalAlignment(Handle global, uint64_t alignment);
  bool setGlobalExternallyInitialized(Handle global, bool value);
  bool setGlobalInitializer(Handle global, Handle value);
  Handle block(Handle function, llvm::StringRef name);
  Handle parameter(Handle block, Handle type, llvm::StringRef name = {});

  Handle attributeEnum(llvm::StringRef name);
  Handle attributeString(llvm::StringRef name, llvm::StringRef value);
  Handle attributeInteger(llvm::StringRef name, uint64_t value);
  Handle attributeType(llvm::StringRef name, Handle type);
  Handle attributeAlignment(uint64_t alignment);
  bool addFunctionAttribute(Handle function, Handle attribute);
  bool addReturnAttribute(Handle function, Handle attribute);
  bool addParameterAttribute(Handle function, unsigned index, Handle attribute);
  bool addGlobalAttribute(Handle global, Handle attribute);
  Handle metadataString(llvm::StringRef text);
  Handle metadataInteger(uint32_t value);
  Handle metadataNode(llvm::ArrayRef<Handle> operands);
  Handle metadataDistinctNode(llvm::ArrayRef<Handle> operands);
  Handle metadataFloat(double value);
  Handle metadataNull();
  Handle metadataGlobal(Handle value);
  bool attachValueMetadata(Handle value, llvm::StringRef kind, Handle metadata);
  bool attachMetadata(Handle instruction, llvm::StringRef kind,
                      Handle metadata);
  Handle namedMetadata(llvm::StringRef name, llvm::ArrayRef<Handle> operands);
  bool addModuleFlag(Handle metadata, llvm::StringRef name, unsigned behavior);

  Handle diFile(llvm::StringRef filename, llvm::StringRef directory);
  Handle diCompileUnit(Handle file, llvm::StringRef producer, unsigned language,
                       bool isOptimized, llvm::StringRef flags,
                       unsigned runtimeVersion = 0, unsigned emissionKind = 1);
  Handle diBasicType(llvm::StringRef name, uint64_t sizeInBits,
                     DIBasicTypeEncoding encoding, unsigned flags = 0);
  Handle diBasicType(llvm::StringRef name, uint64_t sizeInBits,
                     unsigned encoding, unsigned flags = 0);
  Handle diSubroutineType(llvm::ArrayRef<Handle> types, unsigned flags = 0);
  Handle diCompositeType(DICompositeTypeKind kind, Handle scope,
                         llvm::StringRef name, Handle file, unsigned line,
                         uint64_t sizeInBits, uint32_t alignInBits,
                         unsigned flags, llvm::ArrayRef<Handle> elements);
  Handle diMemberType(Handle scope, llvm::StringRef name, Handle file,
                      unsigned line, uint64_t sizeInBits, uint32_t alignInBits,
                      uint64_t offsetInBits, unsigned flags, Handle type);
  Handle diDerivedType(DIDerivedTypeKind kind, Handle base,
                       llvm::StringRef name, Handle file, unsigned line,
                       uint64_t sizeInBits, uint32_t alignInBits,
                       unsigned flags, Handle scope);
  Handle diSubprogram(Handle scope, llvm::StringRef name,
                      llvm::StringRef linkageName, Handle file, unsigned line,
                      Handle type, unsigned scopeLine, unsigned flags = 0,
                      unsigned spFlags = 0);
  Handle diLocation(unsigned line, unsigned column, Handle scope,
                    Handle inlinedAt = InvalidHandle);
  Handle diLexicalBlock(Handle scope, Handle file, unsigned line,
                        unsigned column);
  Handle diLocalVariable(Handle scope, llvm::StringRef name, Handle file,
                         unsigned line, Handle type, unsigned argNumber = 0,
                         unsigned flags = 0);
  bool attachDebugLocation(Handle instruction, Handle location);
  bool attachSubprogram(Handle function, Handle subprogram);
  bool finalizeDebugInfo();

  llvm::StringRef metadataKind(Handle metadata) const;
  unsigned metadataOperandCount(Handle metadata) const;
  Handle metadataOperand(Handle metadata, unsigned index) const;
  llvm::StringRef metadataStringValue(Handle metadata) const;
  uint64_t metadataIntegerValue(Handle metadata) const;
  Handle instructionMetadata(Handle instruction, llvm::StringRef kind) const;
  llvm::StringRef functionName(Handle function) const;
  TypeKind typeKind(Handle type) const;
  uint64_t typeSize(Handle type) const;
  uint32_t typeAlign(Handle type) const;
  unsigned structFieldCount(Handle type) const;
  Handle structField(Handle type, unsigned index) const;
  uint64_t arrayLength(Handle type) const;
  Handle arrayElement(Handle type) const;
  Handle functionReturn(Handle type) const;
  unsigned functionParameterCount(Handle type) const;
  Handle functionParameter(Handle type, unsigned index) const;
  bool isFunctionVarArg(Handle type) const;
  llvm::StringRef typeName(Handle type) const;
  bool eraseFunction(Handle function);
  bool isValidHandle(Handle handle) const;

  Handle constantInteger(Handle type, uint64_t value);
  Handle constantByte(Handle type, const llvm::APInt &value);
  Handle constantFloat(Handle type, double value);
  Handle constantString(Handle type, llvm::StringRef value);
  Handle constantArray(Handle type, llvm::ArrayRef<Handle> elements);
  Handle constantStruct(Handle type, llvm::ArrayRef<Handle> elements);
  Handle constantVector(Handle type, llvm::ArrayRef<Handle> elements);
  Handle constantInlineAsm(Handle functionType, llvm::StringRef asmString,
                           llvm::StringRef constraints, bool sideEffects);
  Handle constantBlockAddress(Handle function, Handle block);
  Handle constantExpr(unsigned opcode, Handle type,
                      llvm::ArrayRef<Handle> operands);
  Handle constantZero(Handle type);
  Handle constantNull(Handle type);
  Handle undef(Handle type);
  Handle poison(Handle type);

  /// Creates one instruction. `opcode` uses LLVM's Instruction::BinaryOps /
  /// Instruction::OtherOps numbering where the builder supports the opcode.
  Handle instruction(unsigned opcode, Handle block,
                     llvm::ArrayRef<Handle> operands, Handle resultType,
                     llvm::StringRef name = {});
  Handle ret(Handle block, Handle value = InvalidHandle);
  Handle br(Handle block, Handle target);
  Handle condBr(Handle block, Handle condition, Handle trueTarget,
                Handle falseTarget);
  Handle add(Handle block, Handle lhs, Handle rhs, llvm::StringRef name = {});
  Handle sub(Handle block, Handle lhs, Handle rhs, llvm::StringRef name = {});
  Handle mul(Handle block, Handle lhs, Handle rhs, llvm::StringRef name = {});
  Handle icmp(unsigned predicate, Handle block, Handle lhs, Handle rhs);
  Handle fcmp(unsigned predicate, Handle block, Handle lhs, Handle rhs);
  Handle fneg(Handle block, Handle value, llvm::StringRef name = {});
  Handle call(Handle block, Handle callee, llvm::ArrayRef<Handle> arguments,
              llvm::StringRef name = {});

  Handle createAlloca(Handle block, Handle allocatedType,
                      Handle count = InvalidHandle, uint32_t alignment = 0);
  Handle load(Handle block, Handle type, Handle pointer, uint32_t alignment = 0,
              bool isVolatile = false);
  Handle store(Handle block, Handle value, Handle pointer,
               uint32_t alignment = 0, bool isVolatile = false);
  Handle gep(Handle block, Handle sourceType, Handle pointer,
             llvm::ArrayRef<Handle> indices, bool inbounds = false);
  Handle cast(unsigned opcode, Handle block, Handle value, Handle targetType);
  Handle select(Handle block, Handle condition, Handle trueValue,
                Handle falseValue);
  Handle phi(Handle block, Handle type, llvm::ArrayRef<Handle> incomingValues,
             llvm::ArrayRef<Handle> incomingBlocks);
  Handle switchInst(Handle block, Handle condition, Handle defaultBlock,
                    llvm::ArrayRef<Handle> caseValues,
                    llvm::ArrayRef<Handle> caseBlocks);
  Handle indirectBr(Handle block, Handle address,
                    llvm::ArrayRef<Handle> destinations);
  Handle invoke(Handle block, Handle callee, llvm::ArrayRef<Handle> arguments,
                Handle normalBlock, Handle unwindBlock,
                llvm::StringRef name = {});
  Handle callBr(Handle block, Handle callee, llvm::ArrayRef<Handle> arguments,
                Handle fallthroughBlock, llvm::ArrayRef<Handle> indirectBlocks,
                llvm::StringRef name = {});
  Handle resume(Handle block, Handle value);
  Handle unreachable(Handle block);
  Handle fence(Handle block, unsigned ordering, llvm::StringRef syncScope = {});
  Handle cmpxchg(Handle block, Handle pointer, Handle compare, Handle newValue,
                 unsigned successOrdering, unsigned failureOrdering,
                 bool weak = false);
  Handle atomicrmw(Handle block, unsigned operation, Handle pointer,
                   Handle value, unsigned ordering, bool volatileFlag = false);
  Handle extractElement(Handle block, Handle vector, Handle index);
  Handle insertElement(Handle block, Handle vector, Handle value, Handle index);
  Handle bitExtract(Handle block, Handle type, Handle source, Handle offset);
  Handle bitInsert(Handle block, Handle base, Handle value, Handle offset);
  Handle shuffleVector(Handle block, Handle first, Handle second, Handle mask);
  Handle extractValue(Handle block, Handle aggregate, unsigned index);
  Handle insertValue(Handle block, Handle aggregate, Handle value,
                     unsigned index);
  Handle vaArg(Handle block, Handle list, Handle type);
  Handle landingPad(Handle block, Handle type, Handle personality,
                    Handle clause);
  Handle catchPad(Handle block, Handle type, llvm::ArrayRef<Handle> args);
  Handle cleanupPad(Handle block, Handle type, llvm::ArrayRef<Handle> args);
  Handle catchSwitch(Handle block, Handle parentPad, Handle defaultPad,
                     llvm::ArrayRef<Handle> handlers);
  Handle catchRet(Handle block, Handle catchPad, Handle target);
  Handle cleanupRet(Handle block, Handle cleanupPad,
                    Handle unwindTarget = InvalidHandle);
  Handle freeze(Handle block, Handle value, llvm::StringRef name = {});

  bool verify(std::string &error);
  std::string print();
  llvm::StringRef lastError() const;
  void setError(llvm::StringRef message);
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
