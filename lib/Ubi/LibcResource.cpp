// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

namespace pllvm::ubi {

std::optional<llvm::ubi::AnyValue>
Libc::callResource(llvm::Function &Callee, llvm::CallBase &CB,
                   llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                   llvm::ubi::ExecutorBase &Exec) {
  (void)Callee;
  (void)CB;
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
