// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_INTERPRETER_H
#define PLLVM_META_INTERPRETER_H

#include "pllvm/Meta/Definitions.h"
#include "pllvm/Support/Diagnostics.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <optional>

using namespace llvm;

namespace pllvm::meta {

/// Supplies compile-time function bodies and integer constants to the
/// interpreter. Implementations must keep returned definitions alive for the
/// lifetime of the interpreter.
class InterpreterHost {
public:
  virtual ~InterpreterHost() = default;

  /// The target data layout used for compile-time type queries such as
  /// getelementptr offsets.
  virtual StringRef dataLayout() const { return {}; }
  virtual const MetaFunctionDefinition *
  findMetaFunction(StringRef Name) const = 0;
  virtual std::optional<APInt> findMetaConstant(StringRef Name) const = 0;
};

/// Evaluates the pure IR subset used by meta functions without JIT
/// compilation. Values use arbitrary-precision integers.
class Interpreter {
public:
  Interpreter(InterpreterHost &Host, DiagnosticEngine &Diagnostics);
  ~Interpreter();

  Interpreter(const Interpreter &) = delete;
  Interpreter &operator=(const Interpreter &) = delete;

  /// Evaluates a meta function on demand. Results are memoized; recursive
  /// calls report a cycle diagnostic.
  Expected<APInt> evaluate(StringRef Name, ArrayRef<APInt> Arguments = {});

private:
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace pllvm::meta

#endif // PLLVM_META_INTERPRETER_H
