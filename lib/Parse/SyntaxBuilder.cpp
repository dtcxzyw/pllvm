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
    SyntaxFragment &fragment, const QuoteTemplate &quoteTemplate,
    llvm::ArrayRef<TemplateSlot> runtimeSlots,
    llvm::ArrayRef<ParsedCodeArgument> codeArguments,
    llvm::ArrayRef<Token> finalTokens,
    const llvm::DenseMap<uint32_t, std::string> &synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &lines,
    SourceManager &sourceManager, FileID file, DiagnosticEngine &diagnostics,
    FragmentContext context) {
  (void)diagnostics;
  const bool functionBody = context == FragmentContext::FunctionBody;
  std::shared_ptr<ParsedFile> parsedTemplate =
      functionBody ? quoteTemplate.Body : quoteTemplate.Module;
  const llvm::SmallVector<QuoteTemplate::Slot, 0> &templateSlots =
      functionBody ? quoteTemplate.BodySlots : quoteTemplate.ModuleSlots;
  const llvm::SmallVector<uint32_t, 0> &templateToSlot =
      functionBody ? quoteTemplate.BodyTokenSlot
                   : quoteTemplate.ModuleTokenSlot;
  const llvm::SmallVector<uint32_t, 0> &parsedToTemplate =
      functionBody ? quoteTemplate.BodyToTemplate
                   : quoteTemplate.ModuleToTemplate;
  if (!parsedTemplate || runtimeSlots.size() != templateSlots.size() ||
      parsedToTemplate.size() != parsedTemplate->Tokens.size())
    return false;

  struct CodeArg {
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
  };
  if (codeArguments.size() != runtimeSlots.size())
    return false;
  llvm::SmallVector<CodeArg, 0> codeArgs(runtimeSlots.size());
  for (size_t slotIndex = 0; slotIndex != runtimeSlots.size(); ++slotIndex) {
    codeArgs[slotIndex].Parsed = codeArguments[slotIndex].Parsed;
    codeArgs[slotIndex].ParsedToRaw = codeArguments[slotIndex].ParsedToRaw;
    if (!templateSlots[slotIndex].IsSplice ||
        templateSlots[slotIndex].SpliceKind != TemplateSpliceKind::Code)
      continue;
    if (runtimeSlots[slotIndex].RawBegin == runtimeSlots[slotIndex].RawEnd)
      continue;
    if (!codeArgs[slotIndex].Parsed ||
        codeArgs[slotIndex].ParsedToRaw.size() !=
            codeArgs[slotIndex].Parsed->Tokens.size())
      return false;
  }

  llvm::SmallVector<Token, 0> parsedTokens;
  llvm::DenseMap<uint32_t, std::string> parsedSpellings;
  llvm::DenseMap<uint32_t, uint32_t> parsedLines;
  llvm::SmallVector<uint32_t, 0> parsedToRaw;
  llvm::SmallVector<uint32_t, 0> parsedBegin(parsedTemplate->Tokens.size(),
                                             TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> parsedEnd(parsedTemplate->Tokens.size(),
                                           TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> slotFinalBegin(templateSlots.size(),
                                                TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> slotFinalEnd(templateSlots.size(),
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

  for (uint32_t index = 0; index != parsedTemplate->Tokens.size(); ++index) {
    uint32_t templateToken = parsedToTemplate[index];
    TokenIndex templateIndex(index);
    if (templateToken == TokenIndex::InvalidIndex) {
      uint32_t position =
          appendParsedToken(parsedTemplate->Tokens.getToken(templateIndex),
                            parsedTemplate->Tokens.getSpelling(templateIndex),
                            parsedTemplate->Tokens.getLine(templateIndex),
                            TokenIndex::InvalidIndex);
      parsedBegin[index] = position;
      parsedEnd[index] = position;
      continue;
    }
    uint32_t slotIndex = templateToSlot[templateToken];
    const QuoteTemplate::Slot &slot = templateSlots[slotIndex];
    const TemplateSlot &runtime = runtimeSlots[slotIndex];
    if (templateToken == slot.TemplateBegin) {
      if (runtime.RawBegin == runtime.RawEnd) {
        slotFinalBegin[slotIndex] = TokenIndex::InvalidIndex;
        slotFinalEnd[slotIndex] = TokenIndex::InvalidIndex;
      } else {
        slotFinalBegin[slotIndex] = static_cast<uint32_t>(parsedTokens.size());
        for (uint32_t raw = runtime.RawBegin; raw != runtime.RawEnd; ++raw) {
          uint32_t position = appendParsedToken(
              finalTokens[raw], synthetics.lookup(raw), lines.lookup(raw), raw);
          rawToFinal[raw] = position;
        }
        slotFinalEnd[slotIndex] =
            static_cast<uint32_t>(parsedTokens.size() - 1);
      }
    }
    parsedBegin[index] = slotFinalBegin[slotIndex];
    parsedEnd[index] = slotFinalEnd[slotIndex];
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
    if (index >= parsedToTemplate.size())
      return -1;
    uint32_t templateToken = parsedToTemplate[index];
    if (templateToken == TokenIndex::InvalidIndex)
      return -1;
    uint32_t slotIndex = templateToSlot[templateToken];
    const QuoteTemplate::Slot &slot = templateSlots[slotIndex];
    if (!slot.IsSplice || slot.SpliceKind != TemplateSpliceKind::Code)
      return -1;
    return static_cast<int>(slotIndex);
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
    uint32_t raw = runtimeSlots[slotIndex].RawBegin + rawArgument;
    uint32_t mapped = rawToFinal[raw];
    return mapped == TokenIndex::InvalidIndex ? TokenIndex()
                                              : TokenIndex(mapped);
  };
  auto argumentEnd = argumentBegin;

  auto containsCodeSlot = [&](NodeId item) {
    if (!item.isValid())
      return false;
    uint32_t itemEnd = item.getRawEncoding();
    uint32_t itemStart =
        itemEnd - parsedTemplate->Tree.getNode(item).SubtreeSize + 1;
    for (uint32_t i = itemStart; i <= itemEnd; ++i)
      if (codeSlotAt(parsedTemplate->Tree.getTokenIndex(NodeId(i))) >= 0)
        return true;
    return false;
  };

  auto appendFunction = [&](NodeId function) -> bool {
    uint32_t firstChild = static_cast<uint32_t>(finalTree.size());
    for (NodeId child : parsedTemplate->Tree.children(function)) {
      if (parsedTemplate->Tree.getNodeKind(child) != NodeKind::BasicBlock) {
        cloneSubtree(
            parsedTemplate->Tree, child,
            [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
            [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
        continue;
      }
      ChildRange instructions = parsedTemplate->Tree.children(child);
      int codeOnlySlot = -1;
      if (instructions.size() == 1)
        codeOnlySlot = codeSlotAt(
            parsedTemplate->Tree.getTokenIndex(instructions.Children.front()));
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
                  ? mapTemplateBegin(parsedTemplate->Tree.getTokenIndex(child))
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
            codeSlotAt(parsedTemplate->Tree.getTokenIndex(instruction));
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
            parsedTemplate->Tree, instruction,
            [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
            [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
      }
      TokenIndex label =
          mapTemplateBegin(parsedTemplate->Tree.getTokenIndex(child));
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
        mapTemplateBegin(parsedTemplate->Tree.getTokenIndex(function));
    TokenIndex end =
        mapTemplateEnd(parsedTemplate->Tree.getEndTokenIndex(function));
    if (finalTree.size() > firstChild)
      end =
          finalTree.getNode(NodeId(static_cast<uint32_t>(finalTree.size() - 1)))
              .EndToken;
    NodeId functionCopy =
        finalTree.addNode(NodeKind::FunctionDefinition, start, end, firstChild);
    finalItems.push_back(functionCopy);
    return true;
  };

  if (functionBody) {
    NodeId function;
    for (NodeId item : parsedTemplate->Items)
      if (parsedTemplate->Tree.getNodeKind(item) ==
          NodeKind::FunctionDefinition) {
        function = item;
        break;
      }
    if (!function.isValid() || !appendFunction(function))
      return false;
  } else {
    for (NodeId item : parsedTemplate->Items) {
      int slotIndex = codeSlotAt(parsedTemplate->Tree.getTokenIndex(item));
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
      if (parsedTemplate->Tree.getNodeKind(item) ==
              NodeKind::FunctionDefinition &&
          containsCodeSlot(item)) {
        if (!appendFunction(item))
          return false;
        continue;
      }
      NodeId copy = cloneSubtree(
          parsedTemplate->Tree, item,
          [&](uint32_t token) { return mapTemplateBegin(TokenIndex(token)); },
          [&](uint32_t token) { return mapTemplateEnd(TokenIndex(token)); });
      if (copy.isValid())
        finalItems.push_back(copy);
    }
  }

  fragment.Parsed = std::make_shared<ParsedFile>(ParsedFile{
      std::move(parsedBuffer), std::move(finalTree), std::move(finalItems)});
  fragment.ParsedAsFunctionBody = functionBody;
  fragment.ParsedToRaw = std::move(parsedToRaw);
  return true;
}

bool SyntaxBuilder::concatenateParsedFragments(
    llvm::ArrayRef<SyntaxFragment> sections, bool functionBody,
    SourceManager &sourceManager, FileID file,
    std::shared_ptr<ParsedFile> &parsed,
    llvm::SmallVectorImpl<uint32_t> &parsedToRaw) {
  if (sections.empty())
    return false;
  for (const SyntaxFragment &section : sections)
    if (!section.Parsed ||
        section.ParsedToRaw.size() != section.Parsed->Tokens.size())
      return false;

  llvm::SmallVector<Token, 0> tokens;
  llvm::DenseMap<uint32_t, std::string> spellings;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  llvm::SmallVector<uint32_t, 0> raw;
  llvm::SmallVector<llvm::SmallVector<uint32_t, 0>, 0> maps(sections.size());
  for (size_t i = 0; i != sections.size(); ++i)
    maps[i].assign(sections[i].Parsed->Tokens.size(), TokenIndex::InvalidIndex);
  auto appendToken = [&](Token token, llvm::StringRef spelling, uint32_t line,
                         uint32_t rawIndex) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(token);
    spellings[index] = spelling.str();
    lines[index] = line;
    raw.push_back(rawIndex);
    return index;
  };
  auto mapToken = [&](const llvm::SmallVector<uint32_t, 0> &map,
                      TokenIndex token) -> TokenIndex {
    uint32_t index = token.getRawEncoding();
    if (index >= map.size() || map[index] == TokenIndex::InvalidIndex)
      return TokenIndex();
    return TokenIndex(map[index]);
  };

  if (!functionBody) {
    for (size_t sectionIndex = 0; sectionIndex != sections.size();
         ++sectionIndex) {
      const SyntaxFragment &section = sections[sectionIndex];
      for (uint32_t i = 0; i != section.Parsed->Tokens.size(); ++i) {
        uint32_t rawIndex = section.ParsedToRaw[i];
        if (rawIndex == TokenIndex::InvalidIndex)
          continue;
        TokenIndex index(i);
        maps[sectionIndex][i] =
            appendToken(section.Parsed->Tokens.getToken(index),
                        section.Parsed->Tokens.getSpelling(index),
                        section.Parsed->Tokens.getLine(index), rawIndex);
      }
    }
    appendToken(Token{TokenKind::Eof, 0, 0}, "", 0, TokenIndex::InvalidIndex);

    ParseTree tree;
    llvm::SmallVector<NodeId, 0> items;
    for (size_t sectionIndex = 0; sectionIndex != sections.size();
         ++sectionIndex) {
      const SyntaxFragment &section = sections[sectionIndex];
      for (NodeId item : section.Parsed->Items) {
        auto map = [&](TokenIndex token) {
          return mapToken(maps[sectionIndex], token);
        };
        NodeId copy = tree.appendSubtree(section.Parsed->Tree, item, map);
        if (copy.isValid())
          items.push_back(copy);
      }
    }
    parsed = std::make_shared<ParsedFile>(
        ParsedFile{TokenizedBuffer(sourceManager, file, std::move(tokens),
                                   std::move(spellings), std::move(lines)),
                   std::move(tree), std::move(items)});
    parsedToRaw = std::move(raw);
    return true;
  }

  NodeId firstFunction;
  for (NodeId item : sections[0].Parsed->Items)
    if (sections[0].Parsed->Tree.getNodeKind(item) ==
        NodeKind::FunctionDefinition) {
      firstFunction = item;
      break;
    }
  if (!firstFunction.isValid())
    return false;
  uint32_t firstBodyBegin = 0;
  uint32_t firstBodyEnd = 0;
  bool sawBody = false;
  for (uint32_t i = 0; i != sections[0].Parsed->Tokens.size(); ++i) {
    if (sections[0].ParsedToRaw[i] == TokenIndex::InvalidIndex)
      continue;
    if (!sawBody) {
      firstBodyBegin = i;
      sawBody = true;
    }
    firstBodyEnd = i;
  }
  if (!sawBody)
    return false;
  for (uint32_t i = 0; i != firstBodyBegin; ++i) {
    TokenIndex index(i);
    maps[0][i] = appendToken(sections[0].Parsed->Tokens.getToken(index),
                             sections[0].Parsed->Tokens.getSpelling(index),
                             sections[0].Parsed->Tokens.getLine(index),
                             TokenIndex::InvalidIndex);
  }
  for (size_t sectionIndex = 0; sectionIndex != sections.size();
       ++sectionIndex) {
    const SyntaxFragment &section = sections[sectionIndex];
    for (uint32_t i = 0; i != section.Parsed->Tokens.size(); ++i) {
      uint32_t rawIndex = section.ParsedToRaw[i];
      if (rawIndex == TokenIndex::InvalidIndex)
        continue;
      TokenIndex index(i);
      maps[sectionIndex][i] =
          appendToken(section.Parsed->Tokens.getToken(index),
                      section.Parsed->Tokens.getSpelling(index),
                      section.Parsed->Tokens.getLine(index), rawIndex);
    }
  }
  for (uint32_t i = firstBodyEnd + 1; i != sections[0].Parsed->Tokens.size();
       ++i) {
    TokenIndex index(i);
    maps[0][i] = appendToken(sections[0].Parsed->Tokens.getToken(index),
                             sections[0].Parsed->Tokens.getSpelling(index),
                             sections[0].Parsed->Tokens.getLine(index),
                             TokenIndex::InvalidIndex);
  }

  ParseTree tree;
  uint32_t firstChild = static_cast<uint32_t>(tree.size());
  auto mapFirst = [&](TokenIndex token) { return mapToken(maps[0], token); };
  for (NodeId child : sections[0].Parsed->Tree.children(firstFunction))
    if (sections[0].Parsed->Tree.getNodeKind(child) != NodeKind::BasicBlock)
      tree.appendSubtree(sections[0].Parsed->Tree, child, mapFirst);

  struct BlockData {
    size_t Section = 0;
    NodeId Block;
    llvm::SmallVector<std::pair<size_t, NodeId>, 0> Instructions;
  };
  llvm::SmallVector<BlockData, 0> blocks;
  for (size_t sectionIndex = 0; sectionIndex != sections.size();
       ++sectionIndex) {
    const SyntaxFragment &section = sections[sectionIndex];
    NodeId function;
    for (NodeId item : section.Parsed->Items)
      if (section.Parsed->Tree.getNodeKind(item) ==
          NodeKind::FunctionDefinition) {
        function = item;
        break;
      }
    if (!function.isValid())
      return false;
    bool firstBlock = true;
    for (NodeId block : section.Parsed->Tree.children(function)) {
      if (section.Parsed->Tree.getNodeKind(block) != NodeKind::BasicBlock)
        continue;
      if (sectionIndex != 0 && firstBlock && !blocks.empty()) {
        firstBlock = false;
        for (NodeId instruction : section.Parsed->Tree.children(block))
          blocks.back().Instructions.push_back({sectionIndex, instruction});
        continue;
      }
      firstBlock = false;
      BlockData data;
      data.Section = sectionIndex;
      data.Block = block;
      for (NodeId instruction : section.Parsed->Tree.children(block))
        data.Instructions.push_back({sectionIndex, instruction});
      blocks.push_back(std::move(data));
    }
  }

  for (const BlockData &block : blocks) {
    uint32_t blockFirstChild = static_cast<uint32_t>(tree.size());
    for (const auto &instruction : block.Instructions) {
      const SyntaxFragment &section = sections[instruction.first];
      auto map = [&](TokenIndex token) {
        return mapToken(maps[instruction.first], token);
      };
      tree.appendSubtree(section.Parsed->Tree, instruction.second, map);
    }
    TokenIndex label = mapToken(
        maps[block.Section],
        sections[block.Section].Parsed->Tree.getTokenIndex(block.Block));
    TokenIndex end = label;
    if (tree.size() > blockFirstChild)
      end =
          tree.getNode(NodeId(static_cast<uint32_t>(tree.size() - 1))).EndToken;
    tree.addNode(NodeKind::BasicBlock, label, end, blockFirstChild);
  }

  appendToken(Token{TokenKind::Eof, 0, 0}, "", 0, TokenIndex::InvalidIndex);
  TokenIndex start =
      mapFirst(sections[0].Parsed->Tree.getTokenIndex(firstFunction));
  TokenIndex end =
      mapFirst(sections[0].Parsed->Tree.getEndTokenIndex(firstFunction));
  if (tree.size() > firstChild)
    end = tree.getNode(NodeId(static_cast<uint32_t>(tree.size() - 1))).EndToken;
  NodeId function =
      tree.addNode(NodeKind::FunctionDefinition, start, end, firstChild);
  llvm::SmallVector<NodeId, 0> items;
  items.push_back(function);
  parsed = std::make_shared<ParsedFile>(
      ParsedFile{TokenizedBuffer(sourceManager, file, std::move(tokens),
                                 std::move(spellings), std::move(lines)),
                 std::move(tree), std::move(items)});
  parsedToRaw = std::move(raw);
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
