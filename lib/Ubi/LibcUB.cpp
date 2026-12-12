// SPDX-License-Identifier: Apache-2.0
#include "LibcUB.h"

#include <climits>
#include <cstdio>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::StringRef;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;
using llvm::ubi::Pointer;

bool isNullPointer(const AnyValue &Value, const llvm::ubi::Context &Ctx) {
  return Value.asPointer().isNullPtr(0, Ctx.getDataLayout());
}

bool checkNonNullPointer(const AnyValue &Value, StringRef Function,
                         StringRef Argument, ExecutorBase &Exec,
                         const llvm::ubi::Context &Ctx) {
  if (!Value.isPointer()) {
    Exec.reportImmediateUB()
        << Function << ": " << Argument << " is not a pointer.";
    return false;
  }
  if (isNullPointer(Value, Ctx)) {
    Exec.reportImmediateUB()
        << Function << ": null " << Argument << " pointer.";
    return false;
  }
  return true;
}

bool rangesOverlap(const Pointer &A, uint64_t ASize, const Pointer &B,
                   uint64_t BSize) {
  if (ASize == 0 || BSize == 0)
    return false;

  const APInt &AAddr = A.address();
  const APInt &BAddr = B.address();
  if (AAddr.ule(BAddr)) {
    APInt Distance = BAddr - AAddr;
    return Distance.ult(APInt(Distance.getBitWidth(), ASize));
  }

  APInt Distance = AAddr - BAddr;
  return Distance.ult(APInt(Distance.getBitWidth(), BSize));
}

bool checkNoOverlap(const Pointer &A, uint64_t ASize, const Pointer &B,
                    uint64_t BSize, StringRef Function, StringRef First,
                    StringRef Second, ExecutorBase &Exec) {
  if (!rangesOverlap(A, ASize, B, BSize))
    return true;
  Exec.reportImmediateUB() << Function << ": " << First << " and " << Second
                           << " overlap.";
  return false;
}

bool checkCTypeArgument(const AnyValue &Value, StringRef Function,
                        ExecutorBase &Exec) {
  if (!Value.isInteger()) {
    Exec.reportImmediateUB() << Function << ": argument is not an integer.";
    return false;
  }

  int64_t C = Value.asInteger().getSExtValue();
  if (C == EOF || (C >= 0 && C <= UCHAR_MAX))
    return true;

  Exec.reportImmediateUB() << Function
                           << ": argument is outside the unsigned char domain.";
  return false;
}

bool checkAbsoluteValue(const AnyValue &Value, unsigned Bits,
                        StringRef Function, ExecutorBase &Exec) {
  APInt C = Value.asInteger().sextOrTrunc(Bits);
  if (!C.isMinSignedValue())
    return true;

  Exec.reportImmediateUB() << Function
                           << ": minimum signed value is not representable.";
  return false;
}

} // namespace pllvm::ubi
