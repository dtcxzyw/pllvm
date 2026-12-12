// SPDX-License-Identifier: Apache-2.0
#include "LibcUB.h"

#include "llvm/Support/SwapByteOrder.h"

#include <climits>
#include <cstdio>
#include <cstring>
#include <limits>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Convert a guest floating-point value to the host long double when the host
/// representation can hold it exactly.
bool convertToHostLongDouble(const APFloat &Value, long double &Result) {
  if (!sys::IsLittleEndianHost)
    return false;

  const fltSemantics &Sem = Value.getSemantics();
  alignas(16) unsigned char Buffer[sizeof(long double)] = {};

  if (&Sem == &APFloat::x87DoubleExtended() &&
      std::numeric_limits<long double>::digits == 64 &&
      sizeof(long double) >= 10) {
    APInt Bits = Value.bitcastToAPInt();
    std::memcpy(Buffer, Bits.getRawData(), 10);
    std::memcpy(&Result, Buffer, sizeof(long double));
    return true;
  }

  if (&Sem == &APFloat::IEEEquad() &&
      std::numeric_limits<long double>::digits == 113 &&
      sizeof(long double) == 16) {
    APInt Bits = Value.bitcastToAPInt();
    std::memcpy(Buffer, Bits.getRawData(), 16);
    std::memcpy(&Result, Buffer, sizeof(long double));
    return true;
  }

  if (&Sem == &APFloat::IEEEdouble()) {
    Result = Value.convertToDouble();
    return true;
  }

  // An x87 value fits exactly in an IEEE quad host long double.
  if (&Sem == &APFloat::x87DoubleExtended() &&
      std::numeric_limits<long double>::digits == 113 &&
      sizeof(long double) == 16) {
    APFloat Converted(Value);
    bool LosesInfo = false;
    Converted.convert(APFloat::IEEEquad(), APFloat::rmNearestTiesToEven,
                      &LosesInfo);
    if (!LosesInfo) {
      APInt Bits = Converted.bitcastToAPInt();
      std::memcpy(Buffer, Bits.getRawData(), 16);
      std::memcpy(&Result, Buffer, sizeof(long double));
      return true;
    }
  }

  return false;
}

bool convertHostLongDoubleToAPFloat(long double Value,
                                    const fltSemantics &Semantics,
                                    APFloat &Result) {
  if (!sys::IsLittleEndianHost)
    return false;

  alignas(16) unsigned char Buffer[sizeof(long double)] = {};
  std::memcpy(Buffer, &Value, sizeof(long double));

  if (&Semantics == &APFloat::x87DoubleExtended() &&
      std::numeric_limits<long double>::digits == 64 &&
      sizeof(long double) >= 10) {
    APInt Bits(80, 0);
    for (unsigned I = 0; I != 10; ++I)
      Bits |= APInt(80, Buffer[I]) << (I * 8);
    Result = APFloat(Semantics, Bits);
    return true;
  }

  if (&Semantics == &APFloat::IEEEquad() &&
      std::numeric_limits<long double>::digits == 113 &&
      sizeof(long double) == 16) {
    APInt Bits(128, 0);
    for (unsigned I = 0; I != 16; ++I)
      Bits |= APInt(128, Buffer[I]) << (I * 8);
    Result = APFloat(Semantics, Bits);
    return true;
  }

  if (&Semantics == &APFloat::IEEEdouble()) {
    Result = APFloat(static_cast<double>(Value));
    return true;
  }

  return false;
}

bool isNullPointer(const AnyValue &Value, const Context &Ctx) {
  return Value.asPointer().isNullPtr(0, Ctx.getDataLayout());
}

bool checkNonNullPointer(const AnyValue &Value, StringRef Function,
                         StringRef Argument, ExecutorBase &Exec,
                         const Context &Ctx) {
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
