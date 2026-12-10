// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_TARGETABI_H
#define PLLVM_LIB_UBI_TARGETABI_H

#include "LibcProtos.types.inc"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Type.h"

#include <cstdint>
#include <memory>
#include <optional>

namespace clang {
class TargetInfo;
} // namespace clang

namespace llvm {
class Module;
} // namespace llvm

namespace pllvm::ubi {

/// Size and alignment of a C type in the guest ABI, in bytes.
struct CTypeInfo {
  uint64_t Size = 0;
  uint64_t Align = 1;
};

struct CFieldLayout {
  CType Type;
  uint64_t Offset = 0;
};

struct CStructLayout {
  uint64_t Size = 0;
  uint64_t Align = 1;
  llvm::SmallVector<CFieldLayout, 4> Fields;
};

/// Resolves C types and C record layouts for the guest target.
///
/// The compiler C types come from clang::TargetInfo. libc types such as
/// time_t are not compiler builtins; those are resolved from the target
/// triple by a small libc ABI table. Unknown targets return no ABI and the
/// caller falls back to the interpreter's unsupported-instruction path.
class TargetABI {
public:
  static std::optional<TargetABI> create(const llvm::Module &M);

  std::optional<CTypeInfo> getCType(CType T) const;
  std::optional<CStructLayout> layout(llvm::ArrayRef<CType> Fields) const;
  bool matches(CType T, llvm::Type *Ty) const;
  bool isLittleEndian() const;

private:
  TargetABI(llvm::DataLayout DL, std::shared_ptr<const clang::TargetInfo> TI,
            std::optional<CType> TimeT);

  llvm::DataLayout DL;
  std::shared_ptr<const clang::TargetInfo> TI;
  std::optional<CType> TimeT;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_TARGETABI_H
