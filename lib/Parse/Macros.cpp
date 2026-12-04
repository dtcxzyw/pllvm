// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"

#include "TokenLineResolver.h"

#include "pllvm/Meta/Engine.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/SyntaxBuilder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"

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

// Quote-local metadata definitions need a numeric name to stay anonymous.
// Start high so a generated name is unlikely to collide with a source-level
// metadata id; the IR printer renumbers all nodes afterwards.
std::atomic<uint64_t> NextQuoteMetadataId{1000000000};

} // namespace

static std::string valueKey(const Value &InputValue) {
  switch (InputValue.Kind) {
  case ValueKind::Integer: {
    llvm::SmallString<40> Text;
    InputValue.Integer.toString(Text, 10, true);
    return "i" + std::to_string(InputValue.Integer.getBitWidth()) + ":" +
           Text.str().str();
  }
  case ValueKind::Float: {
    llvm::SmallString<40> Text;
    InputValue.Float.bitcastToAPInt().toString(Text, 16, false);
    return "f" + Text.str().str();
  }
  case ValueKind::String:
  case ValueKind::Symbol:
  case ValueKind::Type:
    return "t" + InputValue.Text;
  case ValueKind::Code:
    return "code";
  case ValueKind::Aggregate:
  case ValueKind::List: {
    std::string Key = "a[";
    for (const Value &Element : InputValue.Elements)
      Key += valueKey(Element) + ",";
    return Key + "]";
  }
  default:
    return "h" + std::to_string(InputValue.Handle);
  }
}

static std::string joinSpellings(const TokenizedBuffer &Tokens, uint32_t Begin,
                                 uint32_t End) {
  llvm::SmallVector<llvm::StringRef, 0> Spellings;
  Spellings.reserve(End - Begin);
  for (uint32_t I = Begin; I < End; ++I)
    Spellings.push_back(Tokens.getSpelling(TokenIndex(I)));
  return llvm::join(Spellings, " ");
}

namespace {

class Expander;

class ExpansionRuntime : public meta::Runtime {
public:
  explicit ExpansionRuntime(Expander &Expander) : ExpanderRef(Expander) {}
  llvm::Expected<Value> findConstant(llvm::StringRef Name) override;
  llvm::Expected<Value> call(llvm::StringRef Callee,
                             llvm::ArrayRef<Value> Arguments,
                             TokenIndex Location) override;
  llvm::Expected<Value> resolveType(llvm::StringRef Spelling,
                                    TokenIndex Location) override;
  llvm::StringRef dataLayout() const override;

private:
  Expander &ExpanderRef;
};

class Expander {
public:
  Expander(const TokenizedBuffer &Tokens, DiagnosticEngine &Diagnostics,
           llvm::StringMap<MacroDefinition> &Macros,
           llvm::StringMap<MetaDefinition> &MetaFunctions,
           llvm::ArrayRef<MacroOrigin> Origins,
           llvm::ArrayRef<MacroInsertion> Inherited, llvm::StringRef DataLayout,
           size_t TokenLimit)
      : Tokens(Tokens), Diagnostics(Diagnostics), Origins(Origins),
        Inherited(Inherited), Macros(Macros), MetaFunctions(MetaFunctions),
        DataLayout(DataLayout), TokenLimit(TokenLimit), RuntimeImpl(*this),
        Engine(RuntimeImpl, Diagnostics) {}

  ExpandedTokens run();
  bool didExpand() const { return DidExpand; }
  bool tooLarge() const { return TooLarge; }

  llvm::Expected<Value> findConstant(llvm::StringRef Name);
  llvm::Expected<Value> callFunction(llvm::StringRef Callee,
                                     llvm::ArrayRef<Value> Arguments,
                                     TokenIndex Location);
  llvm::Expected<Value> resolveType(llvm::StringRef Spelling);
  llvm::StringRef dataLayout() const { return DataLayout; }

private:
  uint32_t findMatching(uint32_t Open, TokenKind OpenKind,
                        TokenKind CloseKind) const;
  bool at(uint32_t Index, TokenKind Kind) const {
    return Index < Tokens.size() &&
           Tokens.getToken(TokenIndex(Index)).Kind == Kind;
  }
  bool keyword(uint32_t Index, llvm::StringRef Text) const {
    return at(Index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(Index)) == Text;
  }
  std::string spelling(uint32_t Index) const {
    return Tokens.getSpelling(TokenIndex(Index)).str();
  }
  void collectDefinitions();
  std::shared_ptr<TokenizedBuffer> copyRange(uint32_t Begin, uint32_t End);
  void collectMacroDefinitions();
  void buildQuoteTemplates(
      TokenizedBuffer &Buffer, TokenIndex BodyOpen, TokenIndex BodyClose,
      llvm::ArrayRef<meta::Parameter> Parameters,
      llvm::SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &Quotes,
      llvm::DenseMap<uint32_t, uint64_t> &QuoteIds);
  void collectMetaDefinitions();
  void collectNamedTypes();
  bool parseInvocation(uint32_t Start, uint32_t &End,
                       llvm::ArrayRef<meta::Parameter> Parameters,
                       llvm::SmallVector<Argument, 0> &Arguments) const;
  void buildEnclosingBraces();
  bool isInsideFunction(uint32_t Index);
  Value argumentValue(const Argument &Argument,
                      const meta::Parameter &Parameter, TokenIndex Location);
  std::shared_ptr<const CodeFragment>
  argumentFragment(const Argument &Argument) const;
  Argument fragmentArgument(const CodeFragment &Fragment) const;
  void materialize(const CodeFragment &Fragment, llvm::StringRef ExpansionId,
                   TokenIndex Invocation, llvm::SmallVectorImpl<Token> &Output,
                   llvm::DenseMap<uint32_t, std::string> &Synthetic,
                   llvm::DenseMap<uint32_t, uint32_t> &Lines,
                   uint32_t LineBase);
  void materializeLiteral(
      const CodeFragment &Fragment, llvm::StringRef ExpansionId,
      bool RenameLocals, TokenIndex Invocation, unsigned &SpliceCounter,
      llvm::StringMap<std::string> &Renames,
      llvm::StringMap<std::string> &LabelRenames,
      const llvm::DenseMap<uint32_t, std::string> &TypeRenames,
      llvm::SmallVectorImpl<Token> &Output,
      llvm::DenseMap<uint32_t, std::string> &Synthetic,
      llvm::DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase);
  void appendSplice(const Argument &Argument, llvm::StringRef ExpansionId,
                    unsigned SpliceIndex, TokenIndex Invocation,
                    llvm::SmallVectorImpl<Token> &Output,
                    llvm::DenseMap<uint32_t, std::string> &Synthetic,
                    llvm::DenseMap<uint32_t, uint32_t> &Lines,
                    uint32_t LineBase);
  std::string remapMacroError(const MacroDefinition &Macro,
                              llvm::StringRef Message) const;
  void appendExpansion(const CodeFragment &Fragment,
                       const MacroDefinition &Macro, TokenIndex Invocation,
                       bool InFunction, llvm::StringRef ExpansionId,
                       llvm::SmallVectorImpl<Token> &Output,
                       llvm::DenseMap<uint32_t, std::string> &Synthetic,
                       llvm::DenseMap<uint32_t, uint32_t> &Lines,
                       llvm::DenseMap<uint32_t, SourceLocation> &Locations,
                       llvm::SmallVectorImpl<MacroInsertion> &Insertions,
                       unsigned ExpansionLineBase);
  SyntaxBuilder::ParsedCodeArgument buildParsedCodeArgument(
      const CodeFragment &Argument, llvm::ArrayRef<Token> Tokens,
      const llvm::DenseMap<uint32_t, std::string> &Synthetics,
      const llvm::DenseMap<uint32_t, uint32_t> &Lines, bool InFunction);
  bool codePieceContext(const CodeFragment::Piece &Piece, bool Fallback) const;

  const TokenizedBuffer &Tokens;
  DiagnosticEngine &Diagnostics;
  llvm::ArrayRef<MacroOrigin> Origins;
  llvm::ArrayRef<MacroInsertion> Inherited;
  llvm::StringMap<MacroDefinition> &Macros;
  llvm::StringMap<MetaDefinition> &MetaFunctions;
  llvm::StringSet<> NamedTypeNames;
  llvm::StringRef DataLayout;
  size_t TokenLimit;
  bool TooLarge = false;
  ExpansionRuntime RuntimeImpl;
  meta::Engine Engine;
  llvm::StringMap<Value> ConstantCache;
  llvm::StringMap<Value> CallCache;
  llvm::DenseMap<uint64_t, std::shared_ptr<QuoteTemplate>> Templates;
  llvm::StringSet<> ActiveCalls;
  llvm::SmallVector<bool, 0> Removed;
  /// For every token, the innermost brace opened before it, or InvalidIndex.
  /// Built on the first function-body query so macro-heavy modules answer each
  /// invocation in constant time instead of scanning backwards to the start of
  /// the enclosing function.
  llvm::SmallVector<uint32_t, 0> EnclosingBraces;
  /// Owner kind of each brace: -1 unknown, 0 not a function body, 1 function
  /// body.
  llvm::SmallVector<int8_t, 0> BraceOwners;
  bool BracesBuilt = false;
  unsigned ExpansionCounter = 0;
  bool DidExpand = false;
};

} // namespace

/// Returns the spelling recorded for one argument token. Synthetic spellings
/// are dense and in token order, so the common lookup is a direct index.
static llvm::StringRef argumentSpelling(const Argument &Argument,
                                        size_t Index) {
  if (Index < Argument.Synthetic.size() &&
      Argument.Synthetic[Index].first == Index)
    return Argument.Synthetic[Index].second;
  for (const auto &Entry : Argument.Synthetic)
    if (Entry.first == Index)
      return Entry.second;
  return {};
}

/// Returns the space-joined spelling of an argument's tokens.
static std::string joinArgumentSpellings(const Argument &Argument) {
  llvm::SmallVector<llvm::StringRef, 0> Spellings;
  Spellings.reserve(Argument.Tokens.size());
  for (size_t I = 0; I != Argument.Tokens.size(); ++I)
    Spellings.push_back(argumentSpelling(Argument, I));
  return llvm::join(Spellings, " ");
}

/// Returns a view of the synthetic spelling recorded for one output token, or
/// an empty view when there is none. DenseMap::lookup copies the stored string
/// for every query, including the many tokens without an entry.
static llvm::StringRef
syntheticSpelling(const llvm::DenseMap<uint32_t, std::string> &Synthetics,
                  uint32_t Index) {
  auto It = Synthetics.find(Index);
  return It == Synthetics.end() ? llvm::StringRef()
                                : llvm::StringRef(It->second);
}

/// Counts the tokens a code fragment contributes without materializing it.
static uint32_t fragmentTokenCount(const CodeFragment &Fragment) {
  uint32_t Count = 0;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces)
    Count += Piece.Splice ? fragmentTokenCount(*Piece.Splice) : 1;
  return Count;
}

uint32_t Expander::findMatching(uint32_t Open, TokenKind OpenKind,
                                TokenKind CloseKind) const {
  unsigned Depth = 0;
  for (uint32_t I = Open; I < Tokens.size(); ++I) {
    if (at(I, OpenKind))
      ++Depth;
    else if (at(I, CloseKind)) {
      if (--Depth == 0)
        return I;
    }
  }
  return static_cast<uint32_t>(Tokens.size() - 1);
}

std::shared_ptr<TokenizedBuffer> Expander::copyRange(uint32_t Begin,
                                                     uint32_t End) {
  llvm::SmallVector<Token, 0> CopiedTokens;
  CopiedTokens.reserve(End - Begin + 2);
  llvm::DenseMap<uint32_t, std::string> Spellings;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
  for (uint32_t I = Begin; I <= End; ++I) {
    uint32_t Index = static_cast<uint32_t>(CopiedTokens.size());
    CopiedTokens.push_back(Tokens.getToken(TokenIndex(I)));
    // A copied token keeps its source offset, so the copied buffer resolves the
    // spelling and line from the source unless an earlier expansion replaced
    // them. Record only those overrides.
    if (Tokens.hasSyntheticSpelling(TokenIndex(I)))
      Spellings.try_emplace(Index, spelling(I));
    if (Tokens.hasSyntheticLine(TokenIndex(I)))
      Lines.try_emplace(Index, Tokens.getLine(TokenIndex(I)));
  }
  CopiedTokens.push_back(Token{TokenKind::Eof, 0, 0});
  return std::make_shared<TokenizedBuffer>(
      const_cast<SourceManager &>(Tokens.getSourceManager()),
      Tokens.getFileID(), std::move(CopiedTokens), std::move(Spellings),
      std::move(Lines));
}

void Expander::collectDefinitions() {
  Removed.assign(Tokens.size(), false);
  collectMacroDefinitions();
  for (const auto &Entry : Macros)
    for (const auto &Quote : Entry.second.Quotes)
      Templates[Quote->Id] = Quote;
  for (const auto &Entry : MetaFunctions)
    for (const auto &Quote : Entry.second.Quotes)
      Templates[Quote->Id] = Quote;
  collectMetaDefinitions();
  collectNamedTypes();
}

void Expander::buildQuoteTemplates(
    TokenizedBuffer &Buffer, TokenIndex BodyOpen, TokenIndex BodyClose,
    llvm::ArrayRef<meta::Parameter> Parameters,
    llvm::SmallVectorImpl<std::shared_ptr<QuoteTemplate>> &Quotes,
    llvm::DenseMap<uint32_t, uint64_t> &QuoteIds) {
  auto FindMatchingInBuffer = [&](uint32_t Open, TokenKind OpenKind,
                                  TokenKind CloseKind) -> uint32_t {
    unsigned Depth = 0;
    for (uint32_t I = Open; I < Buffer.size(); ++I) {
      TokenKind Kind = Buffer.getToken(TokenIndex(I)).Kind;
      if (Kind == OpenKind)
        ++Depth;
      else if (Kind == CloseKind && --Depth == 0)
        return I;
    }
    return static_cast<uint32_t>(Buffer.size() - 1);
  };
  auto ToSpliceKind = [](meta::Parameter::Kind Kind) {
    switch (Kind) {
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

  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());

  // Infer code/type/symbol/value kinds for local meta variables in the macro
  // body. Parameters are resolved first; this covers values such as
  // `$frag = call code @helper()`.
  llvm::StringMap<TemplateSpliceKind> Locals;
  for (uint32_t I = BodyOpen.getRawEncoding() + 1;
       I + 2 < BodyClose.getRawEncoding(); ++I) {
    if (Buffer.getToken(TokenIndex(I)).Kind != TokenKind::MetaName ||
        Buffer.getToken(TokenIndex(I + 1)).Kind != TokenKind::Equal)
      continue;
    llvm::StringRef Name = Buffer.getSpelling(TokenIndex(I)).drop_front();
    uint32_t Rhs = I + 2;
    auto KindOf =
        [&](llvm::StringRef Spelling) -> std::optional<TemplateSpliceKind> {
      if (Spelling == "quote" || Spelling == "code")
        return TemplateSpliceKind::Code;
      if (Spelling == "type")
        return TemplateSpliceKind::Type;
      if (Spelling == "symbol")
        return TemplateSpliceKind::Symbol;
      if (Spelling == "value")
        return TemplateSpliceKind::Value;
      if (Spelling == "str")
        return TemplateSpliceKind::String;
      if (Spelling == "float" || Spelling == "double" || Spelling == "half" ||
          Spelling == "bfloat")
        return TemplateSpliceKind::Float;
      if (Spelling.starts_with("i") || Spelling.starts_with("b"))
        return TemplateSpliceKind::Integer;
      return std::nullopt;
    };
    if (Buffer.getToken(TokenIndex(Rhs)).Kind != TokenKind::Identifier)
      continue;
    llvm::StringRef Spelling = Buffer.getSpelling(TokenIndex(Rhs));
    if (Spelling == "call") {
      if (Rhs + 1 >= BodyClose.getRawEncoding())
        continue;
      auto Kind = KindOf(Buffer.getSpelling(TokenIndex(Rhs + 1)));
      if (!Kind)
        continue;
      Locals[Name] = *Kind;
      continue;
    }
    auto Kind = KindOf(Spelling);
    if (Kind)
      Locals[Name] = *Kind;
  }

  for (uint32_t I = BodyOpen.getRawEncoding() + 1;
       I + 1 < BodyClose.getRawEncoding(); ++I) {
    if (Buffer.getToken(TokenIndex(I)).Kind != TokenKind::Identifier ||
        Buffer.getSpelling(TokenIndex(I)) != "quote" ||
        Buffer.getToken(TokenIndex(I + 1)).Kind != TokenKind::LBrace)
      continue;
    uint32_t Open = I + 1;
    uint32_t Close =
        FindMatchingInBuffer(Open, TokenKind::LBrace, TokenKind::RBrace);
    if (Close >= Buffer.size())
      continue;

    auto NewQuoteTemplate = std::make_shared<QuoteTemplate>();
    NewQuoteTemplate->Id = NextQuoteTemplateId.fetch_add(1);
    NewQuoteTemplate->Open = Open;
    NewQuoteTemplate->Close = Close;
    SyntaxFragment ModuleTemplate;
    SyntaxFragment BodyTemplate;
    bool Valid = true;
    // Track whether a splice is inside a function body in the module template.
    unsigned FunctionDepth = 0;
    bool ExpectingFunctionBody = false;
    bool InsideFunctionBody = false;
    // Template lines only drive instruction splitting, so they are a
    // monotonic numbering of the source lines plus a forced break around
    // every code splice. Using a large offset for a splice placeholder would
    // make the tokens that follow it appear to be on an earlier line, and the
    // parser would keep them inside the placeholder's instruction.
    uint32_t TemplateLine = 0;
    uint32_t PreviousSourceLine = ~0u;

    auto AppendToken = [](SyntaxFragment &Fragment, TokenKind Kind,
                          llvm::StringRef Spelling, uint32_t Line) {
      Token Token{Kind, 0, static_cast<uint32_t>(Spelling.size())};
      uint32_t Position = static_cast<uint32_t>(Fragment.Tokens.size());
      Fragment.Tokens.push_back(Token);
      Fragment.Spellings.push_back(Spelling.str());
      Fragment.Lines[Position] = Line;
    };
    auto AppendPlaceholder = [&](SyntaxFragment &Fragment,
                                 llvm::SmallVectorImpl<uint32_t> &TokenSlots,
                                 uint32_t SlotIndex, TokenKind Kind,
                                 llvm::StringRef Spelling, uint32_t Line) {
      AppendToken(Fragment, Kind, Spelling, Line);
      TokenSlots.push_back(SlotIndex);
    };

    for (uint32_t J = Open + 1; J < Close; ++J) {
      TokenIndex Token(J);
      TokenKind Kind = Buffer.getToken(Token).Kind;
      llvm::StringRef Spelling = Buffer.getSpelling(Token);
      uint32_t Line = Buffer.getLine(Token);
      if (Line != PreviousSourceLine) {
        ++TemplateLine;
        PreviousSourceLine = Line;
      }
      // Reject nesting while collecting the definition so an unusable macro is
      // diagnosed at its own quote instead of only when it is invoked.
      if (Kind == TokenKind::Identifier && Spelling == "quote" &&
          J + 1 < Close &&
          Buffer.getToken(TokenIndex(J + 1)).Kind == TokenKind::LBrace) {
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Buffer.getLocation(Token), {"quotes do not nest"});
        Valid = false;
        break;
      }
      const bool ModuleBodyContext = InsideFunctionBody;
      if (Kind == TokenKind::Identifier && Spelling == "define" &&
          FunctionDepth == 0) {
        ExpectingFunctionBody = true;
      } else if (Kind == TokenKind::LBrace) {
        if (ExpectingFunctionBody) {
          InsideFunctionBody = true;
          ExpectingFunctionBody = false;
        }
        ++FunctionDepth;
      } else if (Kind == TokenKind::RBrace) {
        if (FunctionDepth != 0)
          --FunctionDepth;
        if (FunctionDepth == 0)
          InsideFunctionBody = false;
      }
      uint32_t SlotIndex =
          static_cast<uint32_t>(NewQuoteTemplate->ModuleSlots.size());
      if (Kind != TokenKind::MetaName) {
        AppendToken(ModuleTemplate, Kind, Spelling, TemplateLine);
        AppendToken(BodyTemplate, Kind, Spelling, TemplateLine);
        QuoteTemplate::Slot Slot;
        Slot.IsSplice = false;
        Slot.TemplateBegin =
            static_cast<uint32_t>(ModuleTemplate.Tokens.size() - 1);
        Slot.TemplateEnd = Slot.TemplateBegin;
        NewQuoteTemplate->ModuleSlots.push_back(Slot);
        NewQuoteTemplate->BodySlots.push_back(Slot);
        NewQuoteTemplate->ModuleTokenSlot.push_back(SlotIndex);
        NewQuoteTemplate->BodyTokenSlot.push_back(SlotIndex);
        continue;
      }

      llvm::StringRef Name = Spelling.drop_front();
      const meta::Parameter *Parameter = nullptr;
      uint32_t ParameterIndex = 0;
      for (uint32_t P = 0; P != Parameters.size(); ++P) {
        if (Parameters[P].Name == Name) {
          Parameter = &Parameters[P];
          ParameterIndex = P;
          break;
        }
      }
      TemplateSpliceKind SpliceKind;
      if (Parameter) {
        SpliceKind = ToSpliceKind(Parameter->ParamKind);
      } else {
        auto Local = Locals.find(Name);
        if (Local == Locals.end()) {
          Valid = false;
          break;
        }
        SpliceKind = Local->second;
      }
      QuoteTemplate::Slot ModuleSlot;
      QuoteTemplate::Slot BodySlot;
      ModuleSlot.IsSplice = true;
      BodySlot.IsSplice = true;
      ModuleSlot.SpliceKind = SpliceKind;
      BodySlot.SpliceKind = SpliceKind;
      ModuleSlot.FunctionBodyContext =
          SpliceKind == TemplateSpliceKind::Code && ModuleBodyContext;
      BodySlot.FunctionBodyContext = SpliceKind == TemplateSpliceKind::Code;
      ModuleSlot.Parameter = ParameterIndex;
      BodySlot.Parameter = ParameterIndex;
      ModuleSlot.TemplateBegin =
          static_cast<uint32_t>(ModuleTemplate.Tokens.size());
      BodySlot.TemplateBegin =
          static_cast<uint32_t>(BodyTemplate.Tokens.size());
      std::string Placeholder = "__pllvm_splice_" + std::to_string(SlotIndex);
      auto AppendBoth = [&](TokenKind PlaceholderKind, llvm::StringRef Text,
                            uint32_t PlaceholderLine) {
        AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                          SlotIndex, PlaceholderKind, Text, PlaceholderLine);
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, PlaceholderKind, Text, PlaceholderLine);
      };
      switch (SpliceKind) {
      case TemplateSpliceKind::Type:
        AppendBoth(TokenKind::Identifier, "i32", TemplateLine);
        break;
      case TemplateSpliceKind::Symbol: {
        bool BlockLabel =
            J + 1 < Close &&
            Buffer.getToken(TokenIndex(J + 1)).Kind == TokenKind::Colon;
        AppendBoth(BlockLabel ? TokenKind::LocalName : TokenKind::GlobalName,
                   (BlockLabel ? "%" : "@") + Placeholder, TemplateLine);
        break;
      }
      case TemplateSpliceKind::Value:
        AppendBoth(TokenKind::LocalName, "%" + Placeholder, TemplateLine);
        break;
      case TemplateSpliceKind::Integer:
        AppendBoth(TokenKind::Integer, "0", TemplateLine);
        break;
      case TemplateSpliceKind::Float:
        AppendBoth(TokenKind::Float, "0.0", TemplateLine);
        break;
      case TemplateSpliceKind::String:
        AppendBoth(TokenKind::String, "\"\"", TemplateLine);
        break;
      case TemplateSpliceKind::Code: {
        ++TemplateLine;
        uint32_t PlaceholderLine = TemplateLine;
        if (ModuleBodyContext) {
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Identifier, "call",
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Identifier, "void",
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::GlobalName, "@" + Placeholder,
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::LParen, "(", PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::RParen, ")", PlaceholderLine);
        } else {
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::GlobalName, "@" + Placeholder,
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Equal, "=", PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Identifier, "global",
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Identifier, "i32",
                            PlaceholderLine);
          AppendPlaceholder(ModuleTemplate, NewQuoteTemplate->ModuleTokenSlot,
                            SlotIndex, TokenKind::Integer, "0",
                            PlaceholderLine);
        }
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, TokenKind::Identifier, "call",
                          PlaceholderLine);
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, TokenKind::Identifier, "void",
                          PlaceholderLine);
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, TokenKind::GlobalName, "@" + Placeholder,
                          PlaceholderLine);
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, TokenKind::LParen, "(", PlaceholderLine);
        AppendPlaceholder(BodyTemplate, NewQuoteTemplate->BodyTokenSlot,
                          SlotIndex, TokenKind::RParen, ")", PlaceholderLine);
        ++TemplateLine;
        break;
      }
      }
      ModuleSlot.TemplateEnd =
          static_cast<uint32_t>(ModuleTemplate.Tokens.size() - 1);
      BodySlot.TemplateEnd =
          static_cast<uint32_t>(BodyTemplate.Tokens.size() - 1);
      NewQuoteTemplate->ModuleSlots.push_back(ModuleSlot);
      NewQuoteTemplate->BodySlots.push_back(BodySlot);
    }
    if (!Valid)
      continue;

    SyntaxBuilder Builder;
    DiagnosticEngine ModuleProbe(SourceManagerRef);
    if (Builder.buildParsedFragment(ModuleTemplate, SourceManagerRef,
                                    Buffer.getFileID(), ModuleProbe,
                                    SyntaxBuilder::FragmentContext::Module)) {
      NewQuoteTemplate->Module = ModuleTemplate.Parsed;
      NewQuoteTemplate->ModuleToTemplate = ModuleTemplate.ParsedToRaw;
      NewQuoteTemplate->ModuleValid = true;
    }
    DiagnosticEngine BodyProbe(SourceManagerRef);
    if (Builder.buildParsedFragment(
            BodyTemplate, SourceManagerRef, Buffer.getFileID(), BodyProbe,
            SyntaxBuilder::FragmentContext::FunctionBody)) {
      NewQuoteTemplate->Body = BodyTemplate.Parsed;
      NewQuoteTemplate->BodyToTemplate = BodyTemplate.ParsedToRaw;
      NewQuoteTemplate->BodyValid = true;
    }
    if (!NewQuoteTemplate->ModuleValid && !NewQuoteTemplate->BodyValid)
      continue;
    QuoteIds[Open] = NewQuoteTemplate->Id;
    Quotes.push_back(NewQuoteTemplate);
    Templates[NewQuoteTemplate->Id] = NewQuoteTemplate;
  }
}

void Expander::collectMacroDefinitions() {
  for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
    if (!keyword(I, "macro"))
      continue;
    uint32_t NameIndex = I + 1;
    // `macro` is also a legal struct field name. Only treat it as a definition
    // when it is followed by the global name that a definition requires.
    if (!at(NameIndex, TokenKind::GlobalName))
      continue;
    uint32_t Cursor = NameIndex + 1;
    if (at(Cursor, TokenKind::LParen)) {
      Cursor = findMatching(Cursor, TokenKind::LParen, TokenKind::RParen) + 1;
    }
    bool InvalidReturn = false;
    if (at(Cursor, TokenKind::Arrow)) {
      ++Cursor;
      if (!at(Cursor, TokenKind::Identifier) || spelling(Cursor) != "code") {
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(TokenIndex(Cursor)),
                           {"a hygienic macro must return 'code'"});
        InvalidReturn = true;
      }
      ++Cursor;
    }
    // A definition is collected before parsing, so a missing brace would
    // otherwise remove the broken definition without any diagnostic.
    auto DiscardDefinition = [&]() {
      for (uint32_t J = I; J < Tokens.size(); ++J)
        Removed[J] = true;
    };
    while (Cursor < Tokens.size() && !at(Cursor, TokenKind::LBrace))
      ++Cursor;
    if (Cursor >= Tokens.size()) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(NameIndex)),
                         {"expected '{' to start macro definition"});
      DiscardDefinition();
      I = static_cast<uint32_t>(Tokens.size() - 1);
      continue;
    }
    uint32_t Close = findMatching(Cursor, TokenKind::LBrace, TokenKind::RBrace);
    if (!at(Close, TokenKind::RBrace)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(Cursor)),
                         {"expected '}' to close macro definition"});
      DiscardDefinition();
      I = static_cast<uint32_t>(Tokens.size() - 1);
      continue;
    }

    std::shared_ptr<TokenizedBuffer> Buffer = copyRange(I, Close);
    uint32_t LocalName = 1;
    uint32_t LocalCursor = LocalName + 1;
    TokenIndex ParamsBegin;
    TokenIndex ParamsEnd;
    if (LocalCursor < Buffer->size() &&
        Buffer->getToken(TokenIndex(LocalCursor)).Kind == TokenKind::LParen) {
      uint32_t Depth = 0;
      uint32_t Open = LocalCursor;
      ParamsBegin = TokenIndex(Open + 1);
      for (; LocalCursor < Buffer->size(); ++LocalCursor) {
        TokenKind Kind = Buffer->getToken(TokenIndex(LocalCursor)).Kind;
        if (Kind == TokenKind::LParen)
          ++Depth;
        else if (Kind == TokenKind::RParen) {
          --Depth;
          if (Depth == 0)
            break;
        }
      }
      ParamsEnd = TokenIndex(LocalCursor - 1);
      ParamsBegin = TokenIndex(Open + 1);
      ++LocalCursor;
    }
    while (LocalCursor < Buffer->size() &&
           Buffer->getToken(TokenIndex(LocalCursor)).Kind != TokenKind::LBrace)
      ++LocalCursor;
    if (LocalCursor >= Buffer->size())
      continue;

    MacroDefinition Macro;
    Macro.Name = Tokens.getSpelling(TokenIndex(NameIndex)).drop_front().str();
    uint32_t TokenOffset = Tokens.getToken(TokenIndex(NameIndex)).Offset;
    for (const MacroOrigin &Origin : Origins)
      if (TokenOffset >= Origin.BeginOffset &&
          TokenOffset <= Origin.EndOffset) {
        Macro.Origin = Origin.Display;
        std::string Display = Origin.Display;
        size_t Colon = Display.rfind(':');
        if (Colon != std::string::npos) {
          uint64_t Line = 0;
          if (!llvm::StringRef(Display).drop_front(Colon + 1).getAsInteger(
                  10, Line)) {
            Macro.OriginFile = Display.substr(0, Colon);
            Macro.OriginLine = static_cast<uint32_t>(Line);
          } else {
            Macro.OriginFile = Display;
          }
        } else {
          Macro.OriginFile = Display;
        }
        break;
      }
    Macro.DefinitionLine = Tokens.getLine(TokenIndex(I));
    Macro.Buffer = std::move(Buffer);
    Macro.BodyOpen = TokenIndex(LocalCursor);
    Macro.BodyClose = TokenIndex(Macro.Buffer->size() - 2);
    Macro.Location = Tokens.getLocation(TokenIndex(NameIndex));
    auto Parameters =
        meta::parseParameters(*Macro.Buffer, ParamsBegin, ParamsEnd, true);
    if (!Parameters) {
      Diagnostics.report(DiagnosticID::err_macro_invalid, Macro.Location,
                         {llvm::toString(Parameters.takeError())});
      continue;
    }
    Macro.Parameters = std::move(*Parameters);
    llvm::StringSet<> ParameterNames;
    for (const meta::Parameter &Parameter : Macro.Parameters) {
      if (Parameter.Name.empty())
        continue;
      if (!ParameterNames.insert(Parameter.Name).second)
        Diagnostics.report(DiagnosticID::err_duplicate_definition,
                           Macro.Location, {Parameter.Name});
    }
    buildQuoteTemplates(*Macro.Buffer, Macro.BodyOpen, Macro.BodyClose,
                        Macro.Parameters, Macro.Quotes, Macro.QuoteIds);
    for (uint32_t J = I; J <= Close; ++J)
      Removed[J] = true;
    if (InvalidReturn)
      continue;
    if (Macros.count(Macro.Name)) {
      Diagnostics.report(DiagnosticID::err_duplicate_definition,
                         Tokens.getLocation(TokenIndex(NameIndex)),
                         {Macro.Name});
      continue;
    }
    Macros[Macro.Name] = std::move(Macro);
    I = Close;
  }
}

void Expander::collectMetaDefinitions() {
  for (uint32_t I = 0; I + 2 < Tokens.size(); ++I) {
    if (!keyword(I, "meta") || !keyword(I + 1, "define"))
      continue;
    // Bound the search for the definition name so a file of malformed
    // `meta define` lines is scanned once rather than to EOF for every line.
    // A wrapped header may put the return type or the name on a later line;
    // stop only at a token that starts a new module item.
    auto AtLineStart = [&](uint32_t Index) {
      if (Index >= Tokens.size())
        return false;
      if (Index == 0)
        return true;
      return Tokens.getLine(TokenIndex(Index)) !=
             Tokens.getLine(TokenIndex(Index - 1));
    };
    auto IsHeaderTypeName = [](llvm::StringRef Spelling) {
      if (Spelling.starts_with("i") || Spelling.starts_with("b")) {
        llvm::StringRef Digits = Spelling.drop_front();
        return !Digits.empty() &&
               llvm::all_of(Digits, [](char C) { return llvm::isDigit(C); });
      }
      return llvm::StringSwitch<bool>(Spelling)
          .Cases({"void", "ptr", "str", "float", "double", "half", "bfloat",
                  "fp128", "x86_fp80", "ppc_fp128", "type", "symbol", "code",
                  "value", "module", "list", "token", "label"},
                 true)
          .Default(false);
    };
    auto StartsItem = [&](uint32_t Index) {
      if (!AtLineStart(Index))
        return false;
      TokenKind Kind = Tokens.getToken(TokenIndex(Index)).Kind;
      switch (Kind) {
      case TokenKind::Hash:
      case TokenKind::MetadataName:
      case TokenKind::LocalName:
        return true;
      case TokenKind::GlobalName:
        // `@g = ...` starts a global definition; `@name` after a wrapped
        // header is the meta function name itself.
        return Index + 1 < Tokens.size() && at(Index + 1, TokenKind::Equal);
      case TokenKind::Identifier:
        return !IsHeaderTypeName(Tokens.getSpelling(TokenIndex(Index)));
      default:
        return false;
      }
    };
    uint32_t NameIndex = I + 2;
    uint32_t Resume = static_cast<uint32_t>(Tokens.size());
    bool FoundName = false;
    for (; NameIndex < Tokens.size(); ++NameIndex) {
      if (at(NameIndex, TokenKind::GlobalName)) {
        if (NameIndex + 1 < Tokens.size() &&
            at(NameIndex + 1, TokenKind::Equal)) {
          Resume = NameIndex;
          break;
        }
        FoundName = true;
        break;
      }
      if (StartsItem(NameIndex)) {
        Resume = NameIndex;
        break;
      }
    }
    if (!FoundName) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(I)),
                         {"expected '@name' in meta definition"});
      uint32_t End = Resume < Tokens.size()
                         ? Resume
                         : static_cast<uint32_t>(Tokens.size());
      for (uint32_t J = I; J < End; ++J)
        Removed[J] = true;
      I = End > I ? End - 1 : I;
      continue;
    }
    uint32_t BodyCursor = NameIndex + 1;
    TokenIndex ParamsBegin;
    TokenIndex ParamsEnd;
    if (at(BodyCursor, TokenKind::LParen)) {
      uint32_t Open = BodyCursor;
      unsigned Depth = 0;
      for (; BodyCursor < Tokens.size(); ++BodyCursor) {
        TokenKind Kind = Tokens.getToken(TokenIndex(BodyCursor)).Kind;
        if (Kind == TokenKind::LParen)
          ++Depth;
        else if (Kind == TokenKind::RParen) {
          --Depth;
          if (Depth == 0)
            break;
        }
      }
      ParamsBegin = TokenIndex(Open + 1);
      ParamsEnd = TokenIndex(BodyCursor - 1);
      ++BodyCursor;
    }
    auto DiscardDefinition = [&]() {
      for (uint32_t J = I; J < Tokens.size(); ++J)
        Removed[J] = true;
    };
    while (BodyCursor < Tokens.size() && !at(BodyCursor, TokenKind::LBrace))
      ++BodyCursor;
    if (BodyCursor >= Tokens.size()) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(NameIndex)),
                         {"expected '{' to start meta definition"});
      DiscardDefinition();
      I = static_cast<uint32_t>(Tokens.size() - 1);
      continue;
    }
    uint32_t Close =
        findMatching(BodyCursor, TokenKind::LBrace, TokenKind::RBrace);
    if (!at(Close, TokenKind::RBrace)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(BodyCursor)),
                         {"expected '}' to close meta definition"});
      DiscardDefinition();
      I = static_cast<uint32_t>(Tokens.size() - 1);
      continue;
    }
    std::shared_ptr<TokenizedBuffer> Buffer = copyRange(I, Close);

    // Find the name and body in the copied buffer.
    uint32_t LocalName = 2;
    while (LocalName < Buffer->size() &&
           Buffer->getToken(TokenIndex(LocalName)).Kind !=
               TokenKind::GlobalName)
      ++LocalName;
    if (LocalName >= Buffer->size())
      continue;
    uint32_t LocalCursor = LocalName + 1;
    TokenIndex LocalParamsBegin;
    TokenIndex LocalParamsEnd;
    if (LocalCursor < Buffer->size() &&
        Buffer->getToken(TokenIndex(LocalCursor)).Kind == TokenKind::LParen) {
      uint32_t Open = LocalCursor;
      unsigned Depth = 0;
      for (; LocalCursor < Buffer->size(); ++LocalCursor) {
        TokenKind Kind = Buffer->getToken(TokenIndex(LocalCursor)).Kind;
        if (Kind == TokenKind::LParen)
          ++Depth;
        else if (Kind == TokenKind::RParen) {
          --Depth;
          if (Depth == 0)
            break;
        }
      }
      LocalParamsBegin = TokenIndex(Open + 1);
      LocalParamsEnd = TokenIndex(LocalCursor - 1);
      ++LocalCursor;
    }
    while (LocalCursor < Buffer->size() &&
           Buffer->getToken(TokenIndex(LocalCursor)).Kind != TokenKind::LBrace)
      ++LocalCursor;
    if (LocalCursor >= Buffer->size())
      continue;

    MetaDefinition Definition;
    Definition.Name =
        Tokens.getSpelling(TokenIndex(NameIndex)).drop_front().str();
    Definition.Buffer = std::move(Buffer);
    Definition.ParamsBegin = LocalParamsBegin;
    Definition.ParamsEnd = LocalParamsEnd;
    Definition.BodyOpen = TokenIndex(LocalCursor);
    Definition.BodyClose = TokenIndex(Definition.Buffer->size() - 2);
    auto Parameters =
        meta::parseParameters(*Definition.Buffer, Definition.ParamsBegin,
                              Definition.ParamsEnd, false);
    if (!Parameters)
      continue;
    Definition.Parameters = std::move(*Parameters);
    // Return type: the tokens between `define` and the name.
    uint32_t ReturnBegin = 2;
    uint32_t ReturnEnd = LocalName;
    if (ReturnBegin < ReturnEnd &&
        Definition.Buffer->getToken(TokenIndex(ReturnBegin)).Kind ==
            TokenKind::Identifier) {
      llvm::StringRef ReturnName =
          Definition.Buffer->getSpelling(TokenIndex(ReturnBegin));
      unsigned Bits = 0;
      if (ReturnName == "code") {
        Definition.ReturnKind = ValueKind::Code;
        Definition.ReturnBits = 0;
      } else if (ReturnName == "void") {
        Definition.ReturnKind = ValueKind::Void;
        Definition.ReturnBits = 0;
      } else if (ReturnName.starts_with("i")) {
        ReturnName.drop_front().getAsInteger(10, Bits);
        Definition.ReturnKind = ValueKind::Integer;
        Definition.ReturnBits = static_cast<unsigned>(Bits);
      } else if (ReturnName == "float" || ReturnName == "double" ||
                 ReturnName == "half" || ReturnName == "bfloat" ||
                 ReturnName == "fp128" || ReturnName == "x86_fp80" ||
                 ReturnName == "ppc_fp128") {
        Definition.ReturnKind = ValueKind::Float;
        Definition.ReturnBits = 0;
      } else if (ReturnName == "str") {
        Definition.ReturnKind = ValueKind::String;
        Definition.ReturnBits = 0;
      }
    }
    auto Existing = MetaFunctions.find(Definition.Name);
    if (Existing != MetaFunctions.end()) {
      if (Existing->second.Buffer->size() != Definition.Buffer->size() ||
          joinSpellings(*Existing->second.Buffer, 0,
                        static_cast<uint32_t>(Existing->second.Buffer->size()) -
                            1) !=
              joinSpellings(*Definition.Buffer, 0,
                            static_cast<uint32_t>(Definition.Buffer->size()) -
                                1)) {
        Diagnostics.report(DiagnosticID::err_duplicate_definition,
                           Tokens.getLocation(TokenIndex(NameIndex)),
                           {Definition.Name});
      }
      I = Close;
      continue;
    }
    buildQuoteTemplates(*Definition.Buffer, Definition.BodyOpen,
                        Definition.BodyClose, Definition.Parameters,
                        Definition.Quotes, Definition.QuoteIds);
    MetaFunctions[Definition.Name] = std::move(Definition);
    I = Close;
  }
}

void Expander::collectNamedTypes() {
  for (uint32_t I = 0; I + 2 < Tokens.size(); ++I) {
    if (at(I, TokenKind::LocalName) && at(I + 1, TokenKind::Equal) &&
        keyword(I + 2, "type")) {
      llvm::StringRef Name = Tokens.getSpelling(TokenIndex(I));
      if (Name.starts_with("%"))
        Name = Name.drop_front();
      NamedTypeNames.insert(Name);
    }
  }
}

void Expander::buildEnclosingBraces() {
  BracesBuilt = true;
  EnclosingBraces.assign(Tokens.size(), TokenIndex::InvalidIndex);
  BraceOwners.assign(Tokens.size(), -1);
  llvm::SmallVector<uint32_t, 0> Open;
  for (uint32_t I = 0; I < Tokens.size(); ++I) {
    if (!Open.empty())
      EnclosingBraces[I] = Open.back();
    switch (Tokens.getToken(TokenIndex(I)).Kind) {
    case TokenKind::LBrace:
      Open.push_back(I);
      break;
    case TokenKind::RBrace:
      if (!Open.empty())
        Open.pop_back();
      break;
    default:
      break;
    }
  }
}

bool Expander::isInsideFunction(uint32_t Index) {
  if (!BracesBuilt)
    buildEnclosingBraces();
  if (Index >= EnclosingBraces.size())
    return false;
  uint32_t Brace = EnclosingBraces[Index];
  if (Brace == TokenIndex::InvalidIndex)
    return false;
  int8_t &Owner = BraceOwners[Brace];
  if (Owner < 0) {
    // A function body's opening brace is preceded by its header's `define`
    // before any other brace. Single-line declarations such as `declare` do not
    // open a body.
    Owner = 0;
    for (uint32_t J = Brace; J-- > 0;) {
      if (keyword(J, "define")) {
        Owner = 1;
        break;
      }
      if (keyword(J, "declare"))
        break;
      TokenKind Kind = Tokens.getToken(TokenIndex(J)).Kind;
      if (Kind == TokenKind::LBrace || Kind == TokenKind::RBrace)
        break;
    }
  }
  return Owner == 1;
}

bool Expander::parseInvocation(
    uint32_t Start, uint32_t &End, llvm::ArrayRef<meta::Parameter> Parameters,
    llvm::SmallVector<Argument, 0> &Arguments) const {
  uint32_t Open = Start + 1; // after @name
  if (!at(Open, TokenKind::Exclaim))
    return false;
  ++Open;
  if (!at(Open, TokenKind::LParen))
    return false;
  uint32_t Close = findMatching(Open, TokenKind::LParen, TokenKind::RParen);
  End = Close;
  uint32_t ArgumentStart = Open + 1;
  unsigned Depth = 0;
  for (uint32_t I = ArgumentStart; I <= Close; ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::Less || Kind == TokenKind::LBrace)
      ++Depth;
    else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
             Kind == TokenKind::Greater || Kind == TokenKind::RBrace) {
      if (Depth != 0)
        --Depth;
    }
    bool IsEnd = I == Close || (Kind == TokenKind::Comma && Depth == 0);
    if (!IsEnd)
      continue;
    uint32_t ArgumentEnd = I;
    Argument Argument;
    uint32_t Begin = ArgumentStart;
    bool ExplicitKind = false;
    if (Begin + 1 < ArgumentEnd && at(Begin, TokenKind::Identifier)) {
      llvm::StringRef Kind = Tokens.getSpelling(TokenIndex(Begin));
      if (Kind == "type") {
        Argument.Kind = meta::Parameter::Kind::Type;
        ExplicitKind = true;
      } else if (Kind == "symbol") {
        Argument.Kind = meta::Parameter::Kind::Symbol;
        ExplicitKind = true;
      } else if (Kind == "value") {
        Argument.Kind = meta::Parameter::Kind::Value;
        ExplicitKind = true;
      } else if (Kind == "code") {
        Argument.Kind = meta::Parameter::Kind::Code;
        ExplicitKind = true;
      }
      if (ExplicitKind)
        ++Begin;
    }
    bool HadBraces = false;
    if (Argument.Kind == meta::Parameter::Kind::Code && Begin < ArgumentEnd &&
        at(Begin, TokenKind::LBrace) &&
        at(ArgumentEnd - 1, TokenKind::RBrace)) {
      uint32_t BraceClose =
          findMatching(Begin, TokenKind::LBrace, TokenKind::RBrace);
      if (BraceClose == ArgumentEnd - 1) {
        ++Begin;
        --ArgumentEnd;
        HadBraces = true;
      }
    }
    if (Begin == ArgumentEnd && Arguments.empty() && I == Close && !HadBraces)
      continue;
    if (ExplicitKind && Begin == ArgumentEnd) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(ArgumentStart)),
                         {"empty macro argument"});
      continue;
    }
    bool Negative = false;
    uint32_t LiteralBegin = Begin;
    if (LiteralBegin < ArgumentEnd && at(LiteralBegin, TokenKind::Minus)) {
      Negative = true;
      ++LiteralBegin;
    }
    bool SingleLiteral = LiteralBegin + 1 == ArgumentEnd;
    if (!ExplicitKind && Arguments.size() < Parameters.size() &&
        SingleLiteral) {
      meta::Parameter::Kind Expected = Parameters[Arguments.size()].ParamKind;
      TokenKind LiteralKind = Tokens.getToken(TokenIndex(LiteralBegin)).Kind;
      bool Integer = LiteralKind == TokenKind::Integer;
      bool Floating =
          LiteralKind == TokenKind::Float || LiteralKind == TokenKind::Integer;
      bool String =
          LiteralKind == TokenKind::String || LiteralKind == TokenKind::CString;
      if (Expected == meta::Parameter::Kind::Integer && Integer)
        Argument.Kind = meta::Parameter::Kind::Integer;
      else if (Expected == meta::Parameter::Kind::Float && Floating)
        Argument.Kind = meta::Parameter::Kind::Float;
      else if (Expected == meta::Parameter::Kind::String && String)
        Argument.Kind = meta::Parameter::Kind::String;
      else if (Expected == meta::Parameter::Kind::Value &&
               (Integer || Floating || String))
        Argument.Kind = meta::Parameter::Kind::Value;
    }
    (void)Negative;
    for (uint32_t J = Begin; J < ArgumentEnd; ++J) {
      Argument.Tokens.push_back(Tokens.getToken(TokenIndex(J)));
      Argument.Lines.push_back(Tokens.getLine(TokenIndex(J)));
      Argument.Synthetic.push_back(
          {static_cast<uint32_t>(Argument.Tokens.size() - 1), spelling(J)});
    }
    Arguments.push_back(std::move(Argument));
    ArgumentStart = I + 1;
  }
  return true;
}

std::shared_ptr<const CodeFragment>
Expander::argumentFragment(const Argument &Argument) const {
  auto Fragment = std::make_shared<CodeFragment>();
  for (size_t I = 0; I != Argument.Tokens.size(); ++I) {
    CodeFragment::Piece Piece;
    Piece.Tok = Argument.Tokens[I];
    llvm::StringRef Spelling = argumentSpelling(Argument, I);
    if (!Spelling.empty())
      Piece.Spelling = Spelling.str();
    else
      Piece.Spelling =
          Tokens.getSourceManager()
              .getBuffer(Tokens.getFileID())
              .substr(Argument.Tokens[I].Offset, Argument.Tokens[I].Length)
              .str();
    Piece.Line = I < Argument.Lines.size() ? Argument.Lines[I] : 0;
    Fragment->Pieces.push_back(std::move(Piece));
  }
  return Fragment;
}

Argument Expander::fragmentArgument(const CodeFragment &Fragment) const {
  Argument Result;
  Result.Kind = meta::Parameter::Kind::Code;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces) {
    if (!Piece.Splice) {
      uint32_t Index = static_cast<uint32_t>(Result.Tokens.size());
      Result.Tokens.push_back(Piece.Tok);
      Result.Lines.push_back(Piece.Line);
      Result.Synthetic.push_back({Index, Piece.Spelling});
      continue;
    }
    Argument Nested = fragmentArgument(*Piece.Splice);
    for (size_t I = 0; I != Nested.Tokens.size(); ++I) {
      uint32_t Index = static_cast<uint32_t>(Result.Tokens.size());
      Result.Tokens.push_back(Nested.Tokens[I]);
      Result.Lines.push_back(Nested.Lines[I]);
      std::string Spelling = Nested.Synthetic[I].second;
      Result.Synthetic.push_back({Index, std::move(Spelling)});
    }
  }
  return Result;
}

Value Expander::argumentValue(const Argument &Argument,
                              const meta::Parameter &Parameter,
                              TokenIndex Location) {
  auto SpellingAt = [&](size_t Index) -> llvm::StringRef {
    return argumentSpelling(Argument, Index);
  };
  if (Parameter.ParamKind == meta::Parameter::Kind::Integer) {
    bool Negative = false;
    size_t Begin = 0;
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Minus) {
      Negative = true;
      ++Begin;
    }
    if (Begin >= Argument.Tokens.size() ||
        Argument.Tokens[Begin].Kind != TokenKind::Integer) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects an integer"});
      return Value();
    }
    llvm::StringRef Digits = SpellingAt(Begin);
    unsigned Radix = 10;
    if (Digits.starts_with("0x") || Digits.starts_with("0X")) {
      Digits = Digits.drop_front(2);
      Radix = 16;
    }
    unsigned Bits = Parameter.Bits ? Parameter.Bits : 64;
    llvm::APInt IntValue(Bits, Digits, Radix);
    if (Negative)
      IntValue = -IntValue;
    return Value::integer(std::move(IntValue));
  }
  if (Parameter.ParamKind == meta::Parameter::Kind::Float) {
    bool Negative = false;
    size_t Begin = 0;
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Minus) {
      Negative = true;
      ++Begin;
    }
    if (Begin >= Argument.Tokens.size() ||
        (Argument.Tokens[Begin].Kind != TokenKind::Float &&
         Argument.Tokens[Begin].Kind != TokenKind::Integer)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects a floating-point value"});
      return Value();
    }
    const llvm::fltSemantics *Semantics = &llvm::APFloat::IEEEdouble();
    if (Parameter.Bits == 16)
      Semantics = &llvm::APFloat::IEEEhalf();
    else if (Parameter.Bits == 32)
      Semantics = &llvm::APFloat::IEEEsingle();
    else if (Parameter.Bits == 80)
      Semantics = &llvm::APFloat::x87DoubleExtended();
    else if (Parameter.Bits == 128)
      Semantics = &llvm::APFloat::IEEEquad();
    llvm::APFloat FloatValue(*Semantics);
    auto Status = FloatValue.convertFromString(
        SpellingAt(Begin), llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      llvm::consumeError(Status.takeError());
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"invalid floating-point macro argument"});
      return Value();
    }
    if (Negative)
      FloatValue.changeSign();
    return Value::floating(std::move(FloatValue));
  }
  if (Parameter.ParamKind == meta::Parameter::Kind::String) {
    if (Argument.Tokens.empty()) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects a string"});
      return Value();
    }
    llvm::StringRef StringValue = SpellingAt(0);
    if (StringValue.starts_with("c\""))
      StringValue = StringValue.drop_front(1);
    if (StringValue.size() >= 2 && StringValue.front() == '"' &&
        StringValue.back() == '"')
      StringValue = StringValue.drop_front().drop_back();
    Value StringResult = Value::text(ValueKind::String, StringValue.str());
    StringResult.Fragment = argumentFragment(Argument);
    return StringResult;
  }
  // Only the aggregate cases below need the space-joined argument text.
  std::string Text = joinArgumentSpellings(Argument);
  switch (Argument.Kind) {
  case meta::Parameter::Kind::Type: {
    Value TypeValue = Value::text(ValueKind::Type, Text);
    TypeValue.Fragment = argumentFragment(Argument);
    return TypeValue;
  }
  case meta::Parameter::Kind::Symbol: {
    Value SymbolValue = Value::text(ValueKind::Symbol, Text);
    SymbolValue.Fragment = argumentFragment(Argument);
    return SymbolValue;
  }
  case meta::Parameter::Kind::Value: {
    if (Argument.Tokens.empty())
      return Value::integer(llvm::APInt(64, 0));
    bool Negative = false;
    size_t Begin = 0;
    if (Argument.Tokens[0].Kind == TokenKind::Minus) {
      Negative = true;
      Begin = 1;
    }
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Integer) {
      llvm::APInt IntValue(64, Argument.Synthetic[Begin].second, 10);
      if (Negative)
        IntValue = -IntValue;
      return Value::integer(std::move(IntValue));
    }
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Float) {
      llvm::APFloat FloatValue(llvm::APFloat::IEEEdouble());
      auto Status = FloatValue.convertFromString(
          Argument.Synthetic[Begin].second, llvm::APFloat::rmNearestTiesToEven);
      if (!Status) {
        llvm::consumeError(Status.takeError());
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(Location),
                           {"invalid floating-point macro argument"});
        return Value();
      }
      if (Negative)
        FloatValue.changeSign();
      return Value::floating(std::move(FloatValue));
    }
    if (Begin < Argument.Tokens.size() &&
        (Argument.Tokens[Begin].Kind == TokenKind::String ||
         Argument.Tokens[Begin].Kind == TokenKind::CString)) {
      Value StringValue = Value::text(ValueKind::String, Text);
      StringValue.Fragment = argumentFragment(Argument);
      return StringValue;
    }
    Value DefaultValue = Value::text(ValueKind::Value, Text);
    DefaultValue.Fragment = argumentFragment(Argument);
    return DefaultValue;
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
  return Value::code(argumentFragment(Argument));
}

llvm::Expected<Value> Expander::resolveType(llvm::StringRef Spelling) {
  Value Result = Value::text(ValueKind::Type, Spelling.str());
  // A quote splice reproduces a type from its token structure. Scalar names
  // are already a single token, but a composite spelling such as
  // `{ i32, i64 }` must stay several tokens so the spliced template keeps a
  // valid type node instead of one identifier containing spaces.
  if (!Spelling.contains(' '))
    return Result;
  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  FileID File = SourceManagerRef.addBuffer("<meta-type>", Spelling);
  TokenizedBuffer Buffer = Lexer::tokenize(SourceManagerRef, File, Diagnostics);
  if (Buffer.size() < 2)
    return Result;
  auto Fragment = std::make_shared<CodeFragment>();
  for (uint32_t I = 0; I + 1 < Buffer.size(); ++I) {
    CodeFragment::Piece Piece;
    Piece.Tok = Buffer.getToken(TokenIndex(I));
    Piece.Spelling = Buffer.getSpelling(TokenIndex(I)).str();
    Piece.Line = 1;
    Fragment->Pieces.push_back(std::move(Piece));
  }
  Result.Fragment = std::move(Fragment);
  return Result;
}

llvm::Expected<Value> Expander::findConstant(llvm::StringRef Name) {
  auto Cached = ConstantCache.find(Name);
  if (Cached != ConstantCache.end())
    return Cached->second;
  for (uint32_t I = 0; I + 4 < Tokens.size(); ++I) {
    if (!keyword(I, "const") || !at(I + 1, TokenKind::MetaName) ||
        !at(I + 2, TokenKind::Equal))
      continue;
    if (Tokens.getSpelling(TokenIndex(I + 1)).drop_front() != Name)
      continue;
    uint32_t ValueIndex = I + 3;
    bool Negative = false;
    if (at(ValueIndex, TokenKind::Minus)) {
      Negative = true;
      ++ValueIndex;
    }
    // Skip a leading type spelling.
    if (at(ValueIndex, TokenKind::Identifier) &&
        (keyword(ValueIndex, "i8") || keyword(ValueIndex, "i16") ||
         keyword(ValueIndex, "i32") || keyword(ValueIndex, "i64") ||
         keyword(ValueIndex, "i128") || keyword(ValueIndex, "float") ||
         keyword(ValueIndex, "double") || keyword(ValueIndex, "half") ||
         keyword(ValueIndex, "bfloat") || keyword(ValueIndex, "str")))
      ++ValueIndex;
    if (ValueIndex >= Tokens.size())
      break;
    if (at(ValueIndex, TokenKind::Integer)) {
      llvm::APInt IntValue(64, Tokens.getSpelling(TokenIndex(ValueIndex)), 10);
      if (Negative)
        IntValue = -IntValue;
      Value Converted = Value::integer(std::move(IntValue));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::Float)) {
      llvm::APFloat FloatValue(llvm::APFloat::IEEEdouble());
      auto Status = FloatValue.convertFromString(
          Tokens.getSpelling(TokenIndex(ValueIndex)),
          llvm::APFloat::rmNearestTiesToEven);
      if (!Status) {
        llvm::consumeError(Status.takeError());
        break;
      }
      if (Negative)
        FloatValue.changeSign();
      Value Converted = Value::floating(std::move(FloatValue));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::String) ||
        at(ValueIndex, TokenKind::CString)) {
      Value Converted = Value::text(ValueKind::String, spelling(ValueIndex));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::GlobalName) &&
        ValueIndex + 1 < Tokens.size() &&
        at(ValueIndex + 1, TokenKind::LParen)) {
      uint32_t Close =
          findMatching(ValueIndex + 1, TokenKind::LParen, TokenKind::RParen);
      llvm::StringRef Callee = Tokens.getSpelling(TokenIndex(ValueIndex));
      llvm::SmallVector<Value, 2> Arguments;
      uint32_t ArgumentIndex = ValueIndex + 2;
      while (ArgumentIndex < Close) {
        uint32_t ArgumentEnd = ArgumentIndex;
        while (ArgumentEnd < Close && !at(ArgumentEnd, TokenKind::Comma))
          ++ArgumentEnd;
        std::string Text = joinSpellings(Tokens, ArgumentIndex, ArgumentEnd);
        if (!Text.empty()) {
          if (at(ArgumentIndex, TokenKind::Integer))
            Arguments.push_back(Value::integer(llvm::APInt(
                64, Tokens.getSpelling(TokenIndex(ArgumentIndex)), 10)));
          else
            Arguments.push_back(Value::text(ValueKind::Value, Text));
        }
        ArgumentIndex = ArgumentEnd + 1;
      }
      auto Result = callFunction(Callee, Arguments, TokenIndex(ValueIndex));
      if (!Result)
        return Result.takeError();
      ConstantCache[Name] = *Result;
      return *Result;
    }
    break;
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unknown meta constant '$" + Name.str() + "'");
}

llvm::Expected<Value> Expander::callFunction(llvm::StringRef Callee,
                                             llvm::ArrayRef<Value> Arguments,
                                             TokenIndex Location) {
  (void)Location;
  std::string Name = Callee.str();
  if (llvm::StringRef(Name).starts_with("@"))
    Name.erase(0, 1);
  // Pure string/integer helpers cannot mutate the module, so hygienic macro
  // bodies may use them even though builder intrinsics stay unavailable.
  if (Name == "pllvm.str_eq" || Name == "pllvm.str_concat" ||
      Name == "pllvm.int_to_str") {
    auto IsText = [](const Value &Argument) {
      return Argument.Kind == ValueKind::String ||
             Argument.Kind == ValueKind::Symbol;
    };
    if (Name == "pllvm.str_eq") {
      bool Equal = Arguments.size() >= 2 &&
                   Arguments[0].Kind == ValueKind::String &&
                   Arguments[1].Kind == ValueKind::String &&
                   Arguments[0].Text == Arguments[1].Text;
      return Value::integer(llvm::APInt(1, Equal ? 1 : 0));
    }
    if (Name == "pllvm.str_concat") {
      if (Arguments.size() < 2 || !IsText(Arguments[0]) ||
          !IsText(Arguments[1]))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "str_concat expects two strings");
      return Value::text(ValueKind::String,
                         Arguments[0].Text + Arguments[1].Text);
    }
    if (Arguments.empty() || Arguments[0].Kind != ValueKind::Integer)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "int_to_str expects an integer");
    llvm::SmallString<32> Text;
    Arguments[0].Integer.toString(Text, 10, /*Signed=*/true);
    return Value::text(ValueKind::String, Text.str().str());
  }
  if (llvm::StringRef(Name).starts_with("pllvm."))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "builder intrinsic '@" + Name +
            "' is not available during hygienic expansion");
  auto Definition = MetaFunctions.find(Name);
  if (Definition == MetaFunctions.end())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta function '@" + Name + "'");
  std::string Key = Name;
  for (const Value &Argument : Arguments)
    Key += ":" + valueKey(Argument);
  auto Cached = CallCache.find(Key);
  if (Cached != CallCache.end())
    return Cached->second;
  if (!ActiveCalls.insert(Key).second)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive meta function '" + Name + "'");
  meta::FunctionDefinition Function;
  Function.Name = Name;
  Function.Tokens = Definition->second.Buffer.get();
  Function.Parameters = Definition->second.Parameters;
  Function.BodyOpen = Definition->second.BodyOpen;
  Function.BodyClose = Definition->second.BodyClose;
  Function.ReturnKind = Definition->second.ReturnKind;
  Function.ReturnBits = Definition->second.ReturnBits;
  Function.QuoteTemplates = Definition->second.QuoteIds;
  auto Result = Engine.execute(Function, Arguments);
  ActiveCalls.erase(Key);
  if (!Result)
    return Result.takeError();
  CallCache[Key] = *Result;
  return *Result;
}

void Expander::appendSplice(const Argument &Argument,
                            llvm::StringRef ExpansionId, unsigned SpliceIndex,
                            TokenIndex Invocation,
                            llvm::SmallVectorImpl<Token> &Output,
                            llvm::DenseMap<uint32_t, std::string> &Synthetic,
                            llvm::DenseMap<uint32_t, uint32_t> &Lines,
                            uint32_t LineBase) {
  std::string Suffix = ExpansionId.str() + "_" + std::to_string(SpliceIndex);
  uint32_t ArgumentLineBase =
      Argument.Lines.empty() ? 0 : Argument.Lines.front();
  llvm::StringMap<std::string> Renames;
  auto SpellingOf = [&](size_t Index) -> llvm::StringRef {
    return argumentSpelling(Argument, Index);
  };
  llvm::StringSet<> DefinedLocals;
  llvm::StringSet<> DefinedLabels;
  bool InFunctionHeader = false;
  unsigned ParameterDepth = 0;
  for (size_t I = 0; I < Argument.Tokens.size(); ++I) {
    Token Token = Argument.Tokens[I];
    if (Token.Kind == TokenKind::LocalName && I + 1 < Argument.Tokens.size() &&
        Argument.Tokens[I + 1].Kind == TokenKind::Equal)
      DefinedLocals.insert(SpellingOf(I));
    if ((Token.Kind == TokenKind::Identifier ||
         Token.Kind == TokenKind::Integer) &&
        I + 1 < Argument.Tokens.size() &&
        Argument.Tokens[I + 1].Kind == TokenKind::Colon)
      DefinedLabels.insert(SpellingOf(I));
    if (Token.Kind == TokenKind::Identifier &&
        (SpellingOf(I) == "define" || SpellingOf(I) == "declare")) {
      InFunctionHeader = true;
      ParameterDepth = 0;
      continue;
    }
    if (!InFunctionHeader)
      continue;
    if (Token.Kind == TokenKind::LParen) {
      ++ParameterDepth;
    } else if (Token.Kind == TokenKind::RParen) {
      if (ParameterDepth != 0)
        --ParameterDepth;
    } else if (Token.Kind == TokenKind::LBrace) {
      InFunctionHeader = false;
    } else if (Token.Kind == TokenKind::LocalName && ParameterDepth != 0) {
      DefinedLocals.insert(SpellingOf(I));
    }
  }
  for (size_t I = 0; I < Argument.Tokens.size(); ++I) {
    Token Token = Argument.Tokens[I];
    if (Argument.Kind != meta::Parameter::Kind::Code) {
      Output.push_back(Token);
      Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase;
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = SpellingOf(I).str();
      continue;
    }
    bool IsLabel = (Token.Kind == TokenKind::Identifier ||
                    Token.Kind == TokenKind::Integer) &&
                   I + 1 < Argument.Tokens.size() &&
                   Argument.Tokens[I + 1].Kind == TokenKind::Colon;
    llvm::StringRef Original = SpellingOf(I);
    // A definition written inside the fragment owns its spelling even when the
    // invocation module also declares a named type with the same name. Only
    // references that stay outside the fragment are external type references.
    bool LocallyDefined = Token.Kind == TokenKind::LocalName &&
                          (DefinedLocals.contains(Original) ||
                           (Original.size() > 1 &&
                            DefinedLabels.contains(Original.drop_front())));
    bool IsNamedType = Token.Kind == TokenKind::LocalName &&
                       Original.size() > 1 && !LocallyDefined &&
                       NamedTypeNames.contains(Original.drop_front());
    bool RenameLocal = LocallyDefined && !IsNamedType;
    if (Token.Kind == TokenKind::LocalName && !RenameLocal && !IsNamedType &&
        !(Original.size() > 1 &&
          DefinedLabels.contains(Original.drop_front()))) {
      Diagnostics.report(
          DiagnosticID::err_macro_invalid, Tokens.getLocation(Invocation),
          {"macro code fragment captures local '" + Original.str() + "'"});
    }
    if (RenameLocal || IsLabel) {
      auto Inserted = Renames.try_emplace(Original);
      if (Inserted.second) {
        llvm::StringRef Base = Original;
        if (Token.Kind == TokenKind::LocalName && Base.starts_with("%"))
          Base = Base.drop_front();
        Inserted.first->second = "__pllvm_macro_" + Suffix + "_" + Base.str();
      }
      std::string Fresh = Inserted.first->second;
      if (Token.Kind == TokenKind::LocalName)
        Fresh = "%" + Fresh;
      uint32_t Line = LineBase + (I < Argument.Lines.size()
                                      ? Argument.Lines[I] - ArgumentLineBase
                                      : static_cast<uint32_t>(I));
      Output.push_back(Token);
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Fresh;
      Lines[static_cast<uint32_t>(Output.size() - 1)] = Line;
      continue;
    }
    Output.push_back(Token);
    uint32_t Line = LineBase + (I < Argument.Lines.size()
                                    ? Argument.Lines[I] - ArgumentLineBase
                                    : static_cast<uint32_t>(I));
    Lines[static_cast<uint32_t>(Output.size() - 1)] = Line;
    Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Original.str();
  }
}

void Expander::materializeLiteral(
    const CodeFragment &Fragment, llvm::StringRef ExpansionId,
    bool RenameLocals, TokenIndex Invocation, unsigned &SpliceCounter,
    llvm::StringMap<std::string> &Renames,
    llvm::StringMap<std::string> &LabelRenames,
    const llvm::DenseMap<uint32_t, std::string> &TypeRenames,
    llvm::SmallVectorImpl<Token> &Output,
    llvm::DenseMap<uint32_t, std::string> &Synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase) {
  // Metadata definitions are module-scoped, so a quote that defines a node
  // must get a fresh id on every expansion.
  llvm::StringMap<std::string> MetadataRenames;
  if (RenameLocals) {
    for (size_t I = 0; I + 1 < Fragment.Pieces.size(); ++I) {
      const CodeFragment::Piece &Piece = Fragment.Pieces[I];
      const CodeFragment::Piece &Next = Fragment.Pieces[I + 1];
      if (Piece.Splice || Next.Splice ||
          Piece.Tok.Kind != TokenKind::MetadataName ||
          Next.Tok.Kind != TokenKind::Equal)
        continue;
      llvm::StringRef Base = llvm::StringRef(Piece.Spelling).drop_front();
      // Named metadata is merged across expansions; only numbered nodes need
      // a fresh id.
      if (Base.empty() ||
          Base.find_first_not_of("0123456789") != llvm::StringRef::npos)
        continue;
      MetadataRenames.try_emplace(
          Piece.Spelling,
          ("!" + llvm::Twine(NextQuoteMetadataId.fetch_add(1))).str());
    }
  }
  for (size_t I = 0; I != Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice) {
      if (Piece.SpliceIsCode) {
        Argument Argument = fragmentArgument(*Piece.Splice);
        uint32_t SpliceBase =
            LineBase + Piece.Line + (SpliceCounter + 1) * 1000;
        appendSplice(Argument, ExpansionId, SpliceCounter++, Invocation, Output,
                     Synthetic, Lines, SpliceBase);
      } else {
        Argument Argument = fragmentArgument(*Piece.Splice);
        for (size_t TokenIndex = 0; TokenIndex != Argument.Tokens.size();
             ++TokenIndex) {
          Output.push_back(Argument.Tokens[TokenIndex]);
          uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
          Lines[Position] = LineBase + Piece.Line;
          Synthetic[Position] = Argument.Synthetic[TokenIndex].second;
        }
      }
      continue;
    }
    Token Token = Piece.Tok;
    if (RenameLocals && Token.Kind == TokenKind::MetadataName) {
      auto Rename = MetadataRenames.find(Piece.Spelling);
      if (Rename != MetadataRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Rename->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals &&
        (Token.Kind == TokenKind::Integer || Token.Kind == TokenKind::String)) {
      auto Label = LabelRenames.find(Piece.Spelling);
      if (Label != LabelRenames.end()) {
        Token.Kind = TokenKind::Identifier;
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Label->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals && Token.Kind == TokenKind::LocalName) {
      auto Label = LabelRenames.find(Piece.Spelling);
      if (Label != LabelRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Label->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals && Token.Kind == TokenKind::LocalName) {
      auto TypeRename = TypeRenames.find(static_cast<uint32_t>(I));
      if (TypeRename != TypeRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] =
            TypeRename->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    bool IsLabel = Token.Kind == TokenKind::Identifier &&
                   I + 1 < Fragment.Pieces.size() &&
                   !Fragment.Pieces[I + 1].Splice &&
                   Fragment.Pieces[I + 1].Tok.Kind == TokenKind::Colon;
    bool IsNamedType =
        Token.Kind == TokenKind::LocalName && Piece.Spelling.size() > 1 &&
        NamedTypeNames.contains(llvm::StringRef(Piece.Spelling).drop_front());
    if (RenameLocals && (Token.Kind == TokenKind::LocalName || IsLabel) &&
        !IsNamedType) {
      llvm::StringRef Original = Piece.Spelling;
      auto Inserted = Renames.try_emplace(Original);
      if (Inserted.second) {
        llvm::StringRef Base = Original;
        if (Token.Kind == TokenKind::LocalName && Base.starts_with("%"))
          Base = Base.drop_front();
        Inserted.first->second =
            "__pllvm_macro_" + ExpansionId.str() + "_" + Base.str();
      }
      std::string Fresh = Inserted.first->second;
      if (Token.Kind == TokenKind::LocalName)
        Fresh = "%" + Fresh;
      Output.push_back(Token);
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Fresh;
      Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
      continue;
    }
    Output.push_back(Token);
    Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Piece.Spelling;
    Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
  }
}

void Expander::materialize(const CodeFragment &Fragment,
                           llvm::StringRef ExpansionId, TokenIndex Invocation,
                           llvm::SmallVectorImpl<Token> &Output,
                           llvm::DenseMap<uint32_t, std::string> &Synthetic,
                           llvm::DenseMap<uint32_t, uint32_t> &Lines,
                           uint32_t LineBase) {
  unsigned SpliceCounter = 0;
  llvm::StringMap<std::string> Renames;
  llvm::StringMap<std::string> LabelRenames;
  // Quote-template sections are the contiguous template ids that the parser
  // instantiates separately. A named type defined in two sections must get a
  // different fresh name in each, while references inside a section resolve to
  // that section's definition. References from a section without a definition
  // use the first definition of the spelling, which keeps the previous
  // cross-section behavior.
  llvm::SmallVector<uint32_t, 0> SectionOfPiece(Fragment.Pieces.size(), 0);
  for (size_t I = 1; I < Fragment.Pieces.size(); ++I)
    SectionOfPiece[I] =
        SectionOfPiece[I - 1] +
        (Fragment.Pieces[I].TemplateId != Fragment.Pieces[I - 1].TemplateId);
  llvm::DenseMap<uint32_t, llvm::StringMap<std::string>> SectionTypeDefs;
  llvm::StringMap<std::string> FirstTypeDef;
  llvm::StringSet<> UsedTypeNames;
  for (size_t I = 0; I + 2 < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice || Piece.Tok.Kind != TokenKind::LocalName ||
        Fragment.Pieces[I + 1].Tok.Kind != TokenKind::Equal ||
        Fragment.Pieces[I + 2].Spelling != "type")
      continue;
    llvm::StringRef Spelling = Piece.Spelling;
    llvm::StringRef Base = Spelling;
    if (Base.starts_with("%"))
      Base = Base.drop_front();
    std::string Fresh =
        ("%__pllvm_macro_" + ExpansionId + "_type_" + Base).str();
    unsigned Ordinal = 1;
    while (!UsedTypeNames.insert(Fresh).second)
      Fresh = ("%__pllvm_macro_" + ExpansionId + "_type_" + Base +
               llvm::Twine(Ordinal++))
                  .str();
    SectionTypeDefs[SectionOfPiece[I]][Spelling] = Fresh;
    FirstTypeDef.try_emplace(Spelling, Fresh);
  }
  llvm::DenseMap<uint32_t, std::string> TypeRenames;
  for (size_t I = 0; I < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice || Piece.Tok.Kind != TokenKind::LocalName)
      continue;
    const std::string *Fresh = nullptr;
    auto Section = SectionTypeDefs.find(SectionOfPiece[I]);
    if (Section != SectionTypeDefs.end()) {
      auto Definition = Section->second.find(Piece.Spelling);
      if (Definition != Section->second.end())
        Fresh = &Definition->second;
    }
    if (!Fresh) {
      auto Definition = FirstTypeDef.find(Piece.Spelling);
      if (Definition != FirstTypeDef.end())
        Fresh = &Definition->second;
    }
    if (Fresh)
      TypeRenames[static_cast<uint32_t>(I)] = *Fresh;
  }
  for (size_t I = 0; I + 1 < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice)
      continue;
    if ((Piece.Tok.Kind == TokenKind::Integer ||
         Piece.Tok.Kind == TokenKind::String) &&
        Fragment.Pieces[I + 1].Tok.Kind == TokenKind::Colon) {
      std::string Fresh =
          "__pllvm_macro_" + ExpansionId.str() + "_label" + std::to_string(I);
      LabelRenames[Piece.Spelling] = Fresh;
      LabelRenames["%" + Piece.Spelling] = "%" + Fresh;
    }
  }
  materializeLiteral(Fragment, ExpansionId, true, Invocation, SpliceCounter,
                     Renames, LabelRenames, TypeRenames, Output, Synthetic,
                     Lines, LineBase);
}

bool Expander::codePieceContext(const CodeFragment::Piece &Piece,
                                bool Fallback) const {
  if (Piece.TemplateId == 0)
    return Fallback;
  auto Found = Templates.find(Piece.TemplateId);
  if (Found == Templates.end())
    return Fallback;
  const auto &Slots =
      Fallback ? Found->second->BodySlots : Found->second->ModuleSlots;
  if (Piece.TemplateSlot >= Slots.size())
    return Fallback;
  return Slots[Piece.TemplateSlot].FunctionBodyContext;
}

SyntaxBuilder::ParsedCodeArgument Expander::buildParsedCodeArgument(
    const CodeFragment &Argument, llvm::ArrayRef<Token> ArgumentTokens,
    const llvm::DenseMap<uint32_t, std::string> &Synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &Lines, bool InFunction) {
  SyntaxBuilder Builder;
  SyntaxFragment Fragment;
  for (uint32_t I = 0; I != ArgumentTokens.size(); ++I)
    Builder.append(Fragment, ArgumentTokens[I],
                   syntheticSpelling(Synthetics, I), Lines.lookup(I));

  llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> Slots;
  uint32_t Cursor = 0;
  for (const CodeFragment::Piece &Piece : Argument.Pieces) {
    uint32_t Count = 1;
    if (Piece.Splice)
      Count = fragmentTokenCount(*Piece.Splice);
    SyntaxBuilder::TemplateSlot Slot;
    Slot.Code = Piece.SpliceIsCode && Piece.Splice;
    Slot.FunctionBodyContext = codePieceContext(Piece, InFunction);
    Slot.RawBegin = Cursor;
    Slot.RawEnd = Cursor + Count;
    Slots.push_back(Slot);
    Cursor += Count;
  }
  if (Cursor != ArgumentTokens.size())
    return {};

  uint64_t TemplateId =
      Argument.Pieces.empty() ? 0 : Argument.Pieces.front().TemplateId;
  bool MixedTemplates = false;
  for (const CodeFragment::Piece &Piece : Argument.Pieces)
    if (Piece.TemplateId != TemplateId)
      MixedTemplates = true;
  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  SyntaxBuilder::FragmentContext Context =
      InFunction ? SyntaxBuilder::FragmentContext::FunctionBody
                 : SyntaxBuilder::FragmentContext::Module;

  if (MixedTemplates) {
    llvm::SmallVector<SyntaxFragment, 0> Sections;
    size_t PieceBegin = 0;
    while (PieceBegin != Argument.Pieces.size()) {
      size_t PieceEnd = PieceBegin + 1;
      while (PieceEnd != Argument.Pieces.size() &&
             Argument.Pieces[PieceEnd].TemplateId ==
                 Argument.Pieces[PieceBegin].TemplateId)
        ++PieceEnd;
      llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> SectionSlots;
      for (size_t I = PieceBegin; I != PieceEnd; ++I)
        SectionSlots.push_back(Slots[I]);
      llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> SectionArgs(
          SectionSlots.size());
      for (size_t SlotIndex = 0; SlotIndex != SectionSlots.size();
           ++SlotIndex) {
        const SyntaxBuilder::TemplateSlot &Slot = SectionSlots[SlotIndex];
        if (!Slot.Code || Slot.RawBegin == Slot.RawEnd)
          continue;
        const CodeFragment::Piece &Piece =
            Argument.Pieces[PieceBegin + SlotIndex];
        if (!Piece.Splice)
          continue;
        llvm::SmallVector<Token, 0> ArgumentTokens;
        llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
        llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
        for (uint32_t Raw = Slot.RawBegin; Raw != Slot.RawEnd; ++Raw) {
          uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
          ArgumentTokens.push_back(Fragment.Tokens[Raw]);
          ArgumentSynthetics[Index] = Synthetics.lookup(Raw);
          ArgumentLines[Index] = Lines.lookup(Raw);
        }
        SectionArgs[SlotIndex] = buildParsedCodeArgument(
            *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
            Slot.FunctionBodyContext);
      }
      uint32_t RawBegin = SectionSlots.front().RawBegin;
      uint32_t RawEnd = SectionSlots.back().RawEnd;
      if (RawBegin == RawEnd) {
        PieceBegin = PieceEnd;
        continue;
      }
      SyntaxFragment Section;
      uint32_t SectionTemplateId = Argument.Pieces[PieceBegin].TemplateId;
      if (SectionTemplateId == 0) {
        for (uint32_t Raw = RawBegin; Raw != RawEnd; ++Raw)
          Builder.append(Section, Fragment.Tokens[Raw],
                         syntheticSpelling(Synthetics, Raw), Lines.lookup(Raw));
        SyntaxBuilder::FragmentContext SectionContext =
            SectionSlots.front().FunctionBodyContext
                ? SyntaxBuilder::FragmentContext::FunctionBody
                : SyntaxBuilder::FragmentContext::Module;
        if (!Builder.buildParsedFragment(Section, SourceManagerRef,
                                         Tokens.getFileID(), Diagnostics,
                                         SectionContext))
          return {};
        for (uint32_t &Raw : Section.ParsedToRaw)
          if (Raw != TokenIndex::InvalidIndex)
            Raw += RawBegin;
      } else {
        auto Found = Templates.find(SectionTemplateId);
        bool Valid = Found != Templates.end() &&
                     (InFunction ? Found->second->BodyValid
                                 : Found->second->ModuleValid);
        if (Valid)
          Valid = Builder.buildTemplateFragment(
              Section, *Found->second, SectionSlots, SectionArgs,
              Fragment.Tokens, Synthetics, Lines, SourceManagerRef,
              Tokens.getFileID(), Diagnostics, Context);
        if (!Valid)
          return {};
      }
      Sections.push_back(std::move(Section));
      PieceBegin = PieceEnd;
    }
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
    if (!SyntaxBuilder::concatenateParsedFragments(
            Sections, InFunction, SourceManagerRef, Tokens.getFileID(), Parsed,
            ParsedToRaw))
      return {};
    return {Parsed, ParsedToRaw};
  }

  llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> Nested(Slots.size());
  for (size_t SlotIndex = 0; SlotIndex != Slots.size(); ++SlotIndex) {
    if (!Slots[SlotIndex].Code ||
        Slots[SlotIndex].RawBegin == Slots[SlotIndex].RawEnd)
      continue;
    const CodeFragment::Piece &Piece = Argument.Pieces[SlotIndex];
    if (!Piece.Splice)
      continue;
    llvm::SmallVector<Token, 0> ArgumentTokens;
    llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
    llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
    for (uint32_t Raw = Slots[SlotIndex].RawBegin;
         Raw != Slots[SlotIndex].RawEnd; ++Raw) {
      uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
      ArgumentTokens.push_back(Fragment.Tokens[Raw]);
      ArgumentSynthetics[Index] = Synthetics.lookup(Raw);
      ArgumentLines[Index] = Lines.lookup(Raw);
    }
    Nested[SlotIndex] = buildParsedCodeArgument(
        *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
        Slots[SlotIndex].FunctionBodyContext);
  }

  if (TemplateId != 0) {
    auto Found = Templates.find(TemplateId);
    bool Valid =
        Found != Templates.end() &&
        (InFunction ? Found->second->BodyValid : Found->second->ModuleValid);
    if (!Valid || !Builder.buildTemplateFragment(
                      Fragment, *Found->second, Slots, Nested, Fragment.Tokens,
                      Synthetics, Lines, SourceManagerRef, Tokens.getFileID(),
                      Diagnostics, Context))
      return {};
  } else {
    if (!Builder.buildParsedFragment(Fragment, SourceManagerRef,
                                     Tokens.getFileID(), Diagnostics, Context))
      return {};
  }
  return {Fragment.Parsed, Fragment.ParsedToRaw};
}

void Expander::appendExpansion(
    const CodeFragment &Fragment, const MacroDefinition &Macro,
    TokenIndex Invocation, bool InFunction, llvm::StringRef ExpansionId,
    llvm::SmallVectorImpl<Token> &Output,
    llvm::DenseMap<uint32_t, std::string> &Synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &Lines,
    llvm::DenseMap<uint32_t, SourceLocation> &Locations,
    llvm::SmallVectorImpl<MacroInsertion> &Insertions,
    unsigned ExpansionLineBase) {
  // A quote may define symbols only through symbol splices. A literal global
  // or function definition would be an implicit capture of the invocation
  // module's symbol namespace.
  struct FlatPiece {
    Token Tok;
    std::string Spelling;
    bool Spliced = false;
  };
  llvm::SmallVector<FlatPiece, 0> Flat;
  std::function<void(const CodeFragment &, bool)> Flatten =
      [&](const CodeFragment &Source, bool Spliced) {
        for (const CodeFragment::Piece &Piece : Source.Pieces) {
          if (Piece.Splice) {
            Flatten(*Piece.Splice, true);
            continue;
          }
          Flat.push_back({Piece.Tok, Piece.Spelling, Spliced});
        }
      };
  Flatten(Fragment, false);
  llvm::StringSet<> Reported;
  bool ExpectFunctionName = false;
  for (size_t I = 0; I != Flat.size(); ++I) {
    if (Flat[I].Tok.Kind == TokenKind::Identifier &&
        (Flat[I].Spelling == "define" || Flat[I].Spelling == "declare")) {
      ExpectFunctionName = true;
      continue;
    }
    if (Flat[I].Tok.Kind == TokenKind::LBrace)
      ExpectFunctionName = false;
    if (Flat[I].Tok.Kind != TokenKind::GlobalName)
      continue;
    bool IsDefinition = ExpectFunctionName;
    ExpectFunctionName = false;
    if (!IsDefinition && I + 1 < Flat.size() && Flat[I + 1].Spelling == "=")
      IsDefinition = true;
    if (!IsDefinition || Flat[I].Spliced ||
        llvm::StringRef(Flat[I].Spelling).starts_with("@pllvm.") ||
        !Reported.insert(Flat[I].Spelling).second)
      continue;
    Diagnostics.report(DiagnosticID::err_macro_invalid,
                       Tokens.getLocation(Invocation),
                       {"macro quote defines '" + Flat[I].Spelling +
                        "' without a symbol splice"});
  }

  uint32_t LineBase = 100000000 + ExpansionLineBase * 10000000;
  llvm::SmallVector<Token, 0> FragmentTokens;
  llvm::DenseMap<uint32_t, std::string> FragmentSynthetic;
  llvm::DenseMap<uint32_t, uint32_t> FragmentLines;
  materialize(Fragment, ExpansionId, Invocation, FragmentTokens,
              FragmentSynthetic, FragmentLines, LineBase);

  // Make line numbers monotonic across splice boundaries so the fragment
  // parser splits instructions using the same rule as ordinary source.
  uint32_t PreviousLogical = ~0u;
  uint32_t NextFragmentLine = 1;
  for (uint32_t I = 0; I != FragmentTokens.size(); ++I) {
    uint32_t Logical = FragmentLines.lookup(I);
    if (I == 0 || Logical != PreviousLogical) {
      PreviousLogical = Logical;
      ++NextFragmentLine;
    }
    FragmentLines[I] = NextFragmentLine;
  }
  SyntaxFragment MergedFragment;
  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  FileID DiagnosticFile = Tokens.getFileID();
  bool RemapDiagnostics = !Macro.OriginFile.empty() && !FragmentTokens.empty();
  std::string DiagnosticText;
  if (RemapDiagnostics) {
    uint32_t FirstLiteralLine = 0;
    std::function<void(const CodeFragment &)> FindFirstLiteral =
        [&](const CodeFragment &Source) {
          for (const CodeFragment::Piece &Piece : Source.Pieces) {
            if (Piece.Splice) {
              if (FirstLiteralLine == 0)
                FindFirstLiteral(*Piece.Splice);
              continue;
            }
            if (Piece.Line >= Macro.DefinitionLine) {
              FirstLiteralLine =
                  Macro.OriginLine + (Piece.Line - Macro.DefinitionLine);
              return;
            }
          }
        };
    FindFirstLiteral(Fragment);
    uint32_t BaseLine =
        FirstLiteralLine == 0 ? Macro.OriginLine + 1 : FirstLiteralLine;
    DiagnosticText.assign(BaseLine > 0 ? BaseLine - 1 : 0, '\n');
  }
  SyntaxBuilder Builder;
  for (uint32_t I = 0; I != FragmentTokens.size(); ++I) {
    llvm::StringRef Spelling = syntheticSpelling(FragmentSynthetic, I);
    if (RemapDiagnostics) {
      if (I != 0 && FragmentLines.lookup(I) != FragmentLines.lookup(I - 1))
        DiagnosticText += '\n';
      else if (I != 0)
        DiagnosticText += ' ';
      FragmentTokens[I].Offset = static_cast<uint32_t>(DiagnosticText.size());
      FragmentTokens[I].Length = static_cast<uint32_t>(Spelling.size());
      DiagnosticText += Spelling;
    }
    Builder.append(MergedFragment, FragmentTokens[I], Spelling,
                   FragmentLines.lookup(I));
  }
  if (RemapDiagnostics)
    DiagnosticFile =
        SourceManagerRef.addBuffer(Macro.OriginFile, DiagnosticText);
  llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> TemplateSlots;
  uint32_t RawCursor = 0;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces) {
    uint32_t Count = 1;
    if (Piece.Splice)
      Count = fragmentTokenCount(*Piece.Splice);
    SyntaxBuilder::TemplateSlot Slot;
    Slot.Code = Piece.SpliceIsCode && Piece.Splice;
    Slot.FunctionBodyContext = codePieceContext(Piece, InFunction);
    Slot.RawBegin = RawCursor;
    Slot.RawEnd = RawCursor + Count;
    TemplateSlots.push_back(Slot);
    RawCursor += Count;
  }
  SyntaxBuilder::FragmentContext Context =
      InFunction ? SyntaxBuilder::FragmentContext::FunctionBody
                 : SyntaxBuilder::FragmentContext::Module;
  uint64_t TemplateId = 0;
  bool MixedTemplates = false;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces) {
    if (Piece.TemplateId == 0)
      continue;
    if (TemplateId == 0)
      TemplateId = Piece.TemplateId;
    else if (TemplateId != Piece.TemplateId)
      MixedTemplates = true;
  }
  bool SplitTemplates = MixedTemplates;
  for (size_t I = 1; I < Fragment.Pieces.size(); ++I)
    if (Fragment.Pieces[I].TemplateId != Fragment.Pieces[I - 1].TemplateId)
      SplitTemplates = true;
  if (SplitTemplates) {
    // Instantiate each contiguous template section separately and concatenate
    // them through the parser. This preserves a parsed fragment for every
    // section instead of falling back to raw token emission.
    size_t PieceBegin = 0;
    while (PieceBegin < Fragment.Pieces.size()) {
      size_t PieceEnd = PieceBegin + 1;
      while (PieceEnd < Fragment.Pieces.size() &&
             Fragment.Pieces[PieceEnd].TemplateId ==
                 Fragment.Pieces[PieceBegin].TemplateId)
        ++PieceEnd;
      uint32_t SectionRawBegin = TemplateSlots[PieceBegin].RawBegin;
      uint32_t SectionRawEnd = TemplateSlots[PieceEnd - 1].RawEnd;
      SyntaxFragment Section;
      llvm::DenseMap<uint32_t, std::string> SectionSynthetics;
      llvm::DenseMap<uint32_t, uint32_t> SectionLines;
      for (uint32_t Raw = SectionRawBegin; Raw != SectionRawEnd; ++Raw) {
        uint32_t Index = static_cast<uint32_t>(Section.Tokens.size());
        Builder.append(Section, FragmentTokens[Raw],
                       syntheticSpelling(FragmentSynthetic, Raw),
                       FragmentLines.lookup(Raw));
        SectionSynthetics[Index] = FragmentSynthetic.lookup(Raw);
        SectionLines[Index] = FragmentLines.lookup(Raw);
      }
      llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> SectionSlots;
      for (size_t PieceIndex = PieceBegin; PieceIndex != PieceEnd;
           ++PieceIndex) {
        SyntaxBuilder::TemplateSlot Slot = TemplateSlots[PieceIndex];
        Slot.RawBegin -= SectionRawBegin;
        Slot.RawEnd -= SectionRawBegin;
        SectionSlots.push_back(Slot);
      }
      llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> SectionArgs(
          SectionSlots.size());
      for (size_t SlotIndex = 0; SlotIndex != SectionSlots.size();
           ++SlotIndex) {
        const SyntaxBuilder::TemplateSlot &Slot = SectionSlots[SlotIndex];
        if (!Slot.Code || Slot.RawBegin == Slot.RawEnd)
          continue;
        const CodeFragment::Piece &Piece =
            Fragment.Pieces[PieceBegin + SlotIndex];
        if (!Piece.Splice)
          continue;
        llvm::SmallVector<Token, 0> ArgumentTokens;
        llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
        llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
        for (uint32_t Raw = Slot.RawBegin; Raw != Slot.RawEnd; ++Raw) {
          uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
          ArgumentTokens.push_back(Section.Tokens[Raw]);
          ArgumentSynthetics[Index] = SectionSynthetics.lookup(Raw);
          ArgumentLines[Index] = SectionLines.lookup(Raw);
        }
        SectionArgs[SlotIndex] = buildParsedCodeArgument(
            *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
            Slot.FunctionBodyContext);
      }
      uint32_t SectionTemplateId = Fragment.Pieces[PieceBegin].TemplateId;
      bool SectionValid = false;
      if (SectionTemplateId == 0) {
        if (!Section.Tokens.empty()) {
          SyntaxBuilder::FragmentContext SectionContext =
              SectionSlots.front().FunctionBodyContext
                  ? SyntaxBuilder::FragmentContext::FunctionBody
                  : SyntaxBuilder::FragmentContext::Module;
          SectionValid = Builder.buildParsedFragment(
              Section, SourceManagerRef, DiagnosticFile, Diagnostics,
              SectionContext);
        }
      } else {
        auto Found = Templates.find(SectionTemplateId);
        SectionValid = Found != Templates.end() &&
                       (InFunction ? Found->second->BodyValid
                                   : Found->second->ModuleValid);
        if (SectionValid)
          SectionValid = Builder.buildTemplateFragment(
              Section, *Found->second, SectionSlots, SectionArgs,
              Section.Tokens, SectionSynthetics, SectionLines, SourceManagerRef,
              DiagnosticFile, Diagnostics, Context);
        if (!SectionValid)
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(Invocation),
                             {"cannot instantiate quote template"});
      }
      uint32_t OutputStart = static_cast<uint32_t>(Output.size());
      for (uint32_t I = 0; I != Section.Tokens.size(); ++I) {
        Output.push_back(Section.Tokens[I]);
        uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
        Lines[Position] = Section.Lines.lookup(I);
        Synthetic[Position] = Section.Spellings[I];
        if (DiagnosticFile != Tokens.getFileID())
          Locations[Position] = SourceManagerRef.getLocation(
              DiagnosticFile, Section.Tokens[I].Offset);
      }
      if (SectionValid && Section.Parsed) {
        MacroInsertion Insertion;
        Insertion.TokenStart = OutputStart;
        Insertion.TokenEnd = static_cast<uint32_t>(Output.size() - 1);
        Insertion.FunctionBody = InFunction;
        Insertion.Parsed = Section.Parsed;
        Insertion.ParsedToFinal.assign(Section.Parsed->Tokens.size(),
                                       TokenIndex::InvalidIndex);
        for (uint32_t Index = 0; Index != Section.Parsed->Tokens.size();
             ++Index) {
          if (Index >= Section.ParsedToRaw.size())
            break;
          uint32_t Raw = Section.ParsedToRaw[Index];
          if (Raw == TokenIndex::InvalidIndex || Raw >= Section.Tokens.size())
            continue;
          Insertion.ParsedToFinal[Index] = OutputStart + Raw;
        }
        Insertions.push_back(std::move(Insertion));
      }
      PieceBegin = PieceEnd;
    }
    return;
  }
  auto TemplateIt = Templates.find(TemplateId);
  bool TemplateValid = RawCursor == FragmentTokens.size() && TemplateId != 0 &&
                       !MixedTemplates && TemplateIt != Templates.end() &&
                       (InFunction ? TemplateIt->second->BodyValid
                                   : TemplateIt->second->ModuleValid);
  llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> CodeArguments(
      TemplateSlots.size());
  for (size_t SlotIndex = 0; SlotIndex != TemplateSlots.size(); ++SlotIndex) {
    const SyntaxBuilder::TemplateSlot &Slot = TemplateSlots[SlotIndex];
    if (!Slot.Code || Slot.RawBegin == Slot.RawEnd)
      continue;
    const CodeFragment::Piece &Piece = Fragment.Pieces[SlotIndex];
    if (!Piece.Splice)
      continue;
    llvm::SmallVector<Token, 0> ArgumentTokens;
    llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
    llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
    for (uint32_t Raw = Slot.RawBegin; Raw != Slot.RawEnd; ++Raw) {
      uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
      ArgumentTokens.push_back(FragmentTokens[Raw]);
      ArgumentSynthetics[Index] = FragmentSynthetic.lookup(Raw);
      ArgumentLines[Index] = FragmentLines.lookup(Raw);
    }
    CodeArguments[SlotIndex] = buildParsedCodeArgument(
        *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
        Slot.FunctionBodyContext);
  }
  if (TemplateId != 0) {
    if (TemplateValid)
      TemplateValid = Builder.buildTemplateFragment(
          MergedFragment, *TemplateIt->second, TemplateSlots, CodeArguments,
          FragmentTokens, FragmentSynthetic, FragmentLines, SourceManagerRef,
          DiagnosticFile, Diagnostics, Context);
    if (!TemplateValid || !MergedFragment.Parsed) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Invocation),
                         {"cannot instantiate quote template"});
      for (uint32_t I = 0; I != MergedFragment.Tokens.size(); ++I) {
        Output.push_back(MergedFragment.Tokens[I]);
        uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
        Lines[Position] = MergedFragment.Lines.lookup(I);
        Synthetic[Position] = MergedFragment.Spellings[I];
        if (DiagnosticFile != Tokens.getFileID())
          Locations[Position] = SourceManagerRef.getLocation(
              DiagnosticFile, MergedFragment.Tokens[I].Offset);
      }
      return;
    }
  } else {
    // A macro may return a source-level code argument directly rather than a
    // quote. Such fragments have no template; parse the source argument once.
    if (FragmentTokens.empty())
      return;
    if (!Builder.buildParsedFragment(MergedFragment, SourceManagerRef,
                                     DiagnosticFile, Diagnostics, Context)) {
      for (uint32_t I = 0; I != MergedFragment.Tokens.size(); ++I) {
        Output.push_back(MergedFragment.Tokens[I]);
        uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
        Lines[Position] = MergedFragment.Lines.lookup(I);
        Synthetic[Position] = MergedFragment.Spellings[I];
        if (DiagnosticFile != Tokens.getFileID())
          Locations[Position] = SourceManagerRef.getLocation(
              DiagnosticFile, MergedFragment.Tokens[I].Offset);
      }
      return;
    }
  }
  if (MergedFragment.Parsed && MergedFragment.ParsedToRaw.size() ==
                                   MergedFragment.Parsed->Tokens.size()) {
    const TokenizedBuffer &ParsedTokens = MergedFragment.Parsed->Tokens;
    MacroInsertion Insertion;
    Insertion.Parsed = MergedFragment.Parsed;
    Insertion.FunctionBody = MergedFragment.ParsedAsFunctionBody;
    Insertion.ParsedToFinal.assign(ParsedTokens.size(),
                                   TokenIndex::InvalidIndex);
    uint32_t Begin = 0;
    uint32_t End = static_cast<uint32_t>(ParsedTokens.size());
    if (MergedFragment.ParsedAsFunctionBody) {
      Begin = End;
      uint32_t Last = 0;
      for (uint32_t Index = 0; Index != ParsedTokens.size(); ++Index) {
        if (Index >= MergedFragment.ParsedToRaw.size() ||
            MergedFragment.ParsedToRaw[Index] == TokenIndex::InvalidIndex)
          continue;
        if (Begin == End)
          Begin = Index;
        Last = Index;
      }
      End = Begin == ParsedTokens.size() ? Begin : Last + 1;
    }
    Insertion.TokenStart = static_cast<uint32_t>(Output.size());
    for (uint32_t Index = Begin; Index < End; ++Index) {
      if (Index >= MergedFragment.ParsedToRaw.size())
        continue;
      uint32_t RawIndex = MergedFragment.ParsedToRaw[Index];
      if (RawIndex == TokenIndex::InvalidIndex ||
          RawIndex >= MergedFragment.Tokens.size())
        continue;
      Token Token = MergedFragment.Tokens[RawIndex];
      Token.Kind = ParsedTokens.getToken(TokenIndex(Index)).Kind;
      Output.push_back(Token);
      uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
      Lines[Position] = MergedFragment.Lines.lookup(RawIndex);
      Synthetic[Position] = ParsedTokens.getSpelling(TokenIndex(Index)).str();
      if (DiagnosticFile != Tokens.getFileID())
        Locations[Position] =
            SourceManagerRef.getLocation(DiagnosticFile, Token.Offset);
      Insertion.ParsedToFinal[Index] = Position;
    }
    if (Output.size() > Insertion.TokenStart) {
      Insertion.TokenEnd = static_cast<uint32_t>(Output.size() - 1);
      Insertions.push_back(std::move(Insertion));
    }
    return;
  }
  for (uint32_t I = 0; I != MergedFragment.Tokens.size(); ++I) {
    Output.push_back(MergedFragment.Tokens[I]);
    uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
    Lines[Position] = MergedFragment.Lines.lookup(I);
    Synthetic[Position] = I < MergedFragment.Spellings.size()
                              ? MergedFragment.Spellings[I]
                              : std::string();
    if (DiagnosticFile != Tokens.getFileID())
      Locations[Position] = SourceManagerRef.getLocation(
          DiagnosticFile, MergedFragment.Tokens[I].Offset);
  }
}

std::string Expander::remapMacroError(const MacroDefinition &Macro,
                                      llvm::StringRef Message) const {
  if (Macro.OriginFile.empty())
    return Message.str();
  size_t Marker = Message.find(" at line ");
  if (Marker == llvm::StringRef::npos)
    return Message.str();
  llvm::StringRef Suffix = Message.drop_front(Marker + 9);
  size_t Colon = Suffix.find(':');
  if (Colon == llvm::StringRef::npos)
    return Message.str();
  uint64_t Line = 0;
  if (Suffix.take_front(Colon).getAsInteger(10, Line))
    return Message.str();
  uint64_t Mapped =
      Macro.OriginLine +
      (Line >= Macro.DefinitionLine ? Line - Macro.DefinitionLine : 0);
  return (Message.take_front(Marker) + " at " + Macro.OriginFile + ":" +
          llvm::Twine(Mapped) + Suffix.drop_front(Colon))
      .str();
}

// Compiler-generated locals use the reserved __pllvm_ namespace and are
// written out by --emit-llvm-text, so the expander must accept them when that
// output is compiled again. Only the generated macro pattern is exempt.
static bool isGeneratedMacroName(llvm::StringRef Name) {
  if (!Name.consume_front("%__pllvm_macro_"))
    return false;
  size_t Digits = 0;
  while (Digits != Name.size() && llvm::isDigit(Name[Digits]))
    ++Digits;
  return Digits != 0 && Digits != Name.size() && Name[Digits] == '_';
}

ExpandedTokens Expander::run() {
  collectDefinitions();
  for (uint32_t I = 0; I < Tokens.size(); ++I) {
    if (Removed[I] || at(I, TokenKind::Eof) ||
        Tokens.hasSyntheticSpelling(TokenIndex(I)))
      continue;
    if (!at(I, TokenKind::LocalName))
      continue;
    llvm::StringRef Name = Tokens.getSpelling(TokenIndex(I));
    if (Name.starts_with("%__pllvm_") && !isGeneratedMacroName(Name))
      Diagnostics.report(DiagnosticID::err_reserved_symbol,
                         Tokens.getLocation(TokenIndex(I)), {Name.str()});
  }
  llvm::SmallVector<Token, 0> Output;
  Output.reserve(Tokens.size());
  llvm::DenseMap<uint32_t, std::string> Synthetic;
  llvm::DenseMap<uint32_t, uint32_t> Lines;
  Lines.reserve(static_cast<unsigned>(Tokens.size()));
  llvm::DenseMap<uint32_t, SourceLocation> Locations;
  llvm::SmallVector<MacroInsertion, 0> Insertions;
  llvm::SmallVector<uint32_t, 0> OldToNew(Tokens.size(),
                                          TokenIndex::InvalidIndex);
  llvm::SmallVector<uint32_t, 0> OldToNewEnd(Tokens.size(),
                                             TokenIndex::InvalidIndex);
  llvm::SmallVector<std::pair<uint32_t, uint32_t>, 0> EmptyExpansions;
  TokenLineResolver LineSource(Tokens);
  unsigned ExpansionLineBase = 0;
  for (uint32_t I = 0; I < Tokens.size(); ++I) {
    if (Output.size() > TokenLimit) {
      Diagnostics.report(DiagnosticID::err_macro_expansion_too_large,
                         Tokens.getLocation(TokenIndex(I)),
                         {std::to_string(TokenLimit)});
      TooLarge = true;
      break;
    }
    if (Removed[I] || at(I, TokenKind::Eof))
      continue;
    if (at(I, TokenKind::GlobalName) && I + 1 < Tokens.size() &&
        at(I + 1, TokenKind::Exclaim)) {
      llvm::StringRef Name = Tokens.getSpelling(TokenIndex(I)).drop_front();
      auto Macro = Macros.find(Name);
      if (Macro != Macros.end()) {
        uint32_t End = I;
        llvm::SmallVector<Argument, 0> Arguments;
        if (!parseInvocation(I, End, Macro->second.Parameters, Arguments)) {
          Diagnostics.report(DiagnosticID::err_macro_invalid,
                             Tokens.getLocation(TokenIndex(I)),
                             {"expected '(' after '!'"});
          continue;
        }
        if (Arguments.size() != Macro->second.Parameters.size()) {
          Diagnostics.report(
              DiagnosticID::err_macro_invalid,
              Tokens.getLocation(TokenIndex(I)),
              {("macro '" + Name + "' expects " +
                llvm::Twine(Macro->second.Parameters.size()) +
                " arguments, got " + llvm::Twine(Arguments.size()))
                   .str()});
          I = End;
          continue;
        }
        bool KindMismatch = false;
        for (size_t P = 0; P != Arguments.size(); ++P) {
          if (Arguments[P].Kind != Macro->second.Parameters[P].ParamKind) {
            Diagnostics.report(DiagnosticID::err_macro_invalid,
                               Tokens.getLocation(TokenIndex(I)),
                               {"macro splice kind mismatch for '$" +
                                Macro->second.Parameters[P].Name + "'"});
            KindMismatch = true;
            break;
          }
        }
        if (KindMismatch) {
          I = End;
          continue;
        }
        llvm::SmallVector<Value, 4> Values;
        for (size_t P = 0; P != Arguments.size(); ++P)
          Values.push_back(argumentValue(
              Arguments[P], Macro->second.Parameters[P], TokenIndex(I)));
        if (Diagnostics.hasErrors()) {
          I = End;
          continue;
        }
        meta::FunctionDefinition Function;
        Function.Name = Name.str();
        Function.Tokens = Macro->second.Buffer.get();
        Function.Parameters = Macro->second.Parameters;
        Function.BodyOpen = Macro->second.BodyOpen;
        Function.BodyClose = Macro->second.BodyClose;
        Function.ReturnKind = ValueKind::Code;
        Function.QuoteTemplates = Macro->second.QuoteIds;
        Function.AccumulateQuoteStatements = true;
        MacroExecutionCount.fetch_add(1);
        auto Result = Engine.execute(Function, Values);
        if (!Result) {
          std::string ErrorMessage = remapMacroError(
              Macro->second, llvm::toString(Result.takeError()));
          DiagnosticBuilder Builder = Diagnostics.report(
              DiagnosticID::err_macro_invalid,
              Tokens.getLocation(TokenIndex(I)), {ErrorMessage});
          if (!Macro->second.Origin.empty())
            Builder.addNote(Tokens.getLocation(TokenIndex(I)),
                            "macro defined in " + Macro->second.Origin);
          I = End;
          continue;
        }
        if (Result->Kind != ValueKind::Code || !Result->Fragment) {
          Diagnostics.report(
              DiagnosticID::err_macro_invalid,
              Tokens.getLocation(TokenIndex(I)),
              {("macro '" + Name + "' did not produce code").str()});
          I = End;
          continue;
        }
        DidExpand = true;
        uint32_t ExpansionStart = static_cast<uint32_t>(Output.size());
        appendExpansion(*Result->Fragment, Macro->second, TokenIndex(I),
                        isInsideFunction(I), std::to_string(++ExpansionCounter),
                        Output, Synthetic, Lines, Locations, Insertions,
                        ExpansionLineBase++);
        uint32_t ExpansionEnd = Output.empty()
                                    ? ExpansionStart
                                    : static_cast<uint32_t>(Output.size() - 1);
        if (Output.size() == ExpansionStart)
          EmptyExpansions.push_back({I, End});
        for (uint32_t Old = I; Old <= End && Old < OldToNew.size(); ++Old) {
          OldToNew[Old] = ExpansionStart;
          OldToNewEnd[Old] = ExpansionEnd;
        }
        I = End;
        continue;
      }
    }
    Output.push_back(Tokens.getToken(TokenIndex(I)));
    uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
    OldToNew[I] = Position;
    OldToNewEnd[I] = Position;
    // Source tokens recover their spelling, line, and location from the
    // source buffer.  Only carry forward entries that were synthesized by an
    // earlier expansion pass.
    if (Tokens.hasSyntheticSpelling(TokenIndex(I)))
      Synthetic[Position] = spelling(I);
    Lines[Position] = LineSource.lineOf(TokenIndex(I));
    if (Tokens.hasSyntheticLocation(TokenIndex(I)))
      Locations[Position] = Tokens.getLocation(TokenIndex(I));
  }
  if (ExpansionLineBase != 0) {
    uint32_t PreviousLogical = ~0u;
    uint32_t NextLine = 1;
    for (uint32_t I = 0; I < Output.size(); ++I) {
      auto It = Lines.find(I);
      uint32_t Logical =
          It != Lines.end() ? It->second : Tokens.getLine(TokenIndex(I));
      if (I == 0 || Logical != PreviousLogical) {
        PreviousLogical = Logical;
        ++NextLine;
      }
      Lines[I] = NextLine;
    }
  }
  for (const MacroInsertion &Entry : Inherited) {
    if (Entry.TokenStart >= OldToNew.size() ||
        Entry.TokenEnd >= OldToNew.size())
      continue;
    // An empty nested expansion removes the placeholder that the enclosing
    // parsed fragment referred to. Fall back to token parsing for that
    // fragment instead of producing an invalid tree span.
    bool ContainsEmptyExpansion = false;
    for (const auto &Empty : EmptyExpansions)
      if (Empty.first >= Entry.TokenStart && Empty.second <= Entry.TokenEnd) {
        ContainsEmptyExpansion = true;
        break;
      }
    if (ContainsEmptyExpansion)
      continue;
    uint32_t RemappedStart = OldToNew[Entry.TokenStart];
    uint32_t RemappedEnd = OldToNewEnd[Entry.TokenEnd];
    if (RemappedStart == TokenIndex::InvalidIndex ||
        RemappedEnd == TokenIndex::InvalidIndex)
      continue;
    MacroInsertion Copy = Entry;
    Copy.TokenStart = RemappedStart;
    Copy.TokenEnd = RemappedEnd;
    for (uint32_t &Final : Copy.ParsedToFinal) {
      if (Final == TokenIndex::InvalidIndex || Final >= OldToNew.size())
        continue;
      uint32_t Mapped = OldToNew[Final];
      if (Mapped != TokenIndex::InvalidIndex)
        Final = Mapped;
    }
    Insertions.push_back(std::move(Copy));
  }
  Output.push_back(
      Token{TokenKind::Eof,
            static_cast<uint32_t>(
                Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size()),
            0});
  return ExpandedTokens{
      TokenizedBuffer(const_cast<SourceManager &>(Tokens.getSourceManager()),
                      Tokens.getFileID(), std::move(Output),
                      std::move(Synthetic), std::move(Lines),
                      std::move(Locations)),
      std::move(Insertions)};
}

llvm::Expected<Value> ExpansionRuntime::findConstant(llvm::StringRef Name) {
  return ExpanderRef.findConstant(Name);
}

llvm::Expected<Value> ExpansionRuntime::call(llvm::StringRef Callee,
                                             llvm::ArrayRef<Value> Arguments,
                                             TokenIndex Location) {
  return ExpanderRef.callFunction(Callee, Arguments, Location);
}

llvm::Expected<Value> ExpansionRuntime::resolveType(llvm::StringRef Spelling,
                                                    TokenIndex Location) {
  (void)Location;
  return ExpanderRef.resolveType(Spelling);
}

llvm::StringRef ExpansionRuntime::dataLayout() const {
  return ExpanderRef.dataLayout();
}

uint64_t macroJITCallCount() { return MacroExecutionCount.load(); }
void resetMacroJITCallCount() { MacroExecutionCount.store(0); }

ExpandedTokens expandHygienicMacros(TokenizedBuffer Tokens,
                                    DiagnosticEngine &Diagnostics,
                                    llvm::ArrayRef<MacroOrigin> Origins,
                                    llvm::StringRef DataLayout) {
  // Expansion only runs when a macro definition or invocation is present.
  // Returning the moved-in buffer avoids copying every token and building
  // spelling and line maps for the common case.
  bool HasMacroWork = false;
  for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
    const Token &Current = Tokens.getToken(TokenIndex(I));
    if (Current.Kind == TokenKind::Identifier) {
      llvm::StringRef Spelling = Tokens.getSpelling(TokenIndex(I));
      if (Spelling == "macro") {
        HasMacroWork = true;
        break;
      }
      if (Spelling == "meta" &&
          Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::Identifier &&
          Tokens.getSpelling(TokenIndex(I + 1)) == "define") {
        HasMacroWork = true;
        break;
      }
    }
    if (Current.Kind == TokenKind::GlobalName &&
        Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::Exclaim) {
      HasMacroWork = true;
      break;
    }
    if (Current.Kind == TokenKind::LocalName) {
      llvm::StringRef Name = Tokens.getSpelling(TokenIndex(I));
      if (Name.starts_with("%__pllvm_") && !isGeneratedMacroName(Name)) {
        // The expander owns the reserved-name diagnostic, so take the slow
        // path even though no macro expansion will happen.
        HasMacroWork = true;
        break;
      }
    }
  }
  if (!HasMacroWork)
    return ExpandedTokens{std::move(Tokens), {}, true};

  size_t TokenLimit = Tokens.size() * 16;
  if (TokenLimit < 100000)
    TokenLimit = 100000;
  if (TokenLimit > 16000000)
    TokenLimit = 16000000;

  llvm::StringMap<MacroDefinition> Macros;
  llvm::StringMap<MetaDefinition> MetaFunctions;
  const TokenizedBuffer *Current = &Tokens;
  std::optional<ExpandedTokens> Last;
  llvm::SmallVector<MacroInsertion, 0> Inherited;
  for (unsigned Pass = 0; Pass != 256; ++Pass) {
    if (Current->size() > TokenLimit) {
      Diagnostics.report(DiagnosticID::err_macro_expansion_too_large,
                         Tokens.getLocation(TokenIndex(0)),
                         {std::to_string(TokenLimit)});
      if (Last)
        return std::move(*Last);
      return ExpandedTokens{std::move(Tokens), {}};
    }
    Expander Expander(*Current, Diagnostics, Macros, MetaFunctions, Origins,
                      Inherited, DataLayout, TokenLimit);
    ExpandedTokens Next = Expander.run();
    if (Expander.tooLarge()) {
      if (Last)
        return std::move(*Last);
      return Next;
    }
    if (Next.Tokens.size() > TokenLimit) {
      Diagnostics.report(DiagnosticID::err_macro_expansion_too_large,
                         Tokens.getLocation(TokenIndex(0)),
                         {std::to_string(TokenLimit)});
      if (Last)
        return std::move(*Last);
      return Next;
    }
    if (!Expander.didExpand()) {
      if (Last && Last->Tokens.size() == Next.Tokens.size())
        return std::move(*Last);
      // Removing macro definitions already changed the stream, so this result
      // is never identical to the input token sequence.
      return Next;
    }
    Inherited = Next.Insertions;
    Last = std::move(Next);
    Current = &Last->Tokens;
  }
  Diagnostics.report(DiagnosticID::err_macro_invalid,
                     Tokens.getLocation(TokenIndex(0)),
                     {"macro expansion exceeds 256 passes"});
  if (Last)
    return ExpandedTokens{std::move(Last->Tokens), {}};
  return ExpandedTokens{std::move(Tokens), {}};
}

} // namespace pllvm
