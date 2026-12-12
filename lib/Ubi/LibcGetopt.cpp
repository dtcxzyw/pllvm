// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include <optional>

namespace pllvm::ubi {

using llvm::ArrayRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<AnyValue> Libc::getopt(ArrayRef<AnyValue> Args,
                                     ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::getoptLong(ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

std::optional<AnyValue> Libc::getoptLongOnly(ArrayRef<AnyValue> Args,
                                             ExecutorBase &Exec) {
  (void)Args;
  (void)Exec;
  return std::nullopt;
}

} // namespace pllvm::ubi
