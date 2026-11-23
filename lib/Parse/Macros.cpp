// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"

#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/SyntaxBuilder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/Support/TargetSelect.h"

#include <atomic>
#include <string>

namespace pllvm {

namespace {

enum class MacroValueKind { Code, Type, Symbol, Value };

struct MacroParameter {
  std::string Name;
  MacroValueKind Kind = MacroValueKind::Code;
};

struct MacroDefinition {
  std::string Name;
  uint64_t JitId = 0;
  llvm::SmallVector<MacroParameter, 0> Parameters;
  llvm::SmallVector<Token, 0> Body;
  llvm::SmallVector<uint32_t, 0> Lines;
  llvm::SmallVector<std::pair<uint32_t, std::string>, 0> Synthetic;
};

struct Argument {
  MacroValueKind Kind = MacroValueKind::Code;
  llvm::SmallVector<Token, 0> Tokens;
  llvm::SmallVector<std::pair<uint32_t, std::string>, 0> Synthetic;
  llvm::SmallVector<uint32_t, 0> Lines;
};

struct MacroFragmentStore {
  std::atomic<uint64_t> Next{1};
  llvm::DenseMap<uint64_t, SyntaxFragment> Fragments;

  uint64_t add(SyntaxFragment fragment) {
    uint64_t id = Next.fetch_add(1);
    Fragments[id] = std::move(fragment);
    return id;
  }

  SyntaxFragment take(uint64_t id) {
    SyntaxFragment fragment;
    auto it = Fragments.find(id);
    if (it != Fragments.end()) {
      fragment = std::move(it->second);
      Fragments.erase(it);
    }
    return fragment;
  }
};

MacroFragmentStore &fragmentStore() {
  static MacroFragmentStore store;
  return store;
}

thread_local void *ActiveExpander = nullptr;
std::atomic<uint64_t> MacroJITCallCount{0};

uint64_t pllvmMacroApply(uint64_t macroId);

class MacroJIT {
public:
  MacroJIT() {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    auto jitOrErr = llvm::orc::LLJITBuilder().create();
    if (!jitOrErr) {
      llvm::consumeError(jitOrErr.takeError());
      return;
    }
    Jit = std::move(*jitOrErr);
    llvm::orc::ExecutionSession &session = Jit->getExecutionSession();
    llvm::orc::SymbolMap symbols;
    auto address = llvm::orc::ExecutorAddr::fromPtr(&pllvmMacroApply);
    symbols[session.intern("pllvm_macro_apply")] = {
        address, llvm::JITSymbolFlags::Exported};
    if (llvm::Error error = Jit->getMainJITDylib().define(
            llvm::orc::absoluteSymbols(std::move(symbols)))) {
      llvm::consumeError(std::move(error));
      Jit.reset();
    }
  }

  uint64_t (*compile(uint64_t macroId))(uint64_t) {
    if (!Jit)
      return nullptr;
    auto context = std::make_unique<llvm::LLVMContext>();
    auto module = std::make_unique<llvm::Module>("pllvm_macro", *context);
    llvm::FunctionType *type =
        llvm::FunctionType::get(llvm::Type::getInt64Ty(*context),
                                {llvm::Type::getInt64Ty(*context)}, false);
    std::string name = "__pllvm_macro_" + std::to_string(macroId);
    llvm::Function *function = llvm::Function::Create(
        type, llvm::Function::ExternalLinkage, name, module.get());
    llvm::BasicBlock *block =
        llvm::BasicBlock::Create(*context, "entry", function);
    llvm::IRBuilder<> builder(block);
    llvm::Function *apply =
        llvm::Function::Create(type, llvm::Function::ExternalLinkage,
                               "pllvm_macro_apply", module.get());
    llvm::Value *id = llvm::ConstantInt::get(type->getParamType(0), macroId);
    builder.CreateRet(builder.CreateCall(apply, {id}));
    auto moduleOrErr = Jit->addIRModule(
        llvm::orc::ThreadSafeModule(std::move(module), std::move(context)));
    if (moduleOrErr) {
      llvm::consumeError(std::move(moduleOrErr));
      return nullptr;
    }
    auto address = Jit->lookup(name);
    if (!address) {
      llvm::consumeError(address.takeError());
      return nullptr;
    }
    return address->toPtr<uint64_t (*)(uint64_t)>();
  }

private:
  std::unique_ptr<llvm::orc::LLJIT> Jit;
};

class Expander {
public:
  Expander(const TokenizedBuffer &tokens, DiagnosticEngine &diagnostics)
      : Tokens(tokens), Diagnostics(diagnostics) {}

  ExpandedTokens run();
  bool didExpand() const { return DidExpand; }
  uint64_t applyJIT(uint64_t macroId);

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
  void copyToken(uint32_t index, llvm::SmallVectorImpl<Token> &output,
                 llvm::DenseMap<uint32_t, std::string> &synthetic,
                 llvm::DenseMap<uint32_t, uint32_t> &lines,
                 const llvm::SmallVectorImpl<std::pair<uint32_t, std::string>>
                     *sourceSynthetic) const;
  void addSynthetic(llvm::SmallVectorImpl<Token> &output,
                    llvm::DenseMap<uint32_t, std::string> &synthetic,
                    llvm::DenseMap<uint32_t, uint32_t> &lines, Token token,
                    llvm::StringRef text, uint32_t line);
  bool parseInvocation(uint32_t start, uint32_t &end,
                       llvm::SmallVector<Argument, 0> &arguments) const;
  bool isInsideFunction(uint32_t index) const;
  void expandBody(const MacroDefinition &macro,
                  llvm::ArrayRef<Argument> arguments,
                  llvm::SmallVectorImpl<Token> &output,
                  llvm::DenseMap<uint32_t, std::string> &synthetic,
                  llvm::DenseMap<uint32_t, uint32_t> &lines, uint32_t lineBase);
  void appendSplice(const Argument &argument, llvm::StringRef expansionId,
                    unsigned spliceIndex, llvm::SmallVectorImpl<Token> &output,
                    llvm::DenseMap<uint32_t, std::string> &synthetic,
                    llvm::DenseMap<uint32_t, uint32_t> &lines,
                    uint32_t lineBase);

  const TokenizedBuffer &Tokens;
  DiagnosticEngine &Diagnostics;
  llvm::StringMap<MacroDefinition> Macros;
  llvm::StringSet<> NamedTypeNames;
  llvm::DenseMap<uint64_t, std::string> MacroNames;
  llvm::DenseMap<uint64_t, uint64_t (*)(uint64_t)> MacroJitFunctions;
  llvm::SmallVector<Argument, 0> PendingArguments;
  bool PendingInFunction = false;
  MacroJIT Jit;
  llvm::SmallVector<bool, 0> Removed;
  unsigned ExpansionCounter = 0;
  uint64_t NextJitId = 1;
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

void Expander::collectDefinitions() {
  Removed.assign(Tokens.size(), false);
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
    MacroDefinition macro;
    macro.Name = spelling(nameIndex).substr(1);
    llvm::StringSet<> macroParameterNames;
    uint32_t cursor = nameIndex + 1;
    if (at(cursor, TokenKind::LParen)) {
      uint32_t close =
          findMatching(cursor, TokenKind::LParen, TokenKind::RParen);
      uint32_t parameterStart = cursor + 1;
      unsigned depth = 0;
      for (uint32_t j = parameterStart; j <= close; ++j) {
        TokenKind kind = Tokens.getToken(TokenIndex(j)).Kind;
        if (kind == TokenKind::LParen || kind == TokenKind::LBracket ||
            kind == TokenKind::Less || kind == TokenKind::LBrace)
          ++depth;
        else if (kind == TokenKind::RParen || kind == TokenKind::RBracket ||
                 kind == TokenKind::Greater || kind == TokenKind::RBrace) {
          if (depth != 0)
            --depth;
        }
        if ((kind == TokenKind::Comma && depth == 0) || j == close) {
          uint32_t end = kind == TokenKind::Comma ? j : j;
          if (end > parameterStart) {
            MacroParameter parameter;
            if (at(parameterStart, TokenKind::MetaName))
              parameter.Name = spelling(parameterStart).substr(1);
            for (uint32_t k = parameterStart; k < end; ++k) {
              if (keyword(k, "type"))
                parameter.Kind = MacroValueKind::Type;
              else if (keyword(k, "symbol"))
                parameter.Kind = MacroValueKind::Symbol;
              else if (keyword(k, "value"))
                parameter.Kind = MacroValueKind::Value;
              else if (keyword(k, "code"))
                parameter.Kind = MacroValueKind::Code;
            }
            if (!parameter.Name.empty()) {
              if (!macroParameterNames.insert(parameter.Name).second) {
                Diagnostics.report(
                    DiagnosticID::err_duplicate_definition,
                    Tokens.getLocation(TokenIndex(parameterStart)),
                    {parameter.Name});
              } else {
                macro.Parameters.push_back(std::move(parameter));
              }
            }
          }
          parameterStart = j + 1;
        }
      }
      cursor = close + 1;
    }
    bool invalidReturn = false;
    if (at(cursor, TokenKind::Arrow)) {
      ++cursor;
      if (!keyword(cursor, "code")) {
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(TokenIndex(cursor)),
                           {"a hygienic macro must return 'code'"});
        invalidReturn = true;
      }
    }
    while (cursor < Tokens.size() && !at(cursor, TokenKind::LBrace))
      ++cursor;
    if (cursor >= Tokens.size())
      continue;
    uint32_t close = findMatching(cursor, TokenKind::LBrace, TokenKind::RBrace);
    uint32_t bodyStart = cursor + 1;
    uint32_t bodyEnd = close;
    // Strip a leading `quote { ... }` wrapper.
    if (bodyStart < bodyEnd && keyword(bodyStart, "quote") &&
        at(bodyStart + 1, TokenKind::LBrace)) {
      uint32_t quoteClose =
          findMatching(bodyStart + 1, TokenKind::LBrace, TokenKind::RBrace);
      if (quoteClose == bodyEnd - 1) {
        bodyStart += 2;
        bodyEnd = quoteClose;
      }
    }
    for (uint32_t j = bodyStart; j < bodyEnd; ++j) {
      Token token = Tokens.getToken(TokenIndex(j));
      macro.Body.push_back(token);
      macro.Lines.push_back(Tokens.getLine(TokenIndex(j)));
      if (Tokens.hasSyntheticSpelling(TokenIndex(j)))
        macro.Synthetic.push_back(
            {static_cast<uint32_t>(macro.Body.size() - 1), spelling(j)});
    }
    for (uint32_t j = i; j <= close; ++j)
      Removed[j] = true;
    if (invalidReturn) {
      i = close;
      continue;
    }
    if (Macros.count(macro.Name)) {
      Diagnostics.report(DiagnosticID::err_duplicate_definition,
                         Tokens.getLocation(TokenIndex(nameIndex)),
                         {macro.Name});
      i = close;
      continue;
    }
    macro.JitId = NextJitId++;
    MacroNames[macro.JitId] = macro.Name;
    Macros[macro.Name] = std::move(macro);
    i = close;
  }
}

void Expander::copyToken(
    uint32_t index, llvm::SmallVectorImpl<Token> &output,
    llvm::DenseMap<uint32_t, std::string> &synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &lines,
    const llvm::SmallVectorImpl<std::pair<uint32_t, std::string>>
        *sourceSynthetic) const {
  output.push_back(Tokens.getToken(TokenIndex(index)));
  lines[static_cast<uint32_t>(output.size() - 1)] =
      Tokens.getLine(TokenIndex(index));
  if (sourceSynthetic) {
    for (const auto &entry : *sourceSynthetic)
      if (entry.first == index)
        synthetic[static_cast<uint32_t>(output.size() - 1)] = entry.second;
  } else if (Tokens.hasSyntheticSpelling(TokenIndex(index))) {
    synthetic[static_cast<uint32_t>(output.size() - 1)] = spelling(index);
  }
}

void Expander::addSynthetic(llvm::SmallVectorImpl<Token> &output,
                            llvm::DenseMap<uint32_t, std::string> &synthetic,
                            llvm::DenseMap<uint32_t, uint32_t> &lines,
                            Token token, llvm::StringRef text, uint32_t line) {
  output.push_back(token);
  synthetic[static_cast<uint32_t>(output.size() - 1)] = text.str();
  lines[static_cast<uint32_t>(output.size() - 1)] = line;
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
    uint32_t start, uint32_t &end,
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
    if (begin + 1 < argumentEnd && at(begin, TokenKind::Identifier)) {
      std::string kind = spelling(begin);
      if (kind == "type")
        argument.Kind = MacroValueKind::Type;
      else if (kind == "symbol")
        argument.Kind = MacroValueKind::Symbol;
      else if (kind == "value")
        argument.Kind = MacroValueKind::Value;
      if (kind == "type" || kind == "symbol" || kind == "value")
        ++begin;
    }
    // A code fragment argument is enclosed in braces; splice its contents.
    bool hadBraces = false;
    if (argument.Kind == MacroValueKind::Code && begin < argumentEnd &&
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
    for (uint32_t j = begin; j < argumentEnd; ++j) {
      argument.Tokens.push_back(Tokens.getToken(TokenIndex(j)));
      argument.Lines.push_back(Tokens.getLine(TokenIndex(j)));
      if (Tokens.hasSyntheticSpelling(TokenIndex(j)))
        argument.Synthetic.push_back(
            {static_cast<uint32_t>(argument.Tokens.size() - 1), spelling(j)});
    }
    arguments.push_back(std::move(argument));
    argumentStart = i + 1;
  }
  return true;
}

uint64_t Expander::applyJIT(uint64_t macroId) {
  auto name = MacroNames.find(macroId);
  if (name == MacroNames.end())
    return 0;
  auto macro = Macros.find(name->second);
  if (macro == Macros.end())
    return 0;
  llvm::SmallVector<Token, 0> output;
  llvm::DenseMap<uint32_t, std::string> synthetic;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  expandBody(macro->second, PendingArguments, output, synthetic, lines,
             100000000 + (++ExpansionCounter) * 10000000);
  SyntaxBuilder builder;
  SyntaxFragment fragment;
  for (uint32_t i = 0; i != output.size(); ++i) {
    std::string spelling;
    auto syntheticIt = synthetic.find(i);
    if (syntheticIt != synthetic.end())
      spelling = syntheticIt->second;
    else {
      const Token &token = output[i];
      spelling = Tokens.getSourceManager()
                     .getBuffer(Tokens.getFileID())
                     .substr(token.Offset, token.Length)
                     .str();
    }
    builder.append(fragment, output[i], spelling, lines.lookup(i));
  }
  SyntaxBuilder parser;
  SourceManager &sourceManager =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  DiagnosticEngine probe(sourceManager);
  if (!parser.parse(fragment, sourceManager, Tokens.getFileID(), probe,
                    PendingInFunction)) {
    fragment.Parsed.reset();
    parser.parse(fragment, sourceManager, Tokens.getFileID(), Diagnostics,
                 true);
  }
  return fragmentStore().add(std::move(fragment));
}

void Expander::appendSplice(const Argument &argument,
                            llvm::StringRef expansionId, unsigned spliceIndex,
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
    const Token &token = argument.Tokens[index];
    return Tokens.getSourceManager()
        .getBuffer(Tokens.getFileID())
        .substr(token.Offset, token.Length);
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
    if (token.Kind == TokenKind::Identifier && i + 1 < argument.Tokens.size() &&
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
    if (argument.Kind != MacroValueKind::Code) {
      output.push_back(token);
      uint32_t line = lineBase + (i < argument.Lines.size()
                                      ? argument.Lines[i] - argumentLineBase
                                      : static_cast<uint32_t>(i));
      lines[static_cast<uint32_t>(output.size() - 1)] = line;
      for (const auto &entry : argument.Synthetic)
        if (entry.first == i)
          synthetic[static_cast<uint32_t>(output.size() - 1)] = entry.second;
      continue;
    }
    bool isLabel = token.Kind == TokenKind::Identifier &&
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
          DiagnosticID::err_macro_invalid, Tokens.getLocation(TokenIndex(0)),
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
      uint32_t line =
          argument.Kind == MacroValueKind::Code
              ? lineBase + (i < argument.Lines.size()
                                ? argument.Lines[i]
                                : static_cast<uint32_t>(i))
              : lineBase + (i < argument.Lines.size()
                                ? argument.Lines[i] - argumentLineBase
                                : static_cast<uint32_t>(i));
      addSynthetic(output, synthetic, lines, token, fresh, line);
      continue;
    }
    output.push_back(token);
    uint32_t line =
        argument.Kind == MacroValueKind::Code
            ? lineBase + (i < argument.Lines.size() ? argument.Lines[i]
                                                    : static_cast<uint32_t>(i))
            : lineBase + (i < argument.Lines.size()
                              ? argument.Lines[i] - argumentLineBase
                              : static_cast<uint32_t>(i));
    lines[static_cast<uint32_t>(output.size() - 1)] = line;
    for (const auto &entry : argument.Synthetic)
      if (entry.first == i)
        synthetic[static_cast<uint32_t>(output.size() - 1)] = entry.second;
  }
}

void Expander::expandBody(const MacroDefinition &macro,
                          llvm::ArrayRef<Argument> arguments,
                          llvm::SmallVectorImpl<Token> &output,
                          llvm::DenseMap<uint32_t, std::string> &synthetic,
                          llvm::DenseMap<uint32_t, uint32_t> &lines,
                          uint32_t lineBase) {
  if (arguments.size() != macro.Parameters.size()) {
    Diagnostics.report(DiagnosticID::err_macro_invalid,
                       Tokens.getLocation(TokenIndex(0)),
                       {"macro argument count does not match its parameters"});
    return;
  }
  std::string expansionId = std::to_string(ExpansionCounter++);
  llvm::StringMap<std::string> renames;
  for (uint32_t i = 0; i < macro.Body.size(); ++i) {
    Token token = macro.Body[i];
    if (token.Kind == TokenKind::MetaName) {
      llvm::StringRef source = Tokens.getSourceManager()
                                   .getBuffer(Tokens.getFileID())
                                   .substr(token.Offset, token.Length);
      for (const auto &entry : macro.Synthetic)
        if (entry.first == i)
          source = entry.second;
      llvm::StringRef name = source.drop_front();
      bool matched = false;
      for (uint32_t p = 0; p < macro.Parameters.size(); ++p) {
        if (macro.Parameters[p].Name == name) {
          matched = true;
          const Argument &argument = arguments[p];
          if (macro.Parameters[p].Kind != argument.Kind) {
            Diagnostics.report(
                DiagnosticID::err_macro_invalid,
                Tokens.getLocation(TokenIndex(i)),
                {"macro splice kind mismatch for '$" + name.str() + "'"});
            break;
          }
          uint32_t spliceLine =
              argument.Kind == MacroValueKind::Code
                  ? lineBase + (i + 1) * 1000
                  : lineBase + (i < macro.Lines.size() ? macro.Lines[i] : 0);
          appendSplice(argument, expansionId, i, output, synthetic, lines,
                       spliceLine);
          break;
        }
      }
      if (!matched) {
        SourceLocation location = Tokens.getSourceManager().getLocation(
            Tokens.getFileID(), token.Offset);
        Diagnostics.report(DiagnosticID::err_macro_invalid, location,
                           {"unknown macro parameter '$" + name.str() + "'"});
      }
      continue;
    }
    if (token.Kind == TokenKind::LocalName ||
        (token.Kind == TokenKind::Identifier && i + 1 < macro.Body.size() &&
         macro.Body[i + 1].Kind == TokenKind::Colon)) {
      llvm::StringRef original = Tokens.getSourceManager()
                                     .getBuffer(Tokens.getFileID())
                                     .substr(token.Offset, token.Length);
      for (const auto &entry : macro.Synthetic)
        if (entry.first == i)
          original = entry.second;
      if (token.Kind == TokenKind::LocalName && original.size() > 1 &&
          NamedTypeNames.contains(original.drop_front())) {
        output.push_back(token);
        lines[static_cast<uint32_t>(output.size() - 1)] =
            lineBase + (i < macro.Lines.size() ? macro.Lines[i] : 0);
        for (const auto &entry : macro.Synthetic)
          if (entry.first == i)
            synthetic[static_cast<uint32_t>(output.size() - 1)] = entry.second;
        continue;
      }
      auto inserted = renames.try_emplace(original);
      if (inserted.second) {
        llvm::StringRef base = original;
        if (token.Kind == TokenKind::LocalName && base.starts_with("%"))
          base = base.drop_front();
        inserted.first->second =
            "__pllvm_macro_" + expansionId + "_" + base.str();
      }
      std::string fresh = inserted.first->second;
      if (token.Kind == TokenKind::LocalName)
        fresh = "%" + fresh;
      addSynthetic(output, synthetic, lines, token, fresh,
                   lineBase + (i < macro.Lines.size() ? macro.Lines[i] : 0));
      continue;
    }
    output.push_back(token);
    lines[static_cast<uint32_t>(output.size() - 1)] =
        lineBase + (i < macro.Lines.size() ? macro.Lines[i] : 0);
    for (const auto &entry : macro.Synthetic)
      if (entry.first == i)
        synthetic[static_cast<uint32_t>(output.size() - 1)] = entry.second;
  }
}

ExpandedTokens Expander::run() {
  for (uint32_t i = 0; i + 2 < Tokens.size(); ++i) {
    if (at(i, TokenKind::LocalName) && at(i + 1, TokenKind::Equal) &&
        keyword(i + 2, "type")) {
      std::string name = spelling(i);
      llvm::StringRef view = name;
      if (view.starts_with("%"))
        view = view.drop_front();
      NamedTypeNames.insert(view);
    }
  }
  collectDefinitions();
  llvm::SmallVector<Token, 0> output;
  llvm::DenseMap<uint32_t, std::string> synthetic;
  llvm::DenseMap<uint32_t, uint32_t> lines;
  llvm::SmallVector<MacroInsertion, 0> insertions;
  unsigned expansionLineBase = 0;
  for (uint32_t i = 0; i < Tokens.size(); ++i) {
    if (Removed[i])
      continue;
    if (at(i, TokenKind::GlobalName) && i + 1 < Tokens.size() &&
        at(i + 1, TokenKind::Exclaim)) {
      std::string name = spelling(i).substr(1);
      auto macro = Macros.find(name);
      if (macro != Macros.end()) {
        uint32_t end = i;
        llvm::SmallVector<Argument, 0> arguments;
        if (!parseInvocation(i, end, arguments)) {
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(TokenIndex(i)),
                             {"expected '(' after '!'"});
          continue;
        }
        PendingArguments = std::move(arguments);
        PendingInFunction = isInsideFunction(i);
        auto functionIt = MacroJitFunctions.find(macro->second.JitId);
        uint64_t (*function)(uint64_t) = nullptr;
        if (functionIt == MacroJitFunctions.end()) {
          function = Jit.compile(macro->second.JitId);
          if (function)
            MacroJitFunctions[macro->second.JitId] = function;
        } else {
          function = functionIt->second;
        }
        SyntaxFragment fragment;
        if (function) {
          ActiveExpander = this;
          MacroJITCallCount.fetch_add(1);
          uint64_t handle = function(macro->second.JitId);
          ActiveExpander = nullptr;
          fragment = fragmentStore().take(handle);
        }
        if (fragment.Tokens.empty() && !Diagnostics.hasErrors()) {
          expandBody(macro->second, PendingArguments, output, synthetic, lines,
                     100000000 + (++expansionLineBase) * 10000000);
        } else if (fragment.Parsed && fragment.ParsedToRaw.size() ==
                                          fragment.Parsed->Tokens.size()) {
          const TokenizedBuffer &parsedTokens = fragment.Parsed->Tokens;
          MacroInsertion insertion;
          insertion.Parsed = fragment.Parsed;
          insertion.FunctionBody = fragment.ParsedAsFunctionBody;
          insertion.ParsedToFinal.assign(parsedTokens.size(),
                                         TokenIndex::InvalidIndex);
          uint32_t begin = 0;
          uint32_t end = static_cast<uint32_t>(parsedTokens.size());
          if (fragment.ParsedAsFunctionBody) {
            begin = end;
            uint32_t last = 0;
            for (uint32_t index = 0; index != parsedTokens.size(); ++index) {
              if (index >= fragment.ParsedToRaw.size() ||
                  fragment.ParsedToRaw[index] == TokenIndex::InvalidIndex)
                continue;
              if (begin == end)
                begin = index;
              last = index;
            }
            end = begin == parsedTokens.size() ? begin : last + 1;
          }
          insertion.TokenStart = static_cast<uint32_t>(output.size());
          for (uint32_t index = begin; index < end; ++index) {
            if (index >= fragment.ParsedToRaw.size())
              continue;
            uint32_t rawIndex = fragment.ParsedToRaw[index];
            if (rawIndex == TokenIndex::InvalidIndex ||
                rawIndex >= fragment.Tokens.size())
              continue;
            Token token = fragment.Tokens[rawIndex];
            token.Kind = parsedTokens.getToken(TokenIndex(index)).Kind;
            output.push_back(token);
            uint32_t position = static_cast<uint32_t>(output.size() - 1);
            lines[position] = fragment.Lines.lookup(rawIndex);
            synthetic[position] =
                parsedTokens.getSpelling(TokenIndex(index)).str();
            insertion.ParsedToFinal[index] = position;
          }
          if (output.size() > insertion.TokenStart) {
            insertion.TokenEnd = static_cast<uint32_t>(output.size() - 1);
            insertions.push_back(std::move(insertion));
          }
          ++expansionLineBase;
        } else {
          for (uint32_t index = 0; index != fragment.Tokens.size(); ++index) {
            output.push_back(fragment.Tokens[index]);
            uint32_t position = static_cast<uint32_t>(output.size() - 1);
            lines[position] = fragment.Lines.lookup(index);
            if (index < fragment.Spellings.size())
              synthetic[position] = fragment.Spellings[index];
          }
          ++expansionLineBase;
        }
        i = end;
        continue;
      }
    }
    copyToken(i, output, synthetic, lines, nullptr);
  }
  if (expansionLineBase != 0) {
    llvm::DenseMap<uint32_t, uint32_t> assignedLines;
    uint32_t nextLine = 1;
    for (uint32_t i = 0; i < output.size(); ++i) {
      auto it = lines.find(i);
      uint32_t logical =
          it != lines.end() ? it->second : Tokens.getLine(TokenIndex(i));
      auto inserted = assignedLines.try_emplace(logical, nextLine);
      if (inserted.second)
        ++nextLine;
      lines[i] = inserted.first->second;
    }
  }
  output.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size()),
            0});
  return ExpandedTokens{
      TokenizedBuffer(const_cast<SourceManager &>(Tokens.getSourceManager()),
                      Tokens.getFileID(), std::move(output),
                      std::move(synthetic), std::move(lines)),
      std::move(insertions)};
}

uint64_t pllvmMacroApply(uint64_t macroId) {
  if (!ActiveExpander)
    return 0;
  return static_cast<Expander *>(ActiveExpander)->applyJIT(macroId);
}

} // namespace

uint64_t macroJITCallCount() { return MacroJITCallCount.load(); }
void resetMacroJITCallCount() { MacroJITCallCount.store(0); }

ExpandedTokens expandHygienicMacros(const TokenizedBuffer &tokens,
                                    DiagnosticEngine &diagnostics) {
  TokenizedBuffer current = tokens;
  for (unsigned pass = 0; pass != 256; ++pass) {
    Expander expander(current, diagnostics);
    ExpandedTokens next = expander.run();
    if (!expander.didExpand())
      return next;
    current = std::move(next.Tokens);
  }
  diagnostics.report(DiagnosticID::err_macro_invalid,
                     tokens.getLocation(TokenIndex(0)),
                     {"macro expansion exceeds 256 passes"});
  return ExpandedTokens{std::move(current), {}};
}

} // namespace pllvm
