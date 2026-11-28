// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"

#include "pllvm/Parse/Parser.h"

namespace pllvm {

SyntaxFragment SyntaxBuilder::collect(const TokenizedBuffer &Tokens,
                                      TokenIndex Begin, TokenIndex End) {
  SyntaxFragment Fragment;
  for (uint32_t I = Begin.getRawEncoding(); I <= End.getRawEncoding(); ++I) {
    TokenIndex Index(I);
    Fragment.Tokens.push_back(Tokens.getToken(Index));
    uint32_t Position = static_cast<uint32_t>(Fragment.Tokens.size() - 1);
    Fragment.Spellings.push_back(Tokens.getSpelling(Index).str());
    Fragment.Lines[Position] = Tokens.getLine(Index);
  }
  return Fragment;
}

void SyntaxBuilder::append(SyntaxFragment &Fragment, Token Token,
                           llvm::StringRef Spelling, uint32_t Line) {
  Fragment.Tokens.push_back(Token);
  uint32_t Position = static_cast<uint32_t>(Fragment.Tokens.size() - 1);
  Fragment.Spellings.push_back(Spelling.str());
  Fragment.Lines[Position] = Line;
}

void SyntaxBuilder::splice(SyntaxFragment &Destination,
                           const SyntaxFragment &Source,
                           llvm::StringRef Prefix) {
  llvm::StringMap<std::string> Renames;
  for (uint32_t I = 0; I != Source.Tokens.size(); ++I) {
    Token Token = Source.Tokens[I];
    std::string Text = I < Source.Spellings.size() ? Source.Spellings[I] : "";
    if (Token.Kind == TokenKind::LocalName && !Text.empty()) {
      auto Inserted = Renames.try_emplace(Text, Text);
      if (Inserted.second)
        Inserted.first->second = Prefix.str() + Text;
      Text = Inserted.first->second;
      Token.Offset = 0;
      Token.Length = static_cast<uint32_t>(Text.size());
    }
    uint32_t Line = Source.Lines.lookup(I);
    Destination.Tokens.push_back(Token);
    uint32_t Position = static_cast<uint32_t>(Destination.Tokens.size() - 1);
    Destination.Spellings.push_back(Text);
    Destination.Lines[Position] = Line;
  }
}

bool SyntaxBuilder::buildParsedFragment(SyntaxFragment &Fragment,
                                        SourceManager &SourceManager,
                                        FileID File,
                                        DiagnosticEngine &Diagnostics,
                                        FragmentContext Context) {
  bool FunctionBody = Context == FragmentContext::FunctionBody;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::DenseMap<uint32_t, std::string> Spellings;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
  Fragment.ParsedToRaw.clear();
  auto AddToken = [&](TokenKind Kind, llvm::StringRef Spelling, uint32_t Line,
                      uint32_t RawIndex) {
    uint32_t Index = static_cast<uint32_t>(Tokens.size());
    Tokens.push_back(Token{Kind, 0, 0});
    Spellings[Index] = Spelling.str();
    Lines[Index] = Line;
    Fragment.ParsedToRaw.push_back(RawIndex);
  };
  if (FunctionBody) {
    AddToken(TokenKind::Identifier, "define", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::Identifier, "void", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::GlobalName, "@__pllvm_fragment", 0,
             TokenIndex::InvalidIndex);
    AddToken(TokenKind::LParen, "(", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::RParen, ")", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::LBrace, "{", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::Identifier, "entry", 0, TokenIndex::InvalidIndex);
    AddToken(TokenKind::Colon, ":", 0, TokenIndex::InvalidIndex);
  }
  for (uint32_t I = 0; I != Fragment.Tokens.size(); ++I) {
    uint32_t Index = static_cast<uint32_t>(Tokens.size());
    Tokens.push_back(Fragment.Tokens[I]);
    Spellings[Index] =
        I < Fragment.Spellings.size() ? Fragment.Spellings[I] : "";
    Lines[Index] = Fragment.Lines.lookup(I);
    Fragment.ParsedToRaw.push_back(I);
  }
  if (FunctionBody)
    AddToken(TokenKind::RBrace, "}", 0, TokenIndex::InvalidIndex);
  Tokens.push_back(Token{TokenKind::Eof, 0, 0});
  Fragment.ParsedToRaw.push_back(TokenIndex::InvalidIndex);
  TokenizedBuffer Buffer(SourceManager, File, std::move(Tokens),
                         std::move(Spellings), std::move(Lines));
  ParsedFile Parsed =
      Parser::parseTokens(SourceManager, std::move(Buffer), Diagnostics);
  if (Diagnostics.hasErrors())
    return false;
  Fragment.Parsed = std::make_shared<ParsedFile>(std::move(Parsed));
  Fragment.ParsedAsFunctionBody = FunctionBody;
  return true;
}

bool SyntaxBuilder::buildTemplateFragment(
    SyntaxFragment &Fragment, const QuoteTemplate &QuoteTemplate,
    llvm::ArrayRef<TemplateSlot> RuntimeSlots,
    llvm::ArrayRef<ParsedCodeArgument> CodeArguments,
    llvm::ArrayRef<Token> FinalTokens,
    const llvm::DenseMap<uint32_t, std::string> &Synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &Lines,
    SourceManager &SourceManager, FileID File, DiagnosticEngine &Diagnostics,
    FragmentContext Context) {
  (void)Diagnostics;
  const bool FunctionBody = Context == FragmentContext::FunctionBody;
  std::shared_ptr<ParsedFile> ParsedTemplate =
      FunctionBody ? QuoteTemplate.Body : QuoteTemplate.Module;
  const llvm::SmallVector<QuoteTemplate::Slot, 0> &TemplateSlots =
      FunctionBody ? QuoteTemplate.BodySlots : QuoteTemplate.ModuleSlots;
  const llvm::SmallVector<uint32_t, 0> &TemplateToSlot =
      FunctionBody ? QuoteTemplate.BodyTokenSlot
                   : QuoteTemplate.ModuleTokenSlot;
  const llvm::SmallVector<uint32_t, 0> &ParsedToTemplate =
      FunctionBody ? QuoteTemplate.BodyToTemplate
                   : QuoteTemplate.ModuleToTemplate;
  if (!ParsedTemplate || RuntimeSlots.size() != TemplateSlots.size() ||
      ParsedToTemplate.size() != ParsedTemplate->Tokens.size())
    return false;

  struct CodeArg {
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
  };
  if (CodeArguments.size() != RuntimeSlots.size())
    return false;
  llvm::SmallVector<CodeArg, 0> CodeArgs(RuntimeSlots.size());
  for (size_t SlotIndex = 0; SlotIndex != RuntimeSlots.size(); ++SlotIndex) {
    CodeArgs[SlotIndex].Parsed = CodeArguments[SlotIndex].Parsed;
    CodeArgs[SlotIndex].ParsedToRaw = CodeArguments[SlotIndex].ParsedToRaw;
    if (!TemplateSlots[SlotIndex].IsSplice ||
        TemplateSlots[SlotIndex].SpliceKind != TemplateSpliceKind::Code)
      continue;
    if (RuntimeSlots[SlotIndex].RawBegin == RuntimeSlots[SlotIndex].RawEnd)
      continue;
    if (!CodeArgs[SlotIndex].Parsed ||
        CodeArgs[SlotIndex].ParsedToRaw.size() !=
            CodeArgs[SlotIndex].Parsed->Tokens.size())
      return false;
  }

  llvm::SmallVector<Token, 0> ParsedTokens;
  llvm::DenseMap<uint32_t, std::string> ParsedSpellings;
  llvm::DenseMap<uint32_t, uint32_t> ParsedLines;
  llvm::SmallVector<uint32_t, 0> ParsedToRaw;
  llvm::SmallVector<uint32_t, 0> ParsedBegin(ParsedTemplate->Tokens.size(),
                                             TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> ParsedEnd(ParsedTemplate->Tokens.size(),
                                           TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> SlotFinalBegin(TemplateSlots.size(),
                                                TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> SlotFinalEnd(TemplateSlots.size(),
                                              TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> RawToFinal(FinalTokens.size(),
                                            TokenIndex::InvalidIndex);

  auto AppendParsedToken = [&](Token Token, llvm::StringRef Spelling,
                               uint32_t Line, uint32_t Raw) {
    uint32_t Index = static_cast<uint32_t>(ParsedTokens.size());
    ParsedTokens.push_back(Token);
    ParsedSpellings[Index] = Spelling.str();
    ParsedLines[Index] = Line;
    ParsedToRaw.push_back(Raw);
    return Index;
  };
  // DenseMap::lookup returns an owning string for every token, including the
  // many without a synthetic spelling.
  auto SyntheticAt = [&](uint32_t Index) -> llvm::StringRef {
    auto It = Synthetics.find(Index);
    return It == Synthetics.end() ? llvm::StringRef()
                                  : llvm::StringRef(It->second);
  };

  for (uint32_t Index = 0; Index != ParsedTemplate->Tokens.size(); ++Index) {
    uint32_t TemplateToken = ParsedToTemplate[Index];
    TokenIndex TemplateIndex(Index);
    if (TemplateToken == TokenIndex::InvalidIndex) {
      uint32_t Position =
          AppendParsedToken(ParsedTemplate->Tokens.getToken(TemplateIndex),
                            ParsedTemplate->Tokens.getSpelling(TemplateIndex),
                            ParsedTemplate->Tokens.getLine(TemplateIndex),
                            TokenIndex::InvalidIndex);
      ParsedBegin[Index] = Position;
      ParsedEnd[Index] = Position;
      continue;
    }
    uint32_t SlotIndex = TemplateToSlot[TemplateToken];
    const QuoteTemplate::Slot &Slot = TemplateSlots[SlotIndex];
    const TemplateSlot &Runtime = RuntimeSlots[SlotIndex];
    if (TemplateToken == Slot.TemplateBegin) {
      if (Runtime.RawBegin == Runtime.RawEnd) {
        SlotFinalBegin[SlotIndex] = TokenIndex::InvalidIndex;
        SlotFinalEnd[SlotIndex] = TokenIndex::InvalidIndex;
      } else {
        SlotFinalBegin[SlotIndex] = static_cast<uint32_t>(ParsedTokens.size());
        for (uint32_t Raw = Runtime.RawBegin; Raw != Runtime.RawEnd; ++Raw) {
          uint32_t Position = AppendParsedToken(
              FinalTokens[Raw], SyntheticAt(Raw), Lines.lookup(Raw), Raw);
          RawToFinal[Raw] = Position;
        }
        SlotFinalEnd[SlotIndex] =
            static_cast<uint32_t>(ParsedTokens.size() - 1);
      }
    }
    ParsedBegin[Index] = SlotFinalBegin[SlotIndex];
    ParsedEnd[Index] = SlotFinalEnd[SlotIndex];
  }

  TokenizedBuffer ParsedBuffer(SourceManager, File, std::move(ParsedTokens),
                               std::move(ParsedSpellings),
                               std::move(ParsedLines));
  ParseTree FinalTree;
  llvm::SmallVector<NodeId, 0> FinalItems;

  auto MapTemplateBegin = [&](TokenIndex Token) -> TokenIndex {
    uint32_t Index = Token.getRawEncoding();
    if (Index >= ParsedBegin.size())
      return Token;
    uint32_t Mapped = ParsedBegin[Index];
    return Mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(Mapped);
  };
  auto MapTemplateEnd = [&](TokenIndex Token) -> TokenIndex {
    uint32_t Index = Token.getRawEncoding();
    if (Index >= ParsedEnd.size())
      return Token;
    uint32_t Mapped = ParsedEnd[Index];
    return Mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(Mapped);
  };
  auto CodeSlotAt = [&](TokenIndex Token) -> int {
    uint32_t Index = Token.getRawEncoding();
    if (Index >= ParsedToTemplate.size())
      return -1;
    uint32_t TemplateToken = ParsedToTemplate[Index];
    if (TemplateToken == TokenIndex::InvalidIndex)
      return -1;
    uint32_t SlotIndex = TemplateToSlot[TemplateToken];
    const QuoteTemplate::Slot &Slot = TemplateSlots[SlotIndex];
    if (!Slot.IsSplice || Slot.SpliceKind != TemplateSpliceKind::Code)
      return -1;
    return static_cast<int>(SlotIndex);
  };

  auto CloneSubtree =
      [&](const ParseTree &Source, NodeId Root,
          llvm::function_ref<TokenIndex(uint32_t)> BeginMap,
          llvm::function_ref<TokenIndex(uint32_t)> EndMap) -> NodeId {
    if (!Root.isValid())
      return NodeId();
    uint32_t End = Root.getRawEncoding();
    uint32_t Start = End - Source.getNode(Root).SubtreeSize + 1;
    uint32_t DestinationStart = static_cast<uint32_t>(FinalTree.size());
    NodeId Copy = FinalTree.appendSubtree(Source, Root, [&](TokenIndex Token) {
      return BeginMap(Token.getRawEncoding());
    });
    for (uint32_t I = 0; I <= End - Start; ++I) {
      Node &Node = FinalTree.getNode(NodeId(DestinationStart + I));
      Node.EndToken =
          EndMap(Source.getNode(NodeId(Start + I)).EndToken.getRawEncoding());
    }
    return Copy;
  };

  auto ArgumentBegin = [&](uint32_t SlotIndex,
                           uint32_t ParsedToken) -> TokenIndex {
    const CodeArg &Argument = CodeArgs[SlotIndex];
    if (!Argument.Parsed || ParsedToken >= Argument.ParsedToRaw.size())
      return TokenIndex();
    uint32_t RawArgument = Argument.ParsedToRaw[ParsedToken];
    if (RawArgument == TokenIndex::InvalidIndex)
      return TokenIndex();
    uint32_t Raw = RuntimeSlots[SlotIndex].RawBegin + RawArgument;
    uint32_t Mapped = RawToFinal[Raw];
    return Mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(Mapped);
  };
  auto ArgumentEnd = ArgumentBegin;

  auto ContainsCodeSlot = [&](NodeId Item) {
    if (!Item.isValid())
      return false;
    uint32_t ItemEnd = Item.getRawEncoding();
    uint32_t ItemStart =
        ItemEnd - ParsedTemplate->Tree.getNode(Item).SubtreeSize + 1;
    for (uint32_t I = ItemStart; I <= ItemEnd; ++I)
      if (CodeSlotAt(ParsedTemplate->Tree.getTokenIndex(NodeId(I))) >= 0)
        return true;
    return false;
  };

  auto AppendFunction = [&](NodeId Function) -> bool {
    uint32_t FirstChild = static_cast<uint32_t>(FinalTree.size());
    for (NodeId Child : ParsedTemplate->Tree.children(Function)) {
      if (ParsedTemplate->Tree.getNodeKind(Child) != NodeKind::BasicBlock) {
        CloneSubtree(
            ParsedTemplate->Tree, Child,
            [&](uint32_t Token) { return MapTemplateBegin(TokenIndex(Token)); },
            [&](uint32_t Token) { return MapTemplateEnd(TokenIndex(Token)); });
        continue;
      }
      ChildRange Instructions = ParsedTemplate->Tree.children(Child);
      int CodeOnlySlot = -1;
      if (Instructions.size() == 1)
        CodeOnlySlot = CodeSlotAt(
            ParsedTemplate->Tree.getTokenIndex(Instructions.Children.front()));
      if (CodeOnlySlot >= 0) {
        const CodeArg &Argument = CodeArgs[CodeOnlySlot];
        if (!Argument.Parsed)
          continue;
        NodeId ArgumentFunction;
        for (NodeId Item : Argument.Parsed->Items)
          if (Argument.Parsed->Tree.getNodeKind(Item) ==
              NodeKind::FunctionDefinition) {
            ArgumentFunction = Item;
            break;
          }
        if (!ArgumentFunction.isValid())
          continue;
        llvm::SmallVector<NodeId, 0> ArgumentBlocks;
        for (NodeId Block : Argument.Parsed->Tree.children(ArgumentFunction))
          if (Argument.Parsed->Tree.getNodeKind(Block) == NodeKind::BasicBlock)
            ArgumentBlocks.push_back(Block);
        for (size_t BlockIndex = 0; BlockIndex != ArgumentBlocks.size();
             ++BlockIndex) {
          NodeId ArgumentBlock = ArgumentBlocks[BlockIndex];
          uint32_t BlockFirstChild = static_cast<uint32_t>(FinalTree.size());
          for (NodeId Instruction :
               Argument.Parsed->Tree.children(ArgumentBlock)) {
            CloneSubtree(
                Argument.Parsed->Tree, Instruction,
                [&](uint32_t Token) {
                  return ArgumentBegin(static_cast<uint32_t>(CodeOnlySlot),
                                       Token);
                },
                [&](uint32_t Token) {
                  return ArgumentEnd(static_cast<uint32_t>(CodeOnlySlot),
                                     Token);
                });
          }
          TokenIndex Label =
              BlockIndex == 0
                  ? MapTemplateBegin(ParsedTemplate->Tree.getTokenIndex(Child))
                  : ArgumentBegin(
                        static_cast<uint32_t>(CodeOnlySlot),
                        Argument.Parsed->Tree.getTokenIndex(ArgumentBlock)
                            .getRawEncoding());
          TokenIndex End = Label;
          if (FinalTree.size() > BlockFirstChild)
            End = FinalTree
                      .getNode(
                          NodeId(static_cast<uint32_t>(FinalTree.size() - 1)))
                      .EndToken;
          FinalTree.addNode(NodeKind::BasicBlock, Label, End, BlockFirstChild);
        }
        continue;
      }

      uint32_t BlockFirstChild = static_cast<uint32_t>(FinalTree.size());
      llvm::SmallVector<std::pair<uint32_t, NodeId>, 0> PendingBlocks;
      for (NodeId Instruction : Instructions) {
        int SlotIndex =
            CodeSlotAt(ParsedTemplate->Tree.getTokenIndex(Instruction));
        if (SlotIndex >= 0) {
          const CodeArg &Argument = CodeArgs[SlotIndex];
          if (!Argument.Parsed)
            continue;
          NodeId ArgumentFunction;
          for (NodeId Item : Argument.Parsed->Items)
            if (Argument.Parsed->Tree.getNodeKind(Item) ==
                NodeKind::FunctionDefinition) {
              ArgumentFunction = Item;
              break;
            }
          if (!ArgumentFunction.isValid())
            continue;
          bool FirstBlock = true;
          for (NodeId ArgumentBlock :
               Argument.Parsed->Tree.children(ArgumentFunction)) {
            if (Argument.Parsed->Tree.getNodeKind(ArgumentBlock) !=
                NodeKind::BasicBlock)
              continue;
            if (FirstBlock) {
              FirstBlock = false;
              for (NodeId ArgumentInstruction :
                   Argument.Parsed->Tree.children(ArgumentBlock))
                CloneSubtree(
                    Argument.Parsed->Tree, ArgumentInstruction,
                    [&](uint32_t Token) {
                      return ArgumentBegin(static_cast<uint32_t>(SlotIndex),
                                           Token);
                    },
                    [&](uint32_t Token) {
                      return ArgumentEnd(static_cast<uint32_t>(SlotIndex),
                                         Token);
                    });
              continue;
            }
            PendingBlocks.push_back(
                {static_cast<uint32_t>(SlotIndex), ArgumentBlock});
          }
          continue;
        }
        CloneSubtree(
            ParsedTemplate->Tree, Instruction,
            [&](uint32_t Token) { return MapTemplateBegin(TokenIndex(Token)); },
            [&](uint32_t Token) { return MapTemplateEnd(TokenIndex(Token)); });
      }
      TokenIndex Label =
          MapTemplateBegin(ParsedTemplate->Tree.getTokenIndex(Child));
      TokenIndex End = Label;
      if (FinalTree.size() > BlockFirstChild)
        End = FinalTree
                  .getNode(NodeId(static_cast<uint32_t>(FinalTree.size() - 1)))
                  .EndToken;
      FinalTree.addNode(NodeKind::BasicBlock, Label, End, BlockFirstChild);
      for (const auto &Pending : PendingBlocks) {
        uint32_t SlotIndex = Pending.first;
        NodeId ArgumentBlock = Pending.second;
        uint32_t ExtraFirstChild = static_cast<uint32_t>(FinalTree.size());
        for (NodeId ArgumentInstruction :
             CodeArgs[SlotIndex].Parsed->Tree.children(ArgumentBlock))
          CloneSubtree(
              CodeArgs[SlotIndex].Parsed->Tree, ArgumentInstruction,
              [&](uint32_t Token) { return ArgumentBegin(SlotIndex, Token); },
              [&](uint32_t Token) { return ArgumentEnd(SlotIndex, Token); });
        TokenIndex ExtraLabel = ArgumentBegin(
            SlotIndex, CodeArgs[SlotIndex]
                           .Parsed->Tree.getTokenIndex(ArgumentBlock)
                           .getRawEncoding());
        TokenIndex ExtraEnd = ExtraLabel;
        if (FinalTree.size() > ExtraFirstChild)
          ExtraEnd =
              FinalTree
                  .getNode(NodeId(static_cast<uint32_t>(FinalTree.size() - 1)))
                  .EndToken;
        FinalTree.addNode(NodeKind::BasicBlock, ExtraLabel, ExtraEnd,
                          ExtraFirstChild);
      }
    }

    TokenIndex Start =
        MapTemplateBegin(ParsedTemplate->Tree.getTokenIndex(Function));
    TokenIndex End =
        MapTemplateEnd(ParsedTemplate->Tree.getEndTokenIndex(Function));
    if (FinalTree.size() > FirstChild)
      End =
          FinalTree.getNode(NodeId(static_cast<uint32_t>(FinalTree.size() - 1)))
              .EndToken;
    NodeId FunctionCopy =
        FinalTree.addNode(NodeKind::FunctionDefinition, Start, End, FirstChild);
    FinalItems.push_back(FunctionCopy);
    return true;
  };

  if (FunctionBody) {
    NodeId Function;
    for (NodeId Item : ParsedTemplate->Items)
      if (ParsedTemplate->Tree.getNodeKind(Item) ==
          NodeKind::FunctionDefinition) {
        Function = Item;
        break;
      }
    if (!Function.isValid() || !AppendFunction(Function))
      return false;
  } else {
    for (NodeId Item : ParsedTemplate->Items) {
      int SlotIndex = CodeSlotAt(ParsedTemplate->Tree.getTokenIndex(Item));
      if (SlotIndex >= 0) {
        const CodeArg &Argument = CodeArgs[SlotIndex];
        if (!Argument.Parsed)
          continue;
        for (NodeId ArgumentItem : Argument.Parsed->Items) {
          NodeId Copy = CloneSubtree(
              Argument.Parsed->Tree, ArgumentItem,
              [&](uint32_t Token) {
                return ArgumentBegin(static_cast<uint32_t>(SlotIndex), Token);
              },
              [&](uint32_t Token) {
                return ArgumentEnd(static_cast<uint32_t>(SlotIndex), Token);
              });
          if (Copy.isValid())
            FinalItems.push_back(Copy);
        }
        continue;
      }
      if (ParsedTemplate->Tree.getNodeKind(Item) ==
              NodeKind::FunctionDefinition &&
          ContainsCodeSlot(Item)) {
        if (!AppendFunction(Item))
          return false;
        continue;
      }
      NodeId Copy = CloneSubtree(
          ParsedTemplate->Tree, Item,
          [&](uint32_t Token) { return MapTemplateBegin(TokenIndex(Token)); },
          [&](uint32_t Token) { return MapTemplateEnd(TokenIndex(Token)); });
      if (Copy.isValid())
        FinalItems.push_back(Copy);
    }
  }

  Fragment.Parsed = std::make_shared<ParsedFile>(ParsedFile{
      std::move(ParsedBuffer), std::move(FinalTree), std::move(FinalItems)});
  Fragment.ParsedAsFunctionBody = FunctionBody;
  Fragment.ParsedToRaw = std::move(ParsedToRaw);
  return true;
}

bool SyntaxBuilder::concatenateParsedFragments(
    llvm::ArrayRef<SyntaxFragment> Sections, bool FunctionBody,
    SourceManager &SourceManager, FileID File,
    std::shared_ptr<ParsedFile> &Parsed,
    llvm::SmallVectorImpl<uint32_t> &ParsedToRaw) {
  if (Sections.empty())
    return false;
  for (const SyntaxFragment &Section : Sections)
    if (!Section.Parsed ||
        Section.ParsedToRaw.size() != Section.Parsed->Tokens.size())
      return false;

  llvm::SmallVector<Token, 0> Tokens;
  llvm::DenseMap<uint32_t, std::string> Spellings;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
  llvm::SmallVector<uint32_t, 0> Raw;
  llvm::SmallVector<llvm::SmallVector<uint32_t, 0>, 0> Maps(Sections.size());
  for (size_t I = 0; I != Sections.size(); ++I)
    Maps[I].assign(Sections[I].Parsed->Tokens.size(), TokenIndex::InvalidIndex);
  auto AppendToken = [&](Token Token, llvm::StringRef Spelling, uint32_t Line,
                         uint32_t RawIndex) {
    uint32_t Index = static_cast<uint32_t>(Tokens.size());
    Tokens.push_back(Token);
    Spellings[Index] = Spelling.str();
    Lines[Index] = Line;
    Raw.push_back(RawIndex);
    return Index;
  };
  auto MapToken = [&](const llvm::SmallVector<uint32_t, 0> &Map,
                      TokenIndex Token) -> TokenIndex {
    uint32_t Index = Token.getRawEncoding();
    if (Index >= Map.size() || Map[Index] == TokenIndex::InvalidIndex)
      return TokenIndex();
    return TokenIndex(Map[Index]);
  };

  if (!FunctionBody) {
    for (size_t SectionIndex = 0; SectionIndex != Sections.size();
         ++SectionIndex) {
      const SyntaxFragment &Section = Sections[SectionIndex];
      for (uint32_t I = 0; I != Section.Parsed->Tokens.size(); ++I) {
        uint32_t RawIndex = Section.ParsedToRaw[I];
        if (RawIndex == TokenIndex::InvalidIndex)
          continue;
        TokenIndex Index(I);
        Maps[SectionIndex][I] =
            AppendToken(Section.Parsed->Tokens.getToken(Index),
                        Section.Parsed->Tokens.getSpelling(Index),
                        Section.Parsed->Tokens.getLine(Index), RawIndex);
      }
    }
    AppendToken(Token{TokenKind::Eof, 0, 0}, "", 0, TokenIndex::InvalidIndex);

    ParseTree Tree;
    llvm::SmallVector<NodeId, 0> Items;
    for (size_t SectionIndex = 0; SectionIndex != Sections.size();
         ++SectionIndex) {
      const SyntaxFragment &Section = Sections[SectionIndex];
      for (NodeId Item : Section.Parsed->Items) {
        auto Map = [&](TokenIndex Token) {
          return MapToken(Maps[SectionIndex], Token);
        };
        NodeId Copy = Tree.appendSubtree(Section.Parsed->Tree, Item, Map);
        if (Copy.isValid())
          Items.push_back(Copy);
      }
    }
    Parsed = std::make_shared<ParsedFile>(
        ParsedFile{TokenizedBuffer(SourceManager, File, std::move(Tokens),
                                   std::move(Spellings), std::move(Lines)),
                   std::move(Tree), std::move(Items)});
    ParsedToRaw = std::move(Raw);
    return true;
  }

  NodeId FirstFunction;
  for (NodeId Item : Sections[0].Parsed->Items)
    if (Sections[0].Parsed->Tree.getNodeKind(Item) ==
        NodeKind::FunctionDefinition) {
      FirstFunction = Item;
      break;
    }
  if (!FirstFunction.isValid())
    return false;
  uint32_t FirstBodyBegin = 0;
  uint32_t FirstBodyEnd = 0;
  bool SawBody = false;
  for (uint32_t I = 0; I != Sections[0].Parsed->Tokens.size(); ++I) {
    if (Sections[0].ParsedToRaw[I] == TokenIndex::InvalidIndex)
      continue;
    if (!SawBody) {
      FirstBodyBegin = I;
      SawBody = true;
    }
    FirstBodyEnd = I;
  }
  if (!SawBody)
    return false;
  for (uint32_t I = 0; I != FirstBodyBegin; ++I) {
    TokenIndex Index(I);
    Maps[0][I] = AppendToken(Sections[0].Parsed->Tokens.getToken(Index),
                             Sections[0].Parsed->Tokens.getSpelling(Index),
                             Sections[0].Parsed->Tokens.getLine(Index),
                             TokenIndex::InvalidIndex);
  }
  for (size_t SectionIndex = 0; SectionIndex != Sections.size();
       ++SectionIndex) {
    const SyntaxFragment &Section = Sections[SectionIndex];
    for (uint32_t I = 0; I != Section.Parsed->Tokens.size(); ++I) {
      uint32_t RawIndex = Section.ParsedToRaw[I];
      if (RawIndex == TokenIndex::InvalidIndex)
        continue;
      TokenIndex Index(I);
      Maps[SectionIndex][I] =
          AppendToken(Section.Parsed->Tokens.getToken(Index),
                      Section.Parsed->Tokens.getSpelling(Index),
                      Section.Parsed->Tokens.getLine(Index), RawIndex);
    }
  }
  for (uint32_t I = FirstBodyEnd + 1; I != Sections[0].Parsed->Tokens.size();
       ++I) {
    TokenIndex Index(I);
    Maps[0][I] = AppendToken(Sections[0].Parsed->Tokens.getToken(Index),
                             Sections[0].Parsed->Tokens.getSpelling(Index),
                             Sections[0].Parsed->Tokens.getLine(Index),
                             TokenIndex::InvalidIndex);
  }

  ParseTree Tree;
  uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
  auto MapFirst = [&](TokenIndex Token) { return MapToken(Maps[0], Token); };
  for (NodeId Child : Sections[0].Parsed->Tree.children(FirstFunction))
    if (Sections[0].Parsed->Tree.getNodeKind(Child) != NodeKind::BasicBlock)
      Tree.appendSubtree(Sections[0].Parsed->Tree, Child, MapFirst);

  struct BlockData {
    size_t Section = 0;
    NodeId Block;
    llvm::SmallVector<std::pair<size_t, NodeId>, 0> Instructions;
  };
  llvm::SmallVector<BlockData, 0> Blocks;
  for (size_t SectionIndex = 0; SectionIndex != Sections.size();
       ++SectionIndex) {
    const SyntaxFragment &Section = Sections[SectionIndex];
    NodeId Function;
    for (NodeId Item : Section.Parsed->Items)
      if (Section.Parsed->Tree.getNodeKind(Item) ==
          NodeKind::FunctionDefinition) {
        Function = Item;
        break;
      }
    if (!Function.isValid())
      return false;
    bool FirstBlock = true;
    for (NodeId Block : Section.Parsed->Tree.children(Function)) {
      if (Section.Parsed->Tree.getNodeKind(Block) != NodeKind::BasicBlock)
        continue;
      if (SectionIndex != 0 && FirstBlock && !Blocks.empty()) {
        FirstBlock = false;
        for (NodeId Instruction : Section.Parsed->Tree.children(Block))
          Blocks.back().Instructions.push_back({SectionIndex, Instruction});
        continue;
      }
      FirstBlock = false;
      BlockData Data;
      Data.Section = SectionIndex;
      Data.Block = Block;
      for (NodeId Instruction : Section.Parsed->Tree.children(Block))
        Data.Instructions.push_back({SectionIndex, Instruction});
      Blocks.push_back(std::move(Data));
    }
  }

  for (const BlockData &Block : Blocks) {
    uint32_t BlockFirstChild = static_cast<uint32_t>(Tree.size());
    for (const auto &Instruction : Block.Instructions) {
      const SyntaxFragment &Section = Sections[Instruction.first];
      auto Map = [&](TokenIndex Token) {
        return MapToken(Maps[Instruction.first], Token);
      };
      Tree.appendSubtree(Section.Parsed->Tree, Instruction.second, Map);
    }
    TokenIndex Label = MapToken(
        Maps[Block.Section],
        Sections[Block.Section].Parsed->Tree.getTokenIndex(Block.Block));
    TokenIndex End = Label;
    if (Tree.size() > BlockFirstChild)
      End =
          Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
    Tree.addNode(NodeKind::BasicBlock, Label, End, BlockFirstChild);
  }

  AppendToken(Token{TokenKind::Eof, 0, 0}, "", 0, TokenIndex::InvalidIndex);
  TokenIndex Start =
      MapFirst(Sections[0].Parsed->Tree.getTokenIndex(FirstFunction));
  TokenIndex End =
      MapFirst(Sections[0].Parsed->Tree.getEndTokenIndex(FirstFunction));
  if (Tree.size() > FirstChild)
    End = Tree.getNode(NodeId(static_cast<uint32_t>(Tree.size() - 1))).EndToken;
  NodeId Function =
      Tree.addNode(NodeKind::FunctionDefinition, Start, End, FirstChild);
  llvm::SmallVector<NodeId, 0> Items;
  Items.push_back(Function);
  Parsed = std::make_shared<ParsedFile>(
      ParsedFile{TokenizedBuffer(SourceManager, File, std::move(Tokens),
                                 std::move(Spellings), std::move(Lines)),
                 std::move(Tree), std::move(Items)});
  ParsedToRaw = std::move(Raw);
  return true;
}

TokenizedBuffer SyntaxBuilder::materialize(SourceManager &SourceManager,
                                           FileID File, SyntaxFragment Fragment,
                                           uint32_t EofOffset) const {
  Fragment.Tokens.push_back(Token{TokenKind::Eof, EofOffset, 0});
  llvm::DenseMap<uint32_t, std::string> Spellings;
  for (uint32_t I = 0; I != Fragment.Spellings.size(); ++I)
    Spellings[I] = std::move(Fragment.Spellings[I]);
  return TokenizedBuffer(SourceManager, File, std::move(Fragment.Tokens),
                         std::move(Spellings), std::move(Fragment.Lines));
}

} // namespace pllvm
