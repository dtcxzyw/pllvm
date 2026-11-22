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

namespace pllvm::builder {

/// Opaque handles are 64-bit values. The high 32 bits identify the object
/// family and the low 32 bits identify the slot in the builder's object store.
using Handle = uint64_t;
inline constexpr Handle InvalidHandle = 0;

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
  Handle block(Handle function, llvm::StringRef name);
  Handle parameter(Handle block, Handle type, llvm::StringRef name = {});

  Handle attributeEnum(llvm::StringRef name);
  bool addFunctionAttribute(Handle function, Handle attribute);
  Handle metadataString(llvm::StringRef text);
  Handle metadataInteger(uint32_t value);
  bool addModuleFlag(Handle metadata, llvm::StringRef name, unsigned behavior);
  llvm::StringRef functionName(Handle function) const;
  bool eraseFunction(Handle function);

  Handle constantInteger(Handle type, uint64_t value);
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
  Handle call(Handle block, Handle callee, llvm::ArrayRef<Handle> arguments,
              llvm::StringRef name = {});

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
  std::unique_ptr<Impl> P;
  std::unique_ptr<llvm::LLVMContext> OwnedContext;
  std::unique_ptr<llvm::Module> Module;
};

} // namespace pllvm::builder

#endif // PLLVM_IR_BUILDER_H
