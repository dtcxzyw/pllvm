// SPDX-License-Identifier: Apache-2.0
//===-- main.cpp - LLVM UB-aware interpreter with libc extensions ---------===//
//
// llubi-ext is a standalone driver for pllvm's UB-aware interpreter. It
// accepts one LLVM IR module and mirrors the command-line interface of LLVM's
// llubi tool, while the pllvm runtime supplies libc and POSIX shims.
//
//===----------------------------------------------------------------------===//

#include "pllvm/Ubi/Ubi.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/AsmParser/AsmParserContext.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/IRReader/IRReader.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Option/OptTable.h"
#include "llvm/Option/Option.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/WithColor.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>

using namespace llvm;
using namespace llvm::opt;
using namespace pllvm::ubi;

namespace {

enum OptionID : unsigned {
  OPT_INVALID = 0,
#define OPTION(PREFIX, NAME, ID, KIND, GROUP, ALIAS, ALIASARGS, FLAGS, VIS,    \
               ...)                                                            \
  OPT_##ID,
#include "LlubiExtOptions.inc"
#undef OPTION
  OPT_LAST
};

#define OPTTABLE_CODE
#include "LlubiExtOptions.inc"
#undef OPTTABLE_CODE

class LlubiExtOptTable : public OptTable {
public:
  explicit LlubiExtOptTable(const Tables &OptionTables)
      : OptTable(OptionTables) {}
};

struct CommandLine {
  std::string Input = "-";
  SmallVector<std::string, 8> ProgramArgs;
  std::string Entry = "main";
  std::string FakeArgv0;
  uint64_t MaxMem = std::numeric_limits<unsigned>::max();
  uint32_t MaxSteps = 0;
  uint32_t MaxStackDepth = 256;
  uint32_t VScale = 4;
  uint32_t Seed = 0;
  bool Deterministic = false;
  bool FuseFMulAdd = true;
  bool DisableVerify = false;
  bool Verbose = false;
  bool Help = false;
  bool HelpHidden = false;
  bool Version = false;
  UndefValueBehavior UndefBehavior = UndefValueBehavior::NonDeterministic;
  NaNPropagationBehavior NaNBehavior = NaNPropagationBehavior::NonDeterministic;
};

} // namespace

static const OptTable &getOptionTable() {
  static LlubiExtOptTable Table(optionTables());
  return Table;
}

static StringRef getValue(const InputArgList &Args, OptSpecifier Id) {
  if (const Arg *A = Args.getLastArg(Id))
    return A->getValue();
  return {};
}

static Expected<bool> getBoolOption(const InputArgList &Args, OptSpecifier Id,
                                    bool Default) {
  const Arg *A = Args.getLastArg(Id);
  if (!A)
    return Default;
  if (A->getNumValues() == 0)
    return true;
  StringRef Value = A->getValue();
  if (Value == "true" || Value == "1")
    return true;
  if (Value == "false" || Value == "0")
    return false;
  return createStringError(inconvertibleErrorCode(),
                           "invalid value '%s' for option '%s'",
                           Value.str().c_str(), A->getSpelling().str().c_str());
}

static Expected<uint64_t> getUnsignedOption(const InputArgList &Args,
                                            OptSpecifier Id, uint64_t Default) {
  const Arg *A = Args.getLastArg(Id);
  if (!A)
    return Default;
  uint64_t Value;
  StringRef Text = A->getValue();
  if (Text.getAsInteger(10, Value))
    return createStringError(
        inconvertibleErrorCode(), "invalid value '%s' for option '%s'",
        Text.str().c_str(), A->getSpelling().str().c_str());
  return Value;
}

static Expected<UndefValueBehavior> getUndefBehavior(const InputArgList &Args) {
  if (!Args.hasArg(OPT_undef_behavior))
    return UndefValueBehavior::NonDeterministic;
  StringRef Value = getValue(Args, OPT_undef_behavior);
  if (Value == "nondet")
    return UndefValueBehavior::NonDeterministic;
  if (Value == "zero")
    return UndefValueBehavior::Zero;
  return createStringError(inconvertibleErrorCode(),
                           "invalid undef behavior '%s'; expected nondet or "
                           "zero",
                           Value.str().c_str());
}

static Expected<NaNPropagationBehavior>
getNaNBehavior(const InputArgList &Args) {
  if (!Args.hasArg(OPT_nan_behavior))
    return NaNPropagationBehavior::NonDeterministic;
  StringRef Value = getValue(Args, OPT_nan_behavior);
  if (Value == "nondet")
    return NaNPropagationBehavior::NonDeterministic;
  if (Value == "preferred")
    return NaNPropagationBehavior::PreferredNaN;
  if (Value == "quieting")
    return NaNPropagationBehavior::QuietingNaN;
  if (Value == "unchanged")
    return NaNPropagationBehavior::UnchangedNaN;
  if (Value == "target-specific")
    return NaNPropagationBehavior::TargetSpecificNaN;
  return createStringError(
      inconvertibleErrorCode(),
      "invalid NaN behavior '%s'; expected nondet, preferred, quieting, "
      "unchanged, or target-specific",
      Value.str().c_str());
}

/// Splits arguments into the option prefix and the guest program arguments.
///
/// llubi consumes the first positional argument as the input module and passes
/// every later argument to the guest, even when it starts with a dash. The
/// prefix is the shortest argument list that parses as options plus exactly one
/// input.
static Expected<CommandLine> parseCommandLine(ArrayRef<const char *> Args) {
  const OptTable &Table = getOptionTable();
  std::optional<InputArgList> Parsed;
  unsigned PrefixSize = Args.size();

  for (unsigned I = 0; I <= Args.size(); ++I) {
    unsigned MissingIndex = 0;
    unsigned MissingCount = 0;
    InputArgList Candidate =
        Table.ParseArgs(Args.take_front(I), MissingIndex, MissingCount);
    if (MissingCount)
      continue;
    bool HasUnknown = any_of(Candidate, [](Arg *A) {
      return A->getOption().getID() == OPT_UNKNOWN;
    });
    if (HasUnknown)
      continue;
    if (Candidate.getAllArgValues(OPT_INPUT).size() == 1) {
      Parsed = std::move(Candidate);
      PrefixSize = I;
      break;
    }
  }

  if (!Parsed) {
    unsigned MissingIndex = 0;
    unsigned MissingCount = 0;
    InputArgList Candidate = Table.ParseArgs(Args, MissingIndex, MissingCount);
    if (MissingCount)
      return createStringError(inconvertibleErrorCode(),
                               "missing argument for option '%s'",
                               Args[MissingIndex]);
    for (Arg *A : Candidate) {
      if (A->getOption().getID() == OPT_UNKNOWN)
        return createStringError(inconvertibleErrorCode(),
                                 "unknown argument '%s'",
                                 A->getSpelling().str().c_str());
    }
    Parsed = std::move(Candidate);
  }

  CommandLine CL;
  if (const Arg *Input = Parsed->getLastArg(OPT_INPUT))
    CL.Input = Input->getValue();
  for (const char *Arg : Args.drop_front(PrefixSize))
    CL.ProgramArgs.emplace_back(Arg);

  CL.Help = Parsed->hasArg(OPT_help);
  CL.HelpHidden = Parsed->hasArg(OPT_help_hidden);
  CL.Version = Parsed->hasArg(OPT_version);

  if (Parsed->hasArg(OPT_entry_function)) {
    CL.Entry = getValue(*Parsed, OPT_entry_function).str();
    if (CL.Entry.empty())
      return createStringError(inconvertibleErrorCode(),
                               "--entry-function name cannot be empty");
  }
  CL.FakeArgv0 = getValue(*Parsed, OPT_fake_argv0).str();

  if (auto Value = getUnsignedOption(*Parsed, OPT_max_mem, CL.MaxMem)) {
    CL.MaxMem = *Value;
  } else {
    return Value.takeError();
  }
  if (auto Value = getUnsignedOption(*Parsed, OPT_max_steps, CL.MaxSteps)) {
    if (*Value > std::numeric_limits<uint32_t>::max())
      return createStringError(inconvertibleErrorCode(),
                               "--max-steps value is too large");
    CL.MaxSteps = static_cast<uint32_t>(*Value);
  } else {
    return Value.takeError();
  }
  if (auto Value =
          getUnsignedOption(*Parsed, OPT_max_stack_depth, CL.MaxStackDepth)) {
    if (*Value > std::numeric_limits<uint32_t>::max())
      return createStringError(inconvertibleErrorCode(),
                               "--max-stack-depth value is too large");
    CL.MaxStackDepth = static_cast<uint32_t>(*Value);
  } else {
    return Value.takeError();
  }
  if (auto Value = getUnsignedOption(*Parsed, OPT_vscale, CL.VScale)) {
    if (*Value > std::numeric_limits<uint32_t>::max())
      return createStringError(inconvertibleErrorCode(),
                               "--vscale value is too large");
    CL.VScale = static_cast<uint32_t>(*Value);
  } else {
    return Value.takeError();
  }
  if (auto Value = getUnsignedOption(*Parsed, OPT_seed, CL.Seed)) {
    if (*Value > std::numeric_limits<uint32_t>::max())
      return createStringError(inconvertibleErrorCode(),
                               "--seed value is too large");
    CL.Seed = static_cast<uint32_t>(*Value);
  } else {
    return Value.takeError();
  }

  if (auto Value =
          getBoolOption(*Parsed, OPT_deterministic, CL.Deterministic)) {
    CL.Deterministic = *Value;
  } else {
    return Value.takeError();
  }
  if (const Arg *Fuse =
          Parsed->getLastArg(OPT_fuse_fmuladd, OPT_no_fuse_fmuladd)) {
    if (Fuse->getOption().getID() == OPT_no_fuse_fmuladd)
      CL.FuseFMulAdd = false;
    else if (Fuse->getNumValues() == 0)
      CL.FuseFMulAdd = true;
    else if (StringRef Value = Fuse->getValue();
             Value == "true" || Value == "1")
      CL.FuseFMulAdd = true;
    else if (Value == "false" || Value == "0")
      CL.FuseFMulAdd = false;
    else
      return createStringError(
          inconvertibleErrorCode(), "invalid value '%s' for option '%s'",
          Value.str().c_str(), Fuse->getSpelling().str().c_str());
  }
  if (auto Value =
          getBoolOption(*Parsed, OPT_disable_verify, CL.DisableVerify)) {
    CL.DisableVerify = *Value;
  } else {
    return Value.takeError();
  }
  if (auto Value = getBoolOption(*Parsed, OPT_verbose, CL.Verbose)) {
    CL.Verbose = *Value;
  } else {
    return Value.takeError();
  }

  if (auto Value = getUndefBehavior(*Parsed)) {
    CL.UndefBehavior = *Value;
  } else {
    return Value.takeError();
  }
  if (auto Value = getNaNBehavior(*Parsed)) {
    CL.NaNBehavior = *Value;
  } else {
    return Value.takeError();
  }

  return CL;
}

static void printHelp(bool ShowHidden) {
  getOptionTable().printHelp(
      outs(), "llubi-ext [options] <input bitcode> [program arguments]...",
      "llvm ub-aware interpreter with libc extensions", ShowHidden);
}

int main(int argc, char **argv) {
  InitLLVM X(argc, argv);

  SmallVector<const char *, 32> Args;
  Args.reserve(static_cast<size_t>(argc > 0 ? argc - 1 : 0));
  for (int I = 1; I < argc; ++I)
    Args.push_back(argv[I]);

  auto CommandLineOrErr = parseCommandLine(Args);
  if (!CommandLineOrErr) {
    WithColor::error() << toString(CommandLineOrErr.takeError()) << '\n';
    return 1;
  }
  CommandLine CL = std::move(*CommandLineOrErr);

  if (CL.Version) {
    cl::PrintVersionMessage();
    return 0;
  }
  if (CL.Help || CL.HelpHidden) {
    printHelp(CL.HelpHidden);
    return 0;
  }

  if (CL.VScale == 0) {
    WithColor::error() << "--vscale value must be positive\n";
    return 1;
  }
  if (!isPowerOf2_32(CL.VScale)) {
    WithColor::error() << "--vscale value must be a power of 2\n";
    return 1;
  }

  LLVMContext Context;
  SMDiagnostic ParseError;
  AsmParserContext ParserContext;
  std::unique_ptr<Module> Mod = parseIRFile(CL.Input, ParseError, Context,
                                            /*Callbacks=*/{}, &ParserContext);
  if (!Mod) {
    ParseError.print(argv[0], errs());
    return 1;
  }

  if (!CL.DisableVerify && verifyModule(*Mod, &errs())) {
    WithColor::error() << CL.Input << ": input module is broken!\n";
    return 1;
  }

  Function *Entry = Mod->getFunction(CL.Entry);
  if (!Entry) {
    WithColor::error() << '\'' << CL.Entry
                       << "' function not found in module.\n";
    return 1;
  }
  if (Entry->isDeclaration()) {
    WithColor::error() << '\'' << CL.Entry << "' must be definition.\n";
    return 1;
  }

  std::string Argv0 = CL.FakeArgv0;
  if (Argv0.empty()) {
    Argv0 = CL.Input;
    if (StringRef(Argv0).ends_with(".bc"))
      Argv0.erase(Argv0.length() - 3);
  }

  SmallVector<std::string, 8> GuestArgs;
  GuestArgs.push_back(Argv0);
  GuestArgs.append(CL.ProgramArgs.begin(), CL.ProgramArgs.end());

  Options Opts;
  Opts.MaxMemory = CL.MaxMem;
  Opts.MaxSteps = CL.MaxSteps;
  Opts.MaxStackDepth = CL.MaxStackDepth;
  Opts.VScale = CL.VScale;
  Opts.FuseFMulAdd = CL.FuseFMulAdd;
  Opts.Deterministic = CL.Deterministic;
  Opts.UndefBehavior = CL.UndefBehavior;
  Opts.NaNBehavior = CL.NaNBehavior;
  Opts.Seed = CL.Seed;
  Opts.Entry = CL.Entry;
  Opts.ParserContext = &ParserContext;
  Opts.Verbose = CL.Verbose;

  std::unique_ptr<HostEnvironment> Env;
  if (CL.Deterministic)
    Env = std::make_unique<DeterministicHostEnvironment>();
  else
    Env = std::make_unique<NativeHostEnvironment>();

  auto Result = runModule(*Mod, GuestArgs, Opts, *Env, outs(), errs());
  if (!Result) {
    WithColor::error() << toString(Result.takeError()) << '\n';
    return 1;
  }

  switch (Result->Exit.Kind) {
  case ProgramExitInfo::ProgramExitKind::Failed:
    WithColor::error() << "Execution of function '" << CL.Entry
                       << "' failed.\n";
    return 1;
  case ProgramExitInfo::ProgramExitKind::Aborted:
  case ProgramExitInfo::ProgramExitKind::Terminated:
    return 134;
  case ProgramExitInfo::ProgramExitKind::Exited:
    return static_cast<int>(Result->Exit.ExitCode & 0xFF);
  case ProgramExitInfo::ProgramExitKind::Returned: {
    if (!Entry->getReturnType()->isIntegerTy())
      return 0;
    if (Result->ReturnValue.isPoison()) {
      WithColor::error() << "Execution of function '" << CL.Entry
                         << "' resulted in poison return value.\n";
      return 1;
    }
    APInt Value = Result->ReturnValue.asInteger();
    return static_cast<int>(
        Value.extractBitsAsZExtValue(std::min(Value.getBitWidth(), 8U), 0));
  }
  }

  llvm_unreachable("unknown program exit kind");
}
