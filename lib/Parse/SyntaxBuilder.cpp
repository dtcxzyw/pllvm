// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/SyntaxBuilder.h"

#include "pllvm/Parse/Parser.h"

namespace pllvm {

SyntaxFragment SyntaxBuilder::collect(const TokenizedBuffer &tokens,
                                      TokenIndex begin, TokenIndex end) {
  SyntaxFragment fragment;
  for (uint32_t i = begin.getRawEncoding(); i <= end.getRawEncoding(); ++i) {
    TokenIndex index(i);
    fragment.Tokens.push_back(tokens.getToken(index));
    uint32_t position = static_cast<uint32_t>(fragment.Tokens.size() - 1);
    fragment.Spellings.push_back(tokens.getSpelling(index).str());
    fragment.Lines[position] = tokens.getLine(index);
  }
  return fragment;
}

void SyntaxBuilder::append(SyntaxFragment &fragment, Token token,
                           llvm::StringRef spelling, uint32_t line) {
  fragment.Tokens.push_back(token);
  uint32_t position = static_cast<uint32_t>(fragment.Tokens.size() - 1);
  fragment.Spellings.push_back(spelling.str());
  fragment.Lines[position] = line;
}

void SyntaxBuilder::splice(SyntaxFragment &destination,
                           const SyntaxFragment &source,
                           llvm::StringRef prefix) {
  llvm::StringMap<std::string> renames;
  for (uint32_t i = 0; i != source.Tokens.size(); ++i) {
    Token token = source.Tokens[i];
    std::string text = i < source.Spellings.size() ? source.Spellings[i] : "";
    if (token.Kind == TokenKind::LocalName && !text.empty()) {
      auto inserted = renames.try_emplace(text, text);
      if (inserted.second)
        inserted.first->second = prefix.str() + text;
      text = inserted.first->second;
      token.Offset = 0;
      token.Length = static_cast<uint32_t>(text.size());
    }
    uint32_t line = source.Lines.lookup(i);
    destination.Tokens.push_back(token);
    uint32_t position = static_cast<uint32_t>(destination.Tokens.size() - 1);
    destination.Spellings.push_back(text);
    destination.Lines[position] = line;
  }
}

bool SyntaxBuilder::buildParsedFragment(SyntaxFragment &fragment,
                                        SourceManager &sourceManager,
                                        FileID file,
                                        DiagnosticEngine &diagnostics,
                                        FragmentContext context) {
  bool functionBody = context == FragmentContext::FunctionBody;
  llvm::SmallVector<Token, 0> tokens;
  llvm::DenseMap<uint32_t, std::string> spellings;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  fragment.ParsedToRaw.clear();
  auto addToken = [&](TokenKind kind, llvm::StringRef spelling, uint32_t line,
                      uint32_t rawIndex) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(Token{kind, 0, 0});
    spellings[index] = spelling.str();
    lines[index] = line;
    fragment.ParsedToRaw.push_back(rawIndex);
  };
  if (functionBody) {
    addToken(TokenKind::Identifier, "define", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Identifier, "void", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::GlobalName, "@__pllvm_fragment", 0,
             TokenIndex::InvalidIndex);
    addToken(TokenKind::LParen, "(", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::RParen, ")", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::LBrace, "{", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Identifier, "entry", 0, TokenIndex::InvalidIndex);
    addToken(TokenKind::Colon, ":", 0, TokenIndex::InvalidIndex);
  }
  for (uint32_t i = 0; i != fragment.Tokens.size(); ++i) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(fragment.Tokens[i]);
    spellings[index] =
        i < fragment.Spellings.size() ? fragment.Spellings[i] : "";
    lines[index] = fragment.Lines.lookup(i);
    fragment.ParsedToRaw.push_back(i);
  }
  if (functionBody)
    addToken(TokenKind::RBrace, "}", 0, TokenIndex::InvalidIndex);
  tokens.push_back(Token{TokenKind::Eof, 0, 0});
  fragment.ParsedToRaw.push_back(TokenIndex::InvalidIndex);
  TokenizedBuffer buffer(sourceManager, file, std::move(tokens),
                         std::move(spellings), std::move(lines));
  ParsedFile parsed =
      Parser::parseTokens(sourceManager, std::move(buffer), diagnostics);
  if (diagnostics.hasErrors())
    return false;
  fragment.Parsed = std::make_shared<ParsedFile>(std::move(parsed));
  fragment.ParsedAsFunctionBody = functionBody;
  return true;
}

bool SyntaxBuilder::buildTemplateFragment(
    SyntaxFragment &fragment, llvm::ArrayRef<Token> finalTokens,
    const llvm::DenseMap<uint32_t, std::string> &synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &lines,
    llvm::ArrayRef<TemplateSlot> templateSlots, SourceManager &sourceManager,
    FileID file, DiagnosticEngine &diagnostics, FragmentContext context) {
  struct Slot {
    bool Code = false;
    uint32_t RawBegin = 0;
    uint32_t RawEnd = 0;
    uint32_t TemplateBegin = 0;
    uint32_t TemplateEnd = 0;
    uint32_t FinalBegin = TokenIndex::InvalidIndex;
    uint32_t FinalEnd = TokenIndex::InvalidIndex;
  };
  struct CodeArg {
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
  };

  SyntaxFragment templ;
  llvm::SmallVector<Slot, 0> slots;
  llvm::SmallVector<uint32_t, 0> templateTokenRaw;
  llvm::SmallVector<uint32_t, 0> templateTokenSlot;
  auto appendTemplateToken = [&](TokenKind kind, llvm::StringRef spelling,
                                 uint32_t line, uint32_t raw,
                                 uint32_t slotIndex) {
    Token token{kind, 0, static_cast<uint32_t>(spelling.size())};
    templ.Tokens.push_back(token);
    uint32_t position = static_cast<uint32_t>(templ.Tokens.size() - 1);
    templ.Spellings.push_back(spelling.str());
    templ.Lines[position] = line;
    templateTokenRaw.push_back(raw);
    templateTokenSlot.push_back(slotIndex);
  };

  for (size_t slotIndex = 0; slotIndex != templateSlots.size(); ++slotIndex) {
    const TemplateSlot &input = templateSlots[slotIndex];
    Slot slot;
    slot.Code = input.Code;
    slot.RawBegin = input.RawBegin;
    slot.RawEnd = input.RawEnd;
    slot.TemplateBegin = static_cast<uint32_t>(templ.Tokens.size());
    if (slot.Code) {
      uint32_t line = 1000000 + slotIndex;
      std::string name = "__pllvm_splice_" + std::to_string(slotIndex);
      if (context == FragmentContext::FunctionBody) {
        appendTemplateToken(TokenKind::Identifier, "call", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::Identifier, "void", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::GlobalName, "@" + name, line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::LParen, "(", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::RParen, ")", line,
                            TokenIndex::InvalidIndex, slotIndex);
      } else {
        appendTemplateToken(TokenKind::GlobalName, "@" + name, line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::Equal, "=", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::Identifier, "global", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::Identifier, "i32", line,
                            TokenIndex::InvalidIndex, slotIndex);
        appendTemplateToken(TokenKind::Integer, "0", line,
                            TokenIndex::InvalidIndex, slotIndex);
      }
    } else {
      for (uint32_t raw = slot.RawBegin; raw != slot.RawEnd; ++raw)
        appendTemplateToken(finalTokens[raw].Kind, synthetics.lookup(raw),
                            lines.lookup(raw), raw, slotIndex);
    }
    slot.TemplateEnd = slot.TemplateBegin == templ.Tokens.size()
                           ? slot.TemplateBegin
                           : static_cast<uint32_t>(templ.Tokens.size() - 1);
    slots.push_back(slot);
  }

  bool functionBody = context == FragmentContext::FunctionBody;
  if (!buildParsedFragment(templ, sourceManager, file, diagnostics, context))
    return false;
  if (!templ.Parsed || templ.ParsedToRaw.size() != templ.Parsed->Tokens.size())
    return false;

  llvm::SmallVector<CodeArg, 0> codeArgs(slots.size());
  for (size_t slotIndex = 0; slotIndex != slots.size(); ++slotIndex) {
    const Slot &slot = slots[slotIndex];
    if (!slot.Code || slot.RawBegin == slot.RawEnd)
      continue;
    SyntaxFragment argument;
    for (uint32_t raw = slot.RawBegin; raw != slot.RawEnd; ++raw)
      append(argument, finalTokens[raw], synthetics.lookup(raw),
             lines.lookup(raw));
    if (!buildParsedFragment(argument, sourceManager, file, diagnostics,
                             context))
      return false;
    codeArgs[slotIndex].Parsed = argument.Parsed;
    codeArgs[slotIndex].ParsedToRaw = argument.ParsedToRaw;
  }

  llvm::SmallVector<Token, 0> parsedTokens;
  llvm::DenseMap<uint32_t, std::string> parsedSpellings;
  llvm::DenseMap<uint32_t, uint32_t> parsedLines;
  llvm::SmallVector<uint32_t, 0> parsedToRaw;
  llvm::SmallVector<uint32_t, 0> parsedBegin(templ.Parsed->Tokens.size(),
                                             TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> parsedEnd(templ.Parsed->Tokens.size(),
                                           TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> rawToFinal(finalTokens.size(),
                                            TokenIndex::InvalidIndex);

  auto appendParsedToken = [&](Token token, llvm::StringRef spelling,
                               uint32_t line, uint32_t raw) {
    uint32_t index = static_cast<uint32_t>(parsedTokens.size());
    parsedTokens.push_back(token);
    parsedSpellings[index] = spelling.str();
    parsedLines[index] = line;
    parsedToRaw.push_back(raw);
    return index;
  };

  for (uint32_t index = 0; index != templ.Parsed->Tokens.size(); ++index) {
    uint32_t templateToken = templ.ParsedToRaw[index];
    TokenIndex templateIndex(index);
    if (templateToken == TokenIndex::InvalidIndex) {
      uint32_t position =
          appendParsedToken(templ.Parsed->Tokens.getToken(templateIndex),
                            templ.Parsed->Tokens.getSpelling(templateIndex),
                            templ.Parsed->Tokens.getLine(templateIndex),
                            TokenIndex::InvalidIndex);
      parsedBegin[index] = position;
      parsedEnd[index] = position;
      continue;
    }
    uint32_t raw = templateTokenRaw[templateToken];
    if (raw != TokenIndex::InvalidIndex) {
      uint32_t position = appendParsedToken(
          finalTokens[raw], synthetics.lookup(raw), lines.lookup(raw), raw);
      rawToFinal[raw] = position;
      parsedBegin[index] = position;
      parsedEnd[index] = position;
      continue;
    }
    uint32_t slotIndex = templateTokenSlot[templateToken];
    Slot &slot = slots[slotIndex];
    if (templateToken == slot.TemplateBegin) {
      if (slot.RawBegin == slot.RawEnd) {
        slot.FinalBegin = TokenIndex::InvalidIndex;
        slot.FinalEnd = TokenIndex::InvalidIndex;
      } else {
        slot.FinalBegin = static_cast<uint32_t>(parsedTokens.size());
        for (uint32_t r = slot.RawBegin; r != slot.RawEnd; ++r) {
          uint32_t position = appendParsedToken(
              finalTokens[r], synthetics.lookup(r), lines.lookup(r), r);
          rawToFinal[r] = position;
        }
        slot.FinalEnd = static_cast<uint32_t>(parsedTokens.size() - 1);
      }
    }
    parsedBegin[index] = slot.FinalBegin;
    parsedEnd[index] = slot.FinalEnd;
  }

  TokenizedBuffer parsedBuffer(sourceManager, file, std::move(parsedTokens),
                               std::move(parsedSpellings),
                               std::move(parsedLines));
  ParseTree finalTree;
  llvm::SmallVector<NodeId, 0> finalItems;

  auto mapTemplateBegin = [&](TokenIndex token) -> TokenIndex {
    uint32_t index = token.getRawEncoding();
    if (index >= parsedBegin.size())
      return token;
    uint32_t mapped = parsedBegin[index];
    return mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(mapped);
  };
  auto mapTemplateEnd = [&](TokenIndex token) -> TokenIndex {
    uint32_t index = token.getRawEncoding();
    if (index >= parsedEnd.size())
      return token;
    uint32_t mapped = parsedEnd[index];
    return mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(mapped);
  };
  auto codeSlotAt = [&](TokenIndex token) -> int {
    uint32_t index = token.getRawEncoding();
    if (index >= templ.ParsedToRaw.size())
      return -1;
    uint32_t templateToken = templ.ParsedToRaw[index];
    if (templateToken == TokenIndex::InvalidIndex)
      return -1;
    if (templateTokenRaw[templateToken] != TokenIndex::InvalidIndex)
      return -1;
    return static_cast<int>(templateTokenSlot[templateToken]);
  };

  auto cloneSubtree =
      [&](const ParseTree &source, NodeId root,
          llvm::function_ref<TokenIndex(uint32_t)> beginMap,
          llvm::function_ref<TokenIndex(uint32_t)> endMap) -> NodeId {
    if (!root.isValid())
      return NodeId();
    uint32_t end = root.getRawEncoding();
    uint32_t start = end - source.getNode(root).SubtreeSize + 1;
    uint32_t destinationStart = static_cast<uint32_t>(finalTree.size());
    NodeId copy = finalTree.appendSubtree(source, root, [&](TokenIndex token) {
      return beginMap(token.getRawEncoding());
    });
    for (uint32_t i = 0; i <= end - start; ++i) {
      Node &node = finalTree.getNode(NodeId(destinationStart + i));
      node.EndToken =
          endMap(source.getNode(NodeId(start + i)).EndToken.getRawEncoding());
    }
    return copy;
  };

  auto argumentBegin = [&](uint32_t slotIndex,
                           uint32_t parsedToken) -> TokenIndex {
    const CodeArg &argument = codeArgs[slotIndex];
    if (!argument.Parsed || parsedToken >= argument.ParsedToRaw.size())
      return TokenIndex();
    uint32_t rawArgument = argument.ParsedToRaw[parsedToken];
    if (rawArgument == TokenIndex::InvalidIndex)
      return TokenIndex();
    uint32_t raw = slots[slotIndex].RawBegin + rawArgument;
    uint32_t mapped = rawToFinal[raw];
    return mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(mapped);
  };
  auto argumentEnd = argumentBegin;

  if (!functionBody) {
    for (NodeId item : templ.Parsed->Items) {
      int slotIndex = codeSlotAt(templ.Parsed->Tree.getTokenIndex(item));
      if (slotIndex >= 0) {
        const CodeArg &argument = codeArgs[slotIndex];
        if (!argument.Parsed)
          continue;
        for (NodeId argumentItem : argument.Parsed->Items) {
          NodeId copy = cloneSubtree(
              argument.Parsed->Tree, argumentItem,
              [&](uint32_t token) {
                return argumentBegin(static_cast<uint32_t>(slotIndex), token);
              },
              [&](uint32_t token) {
                return argumentEnd(static_cast<uint32_t>(slotIndex), token);
              });
          if (copy.isValid())
            finalItems.push_back(copy);
        }
        continue;
      }
      NodeId copy = cloneSubtree(
          templ.Parsed->Tree, item,
          [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
          [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
      if (copy.isValid())
        finalItems.push_back(copy);
    }
  } else {
    NodeId function;
    for (NodeId item : templ.Parsed->Items)
      if (templ.Parsed->Tree.getNodeKind(item) ==
          NodeKind::FunctionDefinition) {
        function = item;
        break;
      }
    if (!function.isValid())
      return false;

    uint32_t firstChild = static_cast<uint32_t>(finalTree.size());
    for (NodeId child : templ.Parsed->Tree.children(function)) {
      if (templ.Parsed->Tree.getNodeKind(child) != NodeKind::BasicBlock) {
        cloneSubtree(
            templ.Parsed->Tree, child,
            [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
            [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
        continue;
      }
      ChildRange instructions = templ.Parsed->Tree.children(child);
      int codeOnlySlot = -1;
      if (instructions.size() == 1)
        codeOnlySlot = codeSlotAt(
            templ.Parsed->Tree.getTokenIndex(instructions.Children.front()));
      if (codeOnlySlot >= 0) {
        const CodeArg &argument = codeArgs[codeOnlySlot];
        if (!argument.Parsed)
          continue;
        NodeId argumentFunction;
        for (NodeId item : argument.Parsed->Items)
          if (argument.Parsed->Tree.getNodeKind(item) ==
              NodeKind::FunctionDefinition) {
            argumentFunction = item;
            break;
          }
        if (!argumentFunction.isValid())
          continue;
        llvm::SmallVector<NodeId, 0> argumentBlocks;
        for (NodeId block : argument.Parsed->Tree.children(argumentFunction))
          if (argument.Parsed->Tree.getNodeKind(block) == NodeKind::BasicBlock)
            argumentBlocks.push_back(block);
        for (size_t blockIndex = 0; blockIndex != argumentBlocks.size();
             ++blockIndex) {
          NodeId argumentBlock = argumentBlocks[blockIndex];
          uint32_t blockFirstChild = static_cast<uint32_t>(finalTree.size());
          for (NodeId instruction :
               argument.Parsed->Tree.children(argumentBlock)) {
            cloneSubtree(
                argument.Parsed->Tree, instruction,
                [&](uint32_t token) {
                  return argumentBegin(static_cast<uint32_t>(codeOnlySlot),
                                       token);
                },
                [&](uint32_t token) {
                  return argumentEnd(static_cast<uint32_t>(codeOnlySlot),
                                     token);
                });
          }
          TokenIndex label =
              blockIndex == 0
                  ? mapTemplateBegin(templ.Parsed->Tree.getTokenIndex(child))
                  : argumentBegin(
                        static_cast<uint32_t>(codeOnlySlot),
                        argument.Parsed->Tree.getTokenIndex(argumentBlock)
                            .getRawEncoding());
          TokenIndex end = label;
          if (finalTree.size() > blockFirstChild)
            end = finalTree
                      .getNode(
                          NodeId(static_cast<uint32_t>(finalTree.size() - 1)))
                      .EndToken;
          finalTree.addNode(NodeKind::BasicBlock, label, end, blockFirstChild);
        }
        continue;
      }

      uint32_t blockFirstChild = static_cast<uint32_t>(finalTree.size());
      llvm::SmallVector<std::pair<uint32_t, NodeId>, 0> pendingBlocks;
      for (NodeId instruction : instructions) {
        int slotIndex =
            codeSlotAt(templ.Parsed->Tree.getTokenIndex(instruction));
        if (slotIndex >= 0) {
          const CodeArg &argument = codeArgs[slotIndex];
          if (!argument.Parsed)
            continue;
          NodeId argumentFunction;
          for (NodeId item : argument.Parsed->Items)
            if (argument.Parsed->Tree.getNodeKind(item) ==
                NodeKind::FunctionDefinition) {
              argumentFunction = item;
              break;
            }
          if (!argumentFunction.isValid())
            continue;
          bool firstBlock = true;
          for (NodeId argumentBlock :
               argument.Parsed->Tree.children(argumentFunction)) {
            if (argument.Parsed->Tree.getNodeKind(argumentBlock) !=
                NodeKind::BasicBlock)
              continue;
            if (firstBlock) {
              firstBlock = false;
              for (NodeId argumentInstruction :
                   argument.Parsed->Tree.children(argumentBlock))
                cloneSubtree(
                    argument.Parsed->Tree, argumentInstruction,
                    [&](uint32_t token) {
                      return argumentBegin(static_cast<uint32_t>(slotIndex),
                                           token);
                    },
                    [&](uint32_t token) {
                      return argumentEnd(static_cast<uint32_t>(slotIndex),
                                         token);
                    });
              continue;
            }
            pendingBlocks.push_back(
                {static_cast<uint32_t>(slotIndex), argumentBlock});
          }
          continue;
        }
        cloneSubtree(
            templ.Parsed->Tree, instruction,
            [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
            [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
      }
      TokenIndex label =
          mapTemplateBegin(templ.Parsed->Tree.getTokenIndex(child));
      TokenIndex end = label;
      if (finalTree.size() > blockFirstChild)
        end = finalTree
                  .getNode(NodeId(static_cast<uint32_t>(finalTree.size() - 1)))
                  .EndToken;
      finalTree.addNode(NodeKind::BasicBlock, label, end, blockFirstChild);
      for (const auto &pending : pendingBlocks) {
        uint32_t slotIndex = pending.first;
        NodeId argumentBlock = pending.second;
        uint32_t extraFirstChild = static_cast<uint32_t>(finalTree.size());
        for (NodeId argumentInstruction :
             codeArgs[slotIndex].Parsed->Tree.children(argumentBlock))
          cloneSubtree(
              codeArgs[slotIndex].Parsed->Tree, argumentInstruction,
              [&](uint32_t token) { return argumentBegin(slotIndex, token); },
              [&](uint32_t token) { return argumentEnd(slotIndex, token); });
        TokenIndex extraLabel = argumentBegin(
            slotIndex, codeArgs[slotIndex]
                           .Parsed->Tree.getTokenIndex(argumentBlock)
                           .getRawEncoding());
        TokenIndex extraEnd = extraLabel;
        if (finalTree.size() > extraFirstChild)
          extraEnd =
              finalTree
                  .getNode(NodeId(static_cast<uint32_t>(finalTree.size() - 1)))
                  .EndToken;
        finalTree.addNode(NodeKind::BasicBlock, extraLabel, extraEnd,
                          extraFirstChild);
      }
    }

    TokenIndex start =
        mapTemplateBegin(templ.Parsed->Tree.getTokenIndex(function));
    TokenIndex end =
        mapTemplateEnd(templ.Parsed->Tree.getEndTokenIndex(function));
    if (finalTree.size() > firstChild)
      end =
          finalTree.getNode(NodeId(static_cast<uint32_t>(finalTree.size() - 1)))
              .EndToken;
    NodeId functionCopy =
        finalTree.addNode(NodeKind::FunctionDefinition, start, end, firstChild);
    finalItems.push_back(functionCopy);
  }

  fragment.Parsed = std::make_shared<ParsedFile>(ParsedFile{
      std::move(parsedBuffer), std::move(finalTree), std::move(finalItems)});
  fragment.ParsedAsFunctionBody = functionBody;
  fragment.ParsedToRaw = std::move(parsedToRaw);
  return true;
}

TokenizedBuffer SyntaxBuilder::materialize(SourceManager &sourceManager,
                                           FileID file, SyntaxFragment fragment,
                                           uint32_t eofOffset) const {
  fragment.Tokens.push_back(Token{TokenKind::Eof, eofOffset, 0});
  llvm::DenseMap<uint32_t, std::string> spellings;
  for (uint32_t i = 0; i != fragment.Spellings.size(); ++i)
    spellings[i] = std::move(fragment.Spellings[i]);
  return TokenizedBuffer(sourceManager, file, std::move(fragment.Tokens),
                         std::move(spellings), std::move(fragment.Lines));
}

} // namespace pllvm
