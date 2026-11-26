// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_CONSTANTPARSER_H
#define PLLVM_PARSE_CONSTANTPARSER_H

#include "pllvm/Syntax/ParseTree.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

namespace pllvm {

/// Flags stored on Constant nodes produced by parseConstantNode.
enum class ConstantNodeKind : uint16_t {
  Leaf = 0,
  Aggregate = 1,
  Expression = 2,
  ExpressionInRange = 3,
  NamedField = 4,
};

/// Parses a constant into ParseTree nodes. Aggregate and expression values get
/// nested Type and Constant children; leaves carry their token range only.
NodeId parseConstantNode(ParseTree &Tree, const TokenizedBuffer &Tokens,
                         TokenIndex Begin, TokenIndex End, TokenIndex &Next);

/// Parses a value operand: a local/global/meta name or a constant expression.
NodeId parseValueNode(ParseTree &Tree, const TokenizedBuffer &Tokens,
                      TokenIndex Begin, TokenIndex End, TokenIndex &Next);

} // namespace pllvm

#endif // PLLVM_PARSE_CONSTANTPARSER_H
