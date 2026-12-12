// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_JITEXECUTOR_H
#define PLLVM_META_JITEXECUTOR_H

#include "pllvm/Meta/Engine.h"

using namespace llvm;

namespace pllvm::meta {

/// Executes a meta function through ORC JIT. Values cross the boundary as
/// boxed meta-value handles; builder calls go through the runtime.
class JITExecutor {
public:
  JITExecutor(Runtime &Runtime, DiagnosticEngine &Diagnostics);

  Expected<Value> execute(const FunctionDefinition &Definition,
                          ArrayRef<Value> Arguments);

private:
  Runtime &RuntimeRef;
};

} // namespace pllvm::meta

#endif // PLLVM_META_JITEXECUTOR_H
