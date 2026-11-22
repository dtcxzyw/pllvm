// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIRDump.h"

namespace pllvm {
namespace semir {

void dumpSemIR(const Module &module, llvm::raw_ostream &os) {
  os << "types " << module.Types.size() << "\n";
  os << "functions " << module.Functions.size() << "\n";
  for (size_t i = 0; i != module.Functions.size(); ++i) {
    const Function &function = module.Functions[i];
    os << "function " << module.Names.get(function.Name);
    if (function.IsDeclaration)
      os << " declare";
    os << "\n";
    for (BlockId block : function.Blocks) {
      const Block &b = module.Blocks.get(block);
      os << "  block " << module.Names.get(b.Name) << "\n";
      for (InstId inst : b.Insts) {
        os << "    " << getOpcodeName(module.Insts.get(inst).Kind);
        os << " operands=" << module.Insts.getOperandCount(inst);
        os << " node=" << module.Insts.getParseNode(inst).getRawEncoding()
           << "\n";
      }
    }
  }
  for (size_t i = 0; i != module.Globals.size(); ++i) {
    os << "global " << module.Names.get(module.Globals[i].Name) << "\n";
  }
}

} // namespace semir
} // namespace pllvm
