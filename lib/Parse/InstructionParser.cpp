// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/InstructionParser.h"

#include "InstructionParserInternal.h"

using namespace llvm;

namespace pllvm {

void InstructionParser::parse(NodeId Node, semir::BlockId Block) {
  Emission = InstructionEmission();
  HasEmission = false;
  parseBody(Node, Block);
  flush();
}

void InstructionParser::flush() {
  if (!HasEmission)
    return;
  HasEmission = false;
  Context.Host.emitInstruction(Emission);
  Emission = InstructionEmission();
}

void InstructionParser::parseBody(NodeId Node, semir::BlockId Block) {
  detail::InstructionParserImpl Impl(Context, Node, Block);
  Impl.run();
  if (Impl.hasEmission()) {
    Emission = Impl.takeEmission();
    HasEmission = true;
  }
}

} // namespace pllvm

namespace pllvm::detail {

void InstructionParserImpl::run() {
  TokenIndex Begin = Context.Tree.getTokenIndex(Node);
  TokenIndex End = Context.Tree.getEndTokenIndex(Node);
  // Stop the operand grammar before trailing metadata attachments such as
  // ", !dbg !5". The attachment scan in Add still sees the full instruction.
  unsigned Depth = 0;
  for (uint32_t I = Begin.getRawEncoding(); I + 1 <= End.getRawEncoding();
       ++I) {
    TokenKind Kind = Context.Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || Kind == TokenKind::Less) {
      ++Depth;
    } else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
      if (Depth != 0)
        --Depth;
    } else if (Depth == 0 && Kind == TokenKind::Comma &&
               Context.Tokens.getToken(TokenIndex(I + 1))
                   .is(TokenKind::MetadataName)) {
      End = TokenIndex(I == Begin.getRawEncoding() ? I : I - 1);
      break;
    }
  }
  Cursor = TokenCursor(Context.Tokens, Begin, End);

  // Attributes before an instruction are conditional-compilation or metadata
  // annotations; they are handled by the meta layer, not by Sema.
  while (Cursor.at(TokenKind::Hash) &&
         Cursor.peek(1).Kind == TokenKind::LBracket) {
    Cursor.advance(2);
    unsigned AttributeDepth = 1;
    while (!Cursor.atEnd() && AttributeDepth != 0) {
      if (Cursor.at(TokenKind::LBracket))
        ++AttributeDepth;
      else if (Cursor.at(TokenKind::RBracket))
        --AttributeDepth;
      Cursor.advance();
    }
  }

  if (Cursor.at(TokenKind::LocalName) &&
      Cursor.peek(1).Kind == TokenKind::Equal) {
    ResultName = stripSigil(Cursor.spelling());
    Cursor.advance(2);
  }

  if (Cursor.atKeyword("tail")) {
    TailCallKind = 1;
    Cursor.advance();
  } else if (Cursor.atKeyword("musttail")) {
    TailCallKind = 2;
    Cursor.advance();
  } else if (Cursor.atKeyword("notail")) {
    TailCallKind = 3;
    Cursor.advance();
  }

  HasFastMath = parseFastMath(Cursor, FastMath);
  for (semir::AttributeId Id : Context.Function.Attributes)
    if (Context.Module.Names.get(Context.Module.Attributes.get(Id).Name) ==
        "strictfp")
      StrictFp = true;
  InheritFastMath = Context.Function.HasFastMathDefaults ||
                    Context.FileFastMathSeen || StrictFp;
  InheritedFastMath = StrictFp ? 0
                      : Context.Function.HasFastMathDefaults
                          ? Context.Function.FastMathFlags
                          : Context.FileFastMathFlags;

  if (Cursor.atEnd()) {
    Context.Host.reportError(DiagnosticID::err_invalid_instruction,
                             Context.Tree.getTokenIndex(Node),
                             {"missing opcode"});
    return;
  }
  OpcodeToken = Cursor.getIndex();
  OpcodeName = Cursor.spelling();
  Cursor.advance();

  if (parseControlFlow())
    return;
  if (parseMemory())
    return;
  if (parseCall())
    return;
  if (parseArithmetic())
    return;
  if (parseAggregate())
    return;

  Context.Host.reportError(DiagnosticID::err_unsupported,
                           Context.Tree.getTokenIndex(Node),
                           {("instruction '" + OpcodeName + "'").str()});
}

} // namespace pllvm::detail
