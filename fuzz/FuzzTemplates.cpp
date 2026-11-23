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

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  std::string text = "template define i32 @fuzz<T>(i32 %x) {\nentry:\n";
  text.append(reinterpret_cast<const char *>(data), size);
  text += "\n}\n"
          "define i32 @main() {\nentry:\n"
          "  %r = call i32 @fuzz<i32>(i32 1)\n"
          "  ret i32 %r\n}\n";
  FileID file = source.addBuffer("fuzz-template.pll", text);
  std::string triple = llvm::sys::getDefaultTargetTriple();
  Config config;
  config.setTarget(triple);
  TokenizedBuffer tokens = Lexer::tokenize(source, file, diagnostics);
  tokens = pruneConditionalTokens(tokens, config, diagnostics);
  ExpandedTokens expanded = expandHygienicMacros(tokens, diagnostics);
  ParsedFile parsed = Parser::parseTokens(source, std::move(expanded.Tokens),
                                          diagnostics, expanded.Insertions);
  SemaOptions options;
  options.TargetTriple = triple;
  Sema sema(source, parsed, diagnostics, std::move(options));
  auto result = sema.run();
  if (!result)
    llvm::consumeError(result.takeError());
  return 0;
}
