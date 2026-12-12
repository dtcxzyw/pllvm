// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Ubi/Ubi.h"

#include "Libc.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Alignment.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/UBAwareInterpreter/ExecutorBase.h"

#include <chrono>
#include <cstdint>
#include <ctime>
#include <optional>
#include <system_error>
#include <utility>

namespace pllvm::ubi {

using llvm::Align;
using llvm::APInt;
using llvm::ArrayRef;
using llvm::CallBase;
using llvm::createStringError;
using llvm::DataLayout;
using llvm::Function;
using llvm::FunctionType;
using llvm::inconvertibleErrorCode;
using llvm::Instruction;
using llvm::Module;
using llvm::PointerType;
using llvm::raw_ostream;
using llvm::StringRef;
using llvm::Type;
using llvm::ubi::AnyValue;
using llvm::ubi::Context;
using llvm::ubi::EventHandler;
using llvm::ubi::ExecutorBase;
using llvm::ubi::MemAllocKind;
using llvm::ubi::MemInitKind;
using llvm::ubi::ProgramExitInfo;

std::chrono::nanoseconds
NativeHostEnvironment::clockGetTime(int ClockId) const {
  (void)ClockId;
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch());
}

std::chrono::nanoseconds NativeHostEnvironment::clock() const {
  std::clock_t Ticks = std::clock();
  if (Ticks == static_cast<std::clock_t>(-1))
    return std::chrono::nanoseconds(0);
  return std::chrono::nanoseconds(static_cast<uint64_t>(Ticks) * 1'000'000'000 /
                                  CLOCKS_PER_SEC);
}

DeterministicHostEnvironment::DeterministicHostEnvironment(uint64_t Step)
    : Step(Step) {}

std::chrono::nanoseconds
DeterministicHostEnvironment::clockGetTime(int ClockId) const {
  (void)ClockId;
  uint64_t Result = Now;
  Now += Step;
  return std::chrono::nanoseconds(Result);
}

namespace {

class HandlerImpl final : public EventHandler {
public:
  HandlerImpl(Libc &Runtime, raw_ostream &Out, raw_ostream &Err)
      : Runtime(Runtime), Out(Out), Err(Err) {}

  bool onPrint(StringRef Msg) override {
    Out << Msg;
    return true;
  }

  void onError(StringRef Msg) override { Err << "error: " << Msg << '\n'; }

  void onImmediateUB(StringRef Msg) override { Err << "UB: " << Msg << '\n'; }

  void onUnrecognizedInstruction(Instruction &I) override {
    Err << "unsupported instruction: " << I << '\n';
  }

  std::optional<AnyValue> onExternalCall(Function &Callee, CallBase &CB,
                                         ArrayRef<AnyValue> Args,
                                         ExecutorBase &Exec) override {
    return Runtime.call(Callee, CB, Args, Exec);
  }

private:
  Libc &Runtime;
  raw_ostream &Out;
  raw_ostream &Err;
};

} // namespace

static llvm::Expected<AnyValue>
buildArgv(Context &C, ArrayRef<std::string> Args, unsigned AddressSpace) {
  const DataLayout &DL = C.getDataLayout();
  Type *PtrTy = PointerType::get(C.getContext(), AddressSpace);
  uint64_t PtrSize = DL.getPointerSize(AddressSpace);
  Align PtrAlign = DL.getPointerABIAlignment(AddressSpace);

  llvm::SmallVector<AnyValue, 8> Strings;
  Strings.reserve(Args.size());
  for (const std::string &Arg : Args) {
    auto Obj = C.allocate(Arg.size() + 1, 1, "argv", AddressSpace,
                          MemInitKind::Zeroed, MemAllocKind::Malloc);
    if (!Obj)
      return createStringError(inconvertibleErrorCode(),
                               "cannot allocate guest argv string");
    C.storeRawBytes(*Obj, 0, Arg.data(), Arg.size());
    Strings.push_back(AnyValue(C.deriveFromMemoryObject(Obj)));
  }

  auto ArrayObj =
      C.allocate((Strings.size() + 1) * PtrSize, PtrAlign.value(), "argv",
                 AddressSpace, MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!ArrayObj)
    return createStringError(inconvertibleErrorCode(),
                             "cannot allocate guest argv array");

  for (size_t I = 0; I != Strings.size(); ++I)
    C.store(*ArrayObj, I * PtrSize, Strings[I], PtrTy);
  C.store(*ArrayObj, Strings.size() * PtrSize, AnyValue::getNullValue(C, PtrTy),
          PtrTy);
  return AnyValue(C.deriveFromMemoryObject(ArrayObj));
}

static llvm::Expected<AnyValue> buildEmptyEnvp(Context &C,
                                               unsigned AddressSpace) {
  const DataLayout &DL = C.getDataLayout();
  Type *PtrTy = PointerType::get(C.getContext(), AddressSpace);
  uint64_t PtrSize = DL.getPointerSize(AddressSpace);
  Align PtrAlign = DL.getPointerABIAlignment(AddressSpace);

  auto ArrayObj = C.allocate(PtrSize, PtrAlign.value(), "envp", AddressSpace,
                             MemInitKind::Zeroed, MemAllocKind::Malloc);
  if (!ArrayObj)
    return createStringError(inconvertibleErrorCode(),
                             "cannot allocate guest envp array");
  C.store(*ArrayObj, 0, AnyValue::getNullValue(C, PtrTy), PtrTy);
  return AnyValue(C.deriveFromMemoryObject(ArrayObj));
}

static llvm::Expected<llvm::SmallVector<AnyValue, 3>>
buildArguments(Context &C, Function &F, ArrayRef<std::string> Args) {
  FunctionType *FT = F.getFunctionType();
  llvm::SmallVector<AnyValue, 3> CallArgs;
  unsigned NumParams = FT->getNumParams();

  if (NumParams == 0)
    return CallArgs;
  if (NumParams != 2 && NumParams != 3)
    return createStringError(inconvertibleErrorCode(),
                             "entry function must take (), (i32, ptr), or "
                             "(i32, ptr, ptr)");

  Type *ArgcTy = FT->getParamType(0);
  Type *ArgvTy = FT->getParamType(1);
  if (!ArgcTy->isIntegerTy() || !ArgvTy->isPointerTy())
    return createStringError(inconvertibleErrorCode(),
                             "entry function has an invalid argument type");

  CallArgs.push_back(
      AnyValue(APInt(ArgcTy->getIntegerBitWidth(), Args.size())));
  auto ArgvOrErr = buildArgv(C, Args, ArgvTy->getPointerAddressSpace());
  if (!ArgvOrErr)
    return ArgvOrErr.takeError();
  CallArgs.push_back(std::move(*ArgvOrErr));

  if (NumParams == 3) {
    Type *EnvpTy = FT->getParamType(2);
    if (!EnvpTy->isPointerTy())
      return createStringError(inconvertibleErrorCode(),
                               "entry function has an invalid envp type");
    auto EnvpOrErr = buildEmptyEnvp(C, EnvpTy->getPointerAddressSpace());
    if (!EnvpOrErr)
      return EnvpOrErr.takeError();
    CallArgs.push_back(std::move(*EnvpOrErr));
  }

  return CallArgs;
}

static int getExitCode(const ProgramExitInfo &Exit, const AnyValue &RetVal) {
  switch (Exit.Kind) {
  case ProgramExitInfo::ProgramExitKind::Returned:
    if (RetVal.isInteger())
      return static_cast<int>(RetVal.asInteger().getZExtValue());
    return 0;
  case ProgramExitInfo::ProgramExitKind::Failed:
    return 1;
  case ProgramExitInfo::ProgramExitKind::Exited:
    return static_cast<int>(Exit.ExitCode);
  case ProgramExitInfo::ProgramExitKind::Aborted:
    return 134;
  case ProgramExitInfo::ProgramExitKind::Terminated:
    return 143;
  }
  llvm_unreachable("unknown program exit kind");
}

llvm::Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                                 const Options &Opts, HostEnvironment &Env,
                                 raw_ostream &Out, raw_ostream &Err) {
  Function *Entry = M.getFunction(Opts.Entry);
  if (!Entry)
    return createStringError(inconvertibleErrorCode(),
                             "entry function '%s' not found",
                             Opts.Entry.c_str());
  if (Entry->isDeclaration())
    return createStringError(inconvertibleErrorCode(),
                             "entry function '%s' has no body",
                             Opts.Entry.c_str());

  Context C(M, nullptr);
  C.setMemoryLimit(Opts.MaxMemory);
  C.setMaxSteps(Opts.MaxSteps);
  C.setMaxStackDepth(Opts.MaxStackDepth);
  C.setDeterministic(Opts.Deterministic);
  C.reseed(Opts.Seed);
  if (!C.initGlobalValues())
    return createStringError(inconvertibleErrorCode(),
                             "failed to initialize global values");

  auto CallArgsOrErr = buildArguments(C, *Entry, Args);
  if (!CallArgsOrErr)
    return CallArgsOrErr.takeError();

  Libc Runtime(Env, C);
  if (llvm::Error E = Runtime.initializeGlobals())
    return E;
  HandlerImpl Handler(Runtime, Out, Err);
  AnyValue RetVal;
  ProgramExitInfo Exit = C.runFunction(*Entry, *CallArgsOrErr, RetVal, Handler);
  int ExitCode = getExitCode(Exit, RetVal);
  return Result(Exit, std::move(RetVal), ExitCode);
}

llvm::Expected<Result> runModule(Module &M, ArrayRef<std::string> Args,
                                 const Options &Opts, raw_ostream &Out,
                                 raw_ostream &Err) {
  NativeHostEnvironment Env;
  return runModule(M, Args, Opts, Env, Out, Err);
}

} // namespace pllvm::ubi
