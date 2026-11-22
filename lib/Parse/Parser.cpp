// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"

#include "pllvm/Parse/Lexer.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm {

namespace {

class TokenCursor {
public:
  explicit TokenCursor(const TokenizedBuffer &tokens) : Tokens(&tokens) {
    if (!tokens.empty())
      Current = TokenIndex(0);
  }

  TokenIndex getIndex() const { return Current; }
  const TokenizedBuffer &getTokens() const { return *Tokens; }
  bool isAtEnd() const { return peek().Kind == TokenKind::Eof; }

  const Token &peek(size_t offset = 0) const {
    return Tokens->getToken(peekIndex(offset));
  }
  TokenIndex peekIndex(size_t offset = 0) const {
    uint32_t index = Current.getRawEncoding();
    uint32_t limit = static_cast<uint32_t>(Tokens->size() - 1);
    return TokenIndex(index + offset > limit ? limit : index + offset);
  }
  llvm::StringRef spelling(size_t offset = 0) const {
    return Tokens->getSpelling(peekIndex(offset));
  }
  bool at(TokenKind kind) const { return peek().Kind == kind; }
  bool atKeyword(llvm::StringRef text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == text;
  }
  bool atKeyword(size_t offset, llvm::StringRef text) const {
    return peek(offset).Kind == TokenKind::Identifier &&
           spelling(offset) == text;
  }
  void advance() {
    if (!isAtEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t count) {
    for (size_t i = 0; i != count; ++i)
      advance();
  }
  void advanceTo(TokenIndex target) {
    while (!isAtEnd() && Current < target)
      advance();
  }
  void advancePast(TokenIndex target) {
    advanceTo(target);
    if (Current == target)
      advance();
  }
  bool consume(TokenKind kind) {
    if (!at(kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(llvm::StringRef text) {
    if (!atKeyword(text))
      return false;
    advance();
    return true;
  }
  TokenIndex previousIndex() const {
    uint32_t index = Current.getRawEncoding();
    return TokenIndex(index == 0 ? 0 : index - 1);
  }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
};

class ParserImpl {
public:
  ParserImpl(SourceManager &sourceManager, TokenizedBuffer tokens,
             DiagnosticEngine &diagnostics,
             llvm::ArrayRef<MacroInsertion> insertions)
      : Tokens(std::move(tokens)), Diagnostics(diagnostics), Cursor(Tokens) {
    (void)sourceManager;
    for (const MacroInsertion &insertion : insertions)
      Insertions[insertion.TokenStart] = &insertion;
  }

  ParsedFile parse();

private:
  uint32_t lineOf(TokenIndex index) const { return Tokens.getLine(index); }

  bool atItemStart(TokenIndex index) const;
  void skipToNextItem();

  TokenIndex findMatching(TokenKind open, TokenKind close,
                          TokenIndex start) const;
  TokenIndex findEndOfLine(TokenIndex start) const;
  TokenIndex findFirstOf(TokenKind kind, TokenIndex start) const;
  void diagnoseExpected(llvm::StringRef expected);
  void diagnoseRejected(TokenIndex index);

  void parseTypeDefinition();
  void parseComdat();
  void parseAttributeGroup();
  void parseMetadataItem();
  void parseGlobalItem();
  void parseSimpleItem(NodeKind kind);
  void parseDeclaration(bool isDefinition);
  void parseMetaBody(NodeKind kind);
  void parseMetaIf();
  void parseCfgGroup();
  bool isTerminator(TokenIndex start, TokenIndex end) const;
  const MacroInsertion *insertionAt(TokenIndex index) const;
  TokenIndex mapInsertionToken(const MacroInsertion &insertion,
                               TokenIndex token) const;
  bool spliceFunctionBody(const MacroInsertion &insertion, bool &inBlock,
                          TokenIndex &blockLabel, TokenIndex &blockStart,
                          uint32_t &blockFirstChild);

  NodeId addItem(NodeKind kind, TokenIndex start, TokenIndex end) {
    return addItemWithChildren(kind, start, end,
                               static_cast<uint32_t>(Tree.size()));
  }
  NodeId addItemWithChildren(NodeKind kind, TokenIndex start, TokenIndex end,
                             uint32_t firstChild) {
    NodeId id = Tree.addNode(kind, start, end, firstChild);
    Items.push_back(id);
    return id;
  }

  TokenizedBuffer Tokens;
  DiagnosticEngine &Diagnostics;
  TokenCursor Cursor;
  ParseTree Tree;
  llvm::SmallVector<NodeId, 0> Items;
  llvm::DenseMap<uint32_t, const MacroInsertion *> Insertions;
};

bool ParserImpl::atItemStart(TokenIndex index) const {
  const Token &token = Tokens.getToken(index);
  switch (token.Kind) {
  case TokenKind::Eof:
  case TokenKind::GlobalName:
  case TokenKind::LocalName:
  case TokenKind::MetadataName:
  case TokenKind::MetaName:
  case TokenKind::Identifier:
  case TokenKind::Hash:
    return true;
  default:
    return false;
  }
}

void ParserImpl::skipToNextItem() {
  uint32_t line = lineOf(Cursor.getIndex());
  while (!Cursor.isAtEnd()) {
    Cursor.advance();
    if (Cursor.isAtEnd())
      return;
    if (lineOf(Cursor.getIndex()) > line && atItemStart(Cursor.getIndex()))
      return;
  }
}

TokenIndex ParserImpl::findMatching(TokenKind open, TokenKind close,
                                    TokenIndex start) const {
  TokenCursor cursor(Tokens);
  cursor.advanceTo(start);
  if (!cursor.at(open))
    return start;
  unsigned depth = 0;
  while (!cursor.isAtEnd()) {
    if (cursor.at(open)) {
      ++depth;
    } else if (cursor.at(close)) {
      if (--depth == 0)
        return cursor.getIndex();
    }
    cursor.advance();
  }
  return TokenIndex(static_cast<uint32_t>(Tokens.size() - 1));
}

TokenIndex ParserImpl::findFirstOf(TokenKind kind, TokenIndex start) const {
  TokenCursor cursor(Tokens);
  cursor.advanceTo(start);
  while (!cursor.isAtEnd() && !cursor.at(kind))
    cursor.advance();
  return cursor.getIndex();
}

TokenIndex ParserImpl::findEndOfLine(TokenIndex start) const {
  TokenCursor cursor(Tokens);
  cursor.advanceTo(start);
  uint32_t startLine = lineOf(start);
  unsigned depth = 0;
  TokenIndex last = start;
  while (!cursor.isAtEnd()) {
    TokenKind kind = cursor.peek().Kind;
    if (kind == TokenKind::RBrace && depth == 0)
      break;
    if (depth == 0 && cursor.getIndex() != start &&
        lineOf(cursor.getIndex()) > startLine)
      break;
    if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
        kind == TokenKind::LBrace || kind == TokenKind::Less) {
      ++depth;
    } else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
               kind == TokenKind::RBrace || kind == TokenKind::Greater) {
      if (depth != 0)
        --depth;
    }
    last = cursor.getIndex();
    cursor.advance();
  }
  return last;
}

void ParserImpl::diagnoseExpected(llvm::StringRef expected) {
  Diagnostics.report(DiagnosticID::err_expected_token,
                     Tokens.getLocation(Cursor.getIndex()),
                     {expected.str(), Cursor.spelling().str()});
}

void ParserImpl::diagnoseRejected(TokenIndex index) {
  Diagnostics.report(DiagnosticID::err_rejected_directive,
                     Tokens.getLocation(index),
                     {Tokens.getSpelling(index).str()});
}

void ParserImpl::parseTypeDefinition() {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance();
  if (!Cursor.consume(TokenKind::Equal)) {
    diagnoseExpected("=");
    skipToNextItem();
    return;
  }
  TokenIndex end = findEndOfLine(start);
  Cursor.advancePast(end);
  addItem(NodeKind::TypeDefinition, start, end);
}

void ParserImpl::parseComdat() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  Cursor.advancePast(end);
  addItem(NodeKind::Comdat, start, end);
}

void ParserImpl::parseAttributeGroup() {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance();
  if (Cursor.at(TokenKind::AttrGroup))
    Cursor.advance();
  if (Cursor.consume(TokenKind::Equal) && Cursor.at(TokenKind::LBrace)) {
    TokenIndex end =
        findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
    Cursor.advancePast(end);
    addItem(NodeKind::AttributeGroup, start, end);
    return;
  }
  diagnoseExpected("{");
  skipToNextItem();
}

void ParserImpl::parseMetadataItem() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  bool named = false;
  for (uint32_t i = start.getRawEncoding(); i < end.getRawEncoding(); ++i) {
    if (Tokens.getToken(TokenIndex(i)).Kind == TokenKind::Equal &&
        Tokens.getToken(TokenIndex(i + 1)).Kind == TokenKind::Exclaim &&
        Tokens.getToken(TokenIndex(i + 2)).Kind == TokenKind::LBrace) {
      named = true;
      break;
    }
  }
  Cursor.advancePast(end);
  addItem(named ? NodeKind::NamedMetadata : NodeKind::MetadataDefinition, start,
          end);
}

void ParserImpl::parseGlobalItem() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  NodeKind kind = NodeKind::Global;
  for (uint32_t i = start.getRawEncoding(); i < end.getRawEncoding(); ++i) {
    llvm::StringRef spelling = Tokens.getSpelling(TokenIndex(i));
    if (spelling == "alias") {
      kind = NodeKind::Alias;
      break;
    }
    if (spelling == "ifunc") {
      kind = NodeKind::IFunc;
      break;
    }
  }
  Cursor.advancePast(end);
  addItem(kind, start, end);
}

void ParserImpl::parseSimpleItem(NodeKind kind) {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end = findEndOfLine(start);
  Cursor.advancePast(end);
  addItem(kind, start, end);
}

void ParserImpl::parseDeclaration(bool isDefinition) {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance(); // define or declare

  if (!isDefinition) {
    TokenIndex end = findEndOfLine(start);
    Cursor.advancePast(end);
    addItem(NodeKind::FunctionDecl, start, end);
    return;
  }

  TokenIndex bodyOpen = findFirstOf(TokenKind::LBrace, start);
  if (!Cursor.getTokens().getToken(bodyOpen).is(TokenKind::LBrace)) {
    TokenIndex end = findEndOfLine(start);
    Cursor.advancePast(end);
    addItem(NodeKind::FunctionDefinition, start, end);
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(start), {"{", "end of line"});
    return;
  }

  TokenIndex bodyEnd =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, bodyOpen);
  uint32_t firstChild = static_cast<uint32_t>(Tree.size());
  TokenIndex blockStart = TokenIndex(bodyOpen.getRawEncoding() + 1);
  TokenIndex blockLabel;
  uint32_t blockFirstChild = firstChild;
  bool inBlock = false;

  TokenCursor body(Tokens);
  body.advanceTo(blockStart);
  while (!body.isAtEnd() && body.getIndex() < bodyEnd) {
    if (const MacroInsertion *insertion = insertionAt(body.getIndex());
        insertion && insertion->FunctionBody &&
        spliceFunctionBody(*insertion, inBlock, blockLabel, blockStart,
                           blockFirstChild)) {
      body.advancePast(TokenIndex(insertion->TokenEnd));
      continue;
    }

    bool isLabel = body.getIndex().getRawEncoding() + 1 < Tokens.size() &&
                   (body.peek().Kind == TokenKind::Identifier ||
                    body.peek().Kind == TokenKind::String ||
                    body.peek().Kind == TokenKind::LocalName) &&
                   body.peek(1).Kind == TokenKind::Colon;
    if (isLabel) {
      if (inBlock) {
        TokenIndex previous = body.previousIndex();
        if (previous < blockStart)
          previous = blockStart;
        Tree.addNode(NodeKind::BasicBlock, blockLabel, previous,
                     blockFirstChild);
      }
      blockLabel = body.getIndex();
      blockStart = body.getIndex();
      blockFirstChild = static_cast<uint32_t>(Tree.size());
      inBlock = true;
      body.advance(2);
      continue;
    }

    if (body.at(TokenKind::RBrace))
      break;

    TokenIndex instructionStart = body.getIndex();
    uint32_t instructionLine = lineOf(instructionStart);
    TokenIndex instructionEnd = instructionStart;
    unsigned depth = 0;
    while (!body.isAtEnd() && body.getIndex() < bodyEnd) {
      TokenKind kind = body.peek().Kind;
      if (kind == TokenKind::RBrace &&
          (depth == 0 || body.getIndex() == bodyEnd))
        break;
      if (depth == 0 && body.getIndex() != instructionStart &&
          lineOf(body.getIndex()) > instructionLine)
        break;
      if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
          kind == TokenKind::LBrace || kind == TokenKind::Less) {
        ++depth;
      } else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
                 kind == TokenKind::RBrace || kind == TokenKind::Greater) {
        if (depth != 0)
          --depth;
      }
      instructionEnd = body.getIndex();
      body.advance();
    }
    if (depth != 0) {
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Tokens.getLocation(instructionStart),
                         {")", Tokens.getSpelling(instructionEnd).str()});
    }
    if (instructionEnd < instructionStart)
      instructionEnd = instructionStart;
    NodeKind kind = isTerminator(instructionStart, instructionEnd)
                        ? NodeKind::Terminator
                        : NodeKind::Instruction;
    Tree.addNode(kind, instructionStart, instructionEnd,
                 static_cast<uint32_t>(Tree.size()));
  }

  if (inBlock) {
    TokenIndex previous = bodyEnd.getRawEncoding() == 0
                              ? bodyEnd
                              : TokenIndex(bodyEnd.getRawEncoding() - 1);
    if (previous < blockLabel)
      previous = blockLabel;
    Tree.addNode(NodeKind::BasicBlock, blockLabel, previous, blockFirstChild);
  }

  Cursor.advancePast(bodyEnd);
  addItemWithChildren(NodeKind::FunctionDefinition, start, bodyEnd, firstChild);
}

bool ParserImpl::isTerminator(TokenIndex start, TokenIndex end) const {
  TokenIndex first = start;
  if (Tokens.getToken(first).Kind == TokenKind::LocalName &&
      first.getRawEncoding() + 1 <= end.getRawEncoding() &&
      Tokens.getToken(TokenIndex(first.getRawEncoding() + 1)).Kind ==
          TokenKind::Equal)
    first = TokenIndex(first.getRawEncoding() + 2);
  if (first.getRawEncoding() > end.getRawEncoding())
    return false;
  return llvm::StringSwitch<bool>(Tokens.getSpelling(first))
      .Cases({"ret", "br", "switch"}, true)
      .Cases({"indirectbr", "invoke", "callbr"}, true)
      .Cases({"resume", "unreachable", "cleanupret"}, true)
      .Cases({"catchret", "catchswitch"}, true)
      .Default(false);
}

const MacroInsertion *ParserImpl::insertionAt(TokenIndex index) const {
  auto it = Insertions.find(index.getRawEncoding());
  return it == Insertions.end() ? nullptr : it->second;
}

TokenIndex ParserImpl::mapInsertionToken(const MacroInsertion &insertion,
                                         TokenIndex token) const {
  uint32_t index = token.getRawEncoding();
  if (index >= insertion.ParsedToFinal.size())
    return token;
  uint32_t mapped = insertion.ParsedToFinal[index];
  if (mapped == TokenIndex::InvalidIndex)
    return token;
  return TokenIndex(mapped);
}

bool ParserImpl::spliceFunctionBody(const MacroInsertion &insertion,
                                    bool &inBlock, TokenIndex &blockLabel,
                                    TokenIndex &blockStart,
                                    uint32_t &blockFirstChild) {
  if (!insertion.Parsed || !inBlock)
    return false;
  NodeId function;
  for (NodeId item : insertion.Parsed->Items) {
    if (insertion.Parsed->Tree.getNodeKind(item) ==
        NodeKind::FunctionDefinition) {
      function = item;
      break;
    }
  }
  if (!function.isValid())
    return false;
  ChildRange blocks = insertion.Parsed->Tree.children(function);
  if (blocks.empty())
    return false;
  for (NodeId block : blocks.Children) {
    if (insertion.Parsed->Tree.getNodeKind(block) != NodeKind::BasicBlock)
      return false;
    for (NodeId instruction : insertion.Parsed->Tree.children(block)) {
      NodeKind kind = insertion.Parsed->Tree.getNodeKind(instruction);
      if (kind != NodeKind::Instruction && kind != NodeKind::Terminator)
        return false;
    }
  }
  auto mapToken = [&](TokenIndex token) {
    return mapInsertionToken(insertion, token);
  };
  for (size_t blockIndex = 1; blockIndex < blocks.size(); ++blockIndex) {
    TokenIndex label =
        insertion.Parsed->Tree.getTokenIndex(blocks.Children[blockIndex]);
    uint32_t raw = label.getRawEncoding();
    if (raw >= insertion.ParsedToFinal.size() ||
        insertion.ParsedToFinal[raw] == TokenIndex::InvalidIndex)
      return false;
  }

  for (size_t blockIndex = 0; blockIndex < blocks.size(); ++blockIndex) {
    if (blockIndex != 0) {
      TokenIndex label =
          insertion.Parsed->Tree.getTokenIndex(blocks.Children[blockIndex]);
      label = mapInsertionToken(insertion, label);
      TokenIndex previous = label.getRawEncoding() > blockStart.getRawEncoding()
                                ? TokenIndex(label.getRawEncoding() - 1)
                                : blockLabel;
      if (previous < blockLabel)
        previous = blockLabel;
      Tree.addNode(NodeKind::BasicBlock, blockLabel, previous, blockFirstChild);
      blockLabel = label;
      blockStart = label;
      blockFirstChild = static_cast<uint32_t>(Tree.size());
    }
    for (NodeId instruction :
         insertion.Parsed->Tree.children(blocks.Children[blockIndex]))
      Tree.appendSubtree(insertion.Parsed->Tree, instruction, mapToken);
  }
  return true;
}

void ParserImpl::parseMetaBody(NodeKind kind) {
  TokenIndex start = Cursor.getIndex();
  TokenIndex open = findFirstOf(TokenKind::LBrace, start);
  if (!Tokens.getToken(open).is(TokenKind::LBrace)) {
    Diagnostics.report(DiagnosticID::err_expected_token,
                       Tokens.getLocation(start), {"{", "end of file"});
    skipToNextItem();
    return;
  }
  TokenIndex close = findMatching(TokenKind::LBrace, TokenKind::RBrace, open);
  Cursor.advancePast(close);
  addItem(kind, start, close);
}

void ParserImpl::parseMetaIf() {
  TokenIndex start = Cursor.getIndex();
  Cursor.advance(2);
  TokenIndex open = findFirstOf(TokenKind::LBrace, start);
  if (!Tokens.getToken(open).is(TokenKind::LBrace)) {
    diagnoseExpected("{");
    skipToNextItem();
    return;
  }
  TokenIndex end = findMatching(TokenKind::LBrace, TokenKind::RBrace, open);
  Cursor.advancePast(end);
  if (Cursor.atKeyword("else")) {
    Cursor.advance();
    if (Cursor.at(TokenKind::LBrace)) {
      end =
          findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
      Cursor.advancePast(end);
    }
  }
  addItem(NodeKind::MetaIf, start, end);
}

void ParserImpl::parseCfgGroup() {
  TokenIndex start = Cursor.getIndex();
  TokenIndex end =
      findMatching(TokenKind::LBrace, TokenKind::RBrace, Cursor.getIndex());
  Cursor.advancePast(end);
  addItem(NodeKind::MetaCfgGroup, start, end);
}

ParsedFile ParserImpl::parse() {
  while (!Cursor.isAtEnd()) {
    TokenIndex attributeStart = Cursor.getIndex();
    bool hadAttributes = false;
    while (Cursor.at(TokenKind::Hash) &&
           Cursor.peek(1).Kind == TokenKind::LBracket) {
      hadAttributes = true;
      Cursor.advance(2);
      TokenIndex close = findMatching(TokenKind::LBracket, TokenKind::RBracket,
                                      Cursor.previousIndex());
      Cursor.advancePast(close);
    }
    if (hadAttributes && Cursor.at(TokenKind::LBrace)) {
      parseCfgGroup();
      continue;
    }

    if (const MacroInsertion *insertion = insertionAt(Cursor.getIndex());
        insertion && !insertion->FunctionBody && insertion->Parsed) {
      auto mapToken = [&](TokenIndex token) {
        return mapInsertionToken(*insertion, token);
      };
      for (NodeId item : insertion->Parsed->Items) {
        NodeId copied =
            Tree.appendSubtree(insertion->Parsed->Tree, item, mapToken);
        if (copied.isValid())
          Items.push_back(copied);
      }
      Cursor.advancePast(TokenIndex(insertion->TokenEnd));
      continue;
    }

    TokenIndex start = Cursor.getIndex();
    if (Cursor.isAtEnd())
      break;

    if (Cursor.atKeyword("target") || Cursor.atKeyword("source_filename") ||
        Cursor.atKeyword("uselistorder") ||
        Cursor.atKeyword("uselistorder_bb")) {
      diagnoseRejected(Cursor.getIndex());
      TokenIndex end = findEndOfLine(Cursor.getIndex());
      Cursor.advancePast(end);
      Tree.addNode(NodeKind::ModuleItem, attributeStart, end,
                   static_cast<uint32_t>(Tree.size()));
      continue;
    }
    if (Cursor.atKeyword("define")) {
      parseDeclaration(true);
      continue;
    }
    if (Cursor.atKeyword("declare")) {
      parseDeclaration(false);
      continue;
    }
    if (Cursor.atKeyword("module") && Cursor.atKeyword(1, "asm")) {
      parseSimpleItem(NodeKind::ModuleAsm);
      continue;
    }
    if (Cursor.atKeyword("attributes") &&
        Cursor.peek(1).Kind == TokenKind::AttrGroup) {
      parseAttributeGroup();
      continue;
    }
    if (Cursor.atKeyword("importC")) {
      parseSimpleItem(NodeKind::MetaImportC);
      continue;
    }
    if (Cursor.atKeyword("import")) {
      parseSimpleItem(NodeKind::MetaImport);
      continue;
    }
    if (Cursor.atKeyword("const")) {
      parseSimpleItem(NodeKind::MetaConst);
      continue;
    }
    if (Cursor.atKeyword("static_assert")) {
      parseSimpleItem(NodeKind::MetaStaticAssert);
      continue;
    }
    if (Cursor.atKeyword("meta") && Cursor.atKeyword(1, "if")) {
      parseMetaIf();
      continue;
    }
    if (Cursor.atKeyword("meta") && Cursor.atKeyword(1, "define")) {
      parseMetaBody(NodeKind::MetaDefine);
      continue;
    }
    if (Cursor.atKeyword("template") && Cursor.atKeyword(1, "define")) {
      parseMetaBody(NodeKind::MetaTemplate);
      continue;
    }
    if (Cursor.atKeyword("macro")) {
      parseMetaBody(NodeKind::MetaMacro);
      continue;
    }
    if (Cursor.atKeyword("proc_macro")) {
      parseMetaBody(NodeKind::MetaProcMacro);
      continue;
    }
    if (Cursor.atKeyword("fastmath_default")) {
      parseSimpleItem(NodeKind::ModuleItem);
      continue;
    }
    if (Cursor.at(TokenKind::GlobalName) &&
        Cursor.peek(1).Kind == TokenKind::Exclaim) {
      parseSimpleItem(NodeKind::MetaItem);
      continue;
    }

    if (Cursor.at(TokenKind::LocalName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseTypeDefinition();
      continue;
    }
    if (Cursor.at(TokenKind::GlobalName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseGlobalItem();
      continue;
    }
    if (Cursor.at(TokenKind::MetaName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseComdat();
      continue;
    }
    if (Cursor.at(TokenKind::MetadataName) &&
        Cursor.peek(1).Kind == TokenKind::Equal) {
      parseMetadataItem();
      continue;
    }

    Diagnostics.report(DiagnosticID::err_expected_module_item,
                       Tokens.getLocation(Cursor.getIndex()));
    skipToNextItem();
    if (Cursor.getIndex() == start)
      Cursor.advance();
  }

  Tree.addNode(NodeKind::File, TokenIndex(0), Tokens.getEofIndex(), 0);
  return ParsedFile{std::move(Tokens), std::move(Tree), std::move(Items)};
}

} // namespace

ParsedFile Parser::parse(SourceManager &sourceManager, FileID file,
                         DiagnosticEngine &diagnostics) {
  TokenizedBuffer tokens = Lexer::tokenize(sourceManager, file, diagnostics);
  return parseTokens(sourceManager, std::move(tokens), diagnostics);
}

ParsedFile Parser::parseTokens(SourceManager &sourceManager,
                               TokenizedBuffer tokens,
                               DiagnosticEngine &diagnostics,
                               llvm::ArrayRef<MacroInsertion> insertions) {
  ParserImpl parser(sourceManager, std::move(tokens), diagnostics, insertions);
  return parser.parse();
}

} // namespace pllvm
