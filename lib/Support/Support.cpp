#include "pllvm/Support/Version.h"

namespace pllvm {

std::string_view version() { return PLLVM_VERSION; }

} // namespace pllvm
