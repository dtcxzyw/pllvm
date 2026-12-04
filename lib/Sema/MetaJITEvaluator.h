// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMA_METAJITEVALUATOR_H
#define PLLVM_SEMA_METAJITEVALUATOR_H

#include "pllvm/IR/Builder.h"
#include "pllvm/Sema/MetaDefinitions.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"

#include <optional>

namespace pllvm {

namespace meta {
enum class ValueKind : uint8_t;
} // namespace meta

class TokenCursor;

/// Compiles integer-returning meta functions to LLVM IR and runs them through
/// the compile-time JIT.  The evaluator is independent of the rest of Sema:
/// it only needs the set of meta function definitions to resolve calls.
class MetaJITEvaluator {
public:
  using FunctionMap = llvm::StringMap<MetaFunctionDefinition>;

  explicit MetaJITEvaluator(const FunctionMap &Functions);

  /// Returns the result, or std::nullopt when the function cannot be compiled
  /// or executed so the caller can fall back to the interpreter.
  std::optional<llvm::APInt> evaluate(const MetaFunctionDefinition &Definition,
                                      llvm::ArrayRef<llvm::APInt> Arguments,
                                      meta::ValueKind ReturnKind,
                                      unsigned ReturnBits);

private:
  struct CompileContext {
    CompileContext(builder::Builder &Builder, builder::Handle I64)
        : Builder(Builder), I64(I64) {}

    builder::Builder &Builder;
    builder::Handle I64 = builder::InvalidHandle;
    llvm::StringMap<builder::Handle> FunctionHandles;
    llvm::StringSet<> Compiling;
  };

  builder::Handle compileFunction(CompileContext &Context,
                                  const MetaFunctionDefinition &Definition);
  builder::Handle compileBody(CompileContext &Context,
                              const MetaFunctionDefinition &Definition,
                              builder::Handle Function, builder::Handle Entry,
                              llvm::StringMap<builder::Handle> &Values,
                              llvm::StringMap<builder::Handle> &Blocks);
  builder::Handle parseType(CompileContext &Context, TokenCursor &Cursor);
  std::optional<builder::Handle>
  parseOperand(CompileContext &Context, TokenCursor &Cursor,
               const llvm::StringMap<builder::Handle> &Values);

  const FunctionMap &Functions;
};

} // namespace pllvm

#endif // PLLVM_SEMA_METAJITEVALUATOR_H
