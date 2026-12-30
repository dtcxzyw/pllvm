// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBCUB_H
#define PLLVM_LIB_UBI_LIBCUB_H

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <cstdint>
#include <limits>
#include <vector>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// Temporary host byte buffer whose data pointer is 4096-byte aligned so host
/// O_DIRECT file I/O succeeds when the guest buffer is page aligned.
class AlignedByteBuffer {
  std::vector<uint8_t> Storage;
  uint8_t *Data = nullptr;

public:
  explicit AlignedByteBuffer(size_t Size) {
    constexpr size_t Alignment = 4096;
    if (Size > std::numeric_limits<size_t>::max() - (Alignment - 1))
      return;
    Storage.resize(Size + Alignment - 1);
    uintptr_t Address = reinterpret_cast<uintptr_t>(Storage.data());
    Address = (Address + Alignment - 1) & ~(uintptr_t(Alignment) - 1);
    Data = reinterpret_cast<uint8_t *>(Address);
  }

  uint8_t *data() { return Data; }
  const uint8_t *data() const { return Data; }
  bool valid() const { return Data != nullptr; }
};

/// Convert a guest floating-point value to the host long double when the host
/// representation can hold it exactly.
bool convertToHostLongDouble(const APFloat &Value, long double &Result);

/// Convert a host long double to the target's APFloat semantics when the host
/// representation and \p Semantics agree.
bool convertHostLongDoubleToAPFloat(long double Value,
                                    const fltSemantics &Semantics,
                                    APFloat &Result);

/// Returns true if \p Value is a null pointer in address space 0.
bool isNullPointer(const AnyValue &Value, const Context &Ctx);

/// Reports immediate UB and returns false unless \p Value is a non-null
/// pointer. \p Function names the libc function and \p Argument names the
/// offending parameter.
bool checkNonNullPointer(const AnyValue &Value, StringRef Function,
                         StringRef Argument, ExecutorBase &Exec,
                         const Context &Ctx);

/// Returns true if the byte ranges [A, A + ASize) and [B, B + BSize) overlap.
/// Empty ranges never overlap. The pointers must be valid guest pointers.
bool rangesOverlap(const Pointer &A, uint64_t ASize, const Pointer &B,
                   uint64_t BSize);

/// Reports immediate UB if the two byte ranges overlap. The pointers must be
/// valid guest pointers.
bool checkNoOverlap(const Pointer &A, uint64_t ASize, const Pointer &B,
                    uint64_t BSize, StringRef Function, StringRef First,
                    StringRef Second, ExecutorBase &Exec);

/// Reports immediate UB unless \p Value is EOF or representable as unsigned
/// char, as required by the ctype functions.
bool checkCTypeArgument(const AnyValue &Value, StringRef Function,
                        ExecutorBase &Exec);

/// Reports immediate UB if \p Format contains a conversion specification that
/// strftime and wcsftime do not define.
bool checkStrftimeFormat(StringRef Format, StringRef Function,
                         ExecutorBase &Exec);

/// Reports immediate UB if the absolute value of \p Value is not representable
/// in a signed integer of \p Bits bits.
bool checkAbsoluteValue(const AnyValue &Value, unsigned Bits,
                        StringRef Function, ExecutorBase &Exec);

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBCUB_H
