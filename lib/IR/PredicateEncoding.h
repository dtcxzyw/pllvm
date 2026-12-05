// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_IR_PREDICATEENCODING_H
#define PLLVM_LIB_IR_PREDICATEENCODING_H

#include "llvm/IR/InstrTypes.h"
#include "llvm/Support/ErrorHandling.h"

namespace pllvm {

/// Decodes the SemIR numeric encoding of an integer comparison predicate.
inline llvm::CmpInst::Predicate decodeICmpPredicate(unsigned Predicate) {
  switch (Predicate) {
  case 0:
    return llvm::CmpInst::ICMP_EQ;
  case 1:
    return llvm::CmpInst::ICMP_NE;
  case 2:
    return llvm::CmpInst::ICMP_UGT;
  case 3:
    return llvm::CmpInst::ICMP_UGE;
  case 4:
    return llvm::CmpInst::ICMP_ULT;
  case 5:
    return llvm::CmpInst::ICMP_ULE;
  case 6:
    return llvm::CmpInst::ICMP_SGT;
  case 7:
    return llvm::CmpInst::ICMP_SGE;
  case 8:
    return llvm::CmpInst::ICMP_SLT;
  case 9:
    return llvm::CmpInst::ICMP_SLE;
  default:
    llvm_unreachable("invalid icmp predicate encoding");
  }
}

/// Decodes the SemIR numeric encoding of a floating-point comparison
/// predicate.
inline llvm::CmpInst::Predicate decodeFCmpPredicate(unsigned Predicate) {
  switch (Predicate) {
  case 10:
    return llvm::CmpInst::FCMP_FALSE;
  case 11:
    return llvm::CmpInst::FCMP_OEQ;
  case 12:
    return llvm::CmpInst::FCMP_OGT;
  case 13:
    return llvm::CmpInst::FCMP_OGE;
  case 14:
    return llvm::CmpInst::FCMP_OLT;
  case 15:
    return llvm::CmpInst::FCMP_OLE;
  case 16:
    return llvm::CmpInst::FCMP_ONE;
  case 17:
    return llvm::CmpInst::FCMP_ORD;
  case 18:
    return llvm::CmpInst::FCMP_UEQ;
  case 19:
    return llvm::CmpInst::FCMP_UGT;
  case 20:
    return llvm::CmpInst::FCMP_UGE;
  case 21:
    return llvm::CmpInst::FCMP_ULT;
  case 22:
    return llvm::CmpInst::FCMP_ULE;
  case 23:
    return llvm::CmpInst::FCMP_UNE;
  case 24:
    return llvm::CmpInst::FCMP_UNO;
  case 25:
    return llvm::CmpInst::FCMP_TRUE;
  default:
    llvm_unreachable("invalid fcmp predicate encoding");
  }
}

} // namespace pllvm

#endif // PLLVM_LIB_IR_PREDICATEENCODING_H
