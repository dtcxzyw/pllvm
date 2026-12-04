// SPDX-License-Identifier: Apache-2.0
#include "MacrosInternal.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"

#include <atomic>
#include <optional>

namespace pllvm::detail {

namespace {

std::atomic<uint64_t> NextQuoteTemplateId{1};

} // namespace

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

} // namespace pllvm::detail
