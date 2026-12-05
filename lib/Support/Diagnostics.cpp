// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Diagnostics.h"

#include "llvm/Support/WithColor.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>

namespace pllvm {

namespace {

struct DiagnosticInfo {
  llvm::StringRef Name;
  llvm::StringRef Message;
  Severity Level;
  DiagnosticLevel DisplayLevel;
};

const DiagnosticInfo DiagnosticInfos[] = {
#define PLLVM_DIAG(ID, SEVERITY, MESSAGE)                                      \
  {#ID, MESSAGE, Severity::SEVERITY, DiagnosticLevel::Default},
#define PLLVM_DIAG_EXTRA(ID, SEVERITY, MESSAGE)                                \
  {#ID, MESSAGE, Severity::SEVERITY, DiagnosticLevel::Extra},
#include "pllvm/Support/Diagnostics.def"
#undef PLLVM_DIAG
#undef PLLVM_DIAG_EXTRA
};

} // namespace

static llvm::StringRef severityName(Severity Level) {
  switch (Level) {
  case Severity::Note:
    return "note";
  case Severity::Warning:
    return "warning";
  case Severity::Error:
    return "error";
  case Severity::Fatal:
    return "fatal error";
  }
  llvm_unreachable("unknown severity");
}

static std::string formatMessage(llvm::StringRef Format,
                                 llvm::ArrayRef<std::string> Args) {
  std::string Result;
  size_t Reserve = Format.size();
  for (const std::string &Arg : Args)
    Reserve += Arg.size();
  Result.reserve(Reserve);
  for (size_t I = 0; I != Format.size(); ++I) {
    char C = Format[I];
    if (C == '{' && I + 1 < Format.size() && Format[I + 1] == '{') {
      Result.push_back('{');
      ++I;
      continue;
    }
    if (C == '}' && I + 1 < Format.size() && Format[I + 1] == '}') {
      Result.push_back('}');
      ++I;
      continue;
    }
    if (C != '{') {
      Result.push_back(C);
      continue;
    }
    size_t Close = Format.find('}', I + 1);
    if (Close == llvm::StringRef::npos) {
      Result.push_back(C);
      continue;
    }
    llvm::StringRef IndexText = Format.slice(I + 1, Close).trim();
    unsigned Index = 0;
    if (IndexText.getAsInteger(10, Index) || Index >= Args.size()) {
      Result.append(Format.data() + I, Close + 1 - I);
    } else {
      Result += Args[Index];
    }
    I = Close;
  }
  return Result;
}

llvm::StringRef getDiagnosticName(DiagnosticID Id) {
  unsigned Index = static_cast<unsigned>(Id);
  if (Index >= std::size(DiagnosticInfos))
    return "unknown";
  return DiagnosticInfos[Index].Name;
}

llvm::StringRef getDiagnosticMessage(DiagnosticID Id) {
  unsigned Index = static_cast<unsigned>(Id);
  if (Index >= std::size(DiagnosticInfos))
    return "unknown diagnostic";
  return DiagnosticInfos[Index].Message;
}

Severity getDiagnosticSeverity(DiagnosticID Id) {
  unsigned Index = static_cast<unsigned>(Id);
  if (Index >= std::size(DiagnosticInfos))
    return Severity::Error;
  return DiagnosticInfos[Index].Level;
}

DiagnosticLevel getDiagnosticLevel(DiagnosticID Id) {
  unsigned Index = static_cast<unsigned>(Id);
  if (Index >= std::size(DiagnosticInfos))
    return DiagnosticLevel::Default;
  return DiagnosticInfos[Index].DisplayLevel;
}

DiagnosticBuilder::DiagnosticBuilder(DiagnosticBuilder &&Other) noexcept
    : Engine(Other.Engine), Index(Other.Index) {
  Other.Engine = nullptr;
}

DiagnosticBuilder &
DiagnosticBuilder::operator=(DiagnosticBuilder &&Other) noexcept {
  Engine = Other.Engine;
  Index = Other.Index;
  Other.Engine = nullptr;
  return *this;
}

DiagnosticBuilder &DiagnosticBuilder::addNote(SourceLocation Location,
                                              llvm::Twine Message) {
  if (Engine)
    Engine->getDiagnostic(Index).Notes.push_back({Location, Message.str()});
  return *this;
}

DiagnosticBuilder &DiagnosticBuilder::addFixIt(SourceRange Range,
                                               llvm::StringRef Replacement) {
  if (Engine)
    Engine->getDiagnostic(Index).FixIts.push_back({Range, Replacement.str()});
  return *this;
}

bool DiagnosticEngine::shouldEmit(Severity Level) {
  if (Level == Severity::Warning)
    ++WarningCount;
  if (Level != Severity::Error && Level != Severity::Fatal)
    return true;
  if (ErrorCount >= ErrorLimit) {
    ++SuppressedCount;
    return false;
  }
  ++ErrorCount;
  return true;
}

DiagnosticBuilder DiagnosticEngine::report(DiagnosticID Id,
                                           SourceLocation Location) {
  return report(Id, Location, {});
}

DiagnosticBuilder DiagnosticEngine::report(DiagnosticID Id,
                                           SourceLocation Location,
                                           llvm::ArrayRef<std::string> Args) {
  if (getDiagnosticLevel(Id) == DiagnosticLevel::Extra && !ExtraWarnings)
    return {};
  Severity Level = getDiagnosticSeverity(Id);
  std::string Message = formatMessage(getDiagnosticMessage(Id), Args);
  // Template calls are pre-instantiated and then parsed again, which can
  // report the same failure twice in a row. Drop an exact adjacent repeat but
  // keep distinct diagnostics and non-adjacent repeats.
  if (!Diagnostics.empty()) {
    const Diagnostic &Previous = Diagnostics.back();
    if (Previous.ID == Id && Previous.Level == Level &&
        Previous.Location == Location && Previous.Message == Message)
      return {};
  }
  if (!shouldEmit(Level)) {
    if ((Level == Severity::Error || Level == Severity::Fatal) &&
        !LimitReported) {
      LimitReported = true;
      Diagnostic Limit;
      Limit.ID = DiagnosticID::err_error_limit;
      Limit.Level = Severity::Error;
      Limit.Location = Location;
      Limit.Message = getDiagnosticMessage(DiagnosticID::err_error_limit).str();
      Diagnostics.push_back(std::move(Limit));
    }
    return {};
  }

  Diagnostic Diagnostic;
  Diagnostic.ID = Id;
  Diagnostic.Level = Level;
  Diagnostic.Location = Location;
  Diagnostic.Message = std::move(Message);
  Diagnostics.push_back(std::move(Diagnostic));
  Finalized = false;
  return DiagnosticBuilder(*this,
                           static_cast<uint32_t>(Diagnostics.size() - 1));
}

void DiagnosticEngine::finalize() {
  if (Finalized)
    return;
  llvm::stable_sort(Diagnostics,
                    [](const Diagnostic &Lhs, const Diagnostic &Rhs) {
                      if (Lhs.Location != Rhs.Location)
                        return Lhs.Location < Rhs.Location;
                      return Lhs.ID < Rhs.ID;
                    });
  // Sorting by location can bring repeated diagnostics together even when
  // another diagnostic separated them at reporting time. Merge an exact
  // repeat into its neighbour so the printed list has no adjacent duplicate,
  // keeping every note and fix-it.
  llvm::SmallVector<Diagnostic, 16> Deduped;
  Deduped.reserve(Diagnostics.size());
  for (Diagnostic &Entry : Diagnostics) {
    if (!Deduped.empty()) {
      Diagnostic &Previous = Deduped.back();
      if (Previous.ID == Entry.ID && Previous.Level == Entry.Level &&
          Previous.Location == Entry.Location &&
          Previous.Message == Entry.Message) {
        Previous.Notes.append(Entry.Notes.begin(), Entry.Notes.end());
        Previous.FixIts.append(Entry.FixIts.begin(), Entry.FixIts.end());
        continue;
      }
    }
    Deduped.push_back(std::move(Entry));
  }
  Diagnostics = std::move(Deduped);
  Finalized = true;
}

void DiagnosticEngine::clear() {
  Diagnostics.clear();
  ErrorCount = 0;
  WarningCount = 0;
  SuppressedCount = 0;
  LimitReported = false;
  Finalized = false;
}

static llvm::raw_ostream::Colors severityColor(Severity Level) {
  switch (Level) {
  case Severity::Note:
    return llvm::raw_ostream::BLACK;
  case Severity::Warning:
    return llvm::raw_ostream::MAGENTA;
  case Severity::Error:
  case Severity::Fatal:
    return llvm::raw_ostream::RED;
  }
  llvm_unreachable("unknown severity");
}

/// Writes a bold "file:line:col: " location prefix.
static void printLocation(llvm::raw_ostream &Os,
                          const SourceManager &SourceManager,
                          SourceLocation Location) {
  LineCol LineCol = SourceManager.getLineCol(Location);
  llvm::WithColor Bold(Os, llvm::raw_ostream::SAVEDCOLOR, /*Bold=*/true);
  Os << SourceManager.getDisplayName(Location.getFile()) << ':' << LineCol.Line
     << ':' << LineCol.Column << ": ";
}

/// Writes the severity label in its color and the message in bold.
static void printSeverityAndMessage(llvm::raw_ostream &Os, Severity Level,
                                    llvm::StringRef Message) {
  {
    llvm::WithColor Color(Os, severityColor(Level), /*Bold=*/true);
    Os << severityName(Level) << ": ";
  }
  llvm::WithColor Bold(Os, llvm::raw_ostream::SAVEDCOLOR, /*Bold=*/true);
  Os << Message;
}

void printDiagnostic(llvm::raw_ostream &Os, const SourceManager &SourceManager,
                     const Diagnostic &Diagnostic) {
  bool HasLocation = Diagnostic.Location.isValid();
  LineCol LocationLineCol;
  if (HasLocation) {
    LocationLineCol = SourceManager.getLineCol(Diagnostic.Location);
    printLocation(Os, SourceManager, Diagnostic.Location);
  }
  printSeverityAndMessage(Os, Diagnostic.Level, Diagnostic.Message);
  Os << '\n';

  if (HasLocation) {
    llvm::StringRef Line = SourceManager.getLine(Diagnostic.Location);
    size_t Column = LocationLineCol.Column ? LocationLineCol.Column - 1 : 0;
    // Show a window around the caret instead of echoing a very long line.
    constexpr size_t MaxLineColumns = 240;
    constexpr size_t ContextBefore = 80;
    size_t Start = 0;
    size_t End = Line.size();
    bool TruncatedBefore = false;
    bool TruncatedAfter = false;
    if (Line.size() > MaxLineColumns) {
      size_t CaretColumn = std::min(Column, Line.size());
      if (CaretColumn > ContextBefore) {
        Start = CaretColumn - ContextBefore;
        TruncatedBefore = true;
      }
      End = std::min(Line.size(), Start + MaxLineColumns);
      TruncatedAfter = End < Line.size();
    }
    if (TruncatedBefore)
      Os << "...";
    Os << Line.substr(Start, End - Start);
    if (TruncatedAfter)
      Os << "...";
    Os << '\n';
    if (TruncatedBefore)
      Os << "   ";
    for (size_t I = Start; I < Column && I < Line.size(); ++I)
      Os << (Line[I] == '\t' ? '\t' : ' ');
    {
      llvm::WithColor Caret(Os, llvm::raw_ostream::GREEN, /*Bold=*/true);
      Os << '^';
    }
    Os << '\n';
  }

  for (const Note &Note : Diagnostic.Notes) {
    if (Note.Location.isValid())
      printLocation(Os, SourceManager, Note.Location);
    printSeverityAndMessage(Os, Severity::Note, Note.Message);
    Os << '\n';
  }

  for (const FixIt &FixIt : Diagnostic.FixIts) {
    if (!FixIt.Range.isValid())
      continue;
    LineCol LineCol = SourceManager.getLineCol(FixIt.Range.getBegin());
    {
      llvm::WithColor Bold(Os, llvm::raw_ostream::SAVEDCOLOR, /*Bold=*/true);
      Os << "fix-it:"
         << SourceManager.getDisplayName(FixIt.Range.getBegin().getFile())
         << ':' << LineCol.Line << ':' << LineCol.Column << ':';
    }
    {
      llvm::WithColor Green(Os, llvm::raw_ostream::GREEN, /*Bold=*/true);
      Os << " \"" << FixIt.Replacement << '"';
    }
    Os << '\n';
  }
}

void DiagnosticEngine::print(llvm::raw_ostream &Os) {
  finalize();
  for (const Diagnostic &Diagnostic : Diagnostics)
    printDiagnostic(Os, *SourceManagerRef, Diagnostic);
}

} // namespace pllvm
