// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_JIT_H
#define PLLVM_META_JIT_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>

namespace pllvm::meta {

/// ORC LLJIT instance used for compile-time meta functions and procedural
/// macros. Builder ABI symbols are registered on the main JITDylib under both
/// their C names and their documented @pllvm.* spellings.
class JIT {
public:
  static llvm::Expected<std::unique_ptr<JIT>> create();
  ~JIT();

  JIT(const JIT &) = delete;
  JIT &operator=(const JIT &) = delete;

  llvm::LLVMContext &getContext();
  llvm::Error addModule(std::unique_ptr<llvm::Module> module);
  llvm::Expected<uint64_t> lookup(llvm::StringRef name);

  /// Calls a JIT symbol returning an integer. Up to four integer arguments are
  /// passed; unused slots are zero. The ABI is the host C integer ABI.
  llvm::Expected<int64_t> callInt(llvm::StringRef name,
                                  llvm::ArrayRef<int64_t> arguments);
  llvm::Expected<uint64_t> callUInt(llvm::StringRef name,
                                    llvm::ArrayRef<uint64_t> arguments);

  /// Number of successful integer calls made through JIT instances. This is
  /// exposed for tests that verify meta execution really uses the JIT.
  static uint64_t getCallCount();
  static void resetCallCount();

private:
  struct Impl;
  explicit JIT(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> P;
};

} // namespace pllvm::meta

#endif // PLLVM_META_JIT_H
