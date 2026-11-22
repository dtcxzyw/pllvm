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

enum class DiagnosticID : uint16_t {
#define PLLVM_DIAG(ID, SEVERITY, MESSAGE) ID,
#include "pllvm/Support/Diagnostics.def"
#undef PLLVM_DIAG
  Last
};

llvm::StringRef getDiagnosticName(DiagnosticID id);
llvm::StringRef getDiagnosticMessage(DiagnosticID id);
Severity getDiagnosticSeverity(DiagnosticID id);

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
  std::string Message;
  llvm::SmallVector<Note, 1> Notes;
  llvm::SmallVector<FixIt, 1> FixIts;
};

class DiagnosticEngine;

/// A lightweight handle used to attach notes and fix-its to a diagnostic.
class DiagnosticBuilder {
public:
  DiagnosticBuilder() = default;
  DiagnosticBuilder(DiagnosticEngine &engine, uint32_t index)
      : Engine(&engine), Index(index) {}
  DiagnosticBuilder(const DiagnosticBuilder &) = delete;
  DiagnosticBuilder &operator=(const DiagnosticBuilder &) = delete;
  DiagnosticBuilder(DiagnosticBuilder &&other) noexcept;
  DiagnosticBuilder &operator=(DiagnosticBuilder &&other) noexcept;
  ~DiagnosticBuilder() = default;

  DiagnosticBuilder &addNote(SourceLocation location, llvm::Twine message);
  DiagnosticBuilder &addFixIt(SourceRange range, llvm::StringRef replacement);

private:
  DiagnosticEngine *Engine = nullptr;
  uint32_t Index = 0;
};

class DiagnosticEngine {
public:
  explicit DiagnosticEngine(SourceManager &sourceManager)
      : SourceManagerRef(&sourceManager) {}

  DiagnosticBuilder report(DiagnosticID id, SourceLocation location);
  DiagnosticBuilder report(DiagnosticID id, SourceRange range) {
    return report(id, range.getBegin());
  }
  DiagnosticBuilder report(DiagnosticID id, SourceLocation location,
                           llvm::ArrayRef<std::string> args);

  bool hasErrors() const { return ErrorCount != 0; }
  unsigned getErrorCount() const { return ErrorCount; }
  unsigned getWarningCount() const { return WarningCount; }
  unsigned getSuppressedCount() const { return SuppressedCount; }

  void setErrorLimit(unsigned limit) { ErrorLimit = limit; }
  unsigned getErrorLimit() const { return ErrorLimit; }

  llvm::ArrayRef<Diagnostic> getDiagnostics() const { return Diagnostics; }

  /// Sorts diagnostics by source location and ID for deterministic output.
  /// Notes and fix-its keep their attachment order.
  void finalize();

  /// Prints diagnostics in a stable order.
  void print(llvm::raw_ostream &os);

  void clear();

  Diagnostic &getDiagnostic(uint32_t index) { return Diagnostics[index]; }

private:
  friend class DiagnosticBuilder;

  bool shouldEmit(Severity level);

  SourceManager *SourceManagerRef;
  llvm::SmallVector<Diagnostic, 16> Diagnostics;
  unsigned ErrorLimit = 20;
  unsigned ErrorCount = 0;
  unsigned WarningCount = 0;
  unsigned SuppressedCount = 0;
  bool LimitReported = false;
  bool Finalized = false;
};

/// Renders a source line with a caret and prints one diagnostic.
void printDiagnostic(llvm::raw_ostream &os, const SourceManager &sourceManager,
                     const Diagnostic &diagnostic);

} // namespace pllvm

#endif // PLLVM_SUPPORT_DIAGNOSTICS_H
