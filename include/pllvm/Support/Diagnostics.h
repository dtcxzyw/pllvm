// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_DIAGNOSTICS_H
#define PLLVM_SUPPORT_DIAGNOSTICS_H

#include "pllvm/Support/SourceManager.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdint>
#include <string>

namespace pllvm {

enum class Severity : uint8_t { Note, Warning, Error, Fatal };

/// Controls whether a diagnostic is shown by default or only when extra
/// warnings are enabled. Severity stays independent: an extra warning is still
/// a warning when it is shown.
enum class DiagnosticLevel : uint8_t { Default, Extra };

/// Selects the rendering used by DiagnosticEngine::print. Human output is the
/// default; JSON writes one machine-readable object per diagnostic line.
enum class DiagnosticFormat : uint8_t { Human, Json };

enum class DiagnosticID : uint16_t {
#define PLLVM_DIAG(ID, SEVERITY, MESSAGE) ID,
#define PLLVM_DIAG_EXTRA(ID, SEVERITY, MESSAGE) ID,
#include "pllvm/Support/Diagnostics.def"
#undef PLLVM_DIAG
#undef PLLVM_DIAG_EXTRA
  Last
};

llvm::StringRef getDiagnosticName(DiagnosticID Id);
llvm::StringRef getDiagnosticMessage(DiagnosticID Id);
Severity getDiagnosticSeverity(DiagnosticID Id);
DiagnosticLevel getDiagnosticLevel(DiagnosticID Id);

struct Note {
  SourceLocation Location;
  std::string Message;
};

struct FixIt {
  SourceRange Range;
  std::string Replacement;
};

struct Diagnostic {
  DiagnosticID ID = DiagnosticID::err_tool;
  Severity Level = Severity::Error;
  SourceLocation Location;
  /// Full range of the primary location. Point reports use an empty range at
  /// Location, so the JSON end_offset equals the start offset.
  SourceRange Range;
  std::string Message;
  llvm::SmallVector<Note, 1> Notes;
  llvm::SmallVector<FixIt, 1> FixIts;
};

class DiagnosticEngine;

/// A lightweight handle used to attach notes and fix-its to a diagnostic.
class DiagnosticBuilder {
public:
  DiagnosticBuilder() = default;
  DiagnosticBuilder(DiagnosticEngine &Engine, uint32_t Index)
      : Engine(&Engine), Index(Index) {}
  DiagnosticBuilder(const DiagnosticBuilder &) = delete;
  DiagnosticBuilder &operator=(const DiagnosticBuilder &) = delete;
  DiagnosticBuilder(DiagnosticBuilder &&Other) noexcept;
  DiagnosticBuilder &operator=(DiagnosticBuilder &&Other) noexcept;
  ~DiagnosticBuilder() = default;

  DiagnosticBuilder &addNote(SourceLocation Location, llvm::Twine Message);
  DiagnosticBuilder &addFixIt(SourceRange Range, llvm::StringRef Replacement);

private:
  DiagnosticEngine *Engine = nullptr;
  uint32_t Index = 0;
};

class DiagnosticEngine {
public:
  explicit DiagnosticEngine(SourceManager &SourceManager)
      : SourceManagerRef(&SourceManager) {}

  DiagnosticBuilder report(DiagnosticID Id, SourceLocation Location) {
    return report(Id, Location, {}, SourceRange(Location, Location));
  }
  DiagnosticBuilder report(DiagnosticID Id, SourceRange Range) {
    return report(Id, Range.getBegin(), {}, Range);
  }
  DiagnosticBuilder report(DiagnosticID Id, SourceLocation Location,
                           llvm::ArrayRef<std::string> Args) {
    return report(Id, Location, Args, SourceRange(Location, Location));
  }

  bool hasErrors() const { return ErrorCount != 0; }
  unsigned getErrorCount() const { return ErrorCount; }
  unsigned getWarningCount() const { return WarningCount; }
  unsigned getSuppressedCount() const { return SuppressedCount; }

  void setErrorLimit(unsigned Limit) { ErrorLimit = Limit; }
  unsigned getErrorLimit() const { return ErrorLimit; }

  /// Shows diagnostics whose level is Extra. Extra warnings are off by default.
  void setExtraWarnings(bool Enable) { ExtraWarnings = Enable; }
  bool getExtraWarnings() const { return ExtraWarnings; }

  void setFormat(DiagnosticFormat NewFormat) { Format = NewFormat; }
  DiagnosticFormat getFormat() const { return Format; }

  llvm::ArrayRef<Diagnostic> getDiagnostics() const { return Diagnostics; }

  /// Sorts diagnostics by source location and ID for deterministic output.
  /// Notes and fix-its keep their attachment order.
  void finalize();

  /// Prints diagnostics in a stable order.
  void print(llvm::raw_ostream &Os);

  void clear();

  Diagnostic &getDiagnostic(uint32_t Index) { return Diagnostics[Index]; }

private:
  friend class DiagnosticBuilder;

  DiagnosticBuilder report(DiagnosticID Id, SourceLocation Location,
                           llvm::ArrayRef<std::string> Args, SourceRange Range);
  bool shouldEmit(Severity Level);

  SourceManager *SourceManagerRef;
  llvm::SmallVector<Diagnostic, 16> Diagnostics;
  unsigned ErrorLimit = 20;
  unsigned ErrorCount = 0;
  unsigned WarningCount = 0;
  unsigned SuppressedCount = 0;
  bool LimitReported = false;
  bool Finalized = false;
  bool ExtraWarnings = false;
  DiagnosticFormat Format = DiagnosticFormat::Human;
};

/// Renders a source line with a caret and prints one diagnostic.
void printDiagnostic(llvm::raw_ostream &Os, const SourceManager &SourceManager,
                     const Diagnostic &Diagnostic);

} // namespace pllvm

#endif // PLLVM_SUPPORT_DIAGNOSTICS_H
