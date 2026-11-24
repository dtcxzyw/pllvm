// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_JITRUNTIME_H
#define PLLVM_META_JITRUNTIME_H

namespace llvm::orc {
class LLJIT;
} // namespace llvm::orc

namespace pllvm::meta {

/// Registers the C ABI symbols implemented by the meta JIT runtime on \p Jit.
void registerJITRuntimeSymbols(llvm::orc::LLJIT &Jit);

} // namespace pllvm::meta

#endif // PLLVM_META_JITRUNTIME_H
