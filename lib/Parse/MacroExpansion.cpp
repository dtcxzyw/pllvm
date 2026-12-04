// SPDX-License-Identifier: Apache-2.0
#include "MacrosInternal.h"

#include "pllvm/Parse/Parser.h"

#include "llvm/ADT/StringExtras.h"

#include <functional>
#include <string>

namespace pllvm::detail {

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

} // namespace pllvm::detail
