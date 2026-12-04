// SPDX-License-Identifier: Apache-2.0
#include "ParserInternal.h"

#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/STLExtras.h"

#include <algorithm>

namespace pllvm::detail {

/// Finds the matching closing token at or before `Limit`. Returns `Limit` when
/// the construct does not close inside the budget.
static uint32_t findMatchingBefore(const TokenizedBuffer &Tokens, uint32_t Open,
                                   TokenKind OpenKind, TokenKind CloseKind,
                                   uint32_t Limit) {
  unsigned Depth = 0;
  uint32_t Size = static_cast<uint32_t>(Tokens.size());
  for (uint32_t I = Open; I < Limit && I < Size; ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == OpenKind)
      ++Depth;
    else if (Kind == CloseKind) {
      if (--Depth == 0)
        return I;
    }
  }
  return Limit;
}

/// Meta definitions must name their function and open their body close to the
/// defining keyword. Bounding the search keeps malformed files from turning
/// every definition into a scan to the end of the file.
static constexpr uint32_t MaxMetaHeaderTokens = 4096;

const MacroInsertion *
ParserImpl::insertionAt(TokenIndex Index, const MacroInsertion *Exclude) const {
  auto It = Insertions.find(Index.getRawEncoding());
  if (It == Insertions.end())
    return nullptr;
  const MacroInsertion *Best = nullptr;
  for (const MacroInsertion *Candidate : It->second) {
    if (Candidate == Exclude)
      continue;
    if (Exclude && (Candidate->TokenStart < Exclude->TokenStart ||
                    Candidate->TokenEnd > Exclude->TokenEnd))
      continue;
    if (!Best || Candidate->TokenEnd > Best->TokenEnd)
      Best = Candidate;
  }
  return Best;
}

llvm::SmallVector<const MacroInsertion *, 2>
ParserImpl::nestedInsertions(const MacroInsertion &Outer, uint32_t Begin,
                             uint32_t End) const {
  llvm::SmallVector<const MacroInsertion *, 2> Candidates;
  // The index is sorted by start token, so only insertions that can begin in
  // [Begin, End) need to be examined.
  const auto *First =
      llvm::lower_bound(SortedInsertions, Begin,
                        [](const MacroInsertion *Candidate, uint32_t Start) {
                          return Candidate->TokenStart < Start;
                        });
  for (const auto *It = First;
       It != SortedInsertions.end() && (*It)->TokenStart < End; ++It) {
    const MacroInsertion *Candidate = *It;
    if (Candidate == &Outer || !Candidate->FunctionBody || !Candidate->Parsed)
      continue;
    if (Candidate->TokenStart < Outer.TokenStart ||
        Candidate->TokenEnd > Outer.TokenEnd || Candidate->TokenEnd >= End)
      continue;
    Candidates.push_back(Candidate);
  }
  llvm::SmallVector<const MacroInsertion *, 2> Result;
  for (const MacroInsertion *Candidate : Candidates) {
    bool Contained = false;
    for (const MacroInsertion *Selected : Result)
      if (Candidate->TokenStart >= Selected->TokenStart &&
          Candidate->TokenEnd <= Selected->TokenEnd) {
        Contained = true;
        break;
      }
    if (!Contained)
      Result.push_back(Candidate);
  }
  return Result;
}

TokenIndex ParserImpl::mapInsertionToken(const MacroInsertion &Insertion,
                                         TokenIndex Token) const {
  uint32_t Index = Token.getRawEncoding();
  if (Index >= Insertion.ParsedToFinal.size())
    return Token;
  uint32_t Mapped = Insertion.ParsedToFinal[Index];
  if (Mapped == TokenIndex::InvalidIndex)
    return Token;
  return TokenIndex(Mapped);
}

bool ParserImpl::spliceFunctionBody(const MacroInsertion &Insertion,
                                    bool &InBlock, TokenIndex &BlockLabel,
                                    TokenIndex &BlockStart,
                                    uint32_t &BlockFirstChild) {
  if (!Insertion.Parsed || !InBlock)
    return false;
  NodeId Function;
  for (NodeId Item : Insertion.Parsed->Items) {
    if (Insertion.Parsed->Tree.getNodeKind(Item) ==
        NodeKind::FunctionDefinition) {
      Function = Item;
      break;
    }
  }
  if (!Function.isValid())
    return false;
  ChildRange Blocks = Insertion.Parsed->Tree.children(Function);
  llvm::SmallVector<NodeId, 0> BodyBlocks;
  for (NodeId Block : Blocks.Children) {
    NodeKind Kind = Insertion.Parsed->Tree.getNodeKind(Block);
    if (Kind == NodeKind::BasicBlock) {
      BodyBlocks.push_back(Block);
      continue;
    }
    if (Kind == NodeKind::Type || Kind == NodeKind::ParameterList ||
        Kind == NodeKind::Parameter || Kind == NodeKind::Attribute ||
        Kind == NodeKind::AttributeList || Kind == NodeKind::Metadata ||
        Kind == NodeKind::MetadataAttachment)
      continue;
    return false;
  }
  if (BodyBlocks.empty())
    return false;
  for (NodeId Block : BodyBlocks) {
    for (NodeId Instruction : Insertion.Parsed->Tree.children(Block)) {
      NodeKind Kind = Insertion.Parsed->Tree.getNodeKind(Instruction);
      if (Kind != NodeKind::Instruction && Kind != NodeKind::Terminator)
        return false;
      for (NodeId Child : Insertion.Parsed->Tree.children(Instruction)) {
        NodeKind ChildKind = Insertion.Parsed->Tree.getNodeKind(Child);
        if (ChildKind != NodeKind::Type && ChildKind != NodeKind::Operand &&
            ChildKind != NodeKind::OperandList &&
            ChildKind != NodeKind::AttributeList &&
            ChildKind != NodeKind::Attribute &&
            ChildKind != NodeKind::MetadataAttachment &&
            ChildKind != NodeKind::OperandBundle &&
            ChildKind != NodeKind::BlockList && ChildKind != NodeKind::Metadata)
          return false;
      }
    }
  }
  auto MapToken = [&](TokenIndex Token) {
    return mapInsertionToken(Insertion, Token);
  };
  for (size_t BlockIndex = 1; BlockIndex < BodyBlocks.size(); ++BlockIndex) {
    TokenIndex Label =
        Insertion.Parsed->Tree.getTokenIndex(BodyBlocks[BlockIndex]);
    uint32_t Raw = Label.getRawEncoding();
    if (Raw >= Insertion.ParsedToFinal.size() ||
        Insertion.ParsedToFinal[Raw] == TokenIndex::InvalidIndex)
      return false;
  }

  for (size_t BlockIndex = 0; BlockIndex < BodyBlocks.size(); ++BlockIndex) {
    if (BlockIndex != 0) {
      TokenIndex Label =
          Insertion.Parsed->Tree.getTokenIndex(BodyBlocks[BlockIndex]);
      Label = mapInsertionToken(Insertion, Label);
      TokenIndex Previous = Label.getRawEncoding() > BlockStart.getRawEncoding()
                                ? TokenIndex(Label.getRawEncoding() - 1)
                                : BlockLabel;
      if (Previous < BlockLabel)
        Previous = BlockLabel;
      Tree.addNode(NodeKind::BasicBlock, BlockLabel, Previous, BlockFirstChild);
      BlockLabel = Label;
      BlockStart = Label;
      BlockFirstChild = static_cast<uint32_t>(Tree.size());
    }
    ChildRange InstructionList =
        Insertion.Parsed->Tree.children(BodyBlocks[BlockIndex]);
    llvm::ArrayRef<NodeId> Instructions = InstructionList.Children;
    for (size_t InstructionIndex = 0; InstructionIndex != Instructions.size();
         ++InstructionIndex) {
      NodeId Instruction = Instructions[InstructionIndex];
      TokenIndex MappedStart = mapInsertionToken(
          Insertion, Insertion.Parsed->Tree.getTokenIndex(Instruction));
      uint32_t Limit =
          InstructionIndex + 1 < Instructions.size()
              ? mapInsertionToken(Insertion,
                                  Insertion.Parsed->Tree.getTokenIndex(
                                      Instructions[InstructionIndex + 1]))
                    .getRawEncoding()
              : Insertion.TokenEnd + 1;
      auto Nested =
          nestedInsertions(Insertion, MappedStart.getRawEncoding(), Limit);
      if (!Nested.empty() &&
          Nested.front()->TokenStart == MappedStart.getRawEncoding()) {
        bool Ok = true;
        for (const MacroInsertion *Candidate : Nested)
          if (!spliceFunctionBody(*Candidate, InBlock, BlockLabel, BlockStart,
                                  BlockFirstChild)) {
            Ok = false;
            break;
          }
        if (!Ok)
          return false;
        continue;
      }
      Tree.appendSubtree(Insertion.Parsed->Tree, Instruction, MapToken);
    }
  }
  return true;
}

bool ParserImpl::appendFunctionItem(const MacroInsertion &Insertion,
                                    NodeId Function) {
  if (!Insertion.Parsed)
    return false;
  const ParseTree &Source = Insertion.Parsed->Tree;
  auto MapToken = [&](TokenIndex Token) {
    return mapInsertionToken(Insertion, Token);
  };
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  bool InBlock = false;
  TokenIndex BlockLabel;
  TokenIndex BlockStart;
  uint32_t BlockFirstChild = 0;
  auto CloseBlock = [&]() {
    if (!InBlock)
      return;
    TokenIndex End = BlockLabel;
    if (Tree.size() > BlockFirstChild)
      End =
          Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
    Tree.addNode(NodeKind::BasicBlock, BlockLabel, End, BlockFirstChild);
    InBlock = false;
  };
  for (NodeId Child : Source.children(Function)) {
    NodeKind Kind = Source.getNodeKind(Child);
    if (Kind != NodeKind::BasicBlock) {
      Tree.appendSubtree(Source, Child, MapToken);
      continue;
    }
    CloseBlock();
    BlockLabel = MapToken(Source.getTokenIndex(Child));
    BlockStart = BlockLabel;
    BlockFirstChild = static_cast<uint32_t>(Tree.size());
    InBlock = true;
    ChildRange InstructionList = Source.children(Child);
    llvm::ArrayRef<NodeId> Instructions = InstructionList.Children;
    for (size_t InstructionIndex = 0; InstructionIndex != Instructions.size();
         ++InstructionIndex) {
      NodeId Instruction = Instructions[InstructionIndex];
      TokenIndex MappedStart = MapToken(Source.getTokenIndex(Instruction));
      uint32_t Limit = InstructionIndex + 1 < Instructions.size()
                           ? MapToken(Source.getTokenIndex(
                                          Instructions[InstructionIndex + 1]))
                                 .getRawEncoding()
                           : Insertion.TokenEnd + 1;
      auto Nested =
          nestedInsertions(Insertion, MappedStart.getRawEncoding(), Limit);
      if (!Nested.empty() &&
          Nested.front()->TokenStart == MappedStart.getRawEncoding()) {
        bool Ok = true;
        for (const MacroInsertion *Candidate : Nested)
          if (!spliceFunctionBody(*Candidate, InBlock, BlockLabel, BlockStart,
                                  BlockFirstChild)) {
            Ok = false;
            break;
          }
        if (!Ok)
          return false;
        continue;
      }
      Tree.appendSubtree(Source, Instruction, MapToken);
    }
  }
  CloseBlock();
  TokenIndex Start = MapToken(Source.getTokenIndex(Function));
  TokenIndex End = Start;
  if (Tree.size() > FirstChild)
    End = Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
  NodeId Copy =
      Tree.addNode(NodeKind::FunctionDefinition, Start, End, FirstChild);
  Items.push_back(Copy);
  return true;
}

void ParserImpl::parseMetaBody(NodeKind Kind) {
  TokenIndex Start = Cursor.getIndex();
  uint32_t Size = static_cast<uint32_t>(Tokens.size());
  uint32_t Index = Start.getRawEncoding() + 1;
  uint32_t NameLimit =
      std::min(Size, Start.getRawEncoding() + MaxMetaHeaderTokens);
  while (Index < NameLimit &&
         Tokens.getToken(TokenIndex(Index)).Kind != TokenKind::GlobalName)
    ++Index;
  if (Index >= NameLimit ||
      Tokens.getToken(TokenIndex(Index)).Kind != TokenKind::GlobalName) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  ++Index;
  if (Index < Size &&
      Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::Less) {
    uint32_t Limit = std::min(Size, Index + MaxMetaHeaderTokens);
    uint32_t Close = findMatchingBefore(Tokens, Index, TokenKind::Less,
                                        TokenKind::Greater, Limit);
    if (Close >= Limit) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(Start), {"{", "end of file"});
      skipToNextItem();
      return;
    }
    Index = Close + 1;
  }
  if (Index < Size &&
      Tokens.getToken(TokenIndex(Index)).Kind == TokenKind::LParen) {
    uint32_t Limit = std::min(Size, Index + MaxMetaHeaderTokens);
    uint32_t Close = findMatchingBefore(Tokens, Index, TokenKind::LParen,
                                        TokenKind::RParen, Limit);
    if (Close >= Limit) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(Start), {"{", "end of file"});
      skipToNextItem();
      return;
    }
    Index = Close + 1;
  }
  uint32_t Open = Index;
  uint32_t BraceLimit = std::min(Size, Index + MaxMetaHeaderTokens);
  while (Open < BraceLimit &&
         Tokens.getToken(TokenIndex(Open)).Kind != TokenKind::LBrace) {
    TokenKind Current = Tokens.getToken(TokenIndex(Open)).Kind;
    if (Current == TokenKind::Eof || Current == TokenKind::RBrace)
      break;
    ++Open;
  }
  if (Open >= BraceLimit ||
      Tokens.getToken(TokenIndex(Open)).Kind != TokenKind::LBrace) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(Start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  TokenIndex Close =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, TokenIndex(Open));
  Cursor.advancePast(Close);
  addItem(Kind, Start, Close);
}

void ParserImpl::parseMetaIf() {
  TokenIndex Start = Cursor.getIndex();
  Cursor.advance(2);
  TokenIndex Open = findFirstOf(TokenKind::LBrace, Start);
  if (!Tokens.getToken(Open).is(TokenKind::LBrace)) {
    diagnoseExpected("{");
    skipToNextItem();
    return;
  }
  TokenIndex End = findMatching(TokenKind::LBrace, TokenKind::RBrace, Open);
  Cursor.advancePast(End);
  if (Cursor.atKeyword("else")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::LBrace)) {
      End =
          findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
      Cursor.advancePast(End);
    }
  }
  addItem(NodeKind::MetaIf, Start, End);
}

void ParserImpl::parseCfgGroup() {
  TokenIndex Start = Cursor.getIndex();
  TokenIndex End =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
  Cursor.advancePast(End);
  addItem(NodeKind::MetaCfgGroup, Start, End);
}

} // namespace pllvm::detail
