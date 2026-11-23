// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_CONSTANTSYNTAX_H
#define PLLVM_PARSE_CONSTANTSYNTAX_H

#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/SmallVector.h"

#include <memory>
#include <string>

namespace pllvm {

/// A syntax-only constant or value expression. Types nested in aggregates or
/// constant expressions are represented as Type nodes whose token range can be
/// parsed by Sema.
struct ConstantSyntax {
  enum class Kind { Leaf, Aggregate, Expression, Type };
  Kind SyntaxKind = Kind::Leaf;
  TokenIndex Begin;
  TokenIndex End;
  std::string Opcode;
  llvm::SmallVector<std::unique_ptr<ConstantSyntax>, 0> Children;

  bool isLeaf() const { return SyntaxKind == Kind::Leaf; }
  bool isAggregate() const { return SyntaxKind == Kind::Aggregate; }
  bool isExpression() const { return SyntaxKind == Kind::Expression; }
  bool isType() const { return SyntaxKind == Kind::Type; }
};

/// Parses a constant expression starting at begin and bounded by end. next is
/// set to the first token after the parsed expression. Returns null when the
/// token does not start a constant.
std::unique_ptr<ConstantSyntax>
parseConstantSyntax(const TokenizedBuffer &tokens, TokenIndex begin,
                    TokenIndex end, TokenIndex &next);

/// Parses a value operand: a local/global/meta name or a constant expression.
std::unique_ptr<ConstantSyntax> parseValueSyntax(const TokenizedBuffer &tokens,
                                                 TokenIndex begin,
                                                 TokenIndex end,
                                                 TokenIndex &next);

/// Parses enough type syntax to bound a type operand. Used for typed constants.
std::unique_ptr<ConstantSyntax> parseTypeSyntax(const TokenizedBuffer &tokens,
                                                TokenIndex begin,
                                                TokenIndex end,
                                                TokenIndex &next);

} // namespace pllvm

#endif // PLLVM_PARSE_CONSTANTSYNTAX_H
