// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Color.h"

#include "llvm/Support/Process.h"
#include "llvm/Support/WithColor.h"

namespace pllvm {

static ColorMode CurrentMode = ColorMode::Auto;

static bool alwaysColor(const llvm::raw_ostream &) { return true; }

static bool neverColor(const llvm::raw_ostream &) { return false; }

void setColorMode(ColorMode Mode) {
  CurrentMode = Mode;
  // llvm::raw_ostream only writes ANSI escape sequences on Windows when asked
  // to; otherwise it falls back to console attributes, which cannot be
  // captured or forwarded to a redirected stream.
  llvm::sys::Process::UseANSIEscapeCodes(Mode == ColorMode::Always);
  llvm::errs().enable_colors(Mode != ColorMode::Never);
  switch (Mode) {
  case ColorMode::Auto:
    llvm::WithColor::setAutoDetectFunction(
        llvm::WithColor::defaultAutoDetectFunction());
    break;
  case ColorMode::Always:
    llvm::WithColor::setAutoDetectFunction(alwaysColor);
    break;
  case ColorMode::Never:
    llvm::WithColor::setAutoDetectFunction(neverColor);
    break;
  }
}

ColorMode getColorMode() { return CurrentMode; }

llvm::raw_ostream &reportError() {
  return llvm::WithColor::error(llvm::errs(), "pllvm");
}

llvm::raw_ostream &reportWarning() {
  return llvm::WithColor::warning(llvm::errs(), "pllvm");
}

llvm::raw_ostream &reportVerbose() {
  llvm::WithColor(llvm::errs(), llvm::raw_ostream::SAVEDCOLOR,
                  /*Bold=*/true)
      << "pllvm: ";
  return llvm::errs();
}

} // namespace pllvm
