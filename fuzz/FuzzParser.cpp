// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Parser.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include <cstddef>
#include <cstdint>

using namespace pllvm;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  SourceManager source;
  DiagnosticEngine diagnostics(source);
  FileID buffer = source.addBuffer(
      "fuzz.pll", llvm::StringRef(reinterpret_cast<const char *>(data), size));
  (void)Parser::parse(source, buffer, diagnostics);
  return 0;
}
