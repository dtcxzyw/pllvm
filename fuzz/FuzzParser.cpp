// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include <cstddef>
#include <cstdint>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *Data, size_t Size) {
  SourceManager Source;
  DiagnosticEngine Diagnostics(Source);
  FileID Buffer = Source.addBuffer(
      "fuzz.pll", llvm::StringRef(reinterpret_cast<const char *>(Data), Size));
  (void)Parser::parse(Source, Buffer, Diagnostics);
  return 0;
}
