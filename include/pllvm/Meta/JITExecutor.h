// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_JITEXECUTOR_H
#define PLLVM_META_JITEXECUTOR_H

#include "pllvm/Meta/Engine.h"

namespace pllvm::meta {

/// Executes a meta function through ORC JIT. Values cross the boundary as
/// boxed meta-value handles; builder calls go through the runtime.
class JITExecutor {
public:
  JITExecutor(Runtime &runtime, DiagnosticEngine &diagnostics);

  llvm::Expected<Value> execute(const FunctionDefinition &definition,
                                llvm::ArrayRef<Value> arguments);

private:
  Runtime &RuntimeRef;
};

} // namespace pllvm::meta

#endif // PLLVM_META_JITEXECUTOR_H
