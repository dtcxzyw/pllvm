// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/StringSwitch.h"

namespace pllvm {
namespace semir {

bool isTerminator(Opcode opcode) {
  switch (opcode) {
  case Opcode::Ret:
  case Opcode::Br:
  case Opcode::Switch:
  case Opcode::IndirectBr:
  case Opcode::Invoke:
  case Opcode::CallBr:
  case Opcode::Resume:
  case Opcode::Unreachable:
  case Opcode::CleanupRet:
  case Opcode::CatchRet:
  case Opcode::CatchSwitch:
  case Opcode::CatchPad:
  case Opcode::CleanupPad:
    return true;
  default:
    return false;
  }
}

llvm::StringRef getOpcodeName(Opcode opcode) {
#define PLLVM_OPCODE(NAME)                                                     \
  case Opcode::NAME:                                                           \
    return #NAME;
  switch (opcode) {
    PLLVM_OPCODE(Ret)
    PLLVM_OPCODE(Br)
    PLLVM_OPCODE(Switch)
    PLLVM_OPCODE(IndirectBr)
    PLLVM_OPCODE(Invoke)
    PLLVM_OPCODE(CallBr)
    PLLVM_OPCODE(Resume)
    PLLVM_OPCODE(Unreachable)
    PLLVM_OPCODE(FNeg)
    PLLVM_OPCODE(Add)
    PLLVM_OPCODE(FAdd)
    PLLVM_OPCODE(Sub)
    PLLVM_OPCODE(FSub)
    PLLVM_OPCODE(Mul)
    PLLVM_OPCODE(FMul)
    PLLVM_OPCODE(UDiv)
    PLLVM_OPCODE(SDiv)
    PLLVM_OPCODE(FDiv)
    PLLVM_OPCODE(URem)
    PLLVM_OPCODE(SRem)
    PLLVM_OPCODE(FRem)
    PLLVM_OPCODE(Shl)
    PLLVM_OPCODE(LShr)
    PLLVM_OPCODE(AShr)
    PLLVM_OPCODE(And)
    PLLVM_OPCODE(Or)
    PLLVM_OPCODE(Xor)
    PLLVM_OPCODE(ExtractElement)
    PLLVM_OPCODE(InsertElement)
    PLLVM_OPCODE(ShuffleVector)
    PLLVM_OPCODE(ExtractValue)
    PLLVM_OPCODE(InsertValue)
    PLLVM_OPCODE(Alloca)
    PLLVM_OPCODE(Load)
    PLLVM_OPCODE(Store)
    PLLVM_OPCODE(Fence)
    PLLVM_OPCODE(CmpXchg)
    PLLVM_OPCODE(AtomicRMW)
    PLLVM_OPCODE(GetElementPtr)
    PLLVM_OPCODE(Trunc)
    PLLVM_OPCODE(ZExt)
    PLLVM_OPCODE(SExt)
    PLLVM_OPCODE(FPTrunc)
    PLLVM_OPCODE(FPExt)
    PLLVM_OPCODE(FPToUI)
    PLLVM_OPCODE(FPToSI)
    PLLVM_OPCODE(UIToFP)
    PLLVM_OPCODE(SIToFP)
    PLLVM_OPCODE(PtrToInt)
    PLLVM_OPCODE(IntToPtr)
    PLLVM_OPCODE(BitCast)
    PLLVM_OPCODE(AddrSpaceCast)
    PLLVM_OPCODE(ICmp)
    PLLVM_OPCODE(FCmp)
    PLLVM_OPCODE(Phi)
    PLLVM_OPCODE(Select)
    PLLVM_OPCODE(Call)
    PLLVM_OPCODE(VAArg)
    PLLVM_OPCODE(LandingPad)
    PLLVM_OPCODE(CatchPad)
    PLLVM_OPCODE(CleanupPad)
    PLLVM_OPCODE(CleanupRet)
    PLLVM_OPCODE(CatchRet)
    PLLVM_OPCODE(CatchSwitch)
    PLLVM_OPCODE(Freeze)
  }
#undef PLLVM_OPCODE
  return "unknown";
}

} // namespace semir
} // namespace pllvm
