// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_PARSE_MACROS_H
#define PLLVM_PARSE_MACROS_H

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Syntax/TokenizedBuffer.h"
#include "llvm/ADT/SmallVector.h"

#include <memory>

namespace pllvm {

struct ParsedFile;

/// One expanded macro invocation and the parse tree returned by its JIT
/// function. Token ranges and mappings refer to the expanded token buffer.
struct MacroInsertion {
  uint32_t TokenStart = 0;
  uint32_t TokenEnd = 0;
  bool FunctionBody = false;
  std::shared_ptr<ParsedFile> Parsed;
  /// Fragment parsed-token index to expanded-token index.
  llvm::SmallVector<uint32_t, 0> ParsedToFinal;
};

struct ExpandedTokens {
  TokenizedBuffer Tokens;
  llvm::SmallVector<MacroInsertion, 0> Insertions;
  /// True when expansion made no change at all, so the result has the same
  /// token sequence as the input. Callers that already parsed the input can
  /// reuse that parse instead of parsing the result again.
  bool Unchanged = false;
};

/// Expands hygienic `macro` definitions and `@name!(...)` invocations over the
/// token stream. The expansion operates on tokens and never re-enters the
/// lexer or builds IR. Definitions and invocations are erased from the result.
/// Each quote expansion records the ParseTree-backed fragment instantiated from
/// its pre-parsed template so the parser can splice the tree instead of
/// reparsing generated syntax. A macro that returns a source-level code
/// argument directly parses that argument once; malformed quote templates are
/// diagnosed instead of silently falling back to token substitution.
/// The source range and display name of an imported macro definition that
/// was appended to the token buffer.
struct MacroOrigin {
  uint32_t BeginOffset = 0;
  uint32_t EndOffset = 0;
  std::string Display;
};

ExpandedTokens expandHygienicMacros(TokenizedBuffer Tokens,
                                    DiagnosticEngine &Diagnostics,
                                    llvm::ArrayRef<MacroOrigin> Origins = {},
                                    llvm::StringRef DataLayout = {});

/// Number of JIT-compiled macro functions invoked during expansion.
uint64_t macroJITCallCount();
void resetMacroJITCallCount();

} // namespace pllvm

#endif // PLLVM_PARSE_MACROS_H
