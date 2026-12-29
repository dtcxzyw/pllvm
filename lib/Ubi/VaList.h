// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_VALIST_H
#define PLLVM_LIB_UBI_VALIST_H

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Instructions.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <memory>
#include <optional>

namespace pllvm::ubi {

using namespace llvm;
using namespace llvm::ubi;

/// The target va_list layout modeled by the interpreter.
enum class VaListABI {
  /// x86_64 System V: struct __va_list_tag { u32 gp_offset; u32 fp_offset;
  /// void *overflow_arg_area; void *reg_save_area; }.
  X86_64SysV,
  /// i386 System V: va_list is a pointer to the next stack argument.
  I386SysV,
  /// AArch64 AAPCS64: struct __va_list { void *stack; void *gr_top;
  /// void *vr_top; int gr_offs; int vr_offs; }.
  AArch64AAPCS64,
  /// ARM AAPCS: struct __va_list { void *ap; }.
  ARM32AAPCS,
  /// RISC-V: va_list is a pointer to the next stack argument.
  RISCV,
};

/// Returns the va_list ABI selected by the module's target triple and data
/// layout, or std::nullopt when this UBI build does not model it.
std::optional<VaListABI> getVaListABI(const Context &Ctx);

/// Executes llvm.va_start on the current function frame.
bool initializeVaList(ExecutorBase &Exec, const AnyValue &VAPtr);

/// Executes llvm.va_end on \p VAPtr.
bool endVaList(ExecutorBase &Exec, const AnyValue &VAPtr);

/// Executes llvm.va_copy from \p Src to \p Dest.
bool copyVaList(ExecutorBase &Exec, const AnyValue &Dest, const AnyValue &Src);

/// Executes a `va_arg` instruction.
std::optional<AnyValue> readVaArg(VAArgInst &I, const AnyValue &VAPtr,
                                  ExecutorBase &Exec);

/// Reads and advances a guest va_list object for a target ABI.
class VaListReader {
public:
  VaListReader(ExecutorBase &Exec, StringRef Name, VaListABI ABI,
               const AnyValue &VAPtr, bool DirectValue = false);
  ~VaListReader();

  VaListReader(const VaListReader &) = delete;
  VaListReader &operator=(const VaListReader &) = delete;

  /// Returns false when the va_list object is invalid and a diagnostic has
  /// already been reported.
  bool isValid() const;

  /// Consumes the next argument of LLVM type \p Ty. If \p NoUndef is true,
  /// undefined bits in the loaded value are reported as immediate UB.
  std::optional<AnyValue> consume(Type *Ty, bool NoUndef = false);

private:
  struct Impl;
  std::unique_ptr<Impl> P;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_VALIST_H
