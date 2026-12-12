// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Color.h"

#include "llvm/Support/Process.h"
#include "llvm/Support/WithColor.h"

using namespace llvm;

namespace pllvm {

static ColorMode CurrentMode = ColorMode::Auto;

static bool alwaysColor(const raw_ostream &) { return true; }

static bool neverColor(const raw_ostream &) { return false; }

void setColorMode(ColorMode Mode) {
  CurrentMode = Mode;
  // raw_ostream only writes ANSI escape sequences on Windows when asked
  // to; otherwise it falls back to console attributes, which cannot be
  // captured or forwarded to a redirected stream.
  sys::Process::UseANSIEscapeCodes(Mode == ColorMode::Always);
  errs().enable_colors(Mode != ColorMode::Never);
  switch (Mode) {
  case ColorMode::Auto:
    WithColor::setAutoDetectFunction(WithColor::defaultAutoDetectFunction());
    break;
  case ColorMode::Always:
    WithColor::setAutoDetectFunction(alwaysColor);
    break;
  case ColorMode::Never:
    WithColor::setAutoDetectFunction(neverColor);
    break;
  }
}

ColorMode getColorMode() { return CurrentMode; }

raw_ostream &reportError() { return WithColor::error(errs(), "pllvm"); }

raw_ostream &reportWarning() { return WithColor::warning(errs(), "pllvm"); }

raw_ostream &reportVerbose() {
  WithColor(errs(), raw_ostream::SAVEDCOLOR,
            /*Bold=*/true)
      << "pllvm: ";
  return errs();
}

} // namespace pllvm
