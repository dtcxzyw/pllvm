// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBCUB_H
#define PLLVM_LIB_UBI_LIBCUB_H

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <cstdint>

namespace pllvm::ubi {

/// Returns true if \p Value is a null pointer in address space 0.
bool isNullPointer(const llvm::ubi::AnyValue &Value,
                   const llvm::ubi::Context &Ctx);

/// Reports immediate UB and returns false unless \p Value is a non-null
/// pointer. \p Function names the libc function and \p Argument names the
/// offending parameter.
bool checkNonNullPointer(const llvm::ubi::AnyValue &Value,
                         llvm::StringRef Function, llvm::StringRef Argument,
                         llvm::ubi::ExecutorBase &Exec,
                         const llvm::ubi::Context &Ctx);

/// Returns true if the byte ranges [A, A + ASize) and [B, B + BSize) overlap.
/// Empty ranges never overlap. The pointers must be valid guest pointers.
bool rangesOverlap(const llvm::ubi::Pointer &A, uint64_t ASize,
                   const llvm::ubi::Pointer &B, uint64_t BSize);

/// Reports immediate UB if the two byte ranges overlap. The pointers must be
/// valid guest pointers.
bool checkNoOverlap(const llvm::ubi::Pointer &A, uint64_t ASize,
                    const llvm::ubi::Pointer &B, uint64_t BSize,
                    llvm::StringRef Function, llvm::StringRef First,
                    llvm::StringRef Second, llvm::ubi::ExecutorBase &Exec);

/// Reports immediate UB unless \p Value is EOF or representable as unsigned
/// char, as required by the ctype functions.
bool checkCTypeArgument(const llvm::ubi::AnyValue &Value,
                        llvm::StringRef Function,
                        llvm::ubi::ExecutorBase &Exec);

/// Reports immediate UB if \p Format contains a conversion specification that
/// strftime and wcsftime do not define.
bool checkStrftimeFormat(llvm::StringRef Format, llvm::StringRef Function,
                         llvm::ubi::ExecutorBase &Exec);

/// Reports immediate UB if the absolute value of \p Value is not representable
/// in a signed integer of \p Bits bits.
bool checkAbsoluteValue(const llvm::ubi::AnyValue &Value, unsigned Bits,
                        llvm::StringRef Function,
                        llvm::ubi::ExecutorBase &Exec);

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBCUB_H
