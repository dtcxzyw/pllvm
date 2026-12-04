// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Macros.h"

#include "MacrosInternal.h"
#include "TokenLineResolver.h"

#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"

#include "llvm/ADT/StringExtras.h"

#include <atomic>
#include <optional>

namespace pllvm::detail {

namespace {

std::atomic<uint64_t> MacroExecutionCount{0};

} // namespace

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
    if (Name.starts_with("%__pllvm_") && !detail::isGeneratedMacroName(Name))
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

} // namespace pllvm::detail

namespace pllvm {

uint64_t macroJITCallCount() { return detail::MacroExecutionCount.load(); }
void resetMacroJITCallCount() { detail::MacroExecutionCount.store(0); }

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
      if (Name.starts_with("%__pllvm_") &&
          !detail::isGeneratedMacroName(Name)) {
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

  llvm::StringMap<detail::MacroDefinition> Macros;
  llvm::StringMap<detail::MetaDefinition> MetaFunctions;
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
    detail::Expander Expander(*Current, Diagnostics, Macros, MetaFunctions,
                              Origins, Inherited, DataLayout, TokenLimit);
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
