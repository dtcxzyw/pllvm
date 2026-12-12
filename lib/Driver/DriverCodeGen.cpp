// SPDX-License-Identifier: Apache-2.0
#include "DriverInternal.h"

#include "pllvm/CodeGen/CodeGen.h"
#include "pllvm/CodeGen/ExportHeader.h"
#include "pllvm/Support/Color.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Module.h"
#include "llvm/Remarks/RemarkLinker.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <string>
#include <utility>

using namespace llvm;

namespace pllvm::driver {

std::string defaultOutputPath(StringRef Input, const Options &Options) {
  if (!Options.Output.empty())
    return Options.Output;
  if (Options.Shared || Options.StaticLib) {
    std::string TripleName =
        Options.Target.empty() ? sys::getDefaultTargetTriple() : Options.Target;
    llvm::Triple Triple(TripleName);
    if (Options.StaticLib)
      return Triple.isOSWindows() ? "a.lib" : "a.a";
    if (Triple.isOSWindows())
      return "a.dll";
    if (Triple.isOSDarwin())
      return "a.dylib";
    return "a.so";
  }
  SmallString<128> Path(Input);
  sys::path::replace_extension(Path, "");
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

Expected<remarks::Format> parseRemarkFormat(const Options &Options) {
  if (!Options.OptimizationRecordFormatSet ||
      Options.OptimizationRecordFormat.empty())
    return remarks::Format::YAML;
  return remarks::parseFormat(Options.OptimizationRecordFormat);
}

static std::string defaultRecordPath(StringRef Output, remarks::Format Format) {
  SmallString<256> Path(Output);
  sys::path::replace_extension(Path, "");
  Path += Format == remarks::Format::Bitstream ? ".opt.bitstream" : ".opt.yaml";
  return Path.str().str();
}

/// Names an archive member after its module. Temporary objects would otherwise
/// embed a random file name in the archive.
static std::string archiveMemberStem(StringRef ModulePath, unsigned Partition) {
  std::string Name;
  Name.reserve(ModulePath.size() + 8);
  for (char Character : ModulePath)
    Name.push_back(isAlnum(Character) || Character == '.' || Character == '_' ||
                           Character == '-'
                       ? Character
                       : '_');
  if (Name.empty())
    Name = "module";
  if (Partition != 0) {
    Name += '.';
    Name += std::to_string(Partition);
  }
  return Name;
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
  // Windows debuggers consume CodeView rather than DWARF. Select it for debug
  // info on Windows unless the user asked for a specific DWARF version.
  if (debugUsesCodeView(Options))
    Settings.DebugCodeView = true;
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

static codegen::LinkSettings makeLinkSettings(const Options &Options) {
  codegen::LinkSettings Settings;
  Settings.Triple = Options.Target;
  Settings.Shared = Options.Shared;
  Settings.Subsystem = Options.Subsystem;
  Settings.DebugInfo =
      Options.DebugInfo || Options.DebugLineTablesOnly || Options.SplitDwarf;
  Settings.DeploymentTarget = Options.DeploymentTarget;
  Settings.RPaths = Options.RPaths;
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
  bool Lto = !Settings.LTO.empty();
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
                       StringRef Output) {
  if (llvm::Error Error =
          codegen::writeModule(Module, Output, makeEmissionSettings(Options))) {
    reportError() << toString(std::move(Error)) << '\n';
    return 1;
  }
  return 0;
}

int writeProgramHeader(const Options &Options, const ModuleUnit &MainUnit,
                       StringRef ModulePath, StringRef Output) {
  std::string HeaderName = MainUnit.Interface->CHeaderName;
  if (HeaderName.empty()) {
    StringRef ModuleName = StringRef(ModulePath).rsplit('.').second;
    if (ModuleName.empty())
      ModuleName = ModulePath;
    SmallString<256> Path(ModuleName);
    sys::path::replace_extension(Path, "h");
    HeaderName = Path.str().str();
  }
  std::string HeaderPath = Options.EmitHeaderPath;
  if (HeaderPath.empty() && Options.EmitHeaderDir.empty() && Options.EmitObj &&
      !Options.NoEmitHeader &&
      (!MainUnit.Interface->CHeaderName.empty() ||
       MainUnit.Interface->HasCExports)) {
    SmallString<256> Path(Output);
    sys::path::remove_filename(Path);
    sys::path::append(Path, HeaderName);
    HeaderPath = Path.str().str();
  }
  if (HeaderPath.empty() && !Options.EmitHeaderDir.empty()) {
    SmallString<256> Path(Options.EmitHeaderDir);
    sys::fs::create_directories(Path);
    sys::path::append(Path, HeaderName);
    HeaderPath = Path.str().str();
  }
  if (HeaderPath.empty())
    return 0;

  std::string ExportHeaderName = sys::path::filename(HeaderPath).str();
  if (!MainUnit.Interface->CHeaderName.empty())
    ExportHeaderName = MainUnit.Interface->CHeaderName;
  // Generate the header before opening the destination so a rejected
  // declaration does not leave an empty file behind.
  std::string HeaderContents;
  raw_string_ostream HeaderBuffer(HeaderContents);
  llvm::Error Error =
      writeCHeader(*MainUnit.Interface, HeaderBuffer, ExportHeaderName);
  if (Error) {
    reportError() << toString(std::move(Error)) << '\n';
    return 1;
  }
  HeaderBuffer.flush();
  std::error_code Ec;
  raw_fd_ostream HeaderStream(HeaderPath, Ec, sys::fs::OF_None);
  if (Ec) {
    reportError() << "cannot write header '" << HeaderPath << "'\n";
    return 1;
  }
  HeaderStream << HeaderContents;
  return 0;
}

int writeProgramInterface(const Options &Options, const ModuleUnit &MainUnit,
                          StringRef ModulePath, StringRef InterfaceDataLayout) {
  if (Options.EmitInterfacePath.empty())
    return 0;
  std::error_code Ec;
  raw_fd_ostream InterfaceStream(Options.EmitInterfacePath, Ec,
                                 sys::fs::OF_None);
  if (Ec) {
    reportError() << "cannot write interface '" << Options.EmitInterfacePath
                  << "'\n";
    return 1;
  }
  std::string InterfaceTarget = Options.Target;
  if (InterfaceTarget.empty())
    InterfaceTarget = sys::getDefaultTargetTriple();
  semir::writeInterface(*MainUnit.Interface, ModulePath, InterfaceTarget,
                        InterfaceDataLayout, MainUnit.Interface->Configuration,
                        InterfaceStream);
  return 0;
}

/// Returns true when a linker option is already present in the raw arguments.
static bool hasLinkerOption(ArrayRef<std::string> LinkArgs, StringRef Option) {
  for (StringRef Argument : LinkArgs) {
    std::string Lower = Argument.lower();
    if (StringRef(Lower).contains(Option))
      return true;
  }
  return false;
}

/// Derives the Windows subsystem and entry point from the symbols the modules
/// define, so a program with wWinMain gets a GUI subsystem and the matching C
/// runtime entry without extra flags.
static void
applyWindowsEntryDefaults(const Options &Options,
                          ArrayRef<std::unique_ptr<ModuleUnit>> Units,
                          codegen::LinkSettings &Settings) {
  if (Settings.Shared || Options.Freestanding)
    return;
  llvm::Triple Triple(Settings.Triple.empty() ? sys::getDefaultTargetTriple()
                                              : Settings.Triple);
  if (!Triple.isOSWindows())
    return;
  bool HasWWinMain = false;
  bool HasWinMain = false;
  bool HasMain = false;
  for (const std::unique_ptr<ModuleUnit> &Unit : Units) {
    if (!Unit || !Unit->LLVM)
      continue;
    for (const llvm::Function &Function : *Unit->LLVM) {
      if (Function.isDeclaration())
        continue;
      StringRef Name = Function.getName();
      if (Name == "wWinMain")
        HasWWinMain = true;
      else if (Name == "WinMain")
        HasWinMain = true;
      else if (Name == "main")
        HasMain = true;
    }
  }
  bool ExplicitSubsystem = !Settings.Subsystem.empty() ||
                           hasLinkerOption(Options.LinkArgs, "/subsystem");
  if (!ExplicitSubsystem && (HasWWinMain || HasWinMain))
    Settings.Subsystem = "windows";
  if (hasLinkerOption(Options.LinkArgs, "/entry"))
    return;
  if (Settings.Subsystem == "windows") {
    if (HasWWinMain)
      Settings.EntryPoint = "wWinMainCRTStartup";
    else if (HasWinMain)
      Settings.EntryPoint = "WinMainCRTStartup";
    else if (HasMain)
      Settings.EntryPoint = "mainCRTStartup";
  } else if (Settings.Subsystem == "console") {
    if (HasWWinMain)
      Settings.EntryPoint = "wWinMainCRTStartup";
    else if (HasWinMain && !HasMain)
      Settings.EntryPoint = "WinMainCRTStartup";
  }
}

int linkProgram(const Options &Options,
                ArrayRef<std::unique_ptr<ModuleUnit>> Units, StringRef Output) {
  // Executable: emit one object per module and let clang link them.
  bool Lto =
      !Options.LTO.empty() && Options.LTO != "false" && Options.LTO != "none";
  unsigned CodegenUnits = 1;
  if (!Options.CodegenUnits.empty())
    StringRef(Options.CodegenUnits).getAsInteger(10, CodegenUnits);
  if (CodegenUnits == 0)
    CodegenUnits = 1;
  if (Lto || Options.SplitDwarf)
    CodegenUnits = 1;

  // Link-style builds compile each module separately, so clang would name each
  // record after a temporary object. Collect the per-module records and merge
  // them into the record file the user asked for.
  bool SaveRecord = Options.SaveOptimizationRecord && !Lto;
  remarks::Format RecordFormat = remarks::Format::YAML;
  if (SaveRecord) {
    auto FormatOrErr = parseRemarkFormat(Options);
    if (!FormatOrErr) {
      reportError() << toString(FormatOrErr.takeError()) << '\n';
      return 1;
    }
    RecordFormat = *FormatOrErr;
  }
  std::string RecordPath;
  if (SaveRecord)
    RecordPath = Options.OptimizationRecordFile.empty()
                     ? defaultRecordPath(Output, RecordFormat)
                     : Options.OptimizationRecordFile;
  SmallVector<std::string, 0> RecordPaths;

  // Every unit emits with the same options; only the split-DWARF output and
  // the optimization record are per-unit.
  codegen::EmissionSettings UnitSettings = makeEmissionSettings(Options);
  applyOutputKind(UnitSettings, Options,
                  Lto ? codegen::OutputKind::Bitcode
                      : codegen::OutputKind::Object);
  SmallVector<std::string, 0> Objects;
  SmallVector<std::string, 0> TemporaryObjects;
  // Archives keep deterministic member names, so their temporary objects use
  // names derived from the module path instead of random file names.
  SmallString<256> ArchiveDirectory;
  if (Options.StaticLib && !Units.empty()) {
    if (std::error_code Error =
            sys::fs::createUniqueDirectory("pllvm-static", ArchiveDirectory)) {
      reportError() << "cannot create temporary directory: " << Error.message()
                    << '\n';
      return 1;
    }
  }
  for (const auto &UnitPtr : Units) {
    ModuleUnit &Unit = *UnitPtr;
    if (!Unit.ObjectPath.empty()) {
      Objects.push_back(Unit.ObjectPath);
      continue;
    }
    if (!Unit.LLVM)
      continue;
    unsigned PartitionIndex = 0;
    auto WritePartition = [&](llvm::Module &Partition) -> llvm::Error {
      SmallString<256> ObjectPath;
      if (!ArchiveDirectory.empty()) {
        ObjectPath = ArchiveDirectory;
        std::string FileName =
            archiveMemberStem(Unit.ModulePath, PartitionIndex++);
        FileName += Lto ? ".bc" : ".o";
        sys::path::append(ObjectPath, FileName);
      } else if (std::error_code Error = sys::fs::createTemporaryFile(
                     "pllvm", Lto ? "bc" : "o", ObjectPath)) {
        return createStringError(Error, "cannot create temporary output file");
      }
      codegen::EmissionSettings Settings = UnitSettings;
      if (Settings.SplitDwarf) {
        SmallString<256> DwoPath(Output);
        sys::path::remove_filename(DwoPath);
        sys::path::append(DwoPath, Unit.SplitDwarfName);
        Settings.SplitDwarfOutput = DwoPath.str().str();
      }
      if (SaveRecord) {
        SmallString<128> RecordTemp;
        if (std::error_code Error = sys::fs::createTemporaryFile(
                "pllvm-remark",
                RecordFormat == remarks::Format::Bitstream ? "bitstream"
                                                           : "yaml",
                RecordTemp))
          return createStringError(
              Error, "cannot create temporary optimization record");
        Settings.OptimizationRecordFile = RecordTemp.str().str();
      }
      if (llvm::Error Error =
              codegen::writeModule(Partition, ObjectPath, Settings)) {
        if (SaveRecord)
          sys::fs::remove(Settings.OptimizationRecordFile);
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
      reportError() << toString(std::move(Error)) << '\n';
      return 1;
    }
  }
  auto RemoveTemporaryObjects = [&]() {
    for (const std::string &Object : TemporaryObjects)
      sys::fs::remove(Object);
    if (!ArchiveDirectory.empty())
      sys::fs::remove(ArchiveDirectory);
  };

  llvm::Error RecordError = llvm::Error::success();
  if (SaveRecord) {
    remarks::RemarkLinker Linker;
    for (const std::string &Path : RecordPaths) {
      auto BufferOrErr = MemoryBuffer::getFile(Path);
      if (!BufferOrErr) {
        RecordError = createStringError(BufferOrErr.getError(),
                                        "cannot read optimization record '%s'",
                                        Path.c_str());
        break;
      }
      StringRef Buffer = (*BufferOrErr)->getBuffer();
      if (Buffer.empty())
        continue;
      if (llvm::Error Error = Linker.link(Buffer)) {
        RecordError = std::move(Error);
        break;
      }
    }
    if (!RecordError) {
      std::error_code Error;
      raw_fd_ostream Stream(RecordPath, Error, sys::fs::OF_None);
      if (Error)
        RecordError = createStringError(
            Error, "cannot write optimization record '%s'", RecordPath.c_str());
      else
        RecordError = Linker.serialize(Stream, RecordFormat);
    }
    for (const std::string &Path : RecordPaths)
      sys::fs::remove(Path);
  }
  if (RecordError) {
    RemoveTemporaryObjects();
    reportError() << toString(std::move(RecordError)) << '\n';
    return 1;
  }

  if (Options.StaticLib) {
    SmallVector<std::string, 0> ArchiveObjects(Objects.begin(), Objects.end());
    ArchiveObjects.append(Options.LinkObjects.begin(),
                          Options.LinkObjects.end());
    llvm::Error ArchiveError =
        codegen::writeStaticArchive(ArchiveObjects, Output, Options.Target);
    RemoveTemporaryObjects();
    if (ArchiveError) {
      reportError() << toString(std::move(ArchiveError)) << '\n';
      return 1;
    }
    return 0;
  }

  codegen::LinkSettings LinkSettings = makeLinkSettings(Options);
  applyWindowsEntryDefaults(Options, Units, LinkSettings);
  llvm::Error LinkError =
      codegen::linkExecutable(Objects, Output, LinkSettings);
  RemoveTemporaryObjects();
  if (LinkError) {
    reportError() << toString(std::move(LinkError)) << '\n';
    return 1;
  }
  return 0;
}

} // namespace pllvm::driver
