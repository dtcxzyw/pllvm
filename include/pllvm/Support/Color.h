// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SUPPORT_COLOR_H
#define PLLVM_SUPPORT_COLOR_H

#include "llvm/Support/raw_ostream.h"

namespace pllvm {

/// How the compiler selects colored output. The spelling matches the --color
/// command-line option.
enum class ColorMode {
  /// Color only when the output stream is a color-capable terminal.
  Auto,
  /// Color even when the stream is redirected or does not report color
  /// support.
  Always,
  /// Never color.
  Never,
};

/// Selects how colored diagnostics are emitted for the rest of the process.
/// Also configures llvm::WithColor's auto-detection and, on Windows, whether
/// raw_ostream writes ANSI escape sequences instead of console attributes.
/// Safe to call more than once; the last call wins.
void setColorMode(ColorMode Mode);

/// Returns the color mode selected by setColorMode.
ColorMode getColorMode();

/// Returns stderr with a colored "pllvm: error: " prefix.
llvm::raw_ostream &reportError();

/// Returns stderr with a colored "pllvm: warning: " prefix.
llvm::raw_ostream &reportWarning();

/// Returns stderr with a colored "pllvm: " prefix for progress messages.
llvm::raw_ostream &reportVerbose();

} // namespace pllvm

#endif // PLLVM_SUPPORT_COLOR_H
