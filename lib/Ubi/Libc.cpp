// SPDX-License-Identifier: Apache-2.0
#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/Alignment.h"

#include <chrono>
#include <cstdint>

namespace pllvm::ubi {

using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::Function;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::ExecutorBase;

std::optional<AnyValue> Libc::clockGetTime(ArrayRef<AnyValue> Args,
                                           ExecutorBase &Exec) {
  if (Args.size() != 2 || !Args[1].isPointer()) {
    Exec.reportError() << "clock_gettime: expected (int, struct timespec *).";
    return std::nullopt;
  }

  if (!Args[0].isInteger()) {
    Exec.reportError() << "clock_gettime: clock id is not an integer.";
    return std::nullopt;
  }

  const auto &Ptr = Args[1].asPointer();
  auto [Obj, Offset] = Exec.verifyMemAccess(Ptr, 16, llvm::Align(8), true);
  if (!Obj)
    return std::nullopt;

  auto Ns =
      Env.clockGetTime(static_cast<int>(Args[0].asInteger().getZExtValue()));
  auto Secs = std::chrono::duration_cast<std::chrono::seconds>(Ns);
  auto Nsecs = std::chrono::duration_cast<std::chrono::nanoseconds>(Ns - Secs);

  auto &Ctx = Exec.getContext();
  Type *I64 = Type::getInt64Ty(Ctx.getContext());
  Ctx.store(*Obj, Offset, AnyValue(APInt(64, Secs.count())), I64);
  Ctx.store(*Obj, Offset + 8, AnyValue(APInt(64, Nsecs.count())), I64);
  return AnyValue(APInt(32, 0));
}

std::optional<AnyValue> Libc::call(Function &Callee, CallBase &CB,
                                   ArrayRef<AnyValue> Args,
                                   ExecutorBase &Exec) {
  (void)CB;
  llvm::StringRef Name = Callee.getName();
  if (Name == "clock_gettime")
    return clockGetTime(Args, Exec);
  return std::nullopt;
}

} // namespace pllvm::ubi
