// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Conditional.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Macros.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Config.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/Host.h"

#include <cstddef>
#include <cstdint>
#include <string>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  std::string Text = "template define i32 @fuzz<T>(i32 %x) {\nentry:\n";
  Text.append(reinterpret_cast<const char *>(Data), Size);
  Text += "\n}\n"
          "define i32 @main() {\nentry:\n"
          "  %r = call i32 @fuzz<i32>(i32 1)\n"
          "  ret i32 %r\n}\n";
  FileID File = Source.addBuffer("fuzz-template.pll", Text);
  std::string Triple = llvm::sys::getDefaultTargetTriple();
  Config Config;
  Config.setTarget(Triple);
  TokenizedBuffer Tokens = Lexer::tokenize(Source, File, Diagnostics);
  Tokens = pruneConditionalTokens(Tokens, Config, Diagnostics);
  ExpandedTokens Expanded = expandHygienicMacros(Tokens, Diagnostics);
  ParsedFile Parsed = Parser::parseTokens(Source, std::move(Expanded.Tokens),
                                          Diagnostics, Expanded.Insertions);
  SemaOptions Options;
  Options.TargetTriple = Triple;
  Sema Sema(Source, Parsed, Diagnostics, std::move(Options));
  auto Result = Sema.run();
  if (!Result)
    llvm::consumeError(Result.takeError());
  return 0;
}
