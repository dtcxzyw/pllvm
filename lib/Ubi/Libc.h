// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBC_H
#define PLLVM_LIB_UBI_LIBC_H

#include "pllvm/Ubi/Ubi.h"

#include "TargetABI.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <optional>

namespace pllvm::ubi {

/// Implements the system-library calls needed by the interpreter.
///
/// A call that is not handled here returns std::nullopt and stays available
/// to the built-in llvm::ubi::Library fallback.
class Libc {
public:
  Libc(HostEnvironment &Env, llvm::ubi::Context &Ctx);

  std::optional<llvm::ubi::AnyValue>
  call(llvm::Function &Callee, llvm::CallBase &CB,
       llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);

private:
  std::optional<llvm::ubi::AnyValue>
  clockGetTime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec, bool Time64);

  HostEnvironment &Env;
  std::optional<TargetABI> ABI;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBC_H
