// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_TYPEPARSER_H
#define PLLVM_PARSE_TYPEPARSER_H

#include "pllvm/SemIR/SemIR.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"

#include <string>

namespace pllvm {

/// Semantic services required by the type grammar. The parser owns the syntax;
/// the host resolves names and meta constants and records diagnostics.
class TypeParserHost {
public:
  virtual ~TypeParserHost() = default;

  /// Returns the type bound to a named type or an invalid id when the name is
  /// unknown. The host reports the diagnostic.
  virtual semir::TypeId lookupNamedType(llvm::StringRef Name,
                                        TokenIndex Location) = 0;
  /// Returns a template type binding or an invalid id.
  virtual semir::TypeId lookupTypeBinding(llvm::StringRef Name) = 0;
  /// Evaluates a meta integer used as an array or vector bound.
  virtual bool lookupMetaInteger(llvm::StringRef Name, uint64_t &Value) = 0;
  /// Evaluates a meta call used as a type. `Open` and `Close` delimit the
  /// argument list. Returns an invalid id after reporting a diagnostic.
  virtual semir::TypeId evaluateMetaTypeCall(llvm::StringRef Name,
                                             TokenIndex NameLocation,
                                             TokenIndex Open,
                                             TokenIndex Close) = 0;
  virtual void reportTypeError(DiagnosticID Id, TokenIndex Location,
                               llvm::ArrayRef<std::string> Args) = 0;
};

/// Parses LLVM IR type syntax, including pointer address spaces, arrays,
/// vectors, packed structs, function types, and target extension types.
class TypeParser {
public:
  TypeParser(const TokenizedBuffer &Tokens, semir::Module &Module,
             TypeParserHost &Host)
      : Tokens(Tokens), Module(Module), Host(Host) {}

  /// Parses one type starting at `begin` and bounded by `end`. `next` receives
  /// the first token after the type.
  semir::TypeId parse(TokenIndex Begin, TokenIndex End, TokenIndex &Next,
                      unsigned Depth = 0);

private:
  const TokenizedBuffer &Tokens;
  semir::Module &Module;
  TypeParserHost &Host;
};

bool isIntegerTypeSpelling(llvm::StringRef Spelling);
bool isByteTypeSpelling(llvm::StringRef Spelling);
bool isFloatTypeSpelling(llvm::StringRef Spelling);
semir::FloatKind getFloatKindSpelling(llvm::StringRef Spelling);

} // namespace pllvm

#endif // PLLVM_PARSE_TYPEPARSER_H
