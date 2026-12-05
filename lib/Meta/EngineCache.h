// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_ENGINECACHE_H
#define PLLVM_META_ENGINECACHE_H

#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/JIT.h"

#include "llvm/ADT/StringMap.h"

#include <memory>

namespace pllvm::meta {

/// One compiled meta definition and the resolved JIT entry address.
struct CompiledDefinition {
  /// Resolved entry address; valid while the owning JIT is alive.
  uint64_t Address = 0;
  unsigned ParameterCount = 0;
  bool VarArg = false;
};

/// State shared by every execution of one engine. A meta definition lowers to
/// the same JIT module whenever its token buffer, token ranges, parameters, and
/// return type are unchanged, so compiled bodies are keyed by that identity and
/// reused across invocations. The key uses buffer identity rather than copying
/// token text, so a token buffer must not be destroyed and reallocated at the
/// same address while the cache is alive. Compile-time host queries are baked
/// into the module, which is why a cache only ever serves the runtime it was
/// created with.
struct EngineCache {
  std::unique_ptr<JIT> Jit;
  /// Compiled definition key to its resolved entry address.
  llvm::StringMap<CompiledDefinition> Functions;
  unsigned NextFunctionId = 0;
};

/// Executes \p Definition through \p Cache, compiling it on first use. The
/// runtime must outlive the cache.
llvm::Expected<Value> executeWithCache(Runtime &Runtime, EngineCache &Cache,
                                       const FunctionDefinition &Definition,
                                       llvm::ArrayRef<Value> Arguments);

} // namespace pllvm::meta

#endif // PLLVM_META_ENGINECACHE_H
