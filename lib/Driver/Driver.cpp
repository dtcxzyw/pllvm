// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Driver.h"

#include "pllvm/IR/IR.h"
#include "pllvm/Parse/Conditional.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/SemIR/SemIRDump.h"
#include "pllvm/Sema/Sema.h"
#include "pllvm/Support/Config.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"
#include "pllvm/Support/Version.h"
#include "pllvm/Syntax/ParseTreeDump.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <string>

namespace pllvm::driver {

namespace {

void initializeTargets() {
  static bool initialized = false;
  if (initialized)
    return;
  llvm::InitializeAllTargetInfos();
  llvm::InitializeAllTargets();
  llvm::InitializeAllTargetMCs();
  llvm::InitializeAllAsmPrinters();
  llvm::InitializeAllAsmParsers();
  initialized = true;
}

std::string defaultOutputPath(llvm::StringRef input, const Options &options) {
  if (!options.Output.empty())
    return options.Output;
  llvm::SmallString<128> path(input);
  llvm::sys::path::replace_extension(path, "");
  if (options.EmitLLVM || options.EmitLLVMText)
    return (path + ".bc").str();
  if (options.EmitAsm)
    return (path + ".s").str();
  if (options.EmitObj || options.Compile)
    return (path + ".o").str();
  return "a.out";
}

llvm::Expected<std::unique_ptr<llvm::TargetMachine>>
createTargetMachine(llvm::StringRef tripleName, const Options &options,
                    llvm::CodeGenOptLevel optLevel) {
  std::string error;
  llvm::Triple triple(tripleName);
  const llvm::Target *target =
      llvm::TargetRegistry::lookupTarget(triple, error);
  if (!target)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot select target '%s': %s",
                                   tripleName.str().c_str(), error.c_str());
  llvm::TargetOptions targetOptions;
  std::string cpu = options.TargetCPU;
  if (cpu.empty())
    cpu = "generic";
  std::string features = options.TargetFeatures;
  auto machine = std::unique_ptr<llvm::TargetMachine>(
      target->createTargetMachine(triple, cpu, features, targetOptions,
                                  std::nullopt, std::nullopt, optLevel));
  if (!machine)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create target machine for '%s'",
                                   tripleName.str().c_str());
  return std::move(machine);
}

llvm::CodeGenOptLevel getOptLevel(const Options &options) {
  llvm::StringRef level = options.OptLevel;
  if (level.empty())
    return llvm::CodeGenOptLevel::None;
  if (level == "0")
    return llvm::CodeGenOptLevel::None;
  if (level == "1")
    return llvm::CodeGenOptLevel::Less;
  if (level == "2")
    return llvm::CodeGenOptLevel::Default;
  if (level == "3" || level == "s" || level == "z")
    return llvm::CodeGenOptLevel::Aggressive;
  return llvm::CodeGenOptLevel::Default;
}

llvm::Error writeModule(llvm::Module &module, const Options &options,
                        llvm::StringRef output) {
  std::error_code ec;
  llvm::raw_fd_ostream stream(output, ec, llvm::sys::fs::OF_None);
  if (ec)
    return llvm::createStringError(ec, "cannot write '%s'",
                                   output.str().c_str());

  if (options.EmitLLVM || options.EmitLLVMText) {
    llvm::WriteBitcodeToFile(module, stream);
    return llvm::Error::success();
  }

  std::string triple = options.Target;
  if (triple.empty())
    triple = llvm::sys::getDefaultTargetTriple();
  initializeTargets();
  auto machineOrErr =
      createTargetMachine(triple, options, getOptLevel(options));
  if (!machineOrErr)
    return machineOrErr.takeError();
  llvm::TargetMachine &machine = **machineOrErr;
  module.setTargetTriple(llvm::Triple(triple));
  module.setDataLayout(machine.createDataLayout());

  llvm::legacy::PassManager passManager;
  llvm::CodeGenFileType fileType = options.EmitAsm
                                       ? llvm::CodeGenFileType::AssemblyFile
                                       : llvm::CodeGenFileType::ObjectFile;
  if (machine.addPassesToEmitFile(passManager, stream, nullptr, fileType))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "target cannot emit the requested file type");
  passManager.run(module);
  return llvm::Error::success();
}

int linkExecutable(llvm::StringRef objectPath, llvm::StringRef output,
                   const Options &options) {
  auto clangOrErr = llvm::sys::findProgramByName("clang");
  if (!clangOrErr) {
    llvm::errs() << "pllvm: cannot find clang for linking: "
                 << clangOrErr.getError().message() << '\n';
    return 1;
  }
  std::string clang = *clangOrErr;
  llvm::SmallVector<llvm::StringRef, 8> arguments;
  arguments.push_back(clang);
  arguments.push_back(objectPath);
  arguments.push_back("-o");
  arguments.push_back(output);
  if (!options.Target.empty()) {
    arguments.push_back("-target");
    arguments.push_back(options.Target);
  }
  if (options.Verbose) {
    llvm::errs() << "pllvm: linking:";
    for (llvm::StringRef argument : arguments)
      llvm::errs() << ' ' << argument;
    llvm::errs() << '\n';
  }
  std::string error;
  int result = llvm::sys::ExecuteAndWait(clang, arguments, std::nullopt, {}, 0,
                                         0, &error);
  if (result != 0) {
    if (!error.empty())
      llvm::errs() << "pllvm: " << error << '\n';
    return 1;
  }
  return 0;
}

void addTargetAttributes(llvm::Module &module, const Options &options) {
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (!options.TargetCPU.empty())
      function.addFnAttr("target-cpu", options.TargetCPU);
    if (!options.TargetFeatures.empty())
      function.addFnAttr("target-features", options.TargetFeatures);
    if (!options.TuneCPU.empty())
      function.addFnAttr("tune-cpu", options.TuneCPU);
    (void)context;
  }
}

int compileOne(const Options &options, llvm::StringRef input) {
  SourceManager sourceManager;
  for (llvm::StringRef path : options.SearchPaths)
    sourceManager.addSearchPath(path);
  for (llvm::StringRef path : options.SystemSearchPaths)
    sourceManager.addSearchPath(path);
  for (llvm::StringRef remap : options.PathRemaps) {
    size_t equals = remap.find('=');
    if (equals != llvm::StringRef::npos)
      sourceManager.addPathRemap(remap.take_front(equals),
                                 remap.drop_front(equals + 1));
  }

  DiagnosticEngine diagnostics(sourceManager);
  auto fileOrErr = sourceManager.addFile(input);
  if (!fileOrErr) {
    llvm::errs() << "pllvm: " << llvm::toString(fileOrErr.takeError()) << '\n';
    return 1;
  }
  FileID file = *fileOrErr;
  Config config;
  std::string targetTriple = options.Target;
  if (targetTriple.empty())
    targetTriple = llvm::sys::getDefaultTargetTriple();
  config.setTarget(targetTriple);
  config.setTargetFeatures(options.TargetFeatures);
  for (const std::string &definition : options.CFG) {
    size_t equals = definition.find('=');
    if (equals == std::string::npos)
      config.define(definition);
    else
      config.define(llvm::StringRef(definition).take_front(equals),
                    llvm::StringRef(definition).drop_front(equals + 1));
  }
  TokenizedBuffer tokens = Lexer::tokenize(sourceManager, file, diagnostics);
  tokens = pruneConditionalTokens(tokens, config, diagnostics);
  ParsedFile parsed =
      Parser::parseTokens(sourceManager, std::move(tokens), diagnostics);
  if (diagnostics.hasErrors()) {
    diagnostics.print(llvm::errs());
    return 1;
  }
  if (options.DumpParseTree) {
    dumpParseTree(parsed.Tokens, parsed.Tree, llvm::outs());
    return 0;
  }

  SemaOptions semaOptions;
  semaOptions.TargetTriple = options.Target;
  if (semaOptions.TargetTriple.empty())
    semaOptions.TargetTriple = llvm::sys::getDefaultTargetTriple();
  semaOptions.TargetCPU = options.TargetCPU;
  semaOptions.TargetFeatures = options.TargetFeatures;
  semaOptions.TuneCPU = options.TuneCPU;
  semaOptions.Config.append(options.CFG.begin(), options.CFG.end());
  semaOptions.DefaultNounwind = options.DefaultNounwind;
  semaOptions.DefaultNoundef = options.DefaultNoundef;

  Sema sema(sourceManager, parsed, diagnostics, semaOptions);
  auto semaResult = sema.run();
  if (!semaResult) {
    llvm::consumeError(semaResult.takeError());
    diagnostics.print(llvm::errs());
    return 1;
  }
  if (options.DumpSemIR) {
    semir::dumpSemIR(*semaResult, llvm::outs());
    return 0;
  }

  llvm::LLVMContext context;
  LoweringOptions loweringOptions;
  loweringOptions.TargetTriple = semaOptions.TargetTriple;
  loweringOptions.TargetCPU = options.TargetCPU;
  loweringOptions.TargetFeatures = options.TargetFeatures;
  loweringOptions.TuneCPU = options.TuneCPU;
  loweringOptions.DebugInfo = options.DebugInfo;
  loweringOptions.DefaultNounwind = options.DefaultNounwind;
  loweringOptions.DefaultNoundef = options.DefaultNoundef;
  auto moduleOrErr = lowerToLLVM(*semaResult, context, loweringOptions);
  if (!moduleOrErr) {
    llvm::errs() << "pllvm: " << llvm::toString(moduleOrErr.takeError())
                 << '\n';
    return 1;
  }
  std::unique_ptr<llvm::Module> module = std::move(*moduleOrErr);
  addTargetAttributes(*module, options);

  std::string output = defaultOutputPath(input, options);
  bool link = !options.EmitLLVM && !options.EmitLLVMText && !options.EmitAsm &&
              !options.EmitObj && !options.Compile;
  if (options.EmitLLVMText) {
    std::error_code ec;
    llvm::raw_fd_ostream stream(output, ec, llvm::sys::fs::OF_None);
    if (ec) {
      llvm::errs() << "pllvm: cannot write '" << output << "'\n";
      return 1;
    }
    module->print(stream, nullptr);
    return 0;
  }
  if (!link) {
    llvm::Error error = writeModule(*module, options, output);
    if (error) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(error)) << '\n';
      return 1;
    }
    return 0;
  }

  llvm::SmallString<128> objectPath;
  if (llvm::sys::fs::createTemporaryFile("pllvm", "o", objectPath)) {
    llvm::errs() << "pllvm: cannot create temporary object file\n";
    return 1;
  }
  Options objectOptions = options;
  objectOptions.EmitObj = true;
  objectOptions.EmitAsm = false;
  objectOptions.EmitLLVM = false;
  llvm::Error error = writeModule(*module, objectOptions, objectPath);
  if (error) {
    llvm::sys::fs::remove(objectPath);
    llvm::errs() << "pllvm: " << llvm::toString(std::move(error)) << '\n';
    return 1;
  }
  int result = linkExecutable(objectPath, output, options);
  llvm::sys::fs::remove(objectPath);
  return result;
}

} // namespace

int run(const Options &options) {
  if (options.Inputs.empty()) {
    llvm::errs() << "pllvm: no input files\n";
    return 1;
  }
  if (options.Inputs.size() != 1) {
    llvm::errs()
        << "pllvm: exactly one input file is supported per invocation\n";
    return 1;
  }
  return compileOne(options, options.Inputs[0]);
}

} // namespace pllvm::driver
