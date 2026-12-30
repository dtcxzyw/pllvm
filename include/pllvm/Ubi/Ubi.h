// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_UBI_UBI_H
#define PLLVM_UBI_UBI_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/AsmParser/AsmParserContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/UBAwareInterpreter/Context.h"
#include "llvm/UBAwareInterpreter/Value.h"

#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>

using namespace llvm;
using namespace llvm::ubi;

namespace pllvm::ubi {

/// Host services used by the libc shims.
///
/// The interpreter itself never reads the host clock. A shim obtains time
/// through this interface so an embedder can make execution deterministic.
class HostEnvironment {
public:
  virtual ~HostEnvironment() = default;

  /// Returns the value of clock \p ClockId as a duration since the epoch.
  virtual std::chrono::nanoseconds clockGetTime(int ClockId) const = 0;

  /// Returns the process CPU time reported by clock().
  virtual std::chrono::nanoseconds clock() const { return clockGetTime(0); }
};

/// Uses the host's real-time clock.
class NativeHostEnvironment final : public HostEnvironment {
public:
  std::chrono::nanoseconds clockGetTime(int ClockId) const override;
  std::chrono::nanoseconds clock() const override;
};

/// Advances a virtual clock by a fixed step on every query.
class DeterministicHostEnvironment final : public HostEnvironment {
  mutable uint64_t Now = 0;
  uint64_t Step;

public:
  explicit DeterministicHostEnvironment(
      uint64_t Step = std::chrono::nanoseconds(1'000'000).count());

  std::chrono::nanoseconds clockGetTime(int ClockId) const override;
};

struct Options {
  /// Maximum number of bytes the guest may allocate, including globals,
  /// stack objects, and heap objects. Kept at the interpreter's maximum
  /// supported object size by default, matching llubi-ext.
  uint64_t MaxMemory = std::numeric_limits<uint32_t>::max();
  /// Maximum number of instructions. Zero disables the limit.
  uint32_t MaxSteps = 0;
  /// Maximum guest call-stack depth. Zero disables the limit. Real programs
  /// often recurse through a few thousand frames while parsing nested input.
  uint32_t MaxStackDepth = 4096;
  /// Value of llvm.vscale for scalable vectors.
  uint32_t VScale = 4;
  /// Fuse llvm.fmuladd.* intrinsic calls.
  bool FuseFMulAdd = false;
  /// Make interpreter choices deterministic where the abstract machine allows
  /// non-determinism.
  bool Deterministic = false;
  /// Behavior of undef values and uninitialized bytes.
  UndefValueBehavior UndefBehavior = UndefValueBehavior::NonDeterministic;
  /// NaN propagation behavior for floating-point results.
  NaNPropagationBehavior NaNBehavior = NaNPropagationBehavior::NonDeterministic;
  /// Seed for the interpreter's non-deterministic choices.
  uint32_t Seed = 0;
  /// Entry function to execute.
  std::string Entry = "main";
  /// Parser context used to map IR locations back to source text.
  const AsmParserContext *ParserContext = nullptr;
  /// Print every executed instruction and function event to Err.
  bool Verbose = false;
};

struct Result {
  ProgramExitInfo Exit;
  AnyValue ReturnValue;
  int ExitCode = 0;

  Result(ProgramExitInfo Exit, AnyValue ReturnValue, int ExitCode)
      : Exit(Exit), ReturnValue(std::move(ReturnValue)), ExitCode(ExitCode) {}
};

/// Runs \p Entry from \p M with the given guest arguments. Args[0] is the
/// program name; the remaining elements become argv[1..]. Guest stdio calls
/// write to the host's standard streams; \p Out and \p Err receive interpreter
/// diagnostics.
LLVM_ABI Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                                    const Options &Opts, HostEnvironment &Env,
                                    raw_ostream &Out, raw_ostream &Err);

/// Convenience overload using a native host clock.
LLVM_ABI Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                                    const Options &Opts = {},
                                    raw_ostream &Out = outs(),
                                    raw_ostream &Err = errs());

} // namespace pllvm::ubi

#endif // PLLVM_UBI_UBI_H
