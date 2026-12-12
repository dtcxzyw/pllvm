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

bool checkStrftimeFormat(StringRef Format, StringRef Function,
                         ExecutorBase &Exec) {
  for (size_t I = 0; I != Format.size(); ++I) {
    if (Format[I] != '%')
      continue;
    if (++I == Format.size()) {
      Exec.reportImmediateUB() << Function << ": format string ends with '%'.";
      return false;
    }

    // GNU strftime accepts padding and case flags before the conversion.
    while (I != Format.size() && StringRef("-_0^#").contains(Format[I]))
      ++I;
    while (I != Format.size() && Format[I] >= '0' && Format[I] <= '9')
      ++I;
    if (I == Format.size()) {
      Exec.reportImmediateUB()
          << Function << ": format string ends before a conversion.";
      return false;
    }

    char Conversion = Format[I];
    if (Conversion == 'E' || Conversion == 'O') {
      char Modifier = Conversion;
      if (++I == Format.size()) {
        Exec.reportImmediateUB()
            << Function << ": format string ends after '%" << Modifier << "'.";
        return false;
      }
      Conversion = Format[I];
      StringRef Allowed =
          Modifier == 'E' ? StringRef("cCxXyY") : StringRef("deHImMSuUVwWy");
      if (Allowed.contains(Conversion))
        continue;
      Exec.reportImmediateUB()
          << Function << ": invalid conversion specifier '%" << Modifier
          << Conversion << "'.";
      return false;
    }

    if (StringRef("aAbBcCdDeFgGhHIjmMnprRStTuUVwWxXyYzZ%").contains(Conversion))
      continue;
    // GNU extensions accepted by the target C library.
    if (Conversion == 'k' || Conversion == 'l' || Conversion == 's' ||
        Conversion == 'P' || Conversion == '+')
      continue;

    Exec.reportImmediateUB() << Function << ": invalid conversion specifier '%"
                             << Conversion << "'.";
    return false;
  }
  return true;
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
