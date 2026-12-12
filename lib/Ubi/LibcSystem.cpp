// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include <optional>

namespace pllvm::ubi {

using llvm::ArrayRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<AnyValue> Libc::fcntl(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::sysconf(ArrayRef<AnyValue> Args,
                                      ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::uname(ArrayRef<AnyValue> Args,
                                    ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::assertFail(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
