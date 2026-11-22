// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Diagnostics.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cassert>

namespace pllvm {

namespace {

struct DiagnosticInfo {
  llvm::StringRef Name;
  llvm::StringRef Message;
  Severity Level;
};

const DiagnosticInfo DiagnosticInfos[] = {
#define PLLVM_DIAG(ID, SEVERITY, MESSAGE) {#ID, MESSAGE, Severity::SEVERITY},
#include "pllvm/Support/Diagnostics.def"
#undef PLLVM_DIAG
};

llvm::StringRef severityName(Severity level) {
  switch (level) {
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

std::string formatMessage(llvm::StringRef format,
                          llvm::ArrayRef<std::string> args) {
  std::string result;
  result.reserve(format.size() + 16);
  for (size_t i = 0; i != format.size(); ++i) {
    char c = format[i];
    if (c == '{' && i + 1 < format.size() && format[i + 1] == '{') {
      result.push_back('{');
      ++i;
      continue;
    }
    if (c == '}' && i + 1 < format.size() && format[i + 1] == '}') {
      result.push_back('}');
      ++i;
      continue;
    }
    if (c != '{') {
      result.push_back(c);
      continue;
    }
    size_t close = format.find('}', i + 1);
    if (close == llvm::StringRef::npos) {
      result.push_back(c);
      continue;
    }
    llvm::StringRef indexText = format.slice(i + 1, close).trim();
    unsigned index = 0;
    if (indexText.getAsInteger(10, index) || index >= args.size()) {
      result.append(format.slice(i, close + 1).str());
    } else {
      result += args[index];
    }
    i = close;
  }
  return result;
}

} // namespace

llvm::StringRef getDiagnosticName(DiagnosticID id) {
  unsigned index = static_cast<unsigned>(id);
  if (index >= std::size(DiagnosticInfos))
    return "unknown";
  return DiagnosticInfos[index].Name;
}

llvm::StringRef getDiagnosticMessage(DiagnosticID id) {
  unsigned index = static_cast<unsigned>(id);
  if (index >= std::size(DiagnosticInfos))
    return "unknown diagnostic";
  return DiagnosticInfos[index].Message;
}

Severity getDiagnosticSeverity(DiagnosticID id) {
  unsigned index = static_cast<unsigned>(id);
  if (index >= std::size(DiagnosticInfos))
    return Severity::Error;
  return DiagnosticInfos[index].Level;
}

DiagnosticBuilder::DiagnosticBuilder(DiagnosticBuilder &&other) noexcept
    : Engine(other.Engine), Index(other.Index) {
  other.Engine = nullptr;
}

DiagnosticBuilder &
DiagnosticBuilder::operator=(DiagnosticBuilder &&other) noexcept {
  Engine = other.Engine;
  Index = other.Index;
  other.Engine = nullptr;
  return *this;
}

DiagnosticBuilder &DiagnosticBuilder::addNote(SourceLocation location,
                                              llvm::Twine message) {
  if (Engine)
    Engine->getDiagnostic(Index).Notes.push_back({location, message.str()});
  return *this;
}

DiagnosticBuilder &DiagnosticBuilder::addFixIt(SourceRange range,
                                               llvm::StringRef replacement) {
  if (Engine)
    Engine->getDiagnostic(Index).FixIts.push_back({range, replacement.str()});
  return *this;
}

bool DiagnosticEngine::shouldEmit(Severity level) {
  if (level == Severity::Warning)
    ++WarningCount;
  if (level != Severity::Error && level != Severity::Fatal)
    return true;
  if (ErrorCount >= ErrorLimit) {
    ++SuppressedCount;
    return false;
  }
  ++ErrorCount;
  return true;
}

DiagnosticBuilder DiagnosticEngine::report(DiagnosticID id,
                                           SourceLocation location) {
  return report(id, location, {});
}

DiagnosticBuilder DiagnosticEngine::report(DiagnosticID id,
                                           SourceLocation location,
                                           llvm::ArrayRef<std::string> args) {
  Severity level = getDiagnosticSeverity(id);
  if (!shouldEmit(level)) {
    if ((level == Severity::Error || level == Severity::Fatal) &&
        !LimitReported) {
      LimitReported = true;
      Diagnostic limit;
      limit.ID = DiagnosticID::err_error_limit;
      limit.Level = Severity::Error;
      limit.Location = location;
      limit.Message = getDiagnosticMessage(DiagnosticID::err_error_limit).str();
      Diagnostics.push_back(std::move(limit));
    }
    return {};
  }

  Diagnostic diagnostic;
  diagnostic.ID = id;
  diagnostic.Level = level;
  diagnostic.Location = location;
  diagnostic.Message = formatMessage(getDiagnosticMessage(id), args);
  Diagnostics.push_back(std::move(diagnostic));
  Finalized = false;
  return DiagnosticBuilder(*this,
                           static_cast<uint32_t>(Diagnostics.size() - 1));
}

void DiagnosticEngine::finalize() {
  if (Finalized)
    return;
  std::stable_sort(Diagnostics.begin(), Diagnostics.end(),
                   [](const Diagnostic &lhs, const Diagnostic &rhs) {
                     if (lhs.Location != rhs.Location)
                       return lhs.Location < rhs.Location;
                     return lhs.ID < rhs.ID;
                   });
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

void printDiagnostic(llvm::raw_ostream &os, const SourceManager &sourceManager,
                     const Diagnostic &diagnostic) {
  if (diagnostic.Location.isValid()) {
    LineCol lineCol = sourceManager.getLineCol(diagnostic.Location);
    os << sourceManager.getDisplayName(diagnostic.Location.getFile()) << ':'
       << lineCol.line << ':' << lineCol.column << ": ";
  }
  os << severityName(diagnostic.Level) << ": " << diagnostic.Message << '\n';

  if (diagnostic.Location.isValid()) {
    llvm::StringRef line = sourceManager.getLine(diagnostic.Location);
    LineCol lineCol = sourceManager.getLineCol(diagnostic.Location);
    os << line << '\n';
    unsigned column = lineCol.column ? lineCol.column - 1 : 0;
    for (unsigned i = 0; i != column; ++i)
      os << (i < line.size() && line[i] == '\t' ? '\t' : ' ');
    os << "^\n";
  }

  for (const Note &note : diagnostic.Notes) {
    if (note.Location.isValid()) {
      LineCol lineCol = sourceManager.getLineCol(note.Location);
      os << sourceManager.getDisplayName(note.Location.getFile()) << ':'
         << lineCol.line << ':' << lineCol.column << ": ";
    }
    os << "note: " << note.Message << '\n';
  }

  for (const FixIt &fixIt : diagnostic.FixIts) {
    if (!fixIt.Range.isValid())
      continue;
    LineCol lineCol = sourceManager.getLineCol(fixIt.Range.getBegin());
    os << "fix-it:"
       << sourceManager.getDisplayName(fixIt.Range.getBegin().getFile()) << ':'
       << lineCol.line << ':' << lineCol.column << ": \"" << fixIt.Replacement
       << "\"\n";
  }
}

void DiagnosticEngine::print(llvm::raw_ostream &os) {
  finalize();
  for (const Diagnostic &diagnostic : Diagnostics)
    printDiagnostic(os, *SourceManagerRef, diagnostic);
}

} // namespace pllvm
