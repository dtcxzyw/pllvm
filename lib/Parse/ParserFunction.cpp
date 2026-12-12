// SPDX-License-Identifier: Apache-2.0
#include "ParserInternal.h"

#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/STLExtras.h"

using namespace llvm;

namespace pllvm::detail {

void ParserImpl::parseFunctionHeaderNodes(TokenIndex Start,
                                          TokenIndex NameIndex,
                                          TokenIndex HeaderEnd) {
  // Return attributes may carry a type argument before the result type, as in
  // `define range(i32 0, 10) i32 @f()`.  Only a type keyword at the top level
  // starts the result type; type keywords inside attribute arguments belong to
  // the attribute.
  ParserTokenCursor Header(Tokens, TokenIndex(Start.getRawEncoding() + 1));
  unsigned HeaderDepth = 0;
  while (!Header.isAtEnd() && Header.getIndex() < NameIndex) {
    TokenKind Kind = Header.peek().Kind;
    if (HeaderDepth == 0 && isTypeKeywordToken(Header.getIndex()))
      break;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::LBrace || Kind == TokenKind::Less)
      ++HeaderDepth;
    else if ((Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
              Kind == TokenKind::RBrace || Kind == TokenKind::Greater) &&
             HeaderDepth != 0)
      --HeaderDepth;
    Header.advance();
  }
  TokenIndex ReturnTypeStart = Header.getIndex();
  if (ReturnTypeStart < NameIndex) {
    Cursor.advanceTo(ReturnTypeStart);
    parseTypeNode(NameIndex);
    parseAttributeRange(TokenIndex(Start.getRawEncoding() + 1),
                        TokenIndex(ReturnTypeStart.getRawEncoding() - 1),
                        false);
  }
  Cursor.advanceTo(NameIndex);
  if (!Cursor.consume(TokenKind::GlobalName))
    return;
  if (!Cursor.at(TokenKind::LParen))
    return;
  TokenIndex ParamsOpen = Cursor.getIndex();
  Cursor.advance();
  uint32_t ParamFirst = static_cast<uint32_t>(Tree.size());
  while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen)) {
    TokenIndex ParameterRangeStart = Cursor.getIndex();
    // The parameter type is the first type token at the top level.  Type
    // keywords inside attribute arguments, such as `range(i32 0, 10)`, do not
    // start the parameter type.
    unsigned ParameterDepth = 0;
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::RParen) &&
           !Cursor.at(TokenKind::Ellipsis)) {
      TokenKind Kind = Cursor.peek().Kind;
      if (ParameterDepth == 0 && isTypeKeywordToken(Cursor.getIndex()))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less)
        ++ParameterDepth;
      else if ((Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                Kind == TokenKind::RBrace || Kind == TokenKind::Greater) &&
               ParameterDepth != 0)
        --ParameterDepth;
      Cursor.advance();
    }
    if (Cursor.at(TokenKind::RParen) || Cursor.at(TokenKind::Ellipsis))
      break;
    TokenIndex ParamStart = Cursor.getIndex();
    unsigned Depth = 0;
    TokenIndex ParamEnd = ParamStart;
    ParserTokenCursor Scan(Tokens, ParamStart);
    while (!Scan.isAtEnd()) {
      TokenKind Kind = Scan.peek().Kind;
      if (Depth == 0 && (Kind == TokenKind::Comma || Kind == TokenKind::RParen))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less)
        ++Depth;
      else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
               Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
        if (Depth != 0)
          --Depth;
      }
      ParamEnd = Scan.getIndex();
      Scan.advance();
    }
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    Cursor.advanceTo(ParamStart);
    parseTypeNode(TokenIndex(ParamEnd.getRawEncoding() + 1));
    parseAttributeRange(ParameterRangeStart, ParamEnd, false);
    Cursor.advanceTo(TokenIndex(ParamEnd.getRawEncoding() + 1));
    while (!Cursor.isAtEnd() && !Cursor.at(TokenKind::Comma) &&
           !Cursor.at(TokenKind::RParen))
      Cursor.advance();
    Tree.addNode(NodeKind::Parameter, ParamStart, ParamEnd, FirstChild);
    if (!Cursor.consume(TokenKind::Comma))
      break;
  }
  TokenIndex ParamsEnd = Cursor.getIndex();
  Tree.addNode(NodeKind::ParameterList, ParamsOpen, ParamsEnd, ParamFirst);
  if (ParamsEnd.getRawEncoding() + 1 <= HeaderEnd.getRawEncoding())
    parseAttributeRange(TokenIndex(ParamsEnd.getRawEncoding() + 1), HeaderEnd,
                        false);
  Cursor.advanceTo(NameIndex);
  Cursor.advance();
}

void ParserImpl::parseDeclaration(bool IsDefinition) {
  TokenIndex Start = Cursor.getIndex();
  if (Cursor.atKeyword("pub"))
    Cursor.advance();
  TokenIndex DeclStart = Cursor.getIndex();
  Cursor.advance(); // define or declare

  // The declaration ends at the first line break outside brackets. A function
  // definition's body keeps the bracket depth nonzero until it closes, so that
  // scan would walk the whole body. It only decides whether the name belongs to
  // the declaration; a name reached before the end needs no clamp, so skip the
  // scan unless the header has no name.
  TokenIndex NameIndex = findFirstOf(TokenKind::GlobalName, DeclStart);
  TokenIndex End;
  bool EndKnown = false;
  if (!IsDefinition || !nameIsInDeclaration(DeclStart, NameIndex)) {
    End = findEndOfLine(Start);
    EndKnown = true;
    if (NameIndex.getRawEncoding() > End.getRawEncoding())
      NameIndex = DeclStart;
  }
  TokenIndex BodyOpen;
  TokenIndex HeaderEnd;
  if (IsDefinition) {
    TokenIndex Search = NameIndex;
    TokenIndex Params = findFirstOf(TokenKind::LParen, Search);
    if (Tokens.getToken(Params).Kind == TokenKind::LParen) {
      TokenIndex ParamsEnd =
          findMatching(TokenKind::LParen, TokenKind::RParen, Params);
      Search = TokenIndex(ParamsEnd.getRawEncoding() + 1);
    }
    BodyOpen = findFirstOf(TokenKind::LBrace, Search);
    HeaderEnd = Tokens.getToken(BodyOpen).Kind == TokenKind::LBrace
                    ? TokenIndex(BodyOpen.getRawEncoding() - 1)
                    : (EndKnown ? End : findEndOfLine(Start));
  } else {
    HeaderEnd = End;
  }
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  if (NameIndex.isValid() && NameIndex != DeclStart)
    parseFunctionHeaderNodes(DeclStart, NameIndex, HeaderEnd);

  if (!IsDefinition) {
    Cursor.advancePast(End);
    addItemWithChildren(NodeKind::FunctionDecl, Start, End, FirstChild);
    return;
  }
  if (!Cursor.getTokens().getToken(BodyOpen).is(TokenKind::LBrace)) {
    TokenIndex End = findEndOfLine(Start);
    Cursor.advancePast(End);
    addItem(NodeKind::FunctionDefinition, Start, End);
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of line"});
    return;
  }

  TokenIndex BodyEnd =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, BodyOpen);
  TokenIndex BlockStart = TokenIndex(BodyOpen.getRawEncoding() + 1);
  TokenIndex BlockLabel;
  uint32_t BlockFirstChild = FirstChild;
  bool InBlock = false;

  ParserTokenCursor Body(Tokens, BlockStart);
  TokenIndex PendingAttributes;
  while (!Body.isAtEnd() && Body.getIndex() < BodyEnd) {
    if (const MacroInsertion *Insertion = insertionAt(Body.getIndex());
        Insertion && Insertion->FunctionBody &&
        spliceFunctionBody(*Insertion, InBlock, BlockLabel, BlockStart,
                           BlockFirstChild)) {
      Body.advancePast(TokenIndex(Insertion->TokenEnd));
      continue;
    }

    bool IsLabel = Body.getIndex().getRawEncoding() + 1 < Tokens.size() &&
                   (Body.peek().Kind == TokenKind::Identifier ||
                    Body.peek().Kind == TokenKind::String ||
                    Body.peek().Kind == TokenKind::Integer ||
                    Body.peek().Kind == TokenKind::LocalName) &&
                   Body.peek(1).Kind == TokenKind::Colon;
    if (IsLabel) {
      if (InBlock) {
        TokenIndex Previous = Body.previousIndex();
        if (Previous < BlockStart)
          Previous = BlockStart;
        Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous,
                     BlockFirstChild);
      }
      BlockLabel = Body.getIndex();
      BlockStart = Body.getIndex();
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
      InBlock = true;
      PendingAttributes = TokenIndex();
      Body.advance(2);
      continue;
    }

    if (Body.at(TokenKind::RBrace))
      break;

    TokenIndex InstructionStart = Body.getIndex();
    uint32_t PreviousLine = lineOf(InstructionStart);
    TokenIndex InstructionEnd = InstructionStart;
    unsigned Depth = 0;
    while (!Body.isAtEnd() && Body.getIndex() < BodyEnd) {
      TokenKind Kind = Body.peek().Kind;
      if (Kind == TokenKind::RBrace &&
          (Depth == 0 || Body.getIndex() == BodyEnd))
        break;
      uint32_t Line = lineOf(Body.getIndex());
      // An instruction may span several lines, for example a `switch` whose
      // case list is closed on a later line or an `invoke` whose destination
      // is written on the next line.  A new instruction starts only when the
      // first token on a line can begin one.
      if (Depth == 0 && Body.getIndex() != InstructionStart &&
          Line > PreviousLine &&
          !continuesInstruction(InstructionStart, Body.getIndex()))
        break;
      if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
          Kind == TokenKind::LBrace || Kind == TokenKind::Less) {
        ++Depth;
      } else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
                 Kind == TokenKind::RBrace || Kind == TokenKind::Greater) {
        if (Depth != 0)
          --Depth;
      }
      PreviousLine = Line;
      InstructionEnd = Body.getIndex();
      Body.advance();
    }
    if (Depth != 0) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(InstructionStart),
                         {")", Tokens.getSpelling(InstructionEnd).str()});
    }
    if (InstructionEnd < InstructionStart)
      InstructionEnd = InstructionStart;
    if (Tokens.getToken(InstructionStart).Kind == TokenKind::Hash) {
      bool OnlyAttributes = true;
      TokenIndex Scan = InstructionStart;
      while (Scan.getRawEncoding() <= InstructionEnd.getRawEncoding()) {
        if (!Tokens.getToken(Scan).is(TokenKind::Hash) ||
            Scan.getRawEncoding() + 1 > InstructionEnd.getRawEncoding() ||
            !Tokens.getToken(TokenIndex(Scan.getRawEncoding() + 1))
                 .is(TokenKind::LBracket)) {
          OnlyAttributes = false;
          break;
        }
        TokenIndex Close =
            findMatching(TokenKind::LBracket, TokenKind::RBracket,
                         TokenIndex(Scan.getRawEncoding() + 1));
        if (Close.getRawEncoding() > InstructionEnd.getRawEncoding()) {
          OnlyAttributes = false;
          break;
        }
        Scan = TokenIndex(Close.getRawEncoding() + 1);
      }
      if (OnlyAttributes) {
        if (!PendingAttributes.isValid())
          PendingAttributes = InstructionStart;
        continue;
      }
    }
    if (PendingAttributes.isValid()) {
      InstructionStart = PendingAttributes;
      PendingAttributes = TokenIndex();
    }
    if (!InBlock) {
      // LLVM's entry block does not need a label.  Start a block at the first
      // instruction; Sema recognizes that its token is not followed by a
      // colon and gives it a fresh block name.
      BlockLabel = InstructionStart;
      BlockStart = InstructionStart;
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
      InBlock = true;
    }
    NodeKind Kind = isTerminator(InstructionStart, InstructionEnd)
                        ? NodeKind::Terminator
                        : NodeKind::Instruction;
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    parseInstructionTypes(InstructionStart, InstructionEnd);
    parseInstructionOperands(InstructionStart, InstructionEnd);
    parseAttributeRange(InstructionStart, InstructionEnd, true);
    Tree.addNode(Kind, InstructionStart, InstructionEnd, FirstChild);
  }

  if (InBlock) {
    TokenIndex Previous = BodyEnd.getRawEncoding() == 0
                              ? BodyEnd
                              : TokenIndex(BodyEnd.getRawEncoding() - 1);
    if (Previous < BlockLabel)
      Previous = BlockLabel;
    Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous, BlockFirstChild);
  }

  Cursor.advancePast(BodyEnd);
  addItemWithChildren(NodeKind::FunctionDefinition, Start, BodyEnd, FirstChild);
}

} // namespace pllvm::detail
