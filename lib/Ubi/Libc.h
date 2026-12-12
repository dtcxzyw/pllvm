// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_LIB_UBI_LIBC_H
#define PLLVM_LIB_UBI_LIBC_H

#include "pllvm/Ubi/Ubi.h"

#include "TargetABI.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/Support/Error.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <cstdint>
#include <cstdio>
#include <optional>

namespace pllvm::ubi {

/// Implements the system-library calls needed by the interpreter.
///
/// A call that is not handled here returns std::nullopt and stays available
/// to the built-in llvm::ubi::Library fallback.
class Libc {
public:
  Libc(HostEnvironment &Env, llvm::ubi::Context &Ctx);

  /// Seeds the libc globals that the guest module declares, such as stdout and
  /// stderr. Call this after Context::initGlobalValues().
  llvm::Error initializeGlobals();

  std::optional<llvm::ubi::AnyValue>
  call(llvm::Function &Callee, llvm::CallBase &CB,
       llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);

private:
  std::optional<llvm::ubi::AnyValue>
  clockGetTime(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
               llvm::ubi::ExecutorBase &Exec, bool Time64);

  std::optional<llvm::ubi::AnyValue>
  printf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fprintf(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  puts(llvm::ArrayRef<llvm::ubi::AnyValue> Args, llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fputc(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fputs(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
        llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  fwrite(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
         llvm::ubi::ExecutorBase &Exec);
  std::optional<llvm::ubi::AnyValue>
  putchar(llvm::ArrayRef<llvm::ubi::AnyValue> Args,
          llvm::ubi::ExecutorBase &Exec);

  /// Formats Args[FormatArg..] to \p File. Returns the number of bytes written,
  /// or std::nullopt after reporting malformed input.
  std::optional<int> writeFormatted(std::FILE *File,
                                    llvm::ArrayRef<llvm::ubi::AnyValue> Args,
                                    unsigned FormatArg,
                                    llvm::ubi::ExecutorBase &Exec);

  std::FILE *getFile(const llvm::ubi::AnyValue &Arg,
                     llvm::ubi::ExecutorBase &Exec);

  llvm::Expected<llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject>>
  allocateStream(llvm::StringRef Name, std::FILE *File);

  llvm::Error
  seedGlobal(llvm::StringRef Name,
             const llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> &Obj);

  HostEnvironment &Env;
  llvm::ubi::Context &Ctx;
  std::optional<TargetABI> ABI;
  llvm::DenseMap<uint64_t, std::FILE *> Files;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StdinObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StdoutObj;
  llvm::IntrusiveRefCntPtr<llvm::ubi::MemoryObject> StderrObj;
};

} // namespace pllvm::ubi

#endif // PLLVM_LIB_UBI_LIBC_H
