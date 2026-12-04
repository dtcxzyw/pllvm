// SPDX-License-Identifier: Apache-2.0
#include "DriverInternal.h"

#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/CodeGen/ExportHeader.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Module.h"
#include "llvm/Remarks/RemarkLinker.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"

#include <string>
#include <utility>

namespace pllvm::driver {

std::string defaultOutputPath(llvm::StringRef Input, const Options &Options) {
  if (!Options.Output.empty())
    return Options.Output;
  llvm::SmallString<128> Path(Input);
  llvm::sys::path::replace_extension(Path, "");
  if (Options.EmitLLVM)
    return (Path + ".bc").str();
  if (Options.EmitLLVMText)
    return (Path + ".ll").str();
  if (Options.EmitAsm)
    return (Path + ".s").str();
  if (Options.EmitObj || Options.Compile)
    return (Path + ".o").str();
  return "a.out";
}

bool wantsOptimizationRemarks(const Options &Options) {
  return Options.SaveOptimizationRecord || !Options.RpassRemarks.empty() ||
         !Options.RpassMissedRemarks.empty() ||
         !Options.RpassAnalysisRemarks.empty() || !Options.RemarkGroups.empty();
}

llvm::Expected<llvm::remarks::Format>
parseRemarkFormat(const Options &Options) {
  if (!Options.OptimizationRecordFormatSet ||
      Options.OptimizationRecordFormat.empty())
    return llvm::remarks::Format::YAML;
  return llvm::remarks::parseFormat(Options.OptimizationRecordFormat);
}

std::string defaultRecordPath(llvm::StringRef Output,
                              llvm::remarks::Format Format) {
  llvm::SmallString<256> Path(Output);
  llvm::sys::path::replace_extension(Path, "");
  Path += Format == llvm::remarks::Format::Bitstream ? ".opt.bitstream"
                                                     : ".opt.yaml";
  return Path.str().str();
}

void applyOutputKind(codegen::EmissionSettings &Settings,
                     const Options &Options, codegen::OutputKind Kind) {
  Settings.Kind = Kind;
  Settings.SplitDwarf =
      Options.SplitDwarf && Kind == codegen::OutputKind::Object;
  if (Options.SplitDwarfKind == "packed")
    Settings.SplitDwarf = false;
}

codegen::EmissionSettings makeEmissionSettings(const Options &Options) {
  codegen::EmissionSettings Settings;
  Settings.Target = makeTargetSettings(Options);
  codegen::OutputKind Kind = codegen::OutputKind::Object;
  if (Options.EmitLLVM)
    Kind = codegen::OutputKind::Bitcode;
  else if (Options.EmitLLVMText)
    Kind = codegen::OutputKind::LLVMText;
  else if (Options.EmitAsm)
    Kind = codegen::OutputKind::Assembly;
  applyOutputKind(Settings, Options, Kind);
  Settings.OptLevel = codegen::parseOptimizationLevel(Options.OptLevel);
  Settings.UseClangDriver = true;
  Settings.Verbose = Options.Verbose;
  Settings.StripDebugInfo = !Options.Strip.empty() &&
                            Options.Strip != "false" && Options.Strip != "none";
  Settings.DebugInfo = Options.DebugInfo;
  Settings.PgoGenerate = Options.PgoGenerate;
  Settings.PgoContextSensitive = Options.PgoContextSensitive;
  Settings.PgoUse = Options.PgoUse;
  Settings.PgoSample = Options.PgoSample;
  Settings.DwarfVersion = Options.DwarfVersion;
  Settings.DebugLineTablesOnly = Options.DebugLineTablesOnly;
  Settings.DebugCodeView = Options.DebugCodeView;
  Settings.Sanitizers.assign(Options.Sanitizers.begin(),
                             Options.Sanitizers.end());
  Settings.RpassRemarks.assign(Options.RpassRemarks.begin(),
                               Options.RpassRemarks.end());
  Settings.RpassMissedRemarks.assign(Options.RpassMissedRemarks.begin(),
                                     Options.RpassMissedRemarks.end());
  Settings.RpassAnalysisRemarks.assign(Options.RpassAnalysisRemarks.begin(),
                                       Options.RpassAnalysisRemarks.end());
  Settings.RemarkGroups.assign(Options.RemarkGroups.begin(),
                               Options.RemarkGroups.end());
  Settings.SaveOptimizationRecord = Options.SaveOptimizationRecord;
  Settings.DiagnosticsShowHotness = Options.DiagnosticsShowHotness;
  Settings.OptimizationRecordFormatSet = Options.OptimizationRecordFormatSet;
  Settings.OptimizationRecordFormat = Options.OptimizationRecordFormat;
  Settings.OptimizationRecordFile = Options.OptimizationRecordFile;
  Settings.OptimizationRecordPasses = Options.OptimizationRecordPasses;
  return Settings;
}

codegen::LinkSettings makeLinkSettings(const Options &Options) {
  codegen::LinkSettings Settings;
  Settings.Triple = Options.Target;
  if (!Options.LTO.empty() && Options.LTO != "false" && Options.LTO != "none")
    Settings.LTO = Options.LTO;
  if (!Options.Strip.empty() && Options.Strip != "false" &&
      Options.Strip != "none")
    Settings.Strip =
        Options.Strip == "all" || Options.Strip == "true" ? "all" : "debug";
  Settings.PgoGenerate = Options.PgoGenerate;
  Settings.PgoContextSensitive = Options.PgoContextSensitive;
  Settings.Verbose = Options.Verbose;
  // LTO runs the optimization pipeline during the link, so that invocation is
  // where remarks and records are produced.
  bool Lto = !Settings.LTO.empty() && Settings.LTO != "false" &&
             Settings.LTO != "none";
  if (Lto) {
    Settings.RpassRemarks = Options.RpassRemarks;
    Settings.RpassMissedRemarks = Options.RpassMissedRemarks;
    Settings.RpassAnalysisRemarks = Options.RpassAnalysisRemarks;
    Settings.RemarkGroups = Options.RemarkGroups;
    Settings.SaveOptimizationRecord = Options.SaveOptimizationRecord;
    Settings.DiagnosticsShowHotness = Options.DiagnosticsShowHotness;
    Settings.OptimizationRecordFormatSet = Options.OptimizationRecordFormatSet;
    Settings.OptimizationRecordFormat = Options.OptimizationRecordFormat;
    Settings.OptimizationRecordFile = Options.OptimizationRecordFile;
    Settings.OptimizationRecordPasses = Options.OptimizationRecordPasses;
  }
  Settings.ExtraObjects = Options.LinkObjects;
  Settings.Libraries = Options.LinkLibraries;
  Settings.SearchPaths = Options.LinkSearchPaths;
  Settings.LinkArgs = Options.LinkArgs;
  Settings.Freestanding = Options.Freestanding;
  return Settings;
}

int writeProgramOutput(const Options &Options, llvm::Module &Module,
                       llvm::StringRef Output) {
  if (llvm::Error Error =
          codegen::writeModule(Module, Output, makeEmissionSettings(Options))) {
    llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
    return 1;
  }
  return 0;
}

int writeProgramHeader(const Options &Options, const ModuleUnit &MainUnit,
                       llvm::StringRef ModulePath, llvm::StringRef Output) {
  std::string HeaderPath = Options.EmitHeaderPath;
  if (HeaderPath.empty() && Options.EmitHeaderDir.empty() &&
      Options.EmitHeaderPath.empty() && Options.EmitObj &&
      !Options.NoEmitHeader &&
      (MainUnit.Interface->CHeaderName.size() != 0 ||
       MainUnit.Interface->HasCExports)) {
    if (!MainUnit.Interface->CHeaderName.empty()) {
      llvm::SmallString<256> Path(Output);
      llvm::sys::path::remove_filename(Path);
      llvm::sys::path::append(Path, MainUnit.Interface->CHeaderName);
      HeaderPath = Path.str().str();
    } else {
      llvm::StringRef ModuleName =
          llvm::StringRef(ModulePath).rsplit('.').second;
      if (ModuleName.empty())
        ModuleName = ModulePath;
      llvm::SmallString<256> Path(ModuleName);
      llvm::sys::path::replace_extension(Path, "h");
      llvm::SmallString<256> OutputDir(Output);
      llvm::sys::path::remove_filename(OutputDir);
      llvm::sys::path::append(OutputDir, Path);
      HeaderPath = OutputDir.str().str();
    }
  }
  if (HeaderPath.empty() && !Options.EmitHeaderDir.empty()) {
    std::string HeaderName = MainUnit.Interface->CHeaderName;
    if (HeaderName.empty()) {
      llvm::StringRef ModuleName =
          llvm::StringRef(ModulePath).rsplit('.').second;
      if (ModuleName.empty())
        ModuleName = ModulePath;
      HeaderName = ModuleName.str() + ".h";
    }
    llvm::SmallString<256> Path(Options.EmitHeaderDir);
    llvm::sys::fs::create_directories(Path);
    llvm::sys::path::append(Path, HeaderName);
    HeaderPath = Path.str().str();
  }
  if (HeaderPath.empty())
    return 0;

  std::string HeaderName = llvm::sys::path::filename(HeaderPath).str();
  if (!MainUnit.Interface->CHeaderName.empty())
    HeaderName = MainUnit.Interface->CHeaderName;
  // Generate the header before opening the destination so a rejected
  // declaration does not leave an empty file behind.
  std::string HeaderContents;
  llvm::raw_string_ostream HeaderBuffer(HeaderContents);
  llvm::Error Error =
      writeCHeader(*MainUnit.Interface, HeaderBuffer, HeaderName);
  if (Error) {
    llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
    return 1;
  }
  HeaderBuffer.flush();
  std::error_code Ec;
  llvm::raw_fd_ostream HeaderStream(HeaderPath, Ec, llvm::sys::fs::OF_None);
  if (Ec) {
    llvm::errs() << "pllvm: cannot write header '" << HeaderPath << "'\n";
    return 1;
  }
  HeaderStream << HeaderContents;
  return 0;
}

int writeProgramInterface(const Options &Options, const ModuleUnit &MainUnit,
                          llvm::StringRef ModulePath,
                          llvm::StringRef InterfaceDataLayout) {
  if (Options.EmitInterfacePath.empty())
    return 0;
  std::error_code Ec;
  llvm::raw_fd_ostream InterfaceStream(Options.EmitInterfacePath, Ec,
                                       llvm::sys::fs::OF_None);
  if (Ec) {
    llvm::errs() << "pllvm: cannot write interface '"
                 << Options.EmitInterfacePath << "'\n";
    return 1;
  }
  std::string InterfaceTarget = Options.Target;
  if (InterfaceTarget.empty())
    InterfaceTarget = llvm::sys::getDefaultTargetTriple();
  semir::writeInterface(*MainUnit.Interface, ModulePath, InterfaceTarget,
                        InterfaceDataLayout, MainUnit.Interface->Configuration,
                        InterfaceStream);
  return 0;
}

int linkProgram(const Options &Options,
                llvm::ArrayRef<std::unique_ptr<ModuleUnit>> Units,
                llvm::StringRef Output) {
  // Executable: emit one object per module and let clang link them.
  bool Lto =
      !Options.LTO.empty() && Options.LTO != "false" && Options.LTO != "none";
  unsigned CodegenUnits = 1;
  if (!Options.CodegenUnits.empty())
    llvm::StringRef(Options.CodegenUnits).getAsInteger(10, CodegenUnits);
  if (CodegenUnits == 0)
    CodegenUnits = 1;
  if (Lto || Options.SplitDwarf)
    CodegenUnits = 1;

  // Link-style builds compile each module separately, so clang would name each
  // record after a temporary object. Collect the per-module records and merge
  // them into the record file the user asked for.
  bool SaveRecord = Options.SaveOptimizationRecord && !Lto;
  llvm::remarks::Format RecordFormat = llvm::remarks::Format::YAML;
  if (SaveRecord) {
    auto FormatOrErr = parseRemarkFormat(Options);
    if (!FormatOrErr) {
      llvm::errs() << "pllvm: " << llvm::toString(FormatOrErr.takeError())
                   << '\n';
      return 1;
    }
    RecordFormat = *FormatOrErr;
  }
  std::string RecordPath;
  if (SaveRecord)
    RecordPath = Options.OptimizationRecordFile.empty()
                     ? defaultRecordPath(Output, RecordFormat)
                     : Options.OptimizationRecordFile;
  llvm::SmallVector<std::string, 0> RecordPaths;

  // Every unit emits with the same options; only the split-DWARF output and
  // the optimization record are per-unit.
  codegen::EmissionSettings UnitSettings = makeEmissionSettings(Options);
  applyOutputKind(UnitSettings, Options,
                  Lto ? codegen::OutputKind::Bitcode
                      : codegen::OutputKind::Object);
  llvm::SmallVector<std::string, 0> Objects;
  llvm::SmallVector<std::string, 0> TemporaryObjects;
  for (const auto &UnitPtr : Units) {
    ModuleUnit &Unit = *UnitPtr;
    if (!Unit.ObjectPath.empty()) {
      Objects.push_back(Unit.ObjectPath);
      continue;
    }
    if (!Unit.LLVM)
      continue;
    auto WritePartition = [&](llvm::Module &Partition) -> llvm::Error {
      llvm::SmallString<128> ObjectPath;
      if (std::error_code Error = llvm::sys::fs::createTemporaryFile(
              "pllvm", Lto ? "bc" : "o", ObjectPath))
        return llvm::createStringError(Error,
                                       "cannot create temporary output file");
      codegen::EmissionSettings Settings = UnitSettings;
      if (Settings.SplitDwarf) {
        llvm::SmallString<256> DwoPath(Output);
        llvm::sys::path::remove_filename(DwoPath);
        llvm::sys::path::append(DwoPath, Unit.SplitDwarfName);
        Settings.SplitDwarfOutput = DwoPath.str().str();
      }
      if (SaveRecord) {
        llvm::SmallString<128> RecordTemp;
        if (std::error_code Error = llvm::sys::fs::createTemporaryFile(
                "pllvm-remark",
                RecordFormat == llvm::remarks::Format::Bitstream ? "bitstream"
                                                                 : "yaml",
                RecordTemp))
          return llvm::createStringError(
              Error, "cannot create temporary optimization record");
        Settings.OptimizationRecordFile = RecordTemp.str().str();
      }
      if (llvm::Error Error =
              codegen::writeModule(Partition, ObjectPath, Settings)) {
        if (SaveRecord)
          llvm::sys::fs::remove(Settings.OptimizationRecordFile);
        return Error;
      }
      if (SaveRecord)
        RecordPaths.push_back(Settings.OptimizationRecordFile);
      Objects.push_back(ObjectPath.str().str());
      TemporaryObjects.push_back(ObjectPath.str().str());
      return llvm::Error::success();
    };
    if (llvm::Error Error = codegen::emitCodeGenUnits(*Unit.LLVM, CodegenUnits,
                                                      WritePartition)) {
      llvm::errs() << "pllvm: " << llvm::toString(std::move(Error)) << '\n';
      return 1;
    }
  }
  auto RemoveTemporaryObjects = [&]() {
    for (const std::string &Object : TemporaryObjects)
      llvm::sys::fs::remove(Object);
  };

  llvm::Error RecordError = llvm::Error::success();
  if (SaveRecord) {
    llvm::remarks::RemarkLinker Linker;
    for (const std::string &Path : RecordPaths) {
      auto BufferOrErr = llvm::MemoryBuffer::getFile(Path);
      if (!BufferOrErr) {
        RecordError = llvm::createStringError(
            BufferOrErr.getError(), "cannot read optimization record '%s'",
            Path.c_str());
        break;
      }
      llvm::StringRef Buffer = (*BufferOrErr)->getBuffer();
      if (Buffer.empty())
        continue;
      if (llvm::Error Error = Linker.link(Buffer)) {
        RecordError = std::move(Error);
        break;
      }
    }
    if (!RecordError) {
      std::error_code Error;
      llvm::raw_fd_ostream Stream(RecordPath, Error, llvm::sys::fs::OF_None);
      if (Error)
        RecordError = llvm::createStringError(
            Error, "cannot write optimization record '%s'", RecordPath.c_str());
      else
        RecordError = Linker.serialize(Stream, RecordFormat);
    }
    for (const std::string &Path : RecordPaths)
      llvm::sys::fs::remove(Path);
  }
  if (RecordError) {
    RemoveTemporaryObjects();
    llvm::errs() << "pllvm: " << llvm::toString(std::move(RecordError)) << '\n';
    return 1;
  }

  llvm::Error LinkError =
      codegen::linkExecutable(Objects, Output, makeLinkSettings(Options));
  RemoveTemporaryObjects();
  if (LinkError) {
    llvm::errs() << "pllvm: " << llvm::toString(std::move(LinkError)) << '\n';
    return 1;
  }
  return 0;
}

} // namespace pllvm::driver
