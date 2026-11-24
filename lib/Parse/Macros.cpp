// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"

#include "pllvm/Meta/Engine.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/SyntaxBuilder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"

#include <atomic>
#include <memory>
#include <string>

namespace pllvm {

namespace {

using meta::CodeFragment;
using meta::Value;
using meta::ValueKind;

struct MacroDefinition {
  std::string Name;
  std::string Origin;
  std::string OriginFile;
  uint32_t OriginLine = 0;
  uint32_t DefinitionLine = 0;
  std::shared_ptr<TokenizedBuffer> Buffer;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  llvm::SmallVector<meta::Parameter, 0> Parameters;
  llvm::SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  llvm::DenseMap<uint32_t, uint64_t> QuoteIds;
  SourceLocation Location;
};

struct MetaDefinition {
  std::string Name;
  std::shared_ptr<TokenizedBuffer> Buffer;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  llvm::SmallVector<meta::Parameter, 0> Parameters;
  llvm::SmallVector<std::shared_ptr<QuoteTemplate>, 0> Quotes;
  llvm::DenseMap<uint32_t, uint64_t> QuoteIds;
  ValueKind ReturnKind = ValueKind::Integer;
  unsigned ReturnBits = 64;
};

struct Argument {
  meta::Parameter::Kind Kind = meta::Parameter::Kind::Code;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::SmallVector<std::pair<uint32_t, std::string>, 0> Synthetic;
  llvm::SmallVector<uint32_t, 0> Lines;
};

std::atomic<uint64_t> MacroExecutionCount{0};
std::atomic<uint64_t> NextQuoteTemplateId{1};

std::string valueKey(const Value &value) {
  switch (value.Kind) {
  case ValueKind::Integer: {
    llvm::SmallString<40> text;
    value.Integer.toString(text, 10, true);
    return "i" + std::to_string(value.Integer.getBitWidth()) + ":" +
           text.str().str();
  }
  case ValueKind::Float: {
    llvm::SmallString<40> text;
    value.Float.bitcastToAPInt().toString(text, 16, false);
    return "f" + text.str().str();
  }
  case ValueKind::String:
  case ValueKind::Symbol:
  case ValueKind::Type:
    return "t" + value.Text;
  case ValueKind::Code:
    return "code";
  case ValueKind::Aggregate:
  case ValueKind::List: {
    std::string key = "a[";
    for (const Value &element : value.Elements)
      key += valueKey(element) + ",";
    return key + "]";
  }
  default:
    return "h" + std::to_string(value.Handle);
  }
}

std::string joinSpellings(const TokenizedBuffer &tokens, uint32_t begin,
                          uint32_t end) {
  std::string text;
  for (uint32_t i = begin; i < end; ++i) {
    if (!text.empty())
      text += " ";
    text += tokens.getSpelling(TokenIndex(i));
  }
  return text;
}

class Expander;

class ExpansionRuntime : public meta::Runtime {
public:
  explicit ExpansionRuntime(Expander &expander) : ExpanderRef(expander) {}
  llvm::Expected<Value> findConstant(llvm::StringRef name) override;
  llvm::Expected<Value> call(llvm::StringRef callee,
                             llvm::ArrayRef<Value> arguments,
                             TokenIndex location) override;
  llvm::Expected<Value> resolveType(llvm::StringRef spelling,
                                    TokenIndex location) override;

private:
  Expander &ExpanderRef;
};

class Expander {
public:
  Expander(const TokenizedBuffer &tokens, DiagnosticEngine &diagnostics,
           llvm::StringMap<MacroDefinition> &macros,
           llvm::StringMap<MetaDefinition> &metaFunctions,
           llvm::ArrayRef<MacroOrigin> origins,
           llvm::ArrayRef<MacroInsertion> inherited)
      : Tokens(tokens), Diagnostics(diagnostics), Origins(origins),
        Inherited(inherited), Macros(macros), MetaFunctions(metaFunctions),
        RuntimeImpl(*this), Engine(RuntimeImpl, diagnostics) {}

  ExpandedTokens run();
  bool didExpand() const { return DidExpand; }

  llvm::Expected<Value> findConstant(llvm::StringRef name);
  llvm::Expected<Value> callFunction(llvm::StringRef callee,
                                     llvm::ArrayRef<Value> arguments,
                                     TokenIndex location);

private:
  uint32_t findMatching(uint32_t open, TokenKind openKind,
                        TokenKind closeKind) const;
  bool at(uint32_t index, TokenKind kind) const {
    return index < Tokens.size() &&
           Tokens.getToken(TokenIndex(index)).Kind == kind;
  }
  bool keyword(uint32_t index, llvm::StringRef text) const {
    return at(index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(index)) == text;
  }
  std::string spelling(uint32_t index) const {
    return Tokens.getSpelling(TokenIndex(index)).str();
  }
  void collectDefinitions();
  std::shared_ptr<TokenizedBuffer> copyRange(uint32_t begin, uint32_t end);
  void collectMacroDefinitions();
  void buildQuoteTemplates(
      TokenizedBuffer &buffer, TokenIndex bodyOpen, TokenIndex bodyClose,
      llvm::ArrayRef<meta::Parameter> parameters,
      llvm::SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &quotes,
      llvm::DenseMap<uint32_t, uint64_t> &quoteIds);
  void collectMetaDefinitions();
  void collectNamedTypes();
  bool parseInvocation(uint32_t start, uint32_t &end,
                       llvm::ArrayRef<meta::Parameter> parameters,
                       llvm::SmallVector<Argument, 0> &arguments) const;
  bool isInsideFunction(uint32_t index) const;
  Value argumentValue(const Argument &argument,
                      const meta::Parameter &parameter, TokenIndex location);
  std::shared_ptr<const CodeFragment>
  argumentFragment(const Argument &argument) const;
  CodeFragment buildFragment(const Argument &argument) const;
  Argument fragmentArgument(const CodeFragment &fragment) const;
  void materialize(const CodeFragment &fragment, llvm::StringRef expansionId,
                   TokenIndex invocation, llvm::SmallVectorImpl<Token> &output,
                   llvm::DenseMap<uint32_t, std::string> &synthetic,
                   llvm::DenseMap<uint32_t, uint32_t> &lines,
                   uint32_t lineBase);
  void materializeLiteral(const CodeFragment &fragment,
                          llvm::StringRef expansionId, bool renameLocals,
                          TokenIndex invocation, unsigned &spliceCounter,
                          llvm::StringMap<std::string> &renames,
                          llvm::StringMap<std::string> &labelRenames,
                          const llvm::StringMap<std::string> &typeRenames,
                          llvm::SmallVectorImpl<Token> &output,
                          llvm::DenseMap<uint32_t, std::string> &synthetic,
                          llvm::DenseMap<uint32_t, uint32_t> &lines,
                          uint32_t lineBase);
  void appendSplice(const Argument &argument, llvm::StringRef expansionId,
                    unsigned spliceIndex, TokenIndex invocation,
                    llvm::SmallVectorImpl<Token> &output,
                    llvm::DenseMap<uint32_t, std::string> &synthetic,
                    llvm::DenseMap<uint32_t, uint32_t> &lines,
                    uint32_t lineBase);
  std::string remapMacroError(const MacroDefinition &macro,
                              llvm::StringRef message) const;
  void appendExpansion(const CodeFragment &fragment,
                       const MacroDefinition &macro, TokenIndex invocation,
                       bool inFunction, llvm::StringRef expansionId,
                       llvm::SmallVectorImpl<Token> &output,
                       llvm::DenseMap<uint32_t, std::string> &synthetic,
                       llvm::DenseMap<uint32_t, uint32_t> &lines,
                       llvm::DenseMap<uint32_t, SourceLocation> &locations,
                       llvm::SmallVectorImpl<MacroInsertion> &insertions,
                       unsigned expansionLineBase);
  SyntaxBuilder::ParsedCodeArgument buildParsedCodeArgument(
      const CodeFragment &argument, llvm::ArrayRef<Token> tokens,
      const llvm::DenseMap<uint32_t, std::string> &synthetics,
      const llvm::DenseMap<uint32_t, uint32_t> &lines, bool inFunction);
  bool codePieceContext(const CodeFragment::Piece &piece, bool fallback) const;

  const TokenizedBuffer &Tokens;
  DiagnosticEngine &Diagnostics;
  llvm::ArrayRef<MacroOrigin> Origins;
  llvm::ArrayRef<MacroInsertion> Inherited;
  llvm::StringMap<MacroDefinition> &Macros;
  llvm::StringMap<MetaDefinition> &MetaFunctions;
  llvm::StringSet<> NamedTypeNames;
  ExpansionRuntime RuntimeImpl;
  meta::Engine Engine;
  llvm::StringMap<Value> ConstantCache;
  llvm::StringMap<Value> CallCache;
  llvm::DenseMap<uint64_t, std::shared_ptr<QuoteTemplate>> Templates;
  llvm::StringSet<> ActiveCalls;
  llvm::SmallVector<bool, 0> Removed;
  unsigned ExpansionCounter = 0;
  bool DidExpand = false;
};

uint32_t Expander::findMatching(uint32_t open, TokenKind openKind,
                                TokenKind closeKind) const {
  unsigned depth = 0;
  for (uint32_t i = open; i < Tokens.size(); ++i) {
    if (at(i, openKind))
      ++depth;
    else if (at(i, closeKind)) {
      if (--depth == 0)
        return i;
    }
  }
  return static_cast<uint32_t>(Tokens.size() - 1);
}

std::shared_ptr<TokenizedBuffer> Expander::copyRange(uint32_t begin,
                                                     uint32_t end) {
  llvm::SmallVector<Token, 0> tokens;
  llvm::DenseMap<uint32_t, std::string> spellings;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  for (uint32_t i = begin; i <= end; ++i) {
    uint32_t index = static_cast<uint32_t>(tokens.size());
    tokens.push_back(Tokens.getToken(TokenIndex(i)));
    spellings[index] = spelling(i);
    lines[index] = Tokens.getLine(TokenIndex(i));
  }
  tokens.push_back(Token{TokenKind::Eof, 0, 0});
  return std::make_shared<TokenizedBuffer>(
      const_cast<SourceManager &>(Tokens.getSourceManager()),
      Tokens.getFileID(), std::move(tokens), std::move(spellings),
      std::move(lines));
}

void Expander::collectDefinitions() {
  Removed.assign(Tokens.size(), false);
  collectMacroDefinitions();
  for (const auto &entry : Macros)
    for (const auto &quote : entry.second.Quotes)
      Templates[quote->Id] = quote;
  for (const auto &entry : MetaFunctions)
    for (const auto &quote : entry.second.Quotes)
      Templates[quote->Id] = quote;
  collectMetaDefinitions();
  collectNamedTypes();
}

void Expander::buildQuoteTemplates(
    TokenizedBuffer &buffer, TokenIndex bodyOpen, TokenIndex bodyClose,
    llvm::ArrayRef<meta::Parameter> parameters,
    llvm::SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &quotes,
    llvm::DenseMap<uint32_t, uint64_t> &quoteIds) {
  auto findMatchingInBuffer = [&](uint32_t open, TokenKind openKind,
                                  TokenKind closeKind) -> uint32_t {
    unsigned depth = 0;
    for (uint32_t i = open; i < buffer.size(); ++i) {
      TokenKind kind = buffer.getToken(TokenIndex(i)).Kind;
      if (kind == openKind)
        ++depth;
      else if (kind == closeKind && --depth == 0)
        return i;
    }
    return static_cast<uint32_t>(buffer.size() - 1);
  };
  auto toSpliceKind = [](meta::Parameter::Kind kind) {
    switch (kind) {
    case meta::Parameter::Kind::Type:
      return TemplateSpliceKind::Type;
    case meta::Parameter::Kind::Symbol:
      return TemplateSpliceKind::Symbol;
    case meta::Parameter::Kind::Value:
      return TemplateSpliceKind::Value;
    case meta::Parameter::Kind::Integer:
      return TemplateSpliceKind::Integer;
    case meta::Parameter::Kind::Float:
      return TemplateSpliceKind::Float;
    case meta::Parameter::Kind::String:
      return TemplateSpliceKind::String;
    case meta::Parameter::Kind::Code:
      return TemplateSpliceKind::Code;
    default:
      return TemplateSpliceKind::Value;
    }
  };

  SourceManager &sourceManager =
      const_cast<SourceManager &>(Tokens.getSourceManager());

  // Infer code/type/symbol/value kinds for local meta variables in the macro
  // body. Parameters are resolved first; this covers values such as
  // `$frag = call code @helper()`.
  llvm::StringMap<TemplateSpliceKind> locals;
  for (uint32_t i = bodyOpen.getRawEncoding() + 1;
       i + 2 < bodyClose.getRawEncoding(); ++i) {
    if (buffer.getToken(TokenIndex(i)).Kind != TokenKind::MetaName ||
        buffer.getToken(TokenIndex(i + 1)).Kind != TokenKind::Equal)
      continue;
    llvm::StringRef name = buffer.getSpelling(TokenIndex(i)).drop_front();
    uint32_t rhs = i + 2;
    auto kindOf =
        [&](llvm::StringRef spelling) -> std::optional<TemplateSpliceKind> {
      if (spelling == "quote" || spelling == "code")
        return TemplateSpliceKind::Code;
      if (spelling == "type")
        return TemplateSpliceKind::Type;
      if (spelling == "symbol")
        return TemplateSpliceKind::Symbol;
      if (spelling == "value")
        return TemplateSpliceKind::Value;
      if (spelling == "str")
        return TemplateSpliceKind::String;
      if (spelling == "float" || spelling == "double" || spelling == "half" ||
          spelling == "bfloat")
        return TemplateSpliceKind::Float;
      if (spelling.starts_with("i") || spelling.starts_with("b"))
        return TemplateSpliceKind::Integer;
      return std::nullopt;
    };
    if (buffer.getToken(TokenIndex(rhs)).Kind != TokenKind::Identifier)
      continue;
    llvm::StringRef spelling = buffer.getSpelling(TokenIndex(rhs));
    if (spelling == "call") {
      if (rhs + 1 >= bodyClose.getRawEncoding())
        continue;
      auto kind = kindOf(buffer.getSpelling(TokenIndex(rhs + 1)));
      if (!kind)
        continue;
      locals[name] = *kind;
      continue;
    }
    auto kind = kindOf(spelling);
    if (kind)
      locals[name] = *kind;
  }

  for (uint32_t i = bodyOpen.getRawEncoding() + 1;
       i + 1 < bodyClose.getRawEncoding(); ++i) {
    if (buffer.getToken(TokenIndex(i)).Kind != TokenKind::Identifier ||
        buffer.getSpelling(TokenIndex(i)) != "quote" ||
        buffer.getToken(TokenIndex(i + 1)).Kind != TokenKind::LBrace)
      continue;
    uint32_t open = i + 1;
    uint32_t close =
        findMatchingInBuffer(open, TokenKind::LBrace, TokenKind::RBrace);
    if (close >= buffer.size())
      continue;

    auto quoteTemplate = std::make_shared<QuoteTemplate>();
    quoteTemplate->Id = NextQuoteTemplateId.fetch_add(1);
    quoteTemplate->Open = open;
    quoteTemplate->Close = close;
    SyntaxFragment moduleTemplate;
    SyntaxFragment bodyTemplate;
    bool valid = true;
    // Track whether a splice is inside a function body in the module template.
    unsigned functionDepth = 0;
    bool expectingFunctionBody = false;
    bool insideFunctionBody = false;

    auto appendToken = [](SyntaxFragment &fragment, TokenKind kind,
                          llvm::StringRef spelling, uint32_t line) {
      Token token{kind, 0, static_cast<uint32_t>(spelling.size())};
      uint32_t position = static_cast<uint32_t>(fragment.Tokens.size());
      fragment.Tokens.push_back(token);
      fragment.Spellings.push_back(spelling.str());
      fragment.Lines[position] = line;
    };
    auto appendPlaceholder = [&](SyntaxFragment &fragment,
                                 llvm::SmallVectorImpl<uint32_t> &tokenSlots,
                                 uint32_t slotIndex, TokenKind kind,
                                 llvm::StringRef spelling, uint32_t line) {
      appendToken(fragment, kind, spelling, line);
      tokenSlots.push_back(slotIndex);
    };

    for (uint32_t j = open + 1; j < close; ++j) {
      TokenIndex token(j);
      TokenKind kind = buffer.getToken(token).Kind;
      std::string spelling = buffer.getSpelling(token).str();
      uint32_t line = buffer.getLine(token);
      const bool moduleBodyContext = insideFunctionBody;
      if (kind == TokenKind::Identifier && spelling == "define" &&
          functionDepth == 0) {
        expectingFunctionBody = true;
      } else if (kind == TokenKind::LBrace) {
        if (expectingFunctionBody) {
          insideFunctionBody = true;
          expectingFunctionBody = false;
        }
        ++functionDepth;
      } else if (kind == TokenKind::RBrace) {
        if (functionDepth != 0)
          --functionDepth;
        if (functionDepth == 0)
          insideFunctionBody = false;
      }
      uint32_t slotIndex =
          static_cast<uint32_t>(quoteTemplate->ModuleSlots.size());
      if (kind != TokenKind::MetaName) {
        appendToken(moduleTemplate, kind, spelling, line);
        appendToken(bodyTemplate, kind, spelling, line);
        QuoteTemplate::Slot slot;
        slot.IsSplice = false;
        slot.TemplateBegin =
            static_cast<uint32_t>(moduleTemplate.Tokens.size() - 1);
        slot.TemplateEnd = slot.TemplateBegin;
        quoteTemplate->ModuleSlots.push_back(slot);
        quoteTemplate->BodySlots.push_back(slot);
        quoteTemplate->ModuleTokenSlot.push_back(slotIndex);
        quoteTemplate->BodyTokenSlot.push_back(slotIndex);
        continue;
      }

      llvm::StringRef name = llvm::StringRef(spelling).drop_front();
      const meta::Parameter *parameter = nullptr;
      uint32_t parameterIndex = 0;
      for (uint32_t p = 0; p != parameters.size(); ++p) {
        if (parameters[p].Name == name) {
          parameter = &parameters[p];
          parameterIndex = p;
          break;
        }
      }
      TemplateSpliceKind spliceKind;
      if (parameter) {
        spliceKind = toSpliceKind(parameter->ParamKind);
      } else {
        auto local = locals.find(name);
        if (local == locals.end()) {
          valid = false;
          break;
        }
        spliceKind = local->second;
      }
      QuoteTemplate::Slot moduleSlot;
      QuoteTemplate::Slot bodySlot;
      moduleSlot.IsSplice = true;
      bodySlot.IsSplice = true;
      moduleSlot.SpliceKind = spliceKind;
      bodySlot.SpliceKind = spliceKind;
      moduleSlot.FunctionBodyContext =
          spliceKind == TemplateSpliceKind::Code && moduleBodyContext;
      bodySlot.FunctionBodyContext = spliceKind == TemplateSpliceKind::Code;
      moduleSlot.Parameter = parameterIndex;
      bodySlot.Parameter = parameterIndex;
      moduleSlot.TemplateBegin =
          static_cast<uint32_t>(moduleTemplate.Tokens.size());
      bodySlot.TemplateBegin =
          static_cast<uint32_t>(bodyTemplate.Tokens.size());
      std::string placeholder = "__pllvm_splice_" + std::to_string(slotIndex);
      auto appendBoth = [&](TokenKind placeholderKind, llvm::StringRef text,
                            uint32_t placeholderLine) {
        appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                          slotIndex, placeholderKind, text, placeholderLine);
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          placeholderKind, text, placeholderLine);
      };
      switch (spliceKind) {
      case TemplateSpliceKind::Type:
        appendBoth(TokenKind::Identifier, "i32", line);
        break;
      case TemplateSpliceKind::Symbol: {
        bool blockLabel =
            j + 1 < close &&
            buffer.getToken(TokenIndex(j + 1)).Kind == TokenKind::Colon;
        appendBoth(blockLabel ? TokenKind::LocalName : TokenKind::GlobalName,
                   (blockLabel ? "%" : "@") + placeholder, line);
        break;
      }
      case TemplateSpliceKind::Value:
        appendBoth(TokenKind::LocalName, "%" + placeholder, line);
        break;
      case TemplateSpliceKind::Integer:
        appendBoth(TokenKind::Integer, "0", line);
        break;
      case TemplateSpliceKind::Float:
        appendBoth(TokenKind::Float, "0.0", line);
        break;
      case TemplateSpliceKind::String:
        appendBoth(TokenKind::String, "\"\"", line);
        break;
      case TemplateSpliceKind::Code: {
        uint32_t placeholderLine = line + slotIndex + 1000;
        if (moduleBodyContext) {
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Identifier, "call",
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Identifier, "void",
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::GlobalName, "@" + placeholder,
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::LParen, "(", placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::RParen, ")", placeholderLine);
        } else {
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::GlobalName, "@" + placeholder,
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Equal, "=", placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Identifier, "global",
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Identifier, "i32",
                            placeholderLine);
          appendPlaceholder(moduleTemplate, quoteTemplate->ModuleTokenSlot,
                            slotIndex, TokenKind::Integer, "0",
                            placeholderLine);
        }
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          TokenKind::Identifier, "call", placeholderLine);
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          TokenKind::Identifier, "void", placeholderLine);
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          TokenKind::GlobalName, "@" + placeholder,
                          placeholderLine);
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          TokenKind::LParen, "(", placeholderLine);
        appendPlaceholder(bodyTemplate, quoteTemplate->BodyTokenSlot, slotIndex,
                          TokenKind::RParen, ")", placeholderLine);
        break;
      }
      }
      moduleSlot.TemplateEnd =
          static_cast<uint32_t>(moduleTemplate.Tokens.size() - 1);
      bodySlot.TemplateEnd =
          static_cast<uint32_t>(bodyTemplate.Tokens.size() - 1);
      quoteTemplate->ModuleSlots.push_back(moduleSlot);
      quoteTemplate->BodySlots.push_back(bodySlot);
    }
    if (!valid)
      continue;

    SyntaxBuilder builder;
    DiagnosticEngine moduleProbe(sourceManager);
    if (builder.buildParsedFragment(moduleTemplate, sourceManager,
                                    buffer.getFileID(), moduleProbe,
                                    SyntaxBuilder::FragmentContext::Module)) {
      quoteTemplate->Module = moduleTemplate.Parsed;
      quoteTemplate->ModuleToTemplate = moduleTemplate.ParsedToRaw;
      quoteTemplate->ModuleValid = true;
    }
    DiagnosticEngine bodyProbe(sourceManager);
    if (builder.buildParsedFragment(
            bodyTemplate, sourceManager, buffer.getFileID(), bodyProbe,
            SyntaxBuilder::FragmentContext::FunctionBody)) {
      quoteTemplate->Body = bodyTemplate.Parsed;
      quoteTemplate->BodyToTemplate = bodyTemplate.ParsedToRaw;
      quoteTemplate->BodyValid = true;
    }
    if (!quoteTemplate->ModuleValid && !quoteTemplate->BodyValid)
      continue;
    quoteIds[open] = quoteTemplate->Id;
    quotes.push_back(quoteTemplate);
    Templates[quoteTemplate->Id] = quoteTemplate;
  }
}

void Expander::collectMacroDefinitions() {
  for (uint32_t i = 0; i + 1 < Tokens.size(); ++i) {
    if (!keyword(i, "macro"))
      continue;
    uint32_t nameIndex = i + 1;
    if (!at(nameIndex, TokenKind::GlobalName)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(nameIndex)),
                         {"expected a macro name after 'macro'"});
      continue;
    }
    uint32_t cursor = nameIndex + 1;
    if (at(cursor, TokenKind::LParen)) {
      cursor = findMatching(cursor, TokenKind::LParen, TokenKind::RParen) + 1;
    }
    bool invalidReturn = false;
    if (at(cursor, TokenKind::Arrow)) {
      ++cursor;
      if (!at(cursor, TokenKind::Identifier) || spelling(cursor) != "code") {
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(TokenIndex(cursor)),
                           {"a hygienic macro must return 'code'"});
        invalidReturn = true;
      }
      ++cursor;
    }
    while (cursor < Tokens.size() && !at(cursor, TokenKind::LBrace))
      ++cursor;
    if (cursor >= Tokens.size())
      continue;
    uint32_t close = findMatching(cursor, TokenKind::LBrace, TokenKind::RBrace);

    std::shared_ptr<TokenizedBuffer> buffer = copyRange(i, close);
    uint32_t localName = 1;
    uint32_t localCursor = localName + 1;
    TokenIndex paramsBegin;
    TokenIndex paramsEnd;
    if (localCursor < buffer->size() &&
        buffer->getToken(TokenIndex(localCursor)).Kind == TokenKind::LParen) {
      uint32_t depth = 0;
      uint32_t open = localCursor;
      paramsBegin = TokenIndex(open + 1);
      for (; localCursor < buffer->size(); ++localCursor) {
        TokenKind kind = buffer->getToken(TokenIndex(localCursor)).Kind;
        if (kind == TokenKind::LParen)
          ++depth;
        else if (kind == TokenKind::RParen) {
          --depth;
          if (depth == 0)
            break;
        }
      }
      paramsEnd = TokenIndex(localCursor - 1);
      paramsBegin = TokenIndex(open + 1);
      ++localCursor;
    }
    while (localCursor < buffer->size() &&
           buffer->getToken(TokenIndex(localCursor)).Kind != TokenKind::LBrace)
      ++localCursor;
    if (localCursor >= buffer->size())
      continue;

    MacroDefinition macro;
    macro.Name = spelling(nameIndex).substr(1);
    uint32_t tokenOffset = Tokens.getToken(TokenIndex(nameIndex)).Offset;
    for (const MacroOrigin &origin : Origins)
      if (tokenOffset >= origin.BeginOffset &&
          tokenOffset <= origin.EndOffset) {
        macro.Origin = origin.Display;
        std::string display = origin.Display;
        size_t colon = display.rfind(':');
        if (colon != std::string::npos) {
          uint64_t line = 0;
          if (!llvm::StringRef(display).drop_front(colon + 1).getAsInteger(
                  10, line)) {
            macro.OriginFile = display.substr(0, colon);
            macro.OriginLine = static_cast<uint32_t>(line);
          } else {
            macro.OriginFile = display;
          }
        } else {
          macro.OriginFile = display;
        }
        break;
      }
    macro.DefinitionLine = Tokens.getLine(TokenIndex(i));
    macro.Buffer = std::move(buffer);
    macro.BodyOpen = TokenIndex(localCursor);
    macro.BodyClose = TokenIndex(macro.Buffer->size() - 2);
    macro.Location = Tokens.getLocation(TokenIndex(nameIndex));
    auto parameters =
        meta::parseParameters(*macro.Buffer, paramsBegin, paramsEnd, true);
    if (!parameters) {
      Diagnostics.report(DiagnosticID::err_macro_invalid, macro.Location,
                         {llvm::toString(parameters.takeError())});
      continue;
    }
    macro.Parameters = std::move(*parameters);
    llvm::StringSet<> parameterNames;
    for (const meta::Parameter &parameter : macro.Parameters) {
      if (parameter.Name.empty())
        continue;
      if (!parameterNames.insert(parameter.Name).second)
        Diagnostics.report(DiagnosticID::err_duplicate_definition,
                           macro.Location, {parameter.Name});
    }
    buildQuoteTemplates(*macro.Buffer, macro.BodyOpen, macro.BodyClose,
                        macro.Parameters, macro.Quotes, macro.QuoteIds);
    for (uint32_t j = i; j <= close; ++j)
      Removed[j] = true;
    if (invalidReturn)
      continue;
    if (Macros.count(macro.Name)) {
      Diagnostics.report(DiagnosticID::err_duplicate_definition,
                         Tokens.getLocation(TokenIndex(nameIndex)),
                         {macro.Name});
      continue;
    }
    Macros[macro.Name] = std::move(macro);
    i = close;
  }
}

void Expander::collectMetaDefinitions() {
  for (uint32_t i = 0; i + 2 < Tokens.size(); ++i) {
    if (!keyword(i, "meta") || !keyword(i + 1, "define"))
      continue;
    uint32_t nameIndex = i + 2;
    while (nameIndex < Tokens.size() && !at(nameIndex, TokenKind::GlobalName))
      ++nameIndex;
    if (nameIndex >= Tokens.size())
      continue;
    uint32_t bodyCursor = nameIndex + 1;
    TokenIndex paramsBegin;
    TokenIndex paramsEnd;
    if (at(bodyCursor, TokenKind::LParen)) {
      uint32_t open = bodyCursor;
      unsigned depth = 0;
      for (; bodyCursor < Tokens.size(); ++bodyCursor) {
        TokenKind kind = Tokens.getToken(TokenIndex(bodyCursor)).Kind;
        if (kind == TokenKind::LParen)
          ++depth;
        else if (kind == TokenKind::RParen) {
          --depth;
          if (depth == 0)
            break;
        }
      }
      paramsBegin = TokenIndex(open + 1);
      paramsEnd = TokenIndex(bodyCursor - 1);
      ++bodyCursor;
    }
    while (bodyCursor < Tokens.size() && !at(bodyCursor, TokenKind::LBrace))
      ++bodyCursor;
    if (bodyCursor >= Tokens.size())
      continue;
    uint32_t close =
        findMatching(bodyCursor, TokenKind::LBrace, TokenKind::RBrace);
    std::shared_ptr<TokenizedBuffer> buffer = copyRange(i, close);

    // Find the name and body in the copied buffer.
    uint32_t localName = 2;
    while (localName < buffer->size() &&
           buffer->getToken(TokenIndex(localName)).Kind !=
               TokenKind::GlobalName)
      ++localName;
    if (localName >= buffer->size())
      continue;
    uint32_t localCursor = localName + 1;
    TokenIndex localParamsBegin;
    TokenIndex localParamsEnd;
    if (localCursor < buffer->size() &&
        buffer->getToken(TokenIndex(localCursor)).Kind == TokenKind::LParen) {
      uint32_t open = localCursor;
      unsigned depth = 0;
      for (; localCursor < buffer->size(); ++localCursor) {
        TokenKind kind = buffer->getToken(TokenIndex(localCursor)).Kind;
        if (kind == TokenKind::LParen)
          ++depth;
        else if (kind == TokenKind::RParen) {
          --depth;
          if (depth == 0)
            break;
        }
      }
      localParamsBegin = TokenIndex(open + 1);
      localParamsEnd = TokenIndex(localCursor - 1);
      ++localCursor;
    }
    while (localCursor < buffer->size() &&
           buffer->getToken(TokenIndex(localCursor)).Kind != TokenKind::LBrace)
      ++localCursor;
    if (localCursor >= buffer->size())
      continue;

    MetaDefinition definition;
    definition.Name = spelling(nameIndex).substr(1);
    definition.Buffer = std::move(buffer);
    definition.ParamsBegin = localParamsBegin;
    definition.ParamsEnd = localParamsEnd;
    definition.BodyOpen = TokenIndex(localCursor);
    definition.BodyClose = TokenIndex(definition.Buffer->size() - 2);
    auto parameters =
        meta::parseParameters(*definition.Buffer, definition.ParamsBegin,
                              definition.ParamsEnd, false);
    if (!parameters)
      continue;
    definition.Parameters = std::move(*parameters);
    // Return type: the tokens between `define` and the name.
    uint32_t returnBegin = 2;
    uint32_t returnEnd = localName;
    if (returnBegin < returnEnd &&
        definition.Buffer->getToken(TokenIndex(returnBegin)).Kind ==
            TokenKind::Identifier) {
      llvm::StringRef returnName =
          definition.Buffer->getSpelling(TokenIndex(returnBegin));
      unsigned bits = 0;
      if (returnName == "code") {
        definition.ReturnKind = ValueKind::Code;
        definition.ReturnBits = 0;
      } else if (returnName == "void") {
        definition.ReturnKind = ValueKind::Void;
        definition.ReturnBits = 0;
      } else if (returnName.starts_with("i")) {
        returnName.drop_front().getAsInteger(10, bits);
        definition.ReturnKind = ValueKind::Integer;
        definition.ReturnBits = static_cast<unsigned>(bits);
      } else if (returnName == "float" || returnName == "double" ||
                 returnName == "half" || returnName == "bfloat" ||
                 returnName == "fp128" || returnName == "x86_fp80" ||
                 returnName == "ppc_fp128") {
        definition.ReturnKind = ValueKind::Float;
        definition.ReturnBits = 0;
      } else if (returnName == "str") {
        definition.ReturnKind = ValueKind::String;
        definition.ReturnBits = 0;
      }
    }
    if (MetaFunctions.count(definition.Name)) {
      const MetaDefinition &existing =
          MetaFunctions.find(definition.Name)->second;
      if (existing.Buffer->size() != definition.Buffer->size() ||
          joinSpellings(*existing.Buffer, 0,
                        static_cast<uint32_t>(existing.Buffer->size()) - 1) !=
              joinSpellings(*definition.Buffer, 0,
                            static_cast<uint32_t>(definition.Buffer->size()) -
                                1)) {
        Diagnostics.report(DiagnosticID::err_duplicate_definition,
                           Tokens.getLocation(TokenIndex(nameIndex)),
                           {definition.Name});
      }
      i = close;
      continue;
    }
    buildQuoteTemplates(*definition.Buffer, definition.BodyOpen,
                        definition.BodyClose, definition.Parameters,
                        definition.Quotes, definition.QuoteIds);
    MetaFunctions[definition.Name] = std::move(definition);
    i = close;
  }
}

void Expander::collectNamedTypes() {
  for (uint32_t i = 0; i + 2 < Tokens.size(); ++i) {
    if (at(i, TokenKind::LocalName) && at(i + 1, TokenKind::Equal) &&
        keyword(i + 2, "type")) {
      llvm::StringRef name = Tokens.getSpelling(TokenIndex(i));
      if (name.starts_with("%"))
        name = name.drop_front();
      NamedTypeNames.insert(name);
    }
  }
}

bool Expander::isInsideFunction(uint32_t index) const {
  unsigned depth = 0;
  for (uint32_t i = index; i-- > 0;) {
    if (at(i, TokenKind::RBrace)) {
      ++depth;
    } else if (at(i, TokenKind::LBrace)) {
      if (depth != 0) {
        --depth;
        continue;
      }
      for (uint32_t j = i; j-- > 0;) {
        if (keyword(j, "define") || keyword(j, "declare"))
          return keyword(j, "define");
        if (at(j, TokenKind::LBrace) || at(j, TokenKind::RBrace))
          break;
      }
      return false;
    }
  }
  return false;
}

bool Expander::parseInvocation(
    uint32_t start, uint32_t &end, llvm::ArrayRef<meta::Parameter> parameters,
    llvm::SmallVector<Argument, 0> &arguments) const {
  uint32_t open = start + 1; // after @name
  if (!at(open, TokenKind::Exclaim))
    return false;
  ++open;
  if (!at(open, TokenKind::LParen))
    return false;
  uint32_t close = findMatching(open, TokenKind::LParen, TokenKind::RParen);
  end = close;
  uint32_t argumentStart = open + 1;
  unsigned depth = 0;
  for (uint32_t i = argumentStart; i <= close; ++i) {
    TokenKind kind = Tokens.getToken(TokenIndex(i)).Kind;
    if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
        kind == TokenKind::Less || kind == TokenKind::LBrace)
      ++depth;
    else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
             kind == TokenKind::Greater || kind == TokenKind::RBrace) {
      if (depth != 0)
        --depth;
    }
    bool isEnd = i == close || (kind == TokenKind::Comma && depth == 0);
    if (!isEnd)
      continue;
    uint32_t argumentEnd = i;
    Argument argument;
    uint32_t begin = argumentStart;
    bool explicitKind = false;
    if (begin + 1 < argumentEnd && at(begin, TokenKind::Identifier)) {
      std::string kind = spelling(begin);
      if (kind == "type") {
        argument.Kind = meta::Parameter::Kind::Type;
        explicitKind = true;
      } else if (kind == "symbol") {
        argument.Kind = meta::Parameter::Kind::Symbol;
        explicitKind = true;
      } else if (kind == "value") {
        argument.Kind = meta::Parameter::Kind::Value;
        explicitKind = true;
      } else if (kind == "code") {
        argument.Kind = meta::Parameter::Kind::Code;
        explicitKind = true;
      }
      if (explicitKind)
        ++begin;
    }
    bool hadBraces = false;
    if (argument.Kind == meta::Parameter::Kind::Code && begin < argumentEnd &&
        at(begin, TokenKind::LBrace) &&
        at(argumentEnd - 1, TokenKind::RBrace)) {
      uint32_t braceClose =
          findMatching(begin, TokenKind::LBrace, TokenKind::RBrace);
      if (braceClose == argumentEnd - 1) {
        ++begin;
        --argumentEnd;
        hadBraces = true;
      }
    }
    if (begin == argumentEnd && arguments.empty() && i == close && !hadBraces)
      continue;
    if (explicitKind && begin == argumentEnd) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(argumentStart)),
                         {"empty macro argument"});
      continue;
    }
    bool negative = false;
    uint32_t literalBegin = begin;
    if (literalBegin < argumentEnd && at(literalBegin, TokenKind::Minus)) {
      negative = true;
      ++literalBegin;
    }
    bool singleLiteral = literalBegin + 1 == argumentEnd;
    if (!explicitKind && arguments.size() < parameters.size() &&
        singleLiteral) {
      meta::Parameter::Kind expected = parameters[arguments.size()].ParamKind;
      TokenKind literalKind = Tokens.getToken(TokenIndex(literalBegin)).Kind;
      bool integer = literalKind == TokenKind::Integer;
      bool floating =
          literalKind == TokenKind::Float || literalKind == TokenKind::Integer;
      bool string =
          literalKind == TokenKind::String || literalKind == TokenKind::CString;
      if (expected == meta::Parameter::Kind::Integer && integer)
        argument.Kind = meta::Parameter::Kind::Integer;
      else if (expected == meta::Parameter::Kind::Float && floating)
        argument.Kind = meta::Parameter::Kind::Float;
      else if (expected == meta::Parameter::Kind::String && string)
        argument.Kind = meta::Parameter::Kind::String;
      else if (expected == meta::Parameter::Kind::Value &&
               (integer || floating || string))
        argument.Kind = meta::Parameter::Kind::Value;
    }
    (void)negative;
    for (uint32_t j = begin; j < argumentEnd; ++j) {
      argument.Tokens.push_back(Tokens.getToken(TokenIndex(j)));
      argument.Lines.push_back(Tokens.getLine(TokenIndex(j)));
      argument.Synthetic.push_back(
          {static_cast<uint32_t>(argument.Tokens.size() - 1), spelling(j)});
    }
    arguments.push_back(std::move(argument));
    argumentStart = i + 1;
  }
  return true;
}

std::shared_ptr<const CodeFragment>
Expander::argumentFragment(const Argument &argument) const {
  auto fragment = std::make_shared<CodeFragment>();
  for (size_t i = 0; i != argument.Tokens.size(); ++i) {
    CodeFragment::Piece piece;
    piece.Tok = argument.Tokens[i];
    for (const auto &entry : argument.Synthetic)
      if (entry.first == i)
        piece.Spelling = entry.second;
    if (piece.Spelling.empty())
      piece.Spelling = llvm::StringRef(Tokens.getSourceManager()
                                           .getBuffer(Tokens.getFileID())
                                           .substr(argument.Tokens[i].Offset,
                                                   argument.Tokens[i].Length))
                           .str();
    piece.Line = i < argument.Lines.size() ? argument.Lines[i] : 0;
    fragment->Pieces.push_back(std::move(piece));
  }
  return fragment;
}

CodeFragment Expander::buildFragment(const Argument &argument) const {
  CodeFragment fragment;
  for (const CodeFragment::Piece &piece : argumentFragment(argument)->Pieces)
    fragment.Pieces.push_back(piece);
  return fragment;
}

Argument Expander::fragmentArgument(const CodeFragment &fragment) const {
  Argument argument;
  argument.Kind = meta::Parameter::Kind::Code;
  for (const CodeFragment::Piece &piece : fragment.Pieces) {
    if (!piece.Splice) {
      uint32_t index = static_cast<uint32_t>(argument.Tokens.size());
      argument.Tokens.push_back(piece.Tok);
      argument.Lines.push_back(piece.Line);
      argument.Synthetic.push_back({index, piece.Spelling});
      continue;
    }
    Argument nested = fragmentArgument(*piece.Splice);
    for (size_t i = 0; i != nested.Tokens.size(); ++i) {
      uint32_t index = static_cast<uint32_t>(argument.Tokens.size());
      argument.Tokens.push_back(nested.Tokens[i]);
      argument.Lines.push_back(nested.Lines[i]);
      std::string spelling = nested.Synthetic[i].second;
      argument.Synthetic.push_back({index, std::move(spelling)});
    }
  }
  return argument;
}

Value Expander::argumentValue(const Argument &argument,
                              const meta::Parameter &parameter,
                              TokenIndex location) {
  std::string text;
  for (size_t i = 0; i != argument.Tokens.size(); ++i) {
    if (!text.empty())
      text += " ";
    for (const auto &entry : argument.Synthetic)
      if (entry.first == i)
        text += entry.second;
  }
  auto spellingAt = [&](size_t index) -> llvm::StringRef {
    for (const auto &entry : argument.Synthetic)
      if (entry.first == index)
        return entry.second;
    return llvm::StringRef();
  };
  if (parameter.ParamKind == meta::Parameter::Kind::Integer) {
    bool negative = false;
    size_t begin = 0;
    if (begin < argument.Tokens.size() &&
        argument.Tokens[begin].Kind == TokenKind::Minus) {
      negative = true;
      ++begin;
    }
    if (begin >= argument.Tokens.size() ||
        argument.Tokens[begin].Kind != TokenKind::Integer) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(location),
                         {"macro argument expects an integer"});
      return Value();
    }
    llvm::StringRef digits = spellingAt(begin);
    unsigned radix = 10;
    if (digits.starts_with("0x") || digits.starts_with("0X")) {
      digits = digits.drop_front(2);
      radix = 16;
    }
    unsigned bits = parameter.Bits ? parameter.Bits : 64;
    llvm::APInt value(bits, digits, radix);
    if (negative)
      value = -value;
    return Value::integer(std::move(value));
  }
  if (parameter.ParamKind == meta::Parameter::Kind::Float) {
    bool negative = false;
    size_t begin = 0;
    if (begin < argument.Tokens.size() &&
        argument.Tokens[begin].Kind == TokenKind::Minus) {
      negative = true;
      ++begin;
    }
    if (begin >= argument.Tokens.size() ||
        (argument.Tokens[begin].Kind != TokenKind::Float &&
         argument.Tokens[begin].Kind != TokenKind::Integer)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(location),
                         {"macro argument expects a floating-point value"});
      return Value();
    }
    const llvm::fltSemantics *semantics = &llvm::APFloat::IEEEdouble();
    if (parameter.Bits == 16)
      semantics = &llvm::APFloat::IEEEhalf();
    else if (parameter.Bits == 32)
      semantics = &llvm::APFloat::IEEEsingle();
    else if (parameter.Bits == 80)
      semantics = &llvm::APFloat::x87DoubleExtended();
    else if (parameter.Bits == 128)
      semantics = &llvm::APFloat::IEEEquad();
    llvm::APFloat value(*semantics);
    auto status = value.convertFromString(spellingAt(begin),
                                          llvm::APFloat::rmNearestTiesToEven);
    if (!status) {
      llvm::consumeError(status.takeError());
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(location),
                         {"invalid floating-point macro argument"});
      return Value();
    }
    if (negative)
      value.changeSign();
    return Value::floating(std::move(value));
  }
  if (parameter.ParamKind == meta::Parameter::Kind::String) {
    if (argument.Tokens.empty()) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(location),
                         {"macro argument expects a string"});
      return Value();
    }
    llvm::StringRef value = spellingAt(0);
    if (value.starts_with("c\""))
      value = value.drop_front(1);
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
      value = value.drop_front().drop_back();
    return Value::text(ValueKind::String, value.str());
  }
  switch (argument.Kind) {
  case meta::Parameter::Kind::Type: {
    Value value = Value::text(ValueKind::Type, text);
    value.Fragment = argumentFragment(argument);
    return value;
  }
  case meta::Parameter::Kind::Symbol: {
    Value value = Value::text(ValueKind::Symbol, text);
    value.Fragment = argumentFragment(argument);
    return value;
  }
  case meta::Parameter::Kind::Value: {
    if (argument.Tokens.empty())
      return Value::integer(llvm::APInt(64, 0));
    bool negative = false;
    size_t begin = 0;
    if (argument.Tokens[0].Kind == TokenKind::Minus) {
      negative = true;
      begin = 1;
    }
    if (begin < argument.Tokens.size() &&
        argument.Tokens[begin].Kind == TokenKind::Integer) {
      llvm::APInt value(64, argument.Synthetic[begin].second, 10);
      if (negative)
        value = -value;
      return Value::integer(std::move(value));
    }
    if (begin < argument.Tokens.size() &&
        argument.Tokens[begin].Kind == TokenKind::Float) {
      llvm::APFloat value(llvm::APFloat::IEEEdouble());
      auto status = value.convertFromString(argument.Synthetic[begin].second,
                                            llvm::APFloat::rmNearestTiesToEven);
      if (!status) {
        llvm::consumeError(status.takeError());
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(location),
                           {"invalid floating-point macro argument"});
        return Value();
      }
      if (negative)
        value.changeSign();
      return Value::floating(std::move(value));
    }
    if (begin < argument.Tokens.size() &&
        (argument.Tokens[begin].Kind == TokenKind::String ||
         argument.Tokens[begin].Kind == TokenKind::CString)) {
      Value value = Value::text(ValueKind::String, text);
      value.Fragment = argumentFragment(argument);
      return value;
    }
    Value value = Value::text(ValueKind::Value, text);
    value.Fragment = argumentFragment(argument);
    return value;
  }
  case meta::Parameter::Kind::Code:
  case meta::Parameter::Kind::String:
  case meta::Parameter::Kind::Integer:
  case meta::Parameter::Kind::Float:
  case meta::Parameter::Kind::Handle:
  case meta::Parameter::Kind::List:
  case meta::Parameter::Kind::SSAContainer:
    break;
  }
  return Value::code(argumentFragment(argument));
}

llvm::Expected<Value> Expander::findConstant(llvm::StringRef name) {
  auto cached = ConstantCache.find(name);
  if (cached != ConstantCache.end())
    return cached->second;
  for (uint32_t i = 0; i + 4 < Tokens.size(); ++i) {
    if (!keyword(i, "const") || !at(i + 1, TokenKind::MetaName) ||
        !at(i + 2, TokenKind::Equal))
      continue;
    if (Tokens.getSpelling(TokenIndex(i + 1)).drop_front() != name)
      continue;
    uint32_t valueIndex = i + 3;
    bool negative = false;
    if (at(valueIndex, TokenKind::Minus)) {
      negative = true;
      ++valueIndex;
    }
    // Skip a leading type spelling.
    if (at(valueIndex, TokenKind::Identifier) &&
        (keyword(valueIndex, "i8") || keyword(valueIndex, "i16") ||
         keyword(valueIndex, "i32") || keyword(valueIndex, "i64") ||
         keyword(valueIndex, "i128") || keyword(valueIndex, "float") ||
         keyword(valueIndex, "double") || keyword(valueIndex, "half") ||
         keyword(valueIndex, "bfloat") || keyword(valueIndex, "str")))
      ++valueIndex;
    if (valueIndex >= Tokens.size())
      break;
    if (at(valueIndex, TokenKind::Integer)) {
      llvm::APInt value(64, spelling(valueIndex), 10);
      if (negative)
        value = -value;
      Value converted = Value::integer(std::move(value));
      ConstantCache[name] = converted;
      return converted;
    }
    if (at(valueIndex, TokenKind::Float)) {
      llvm::APFloat value(llvm::APFloat::IEEEdouble());
      auto status = value.convertFromString(spelling(valueIndex),
                                            llvm::APFloat::rmNearestTiesToEven);
      if (!status) {
        llvm::consumeError(status.takeError());
        break;
      }
      if (negative)
        value.changeSign();
      Value converted = Value::floating(std::move(value));
      ConstantCache[name] = converted;
      return converted;
    }
    if (at(valueIndex, TokenKind::String) ||
        at(valueIndex, TokenKind::CString)) {
      Value converted = Value::text(ValueKind::String, spelling(valueIndex));
      ConstantCache[name] = converted;
      return converted;
    }
    if (at(valueIndex, TokenKind::GlobalName) &&
        valueIndex + 1 < Tokens.size() &&
        at(valueIndex + 1, TokenKind::LParen)) {
      uint32_t close =
          findMatching(valueIndex + 1, TokenKind::LParen, TokenKind::RParen);
      std::string callee = spelling(valueIndex);
      llvm::SmallVector<Value, 2> arguments;
      uint32_t argumentIndex = valueIndex + 2;
      while (argumentIndex < close) {
        uint32_t argumentEnd = argumentIndex;
        while (argumentEnd < close && !at(argumentEnd, TokenKind::Comma))
          ++argumentEnd;
        std::string text;
        for (uint32_t j = argumentIndex; j < argumentEnd; ++j) {
          if (!text.empty())
            text += " ";
          text += spelling(j);
        }
        if (!text.empty()) {
          if (at(argumentIndex, TokenKind::Integer))
            arguments.push_back(
                Value::integer(llvm::APInt(64, spelling(argumentIndex), 10)));
          else
            arguments.push_back(Value::text(ValueKind::Value, text));
        }
        argumentIndex = argumentEnd + 1;
      }
      auto result = callFunction(callee, arguments, TokenIndex(valueIndex));
      if (!result)
        return result.takeError();
      ConstantCache[name] = *result;
      return *result;
    }
    break;
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unknown meta constant '$" + name.str() + "'");
}

llvm::Expected<Value> Expander::callFunction(llvm::StringRef callee,
                                             llvm::ArrayRef<Value> arguments,
                                             TokenIndex location) {
  (void)location;
  std::string name = callee.str();
  if (llvm::StringRef(name).starts_with("@"))
    name.erase(0, 1);
  if (llvm::StringRef(name).starts_with("pllvm."))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "builder intrinsic '@" + name +
            "' is not available during hygienic expansion");
  auto definition = MetaFunctions.find(name);
  if (definition == MetaFunctions.end())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta function '@" + name + "'");
  std::string key = name;
  for (const Value &argument : arguments)
    key += ":" + valueKey(argument);
  auto cached = CallCache.find(key);
  if (cached != CallCache.end())
    return cached->second;
  if (!ActiveCalls.insert(key).second)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive meta function '" + name + "'");
  meta::FunctionDefinition function;
  function.Name = name;
  function.Tokens = definition->second.Buffer.get();
  function.Parameters = definition->second.Parameters;
  function.BodyOpen = definition->second.BodyOpen;
  function.BodyClose = definition->second.BodyClose;
  function.ReturnKind = definition->second.ReturnKind;
  function.ReturnBits = definition->second.ReturnBits;
  function.QuoteTemplates = definition->second.QuoteIds;
  auto result = Engine.execute(function, arguments);
  ActiveCalls.erase(key);
  if (!result)
    return result.takeError();
  CallCache[key] = *result;
  return *result;
}

void Expander::appendSplice(const Argument &argument,
                            llvm::StringRef expansionId, unsigned spliceIndex,
                            TokenIndex invocation,
                            llvm::SmallVectorImpl<Token> &output,
                            llvm::DenseMap<uint32_t, std::string> &synthetic,
                            llvm::DenseMap<uint32_t, uint32_t> &lines,
                            uint32_t lineBase) {
  std::string suffix = expansionId.str() + "_" + std::to_string(spliceIndex);
  uint32_t argumentLineBase =
      argument.Lines.empty() ? 0 : argument.Lines.front();
  llvm::StringMap<std::string> renames;
  auto spellingOf = [&](size_t index) -> llvm::StringRef {
    for (const auto &entry : argument.Synthetic)
      if (entry.first == index)
        return entry.second;
    return llvm::StringRef();
  };
  llvm::StringSet<> definedLocals;
  llvm::StringSet<> definedLabels;
  bool inFunctionHeader = false;
  unsigned parameterDepth = 0;
  for (size_t i = 0; i < argument.Tokens.size(); ++i) {
    Token token = argument.Tokens[i];
    if (token.Kind == TokenKind::LocalName && i + 1 < argument.Tokens.size() &&
        argument.Tokens[i + 1].Kind == TokenKind::Equal)
      definedLocals.insert(spellingOf(i));
    if ((token.Kind == TokenKind::Identifier ||
         token.Kind == TokenKind::Integer) &&
        i + 1 < argument.Tokens.size() &&
        argument.Tokens[i + 1].Kind == TokenKind::Colon)
      definedLabels.insert(spellingOf(i));
    if (token.Kind == TokenKind::Identifier &&
        (spellingOf(i) == "define" || spellingOf(i) == "declare")) {
      inFunctionHeader = true;
      parameterDepth = 0;
      continue;
    }
    if (!inFunctionHeader)
      continue;
    if (token.Kind == TokenKind::LParen) {
      ++parameterDepth;
    } else if (token.Kind == TokenKind::RParen) {
      if (parameterDepth != 0)
        --parameterDepth;
    } else if (token.Kind == TokenKind::LBrace) {
      inFunctionHeader = false;
    } else if (token.Kind == TokenKind::LocalName && parameterDepth != 0) {
      definedLocals.insert(spellingOf(i));
    }
  }
  for (size_t i = 0; i < argument.Tokens.size(); ++i) {
    Token token = argument.Tokens[i];
    if (argument.Kind != meta::Parameter::Kind::Code) {
      output.push_back(token);
      lines[static_cast<uint32_t>(output.size() - 1)] = lineBase;
      synthetic[static_cast<uint32_t>(output.size() - 1)] = spellingOf(i).str();
      continue;
    }
    bool isLabel = (token.Kind == TokenKind::Identifier ||
                    token.Kind == TokenKind::Integer) &&
                   i + 1 < argument.Tokens.size() &&
                   argument.Tokens[i + 1].Kind == TokenKind::Colon;
    llvm::StringRef original = spellingOf(i);
    bool isNamedType = token.Kind == TokenKind::LocalName &&
                       original.size() > 1 &&
                       NamedTypeNames.contains(original.drop_front());
    bool renameLocal = token.Kind == TokenKind::LocalName && !isNamedType &&
                       (definedLocals.contains(original) ||
                        (original.size() > 1 &&
                         definedLabels.contains(original.drop_front())));
    if (token.Kind == TokenKind::LocalName && !renameLocal && !isNamedType &&
        !(original.size() > 1 &&
          definedLabels.contains(original.drop_front()))) {
      Diagnostics.report(
          DiagnosticID::err_macro_invalid, Tokens.getLocation(invocation),
          {"macro code fragment captures local '" + original.str() + "'"});
    }
    if (renameLocal || isLabel) {
      auto inserted = renames.try_emplace(original);
      if (inserted.second) {
        llvm::StringRef base = original;
        if (token.Kind == TokenKind::LocalName && base.starts_with("%"))
          base = base.drop_front();
        inserted.first->second = "__pllvm_macro_" + suffix + "_" + base.str();
      }
      std::string fresh = inserted.first->second;
      if (token.Kind == TokenKind::LocalName)
        fresh = "%" + fresh;
      uint32_t line = lineBase + (i < argument.Lines.size()
                                      ? argument.Lines[i] - argumentLineBase
                                      : static_cast<uint32_t>(i));
      output.push_back(token);
      synthetic[static_cast<uint32_t>(output.size() - 1)] = fresh;
      lines[static_cast<uint32_t>(output.size() - 1)] = line;
      continue;
    }
    output.push_back(token);
    uint32_t line = lineBase + (i < argument.Lines.size()
                                    ? argument.Lines[i] - argumentLineBase
                                    : static_cast<uint32_t>(i));
    lines[static_cast<uint32_t>(output.size() - 1)] = line;
    synthetic[static_cast<uint32_t>(output.size() - 1)] = original.str();
  }
}

void Expander::materializeLiteral(
    const CodeFragment &fragment, llvm::StringRef expansionId,
    bool renameLocals, TokenIndex invocation, unsigned &spliceCounter,
    llvm::StringMap<std::string> &renames,
    llvm::StringMap<std::string> &labelRenames,
    const llvm::StringMap<std::string> &typeRenames,
    llvm::SmallVectorImpl<Token> &output,
    llvm::DenseMap<uint32_t, std::string> &synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &lines, uint32_t lineBase) {
  for (size_t i = 0; i != fragment.Pieces.size(); ++i) {
    const CodeFragment::Piece &piece = fragment.Pieces[i];
    if (piece.Splice) {
      if (piece.SpliceIsCode) {
        Argument argument = fragmentArgument(*piece.Splice);
        uint32_t spliceBase =
            lineBase + piece.Line + (spliceCounter + 1) * 1000;
        appendSplice(argument, expansionId, spliceCounter++, invocation, output,
                     synthetic, lines, spliceBase);
      } else {
        Argument argument = fragmentArgument(*piece.Splice);
        for (size_t tokenIndex = 0; tokenIndex != argument.Tokens.size();
             ++tokenIndex) {
          output.push_back(argument.Tokens[tokenIndex]);
          uint32_t position = static_cast<uint32_t>(output.size() - 1);
          lines[position] = lineBase + piece.Line;
          synthetic[position] = argument.Synthetic[tokenIndex].second;
        }
      }
      continue;
    }
    Token token = piece.Tok;
    if (renameLocals &&
        (token.Kind == TokenKind::Integer || token.Kind == TokenKind::String)) {
      auto label = labelRenames.find(piece.Spelling);
      if (label != labelRenames.end()) {
        token.Kind = TokenKind::Identifier;
        output.push_back(token);
        synthetic[static_cast<uint32_t>(output.size() - 1)] = label->second;
        lines[static_cast<uint32_t>(output.size() - 1)] = lineBase + piece.Line;
        continue;
      }
    }
    if (renameLocals && token.Kind == TokenKind::LocalName) {
      auto label = labelRenames.find(piece.Spelling);
      if (label != labelRenames.end()) {
        output.push_back(token);
        synthetic[static_cast<uint32_t>(output.size() - 1)] = label->second;
        lines[static_cast<uint32_t>(output.size() - 1)] = lineBase + piece.Line;
        continue;
      }
    }
    if (renameLocals && token.Kind == TokenKind::LocalName) {
      auto typeRename = typeRenames.find(piece.Spelling);
      if (typeRename != typeRenames.end()) {
        output.push_back(token);
        synthetic[static_cast<uint32_t>(output.size() - 1)] =
            typeRename->second;
        lines[static_cast<uint32_t>(output.size() - 1)] = lineBase + piece.Line;
        continue;
      }
    }
    bool isLabel = token.Kind == TokenKind::Identifier &&
                   i + 1 < fragment.Pieces.size() &&
                   !fragment.Pieces[i + 1].Splice &&
                   fragment.Pieces[i + 1].Tok.Kind == TokenKind::Colon;
    bool isNamedType =
        token.Kind == TokenKind::LocalName && piece.Spelling.size() > 1 &&
        NamedTypeNames.contains(llvm::StringRef(piece.Spelling).drop_front());
    if (renameLocals && (token.Kind == TokenKind::LocalName || isLabel) &&
        !isNamedType) {
      llvm::StringRef original = piece.Spelling;
      auto inserted = renames.try_emplace(original);
      if (inserted.second) {
        llvm::StringRef base = original;
        if (token.Kind == TokenKind::LocalName && base.starts_with("%"))
          base = base.drop_front();
        inserted.first->second =
            "__pllvm_macro_" + expansionId.str() + "_" + base.str();
      }
      std::string fresh = inserted.first->second;
      if (token.Kind == TokenKind::LocalName)
        fresh = "%" + fresh;
      output.push_back(token);
      synthetic[static_cast<uint32_t>(output.size() - 1)] = fresh;
      lines[static_cast<uint32_t>(output.size() - 1)] = lineBase + piece.Line;
      continue;
    }
    output.push_back(token);
    synthetic[static_cast<uint32_t>(output.size() - 1)] = piece.Spelling;
    lines[static_cast<uint32_t>(output.size() - 1)] = lineBase + piece.Line;
  }
}

void Expander::materialize(const CodeFragment &fragment,
                           llvm::StringRef expansionId, TokenIndex invocation,
                           llvm::SmallVectorImpl<Token> &output,
                           llvm::DenseMap<uint32_t, std::string> &synthetic,
                           llvm::DenseMap<uint32_t, uint32_t> &lines,
                           uint32_t lineBase) {
  unsigned spliceCounter = 0;
  llvm::StringMap<std::string> renames;
  llvm::StringMap<std::string> labelRenames;
  llvm::StringMap<std::string> typeRenames;
  for (size_t i = 0; i + 2 < fragment.Pieces.size(); ++i) {
    const CodeFragment::Piece &piece = fragment.Pieces[i];
    if (piece.Splice || piece.Tok.Kind != TokenKind::LocalName ||
        fragment.Pieces[i + 1].Tok.Kind != TokenKind::Equal ||
        fragment.Pieces[i + 2].Spelling != "type")
      continue;
    llvm::StringRef spelling = piece.Spelling;
    llvm::StringRef base = spelling;
    if (base.starts_with("%"))
      base = base.drop_front();
    typeRenames[spelling] =
        ("%__pllvm_macro_" + expansionId + "_type_" + base).str();
  }
  for (size_t i = 0; i + 1 < fragment.Pieces.size(); ++i) {
    const CodeFragment::Piece &piece = fragment.Pieces[i];
    if (piece.Splice)
      continue;
    if ((piece.Tok.Kind == TokenKind::Integer ||
         piece.Tok.Kind == TokenKind::String) &&
        fragment.Pieces[i + 1].Tok.Kind == TokenKind::Colon) {
      std::string fresh =
          "__pllvm_macro_" + expansionId.str() + "_label" + std::to_string(i);
      labelRenames[piece.Spelling] = fresh;
      labelRenames["%" + piece.Spelling] = "%" + fresh;
    }
  }
  materializeLiteral(fragment, expansionId, true, invocation, spliceCounter,
                     renames, labelRenames, typeRenames, output, synthetic,
                     lines, lineBase);
}

bool Expander::codePieceContext(const CodeFragment::Piece &piece,
                                bool fallback) const {
  if (piece.TemplateId == 0)
    return fallback;
  auto found = Templates.find(piece.TemplateId);
  if (found == Templates.end())
    return fallback;
  const auto &slots =
      fallback ? found->second->BodySlots : found->second->ModuleSlots;
  if (piece.TemplateSlot >= slots.size())
    return fallback;
  return slots[piece.TemplateSlot].FunctionBodyContext;
}

SyntaxBuilder::ParsedCodeArgument Expander::buildParsedCodeArgument(
    const CodeFragment &argument, llvm::ArrayRef<Token> tokens,
    const llvm::DenseMap<uint32_t, std::string> &synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &lines, bool inFunction) {
  SyntaxBuilder builder;
  SyntaxFragment fragment;
  for (uint32_t i = 0; i != tokens.size(); ++i)
    builder.append(fragment, tokens[i], synthetics.lookup(i), lines.lookup(i));

  llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> slots;
  uint32_t cursor = 0;
  for (const CodeFragment::Piece &piece : argument.Pieces) {
    uint32_t count = 1;
    if (piece.Splice)
      count =
          static_cast<uint32_t>(fragmentArgument(*piece.Splice).Tokens.size());
    SyntaxBuilder::TemplateSlot slot;
    slot.Code = piece.SpliceIsCode && piece.Splice;
    slot.FunctionBodyContext = codePieceContext(piece, inFunction);
    slot.RawBegin = cursor;
    slot.RawEnd = cursor + count;
    slots.push_back(slot);
    cursor += count;
  }
  if (cursor != tokens.size())
    return {};

  uint64_t templateId =
      argument.Pieces.empty() ? 0 : argument.Pieces.front().TemplateId;
  bool mixedTemplates = false;
  for (const CodeFragment::Piece &piece : argument.Pieces)
    if (piece.TemplateId != templateId)
      mixedTemplates = true;
  SourceManager &sourceManager =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  SyntaxBuilder::FragmentContext context =
      inFunction ? SyntaxBuilder::FragmentContext::FunctionBody
                 : SyntaxBuilder::FragmentContext::Module;

  if (mixedTemplates) {
    llvm::SmallVector<SyntaxFragment, 0> sections;
    size_t pieceBegin = 0;
    while (pieceBegin != argument.Pieces.size()) {
      size_t pieceEnd = pieceBegin + 1;
      while (pieceEnd != argument.Pieces.size() &&
             argument.Pieces[pieceEnd].TemplateId ==
                 argument.Pieces[pieceBegin].TemplateId)
        ++pieceEnd;
      llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> sectionSlots;
      for (size_t i = pieceBegin; i != pieceEnd; ++i)
        sectionSlots.push_back(slots[i]);
      llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> sectionArgs(
          sectionSlots.size());
      for (size_t slotIndex = 0; slotIndex != sectionSlots.size();
           ++slotIndex) {
        const SyntaxBuilder::TemplateSlot &slot = sectionSlots[slotIndex];
        if (!slot.Code || slot.RawBegin == slot.RawEnd)
          continue;
        const CodeFragment::Piece &piece =
            argument.Pieces[pieceBegin + slotIndex];
        if (!piece.Splice)
          continue;
        llvm::SmallVector<Token, 0> argumentTokens;
        llvm::DenseMap<uint32_t, std::string> argumentSynthetics;
        llvm::DenseMap<uint32_t, uint32_t> argumentLines;
        for (uint32_t raw = slot.RawBegin; raw != slot.RawEnd; ++raw) {
          uint32_t index = static_cast<uint32_t>(argumentTokens.size());
          argumentTokens.push_back(fragment.Tokens[raw]);
          argumentSynthetics[index] = synthetics.lookup(raw);
          argumentLines[index] = lines.lookup(raw);
        }
        sectionArgs[slotIndex] = buildParsedCodeArgument(
            *piece.Splice, argumentTokens, argumentSynthetics, argumentLines,
            slot.FunctionBodyContext);
      }
      uint32_t rawBegin = sectionSlots.front().RawBegin;
      uint32_t rawEnd = sectionSlots.back().RawEnd;
      if (rawBegin == rawEnd) {
        pieceBegin = pieceEnd;
        continue;
      }
      SyntaxFragment section;
      uint32_t sectionTemplateId = argument.Pieces[pieceBegin].TemplateId;
      if (sectionTemplateId == 0) {
        for (uint32_t raw = rawBegin; raw != rawEnd; ++raw)
          builder.append(section, fragment.Tokens[raw], synthetics.lookup(raw),
                         lines.lookup(raw));
        SyntaxBuilder::FragmentContext sectionContext =
            sectionSlots.front().FunctionBodyContext
                ? SyntaxBuilder::FragmentContext::FunctionBody
                : SyntaxBuilder::FragmentContext::Module;
        if (!builder.buildParsedFragment(section, sourceManager,
                                         Tokens.getFileID(), Diagnostics,
                                         sectionContext))
          return {};
        for (uint32_t &raw : section.ParsedToRaw)
          if (raw != TokenIndex::InvalidIndex)
            raw += rawBegin;
      } else {
        auto found = Templates.find(sectionTemplateId);
        bool valid = found != Templates.end() &&
                     (inFunction ? found->second->BodyValid
                                 : found->second->ModuleValid);
        if (valid)
          valid = builder.buildTemplateFragment(
              section, *found->second, sectionSlots, sectionArgs,
              fragment.Tokens, synthetics, lines, sourceManager,
              Tokens.getFileID(), Diagnostics, context);
        if (!valid)
          return {};
      }
      sections.push_back(std::move(section));
      pieceBegin = pieceEnd;
    }
    std::shared_ptr<ParsedFile> parsed;
    llvm::SmallVector<uint32_t, 0> parsedToRaw;
    if (!SyntaxBuilder::concatenateParsedFragments(
            sections, inFunction, sourceManager, Tokens.getFileID(), parsed,
            parsedToRaw))
      return {};
    return {parsed, parsedToRaw};
  }

  llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> nested(slots.size());
  for (size_t slotIndex = 0; slotIndex != slots.size(); ++slotIndex) {
    if (!slots[slotIndex].Code ||
        slots[slotIndex].RawBegin == slots[slotIndex].RawEnd)
      continue;
    const CodeFragment::Piece &piece = argument.Pieces[slotIndex];
    if (!piece.Splice)
      continue;
    llvm::SmallVector<Token, 0> argumentTokens;
    llvm::DenseMap<uint32_t, std::string> argumentSynthetics;
    llvm::DenseMap<uint32_t, uint32_t> argumentLines;
    for (uint32_t raw = slots[slotIndex].RawBegin;
         raw != slots[slotIndex].RawEnd; ++raw) {
      uint32_t index = static_cast<uint32_t>(argumentTokens.size());
      argumentTokens.push_back(fragment.Tokens[raw]);
      argumentSynthetics[index] = synthetics.lookup(raw);
      argumentLines[index] = lines.lookup(raw);
    }
    nested[slotIndex] = buildParsedCodeArgument(
        *piece.Splice, argumentTokens, argumentSynthetics, argumentLines,
        slots[slotIndex].FunctionBodyContext);
  }

  if (templateId != 0) {
    auto found = Templates.find(templateId);
    bool valid =
        found != Templates.end() &&
        (inFunction ? found->second->BodyValid : found->second->ModuleValid);
    if (!valid || !builder.buildTemplateFragment(
                      fragment, *found->second, slots, nested, fragment.Tokens,
                      synthetics, lines, sourceManager, Tokens.getFileID(),
                      Diagnostics, context))
      return {};
  } else {
    if (!builder.buildParsedFragment(fragment, sourceManager,
                                     Tokens.getFileID(), Diagnostics, context))
      return {};
  }
  return {fragment.Parsed, fragment.ParsedToRaw};
}

void Expander::appendExpansion(
    const CodeFragment &fragment, const MacroDefinition &macro,
    TokenIndex invocation, bool inFunction, llvm::StringRef expansionId,
    llvm::SmallVectorImpl<Token> &output,
    llvm::DenseMap<uint32_t, std::string> &synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &lines,
    llvm::DenseMap<uint32_t, SourceLocation> &locations,
    llvm::SmallVectorImpl<MacroInsertion> &insertions,
    unsigned expansionLineBase) {
  // A quote may define symbols only through symbol splices. A literal global
  // or function definition would be an implicit capture of the invocation
  // module's symbol namespace.
  struct FlatPiece {
    Token Tok;
    std::string Spelling;
    bool Spliced = false;
  };
  llvm::SmallVector<FlatPiece, 0> flat;
  std::function<void(const CodeFragment &, bool)> flatten =
      [&](const CodeFragment &source, bool spliced) {
        for (const CodeFragment::Piece &piece : source.Pieces) {
          if (piece.Splice) {
            flatten(*piece.Splice, true);
            continue;
          }
          flat.push_back({piece.Tok, piece.Spelling, spliced});
        }
      };
  flatten(fragment, false);
  llvm::StringSet<> reported;
  bool expectFunctionName = false;
  for (size_t i = 0; i != flat.size(); ++i) {
    if (flat[i].Tok.Kind == TokenKind::Identifier &&
        (flat[i].Spelling == "define" || flat[i].Spelling == "declare")) {
      expectFunctionName = true;
      continue;
    }
    if (flat[i].Tok.Kind == TokenKind::LBrace)
      expectFunctionName = false;
    if (flat[i].Tok.Kind != TokenKind::GlobalName)
      continue;
    bool isDefinition = expectFunctionName;
    expectFunctionName = false;
    if (!isDefinition && i + 1 < flat.size() && flat[i + 1].Spelling == "=")
      isDefinition = true;
    if (!isDefinition || flat[i].Spliced ||
        llvm::StringRef(flat[i].Spelling).starts_with("@pllvm.") ||
        !reported.insert(flat[i].Spelling).second)
      continue;
    Diagnostics.report(DiagnosticID::err_macro_invalid,
                       Tokens.getLocation(invocation),
                       {"macro quote defines '" + flat[i].Spelling +
                        "' without a symbol splice"});
  }

  uint32_t lineBase = 100000000 + expansionLineBase * 10000000;
  llvm::SmallVector<Token, 0> fragmentTokens;
  llvm::DenseMap<uint32_t, std::string> fragmentSynthetic;
  llvm::DenseMap<uint32_t, uint32_t> fragmentLines;
  materialize(fragment, expansionId, invocation, fragmentTokens,
              fragmentSynthetic, fragmentLines, lineBase);

  // Make line numbers monotonic across splice boundaries so the fragment
  // parser splits instructions using the same rule as ordinary source.
  uint32_t previousLogical = ~0u;
  uint32_t nextFragmentLine = 1;
  for (uint32_t i = 0; i != fragmentTokens.size(); ++i) {
    uint32_t logical = fragmentLines.lookup(i);
    if (i == 0 || logical != previousLogical) {
      previousLogical = logical;
      ++nextFragmentLine;
    }
    fragmentLines[i] = nextFragmentLine;
  }
  SyntaxFragment syntaxFragment;
  SourceManager &sourceManager =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  FileID diagnosticFile = Tokens.getFileID();
  bool remapDiagnostics = !macro.OriginFile.empty() && !fragmentTokens.empty();
  std::string diagnosticText;
  if (remapDiagnostics) {
    uint32_t firstLiteralLine = 0;
    std::function<void(const CodeFragment &)> findFirstLiteral =
        [&](const CodeFragment &source) {
          for (const CodeFragment::Piece &piece : source.Pieces) {
            if (piece.Splice) {
              if (firstLiteralLine == 0)
                findFirstLiteral(*piece.Splice);
              continue;
            }
            if (piece.Line >= macro.DefinitionLine) {
              firstLiteralLine =
                  macro.OriginLine + (piece.Line - macro.DefinitionLine);
              return;
            }
          }
        };
    findFirstLiteral(fragment);
    uint32_t baseLine =
        firstLiteralLine == 0 ? macro.OriginLine + 1 : firstLiteralLine;
    diagnosticText.assign(baseLine > 0 ? baseLine - 1 : 0, '\n');
  }
  SyntaxBuilder builder;
  for (uint32_t i = 0; i != fragmentTokens.size(); ++i) {
    std::string spelling = fragmentSynthetic.lookup(i);
    if (remapDiagnostics) {
      if (i != 0 && fragmentLines.lookup(i) != fragmentLines.lookup(i - 1))
        diagnosticText += '\n';
      else if (i != 0)
        diagnosticText += ' ';
      fragmentTokens[i].Offset = static_cast<uint32_t>(diagnosticText.size());
      fragmentTokens[i].Length = static_cast<uint32_t>(spelling.size());
      diagnosticText += spelling;
    }
    builder.append(syntaxFragment, fragmentTokens[i], spelling,
                   fragmentLines.lookup(i));
  }
  if (remapDiagnostics)
    diagnosticFile = sourceManager.addBuffer(macro.OriginFile, diagnosticText);
  llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> templateSlots;
  uint32_t rawCursor = 0;
  for (const CodeFragment::Piece &piece : fragment.Pieces) {
    uint32_t count = 1;
    if (piece.Splice)
      count =
          static_cast<uint32_t>(fragmentArgument(*piece.Splice).Tokens.size());
    SyntaxBuilder::TemplateSlot slot;
    slot.Code = piece.SpliceIsCode && piece.Splice;
    slot.FunctionBodyContext = codePieceContext(piece, inFunction);
    slot.RawBegin = rawCursor;
    slot.RawEnd = rawCursor + count;
    templateSlots.push_back(slot);
    rawCursor += count;
  }
  SyntaxBuilder::FragmentContext context =
      inFunction ? SyntaxBuilder::FragmentContext::FunctionBody
                 : SyntaxBuilder::FragmentContext::Module;
  uint64_t templateId = 0;
  bool mixedTemplates = false;
  for (const CodeFragment::Piece &piece : fragment.Pieces) {
    if (piece.TemplateId == 0)
      continue;
    if (templateId == 0)
      templateId = piece.TemplateId;
    else if (templateId != piece.TemplateId)
      mixedTemplates = true;
  }
  bool splitTemplates = mixedTemplates;
  for (size_t i = 1; i < fragment.Pieces.size(); ++i)
    if (fragment.Pieces[i].TemplateId != fragment.Pieces[i - 1].TemplateId)
      splitTemplates = true;
  if (splitTemplates) {
    // Instantiate each contiguous template section separately and concatenate
    // them through the parser. This preserves a parsed fragment for every
    // section instead of falling back to raw token emission.
    size_t pieceBegin = 0;
    while (pieceBegin < fragment.Pieces.size()) {
      size_t pieceEnd = pieceBegin + 1;
      while (pieceEnd < fragment.Pieces.size() &&
             fragment.Pieces[pieceEnd].TemplateId ==
                 fragment.Pieces[pieceBegin].TemplateId)
        ++pieceEnd;
      uint32_t sectionRawBegin = templateSlots[pieceBegin].RawBegin;
      uint32_t sectionRawEnd = templateSlots[pieceEnd - 1].RawEnd;
      SyntaxFragment section;
      llvm::DenseMap<uint32_t, std::string> sectionSynthetics;
      llvm::DenseMap<uint32_t, uint32_t> sectionLines;
      for (uint32_t raw = sectionRawBegin; raw != sectionRawEnd; ++raw) {
        uint32_t index = static_cast<uint32_t>(section.Tokens.size());
        builder.append(section, fragmentTokens[raw],
                       fragmentSynthetic.lookup(raw),
                       fragmentLines.lookup(raw));
        sectionSynthetics[index] = fragmentSynthetic.lookup(raw);
        sectionLines[index] = fragmentLines.lookup(raw);
      }
      llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> sectionSlots;
      for (size_t pieceIndex = pieceBegin; pieceIndex != pieceEnd;
           ++pieceIndex) {
        SyntaxBuilder::TemplateSlot slot = templateSlots[pieceIndex];
        slot.RawBegin -= sectionRawBegin;
        slot.RawEnd -= sectionRawBegin;
        sectionSlots.push_back(slot);
      }
      llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> sectionArgs(
          sectionSlots.size());
      for (size_t slotIndex = 0; slotIndex != sectionSlots.size();
           ++slotIndex) {
        const SyntaxBuilder::TemplateSlot &slot = sectionSlots[slotIndex];
        if (!slot.Code || slot.RawBegin == slot.RawEnd)
          continue;
        const CodeFragment::Piece &piece =
            fragment.Pieces[pieceBegin + slotIndex];
        if (!piece.Splice)
          continue;
        llvm::SmallVector<Token, 0> argumentTokens;
        llvm::DenseMap<uint32_t, std::string> argumentSynthetics;
        llvm::DenseMap<uint32_t, uint32_t> argumentLines;
        for (uint32_t raw = slot.RawBegin; raw != slot.RawEnd; ++raw) {
          uint32_t index = static_cast<uint32_t>(argumentTokens.size());
          argumentTokens.push_back(section.Tokens[raw]);
          argumentSynthetics[index] = sectionSynthetics.lookup(raw);
          argumentLines[index] = sectionLines.lookup(raw);
        }
        sectionArgs[slotIndex] = buildParsedCodeArgument(
            *piece.Splice, argumentTokens, argumentSynthetics, argumentLines,
            slot.FunctionBodyContext);
      }
      uint32_t sectionTemplateId = fragment.Pieces[pieceBegin].TemplateId;
      bool sectionValid = false;
      if (sectionTemplateId == 0) {
        if (!section.Tokens.empty()) {
          SyntaxBuilder::FragmentContext sectionContext =
              sectionSlots.front().FunctionBodyContext
                  ? SyntaxBuilder::FragmentContext::FunctionBody
                  : SyntaxBuilder::FragmentContext::Module;
          sectionValid = builder.buildParsedFragment(
              section, sourceManager, diagnosticFile, Diagnostics,
              sectionContext);
        }
      } else {
        auto found = Templates.find(sectionTemplateId);
        sectionValid = found != Templates.end() &&
                       (inFunction ? found->second->BodyValid
                                   : found->second->ModuleValid);
        if (sectionValid)
          sectionValid = builder.buildTemplateFragment(
              section, *found->second, sectionSlots, sectionArgs,
              section.Tokens, sectionSynthetics, sectionLines, sourceManager,
              diagnosticFile, Diagnostics, context);
        if (!sectionValid)
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(invocation),
                             {"cannot instantiate quote template"});
      }
      uint32_t outputStart = static_cast<uint32_t>(output.size());
      for (uint32_t i = 0; i != section.Tokens.size(); ++i) {
        output.push_back(section.Tokens[i]);
        uint32_t position = static_cast<uint32_t>(output.size() - 1);
        lines[position] = section.Lines.lookup(i);
        synthetic[position] = section.Spellings[i];
        if (diagnosticFile != Tokens.getFileID())
          locations[position] = sourceManager.getLocation(
              diagnosticFile, section.Tokens[i].Offset);
      }
      if (sectionValid && section.Parsed) {
        MacroInsertion insertion;
        insertion.TokenStart = outputStart;
        insertion.TokenEnd = static_cast<uint32_t>(output.size() - 1);
        insertion.FunctionBody = inFunction;
        insertion.Parsed = section.Parsed;
        insertion.ParsedToFinal.assign(section.Parsed->Tokens.size(),
                                       TokenIndex::InvalidIndex);
        for (uint32_t index = 0; index != section.Parsed->Tokens.size();
             ++index) {
          if (index >= section.ParsedToRaw.size())
            break;
          uint32_t raw = section.ParsedToRaw[index];
          if (raw == TokenIndex::InvalidIndex || raw >= section.Tokens.size())
            continue;
          insertion.ParsedToFinal[index] = outputStart + raw;
        }
        insertions.push_back(std::move(insertion));
      }
      pieceBegin = pieceEnd;
    }
    return;
  }
  auto templateIt = Templates.find(templateId);
  bool templateValid = rawCursor == fragmentTokens.size() && templateId != 0 &&
                       !mixedTemplates && templateIt != Templates.end() &&
                       (inFunction ? templateIt->second->BodyValid
                                   : templateIt->second->ModuleValid);
  llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> codeArguments(
      templateSlots.size());
  for (size_t slotIndex = 0; slotIndex != templateSlots.size(); ++slotIndex) {
    const SyntaxBuilder::TemplateSlot &slot = templateSlots[slotIndex];
    if (!slot.Code || slot.RawBegin == slot.RawEnd)
      continue;
    const CodeFragment::Piece &piece = fragment.Pieces[slotIndex];
    if (!piece.Splice)
      continue;
    llvm::SmallVector<Token, 0> argumentTokens;
    llvm::DenseMap<uint32_t, std::string> argumentSynthetics;
    llvm::DenseMap<uint32_t, uint32_t> argumentLines;
    for (uint32_t raw = slot.RawBegin; raw != slot.RawEnd; ++raw) {
      uint32_t index = static_cast<uint32_t>(argumentTokens.size());
      argumentTokens.push_back(fragmentTokens[raw]);
      argumentSynthetics[index] = fragmentSynthetic.lookup(raw);
      argumentLines[index] = fragmentLines.lookup(raw);
    }
    codeArguments[slotIndex] = buildParsedCodeArgument(
        *piece.Splice, argumentTokens, argumentSynthetics, argumentLines,
        slot.FunctionBodyContext);
  }
  if (templateId != 0) {
    if (templateValid)
      templateValid = builder.buildTemplateFragment(
          syntaxFragment, *templateIt->second, templateSlots, codeArguments,
          fragmentTokens, fragmentSynthetic, fragmentLines, sourceManager,
          diagnosticFile, Diagnostics, context);
    if (!templateValid || !syntaxFragment.Parsed) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(invocation),
                         {"cannot instantiate quote template"});
      for (uint32_t i = 0; i != syntaxFragment.Tokens.size(); ++i) {
        output.push_back(syntaxFragment.Tokens[i]);
        uint32_t position = static_cast<uint32_t>(output.size() - 1);
        lines[position] = syntaxFragment.Lines.lookup(i);
        synthetic[position] = syntaxFragment.Spellings[i];
        if (diagnosticFile != Tokens.getFileID())
          locations[position] = sourceManager.getLocation(
              diagnosticFile, syntaxFragment.Tokens[i].Offset);
      }
      return;
    }
  } else {
    // A macro may return a source-level code argument directly rather than a
    // quote. Such fragments have no template; parse the source argument once.
    if (fragmentTokens.empty())
      return;
    if (!builder.buildParsedFragment(syntaxFragment, sourceManager,
                                     diagnosticFile, Diagnostics, context)) {
      for (uint32_t i = 0; i != syntaxFragment.Tokens.size(); ++i) {
        output.push_back(syntaxFragment.Tokens[i]);
        uint32_t position = static_cast<uint32_t>(output.size() - 1);
        lines[position] = syntaxFragment.Lines.lookup(i);
        synthetic[position] = syntaxFragment.Spellings[i];
        if (diagnosticFile != Tokens.getFileID())
          locations[position] = sourceManager.getLocation(
              diagnosticFile, syntaxFragment.Tokens[i].Offset);
      }
      return;
    }
  }
  if (syntaxFragment.Parsed && syntaxFragment.ParsedToRaw.size() ==
                                   syntaxFragment.Parsed->Tokens.size()) {
    const TokenizedBuffer &parsedTokens = syntaxFragment.Parsed->Tokens;
    MacroInsertion insertion;
    insertion.Parsed = syntaxFragment.Parsed;
    insertion.FunctionBody = syntaxFragment.ParsedAsFunctionBody;
    insertion.ParsedToFinal.assign(parsedTokens.size(),
                                   TokenIndex::InvalidIndex);
    uint32_t begin = 0;
    uint32_t end = static_cast<uint32_t>(parsedTokens.size());
    if (syntaxFragment.ParsedAsFunctionBody) {
      begin = end;
      uint32_t last = 0;
      for (uint32_t index = 0; index != parsedTokens.size(); ++index) {
        if (index >= syntaxFragment.ParsedToRaw.size() ||
            syntaxFragment.ParsedToRaw[index] == TokenIndex::InvalidIndex)
          continue;
        if (begin == end)
          begin = index;
        last = index;
      }
      end = begin == parsedTokens.size() ? begin : last + 1;
    }
    insertion.TokenStart = static_cast<uint32_t>(output.size());
    for (uint32_t index = begin; index < end; ++index) {
      if (index >= syntaxFragment.ParsedToRaw.size())
        continue;
      uint32_t rawIndex = syntaxFragment.ParsedToRaw[index];
      if (rawIndex == TokenIndex::InvalidIndex ||
          rawIndex >= syntaxFragment.Tokens.size())
        continue;
      Token token = syntaxFragment.Tokens[rawIndex];
      token.Kind = parsedTokens.getToken(TokenIndex(index)).Kind;
      output.push_back(token);
      uint32_t position = static_cast<uint32_t>(output.size() - 1);
      lines[position] = syntaxFragment.Lines.lookup(rawIndex);
      synthetic[position] = parsedTokens.getSpelling(TokenIndex(index)).str();
      if (diagnosticFile != Tokens.getFileID())
        locations[position] =
            sourceManager.getLocation(diagnosticFile, token.Offset);
      insertion.ParsedToFinal[index] = position;
    }
    if (output.size() > insertion.TokenStart) {
      insertion.TokenEnd = static_cast<uint32_t>(output.size() - 1);
      insertions.push_back(std::move(insertion));
    }
    return;
  }
  for (uint32_t i = 0; i != syntaxFragment.Tokens.size(); ++i) {
    output.push_back(syntaxFragment.Tokens[i]);
    uint32_t position = static_cast<uint32_t>(output.size() - 1);
    lines[position] = syntaxFragment.Lines.lookup(i);
    synthetic[position] = i < syntaxFragment.Spellings.size()
                              ? syntaxFragment.Spellings[i]
                              : std::string();
    if (diagnosticFile != Tokens.getFileID())
      locations[position] = sourceManager.getLocation(
          diagnosticFile, syntaxFragment.Tokens[i].Offset);
  }
}

std::string Expander::remapMacroError(const MacroDefinition &macro,
                                      llvm::StringRef message) const {
  if (macro.OriginFile.empty())
    return message.str();
  size_t marker = message.find(" at line ");
  if (marker == llvm::StringRef::npos)
    return message.str();
  llvm::StringRef suffix = message.drop_front(marker + 9);
  size_t colon = suffix.find(':');
  if (colon == llvm::StringRef::npos)
    return message.str();
  uint64_t line = 0;
  if (suffix.take_front(colon).getAsInteger(10, line))
    return message.str();
  uint64_t mapped =
      macro.OriginLine +
      (line >= macro.DefinitionLine ? line - macro.DefinitionLine : 0);
  return (message.take_front(marker) + " at " + macro.OriginFile + ":" +
          llvm::Twine(mapped) + suffix.drop_front(colon))
      .str();
}

ExpandedTokens Expander::run() {
  collectDefinitions();
  for (uint32_t i = 0; i < Tokens.size(); ++i) {
    if (Removed[i] || at(i, TokenKind::Eof) ||
        Tokens.hasSyntheticSpelling(TokenIndex(i)))
      continue;
    if (!at(i, TokenKind::LocalName))
      continue;
    llvm::StringRef name = Tokens.getSpelling(TokenIndex(i));
    if (name.starts_with("%__pllvm_"))
      Diagnostics.report(DiagnosticID::err_reserved_symbol,
                         Tokens.getLocation(TokenIndex(i)), {name.str()});
  }
  llvm::SmallVector<Token, 0> output;
  llvm::DenseMap<uint32_t, std::string> synthetic;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  llvm::DenseMap<uint32_t, SourceLocation> locations;
  llvm::SmallVector<MacroInsertion, 0> insertions;
  llvm::SmallVector<uint32_t, 0> oldToNew(Tokens.size(),
                                          TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> oldToNewEnd(Tokens.size(),
                                             TokenIndex::InvalidIndex);
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 0> emptyExpansions;
  unsigned expansionLineBase = 0;
  for (uint32_t i = 0; i < Tokens.size(); ++i) {
    if (Removed[i] || at(i, TokenKind::Eof))
      continue;
    if (at(i, TokenKind::GlobalName) && i + 1 < Tokens.size() &&
        at(i + 1, TokenKind::Exclaim)) {
      std::string name = spelling(i).substr(1);
      auto macro = Macros.find(name);
      if (macro != Macros.end()) {
        uint32_t end = i;
        llvm::SmallVector<Argument, 0> arguments;
        if (!parseInvocation(i, end, macro->second.Parameters, arguments)) {
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(TokenIndex(i)),
                             {"expected '(' after '!'"});
          continue;
        }
        if (arguments.size() != macro->second.Parameters.size()) {
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(TokenIndex(i)),
                             {"macro '" + name + "' expects " +
                              std::to_string(macro->second.Parameters.size()) +
                              " arguments, got " +
                              std::to_string(arguments.size())});
          i = end;
          continue;
        }
        bool kindMismatch = false;
        for (size_t p = 0; p != arguments.size(); ++p) {
          if (arguments[p].Kind != macro->second.Parameters[p].ParamKind) {
            Diagnostics.report(DiagnosticID::err_macro_invalid,
                               Tokens.getLocation(TokenIndex(i)),
                               {"macro splice kind mismatch for '$" +
                                macro->second.Parameters[p].Name + "'"});
            kindMismatch = true;
            break;
          }
        }
        if (kindMismatch) {
          i = end;
          continue;
        }
        llvm::SmallVector<Value, 4> values;
        for (size_t p = 0; p != arguments.size(); ++p)
          values.push_back(argumentValue(
              arguments[p], macro->second.Parameters[p], TokenIndex(i)));
        if (Diagnostics.hasErrors()) {
          i = end;
          continue;
        }
        meta::FunctionDefinition function;
        function.Name = name;
        function.Tokens = macro->second.Buffer.get();
        function.Parameters = macro->second.Parameters;
        function.BodyOpen = macro->second.BodyOpen;
        function.BodyClose = macro->second.BodyClose;
        function.ReturnKind = ValueKind::Code;
        function.QuoteTemplates = macro->second.QuoteIds;
        function.AccumulateQuoteStatements = true;
        MacroExecutionCount.fetch_add(1);
        auto result = Engine.execute(function, values);
        if (!result) {
          std::string errorMessage = remapMacroError(
              macro->second, llvm::toString(result.takeError()));
          DiagnosticBuilder builder = Diagnostics.report(
              DiagnosticID::err_macro_invalid,
              Tokens.getLocation(TokenIndex(i)), {errorMessage});
          if (!macro->second.Origin.empty())
            builder.addNote(Tokens.getLocation(TokenIndex(i)),
                            "macro defined in " + macro->second.Origin);
          i = end;
          continue;
        }
        if (result->Kind != ValueKind::Code || !result->Fragment) {
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(TokenIndex(i)),
                             {"macro '" + name + "' did not produce code"});
          i = end;
          continue;
        }
        DidExpand = true;
        uint32_t expansionStart = static_cast<uint32_t>(output.size());
        appendExpansion(*result->Fragment, macro->second, TokenIndex(i),
                        isInsideFunction(i), std::to_string(++ExpansionCounter),
                        output, synthetic, lines, locations, insertions,
                        expansionLineBase++);
        uint32_t expansionEnd = output.empty()
                                    ? expansionStart
                                    : static_cast<uint32_t>(output.size() - 1);
        if (output.size() == expansionStart)
          emptyExpansions.push_back({i, end});
        for (uint32_t old = i; old <= end && old < oldToNew.size(); ++old) {
          oldToNew[old] = expansionStart;
          oldToNewEnd[old] = expansionEnd;
        }
        i = end;
        continue;
      }
    }
    output.push_back(Tokens.getToken(TokenIndex(i)));
    uint32_t position = static_cast<uint32_t>(output.size() - 1);
    oldToNew[i] = position;
    oldToNewEnd[i] = position;
    lines[position] = Tokens.getLine(TokenIndex(i));
    synthetic[position] = spelling(i);
    if (Tokens.hasSyntheticLocation(TokenIndex(i)))
      locations[position] = Tokens.getLocation(TokenIndex(i));
  }
  if (expansionLineBase != 0) {
    uint32_t previousLogical = ~0u;
    uint32_t nextLine = 1;
    for (uint32_t i = 0; i < output.size(); ++i) {
      auto it = lines.find(i);
      uint32_t logical =
          it != lines.end() ? it->second : Tokens.getLine(TokenIndex(i));
      if (i == 0 || logical != previousLogical) {
        previousLogical = logical;
        ++nextLine;
      }
      lines[i] = nextLine;
    }
  }
  for (const MacroInsertion &inherited : Inherited) {
    if (inherited.TokenStart >= oldToNew.size() ||
        inherited.TokenEnd >= oldToNew.size())
      continue;
    // An empty nested expansion removes the placeholder that the enclosing
    // parsed fragment referred to. Fall back to token parsing for that
    // fragment instead of producing an invalid tree span.
    bool containsEmptyExpansion = false;
    for (const auto &empty : emptyExpansions)
      if (empty.first >= inherited.TokenStart &&
          empty.second <= inherited.TokenEnd) {
        containsEmptyExpansion = true;
        break;
      }
    if (containsEmptyExpansion)
      continue;
    uint32_t remappedStart = oldToNew[inherited.TokenStart];
    uint32_t remappedEnd = oldToNewEnd[inherited.TokenEnd];
    if (remappedStart == TokenIndex::InvalidIndex ||
        remappedEnd == TokenIndex::InvalidIndex)
      continue;
    MacroInsertion copy = inherited;
    copy.TokenStart = remappedStart;
    copy.TokenEnd = remappedEnd;
    for (uint32_t &final : copy.ParsedToFinal) {
      if (final == TokenIndex::InvalidIndex || final >= oldToNew.size())
        continue;
      uint32_t mapped = oldToNew[final];
      if (mapped != TokenIndex::InvalidIndex)
        final = mapped;
    }
    insertions.push_back(std::move(copy));
  }
  output.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size()),
            0});
  return ExpandedTokens{
      TokenizedBuffer(const_cast<SourceManager &>(Tokens.getSourceManager()),
                      Tokens.getFileID(), std::move(output),
                      std::move(synthetic), std::move(lines),
                      std::move(locations)),
      std::move(insertions)};
}

llvm::Expected<Value> ExpansionRuntime::findConstant(llvm::StringRef name) {
  return ExpanderRef.findConstant(name);
}

llvm::Expected<Value> ExpansionRuntime::call(llvm::StringRef callee,
                                             llvm::ArrayRef<Value> arguments,
                                             TokenIndex location) {
  return ExpanderRef.callFunction(callee, arguments, location);
}

llvm::Expected<Value> ExpansionRuntime::resolveType(llvm::StringRef spelling,
                                                    TokenIndex location) {
  (void)location;
  return Value::text(ValueKind::Type, spelling.str());
}

} // namespace

uint64_t macroJITCallCount() { return MacroExecutionCount.load(); }
void resetMacroJITCallCount() { MacroExecutionCount.store(0); }

ExpandedTokens expandHygienicMacros(const TokenizedBuffer &tokens,
                                    DiagnosticEngine &diagnostics,
                                    llvm::ArrayRef<MacroOrigin> origins) {
  llvm::StringMap<MacroDefinition> macros;
  llvm::StringMap<MetaDefinition> metaFunctions;
  TokenizedBuffer current = tokens;
  std::optional<ExpandedTokens> last;
  llvm::SmallVector<MacroInsertion, 0> inherited;
  for (unsigned pass = 0; pass != 256; ++pass) {
    Expander expander(current, diagnostics, macros, metaFunctions, origins,
                      inherited);
    ExpandedTokens next = expander.run();
    if (!expander.didExpand()) {
      if (last && last->Tokens.size() == next.Tokens.size())
        return std::move(*last);
      return next;
    }
    inherited = next.Insertions;
    last = std::move(next);
    current = last->Tokens;
  }
  diagnostics.report(DiagnosticID::err_macro_invalid,
                     tokens.getLocation(TokenIndex(0)),
                     {"macro expansion exceeds 256 passes"});
  return ExpandedTokens{std::move(current), {}};
}

} // namespace pllvm
