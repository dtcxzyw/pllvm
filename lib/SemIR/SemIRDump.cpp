// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIRDump.h"

using namespace llvm;

namespace pllvm {
namespace semir {

void dumpSemIR(const Module &Module, raw_ostream &Os) {
  Os << "types " << Module.Types.size() << "\n";
  Os << "functions " << Module.Functions.size() << "\n";
  for (size_t I = 0; I != Module.Functions.size(); ++I) {
    const Function &Function = Module.Functions[I];
    Os << "function " << Module.Names.get(Function.Name);
    if (Function.IsDeclaration)
      Os << " declare";
    Os << "\n";
    for (BlockId BlockIdValue : Function.Blocks) {
      const Block &B = Module.Blocks.get(BlockIdValue);
      Os << "  block " << Module.Names.get(B.Name) << "\n";
      for (InstId InstIdValue : B.Insts) {
        const Inst &Instruction = Module.Insts.get(InstIdValue);
        Os << "    " << getOpcodeName(Instruction.Kind);
        Os << " operands=" << Module.Insts.getOperandCount(InstIdValue);
        Os << " node=" << Instruction.ParseNode.getRawEncoding() << "\n";
      }
    }
  }
  for (size_t I = 0; I != Module.Globals.size(); ++I) {
    Os << "global " << Module.Names.get(Module.Globals[I].Name) << "\n";
  }
}

} // namespace semir
} // namespace pllvm
