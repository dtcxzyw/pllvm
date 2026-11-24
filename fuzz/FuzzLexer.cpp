// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include <cstddef>
#include <cstdint>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID File = Source.addBuffer(
      "fuzz.pll", llvm::StringRef(reinterpret_cast<const char *>(Data), Size));
  (void)Lexer::tokenize(Source, File, Diagnostics);
  return 0;
}
