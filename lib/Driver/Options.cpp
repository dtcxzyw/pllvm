// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Options.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Option/OptTable.h"
#include "llvm/Option/Option.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/Regex.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

using namespace llvm;

namespace pllvm {

namespace {

using namespace llvm::opt;

enum OptionID : unsigned {
  OPT_INVALID = 0,
#define OPTION(PREFIX, NAME, ID, KIND, GROUP, ALIAS, ALIASARGS, FLAGS, VIS,    \
               ...)                                                            \
  OPT_##ID,
#include "Options.inc"
#undef OPTION
  OPT_LAST
};

#if LLVM_VERSION_MAJOR >= 24
#define OPTTABLE_CODE
#include "Options.inc"
#undef OPTTABLE_CODE

class PlLvmOptTable : public opt::OptTable {
public:
  explicit PlLvmOptTable(const Tables &Tables) : OptTable(Tables) {}
};
#else
#define OPTTABLE_STR_TABLE_CODE
#define OPTTABLE_PREFIXES_TABLE_CODE
#define OPTTABLE_SUBCOMMAND_IDS_TABLE_CODE
#define OPTTABLE_PREFIXES_UNION_CODE
#define OPTTABLE_SUBCOMMANDS_CODE
#include "Options.inc"
#undef OPTTABLE_STR_TABLE_CODE
#undef OPTTABLE_PREFIXES_TABLE_CODE
#undef OPTTABLE_SUBCOMMAND_IDS_TABLE_CODE
#undef OPTTABLE_PREFIXES_UNION_CODE
#undef OPTTABLE_SUBCOMMANDS_CODE

#define OPTION(PREFIX, NAME, ID, KIND, GROUP, ALIAS, ALIASARGS, FLAGS, VIS,    \
               PARAM, HELPTEXT, HELPTEXTSFORVARIANTS, METAVAR, VALUES,         \
               SUBCOMMANDS)                                                    \
  {PREFIX,                                                                     \
   NAME,                                                                       \
   HELPTEXT,                                                                   \
   HELPTEXTSFORVARIANTS,                                                       \
   METAVAR,                                                                    \
   OPT_##ID,                                                                   \
   opt::Option::KIND##Class,                                                   \
   PARAM,                                                                      \
   FLAGS,                                                                      \
   VIS,                                                                        \
   OPT_##GROUP,                                                                \
   OPT_##ALIAS,                                                                \
   ALIASARGS,                                                                  \
   VALUES,                                                                     \
   SUBCOMMANDS},
static constexpr opt::OptTable::Info OptionInfoTable[] = {
#include "Options.inc"
};
#undef OPTION

// The generated array is empty for the current table. Keep the zero length
// from selecting ArrayRef's pointer-range overload.
constexpr size_t NumOptionSubCommands =
    sizeof(OptionSubCommands) / sizeof(OptionSubCommands[0]);

class PlLvmOptTable : public opt::GenericOptTable {
public:
  PlLvmOptTable()
      : GenericOptTable(
            OptionStrTable, OptionPrefixesTable, OptionInfoTable,
            /*IgnoreCase=*/false,
            ArrayRef<opt::OptTable::SubCommand>(
                OptionSubCommands, static_cast<size_t>(NumOptionSubCommands)),
            OptionSubCommandIDsTable) {
    buildPrefixChars();
  }
};
#endif

} // namespace

static const opt::OptTable &getOptionTable() {
#if LLVM_VERSION_MAJOR >= 24
  static PlLvmOptTable Table(optionTables());
#else
  static PlLvmOptTable Table;
#endif
  return Table;
}

static StringRef getValue(const opt::InputArgList &Args, opt::OptSpecifier Id) {
  if (const opt::Arg *Arg = Args.getLastArg(Id))
    return Arg->getValue();
  return {};
}

static std::string getFlagValue(const opt::InputArgList &Args,
                                opt::OptSpecifier Id) {
  std::string Value = getValue(Args, Id).str();
  if (!Value.empty() && Value.front() == '=')
    Value.erase(0, 1);
  return Value;
}

static bool hasArg(const opt::InputArgList &Args, opt::OptSpecifier Id) {
  return Args.hasArg(Id);
}

Expected<Options> Options::parse(ArrayRef<const char *> Args) {
  const opt::OptTable &Table = getOptionTable();
  SmallVector<const char *, 32> Normalized;
  Normalized.reserve(Args.size());
  bool InProgramArgs = false;
  for (size_t I = 0; I != Args.size(); ++I) {
    // Everything after the first `--` is a program argument, including any
    // later `--` tokens that belong to the guest command line.
    StringRef Arg = Args[I];
    if (InProgramArgs)
      continue;
    if (Arg == "--") {
      InProgramArgs = true;
      continue;
    }
    // clang spells bare `-gz` as zlib compression. Keep the separate form when
    // the next argument is a compression kind so `-gz zlib` does not leave the
    // value behind as an input file.
    if (Arg == "-gz") {
      StringRef Next =
          I + 1 == Args.size() ? StringRef() : StringRef(Args[I + 1]);
      if (Next == "zlib" || Next == "zstd" || Next == "none")
        Normalized.push_back(Args[I]);
      else
        Normalized.push_back("-gz=zlib");
      continue;
    }
    Normalized.push_back(Args[I]);
  }
  unsigned MissingIndex = 0;
  unsigned MissingCount = 0;
  opt::InputArgList Parsed =
      Table.ParseArgs(Normalized, MissingIndex, MissingCount);
  if (MissingCount) {
    return createStringError(inconvertibleErrorCode(),
                             "missing argument for option '%s'",
                             Normalized[MissingIndex]);
  }

  for (const opt::Arg *Arg : Parsed) {
    if (Arg->getOption().getID() == OPT_UNKNOWN) {
      return createStringError(inconvertibleErrorCode(),
                               "unknown argument '%s'",
                               Arg->getSpelling().str().c_str());
    }
  }

  Options Options;
  Options.Help = hasArg(Parsed, OPT_help);
  Options.HelpHidden = hasArg(Parsed, OPT_help_hidden);
  Options.Version = hasArg(Parsed, OPT_version);
  Options.Compile = hasArg(Parsed, OPT_compile);
  Options.Demangle = hasArg(Parsed, OPT_demangle);
  Options.EmitLLVM = hasArg(Parsed, OPT_emit_llvm);
  Options.EmitLLVMText = hasArg(Parsed, OPT_emit_llvm_text);
  Options.KeepIR = hasArg(Parsed, OPT_keep_ir);
  Options.EmitIROnErrorPath = getValue(Parsed, OPT_emit_ir_on_error).str();
  Options.DumpParseTree = hasArg(Parsed, OPT_dump_parse_tree);
  Options.DumpSemIR = hasArg(Parsed, OPT_dump_semir);
  Options.EmitAsm = hasArg(Parsed, OPT_emit_asm) || hasArg(Parsed, OPT_S);
  Options.EmitObj = hasArg(Parsed, OPT_emit_obj) || hasArg(Parsed, OPT_c);
  Options.Shared = hasArg(Parsed, OPT_shared);
  Options.StaticLib = hasArg(Parsed, OPT_static_lib);
  Options.Check = hasArg(Parsed, OPT_check);
  Options.Test = hasArg(Parsed, OPT_test);
  Options.Ubi = hasArg(Parsed, OPT_ubi);
  Options.UbiDeterministic = hasArg(Parsed, OPT_ubi_deterministic);
  if (StringRef Value = getValue(Parsed, OPT_ubi_max_mem);
      !Value.empty() && Value.getAsInteger(10, Options.UbiMaxMem)) {
    return createStringError(inconvertibleErrorCode(),
                             "invalid --ubi-max-mem value '%s'",
                             Value.str().c_str());
  }
  if (StringRef Value = getValue(Parsed, OPT_ubi_max_steps);
      !Value.empty() && Value.getAsInteger(10, Options.UbiMaxSteps)) {
    return createStringError(inconvertibleErrorCode(),
                             "invalid --ubi-max-steps value '%s'",
                             Value.str().c_str());
  }
  if (StringRef Value = getValue(Parsed, OPT_ubi_max_stack_depth);
      !Value.empty() && Value.getAsInteger(10, Options.UbiMaxStackDepth)) {
    return createStringError(inconvertibleErrorCode(),
                             "invalid --ubi-max-stack-depth value '%s'",
                             Value.str().c_str());
  }
  if (StringRef Value = getValue(Parsed, OPT_ubi_seed);
      !Value.empty() && Value.getAsInteger(10, Options.UbiSeed)) {
    return createStringError(inconvertibleErrorCode(),
                             "invalid --ubi-seed value '%s'",
                             Value.str().c_str());
  }
  Options.UbiArgv0 = getValue(Parsed, OPT_ubi_argv0).str();
  Options.UbiEntry = getValue(Parsed, OPT_ubi_entry).str();
  if (Options.UbiEntry.empty())
    Options.UbiEntry = "main";
  Options.DebugInfo = hasArg(Parsed, OPT_g) || hasArg(Parsed, OPT_gdwarf_4) ||
                      hasArg(Parsed, OPT_gdwarf_5) || hasArg(Parsed, OPT_gz) ||
                      hasArg(Parsed, OPT_gsplit_dwarf) ||
                      hasArg(Parsed, OPT_gpubnames) ||
                      hasArg(Parsed, OPT_gcodeview);
  Options.DebugLineTablesOnly =
      hasArg(Parsed, OPT_gline_tables_only) || hasArg(Parsed, OPT_gmlt);
  Options.SplitDwarfKind = getFlagValue(Parsed, OPT_split_dwarf_kind);
  if (!Options.SplitDwarfKind.empty() && Options.SplitDwarfKind != "packed" &&
      Options.SplitDwarfKind != "unpacked") {
    return createStringError(inconvertibleErrorCode(),
                             "unknown split debug info kind '%s'",
                             Options.SplitDwarfKind.c_str());
  }
  Options.SplitDwarf = hasArg(Parsed, OPT_split_dwarf) ||
                       hasArg(Parsed, OPT_gsplit_dwarf) ||
                       Options.SplitDwarfKind == "unpacked";
  if (Options.SplitDwarfKind.empty() && Options.SplitDwarf)
    Options.SplitDwarfKind = "unpacked";
  if (Options.SplitDwarfKind == "packed")
    Options.DebugInfo = true;
  Options.DebugPubnames = hasArg(Parsed, OPT_gpubnames);
  Options.DebugCodeView = hasArg(Parsed, OPT_gcodeview);
  Options.DebugCompression = getFlagValue(Parsed, OPT_gz);
  Options.DebugCompilationDir =
      getFlagValue(Parsed, OPT_fdebug_compilation_dir);
  Options.DefaultNounwind = hasArg(Parsed, OPT_default_nounwind);
  Options.DefaultNoundef = hasArg(Parsed, OPT_default_noundef);
  StringRef TemplateDepth = getValue(Parsed, OPT_template_depth);
  if (!TemplateDepth.empty() &&
      (TemplateDepth.getAsInteger(10, Options.TemplateDepth) ||
       Options.TemplateDepth == 0)) {
    return createStringError(
        inconvertibleErrorCode(),
        "invalid template depth '%s'; expected a positive integer",
        TemplateDepth.str().c_str());
  }
  Options.PgoGenerate = hasArg(Parsed, OPT_pgo_generate);
  Options.PgoContextSensitive =
      hasArg(Parsed, OPT_pgo_context_sensitive) || hasArg(Parsed, OPT_pgo_cs);
  Options.Verbose = hasArg(Parsed, OPT_v);
  if (const opt::Arg *WarnArg = Parsed.getLastArg(OPT_Wextra, OPT_Wno_extra))
    Options.WarnExtra = WarnArg->getOption().matches(OPT_Wextra);
  if (const opt::Arg *ColorArg = Parsed.getLastArg(OPT_color)) {
    StringRef Value = ColorArg->getValue();
    if (!Value.empty() && Value.front() == '=')
      Value = Value.drop_front();
    if (Value == "auto")
      Options.Color = ColorMode::Auto;
    else if (Value == "always")
      Options.Color = ColorMode::Always;
    else if (Value == "never")
      Options.Color = ColorMode::Never;
    else
      return createStringError(
          inconvertibleErrorCode(),
          "invalid color mode '%s'; expected auto, always, or never",
          Value.str().c_str());
  }
  Options.ErrorFormat = getFlagValue(Parsed, OPT_error_format);
  if (Options.ErrorFormat.empty())
    Options.ErrorFormat = "human";
  else if (Options.ErrorFormat != "human" && Options.ErrorFormat != "json")
    return createStringError(
        inconvertibleErrorCode(),
        "invalid error format '%s'; expected human or json",
        Options.ErrorFormat.c_str());

  Options.Output = getValue(Parsed, OPT_o).str();
  Options.Target = getFlagValue(Parsed, OPT_target);
  Options.TargetCPU = getValue(Parsed, OPT_target_cpu).str();
  Options.TargetFeatures = getValue(Parsed, OPT_target_features).str();
  Options.TuneCPU = getValue(Parsed, OPT_tune_cpu).str();
  Options.ModulePath = getValue(Parsed, OPT_module_path).str();
  Options.OptLevel = getValue(Parsed, OPT_opt_level).str();
  Options.CodegenUnits = getValue(Parsed, OPT_codegen_units).str();
  Options.LTO = getValue(Parsed, OPT_lto).str();
  Options.Strip = getValue(Parsed, OPT_strip).str();
  Options.DwarfVersion = getValue(Parsed, OPT_dwarf_version).str();
  if (Options.DwarfVersion.empty() && hasArg(Parsed, OPT_gdwarf_4))
    Options.DwarfVersion = "4";
  if (Options.DwarfVersion.empty() && hasArg(Parsed, OPT_gdwarf_5))
    Options.DwarfVersion = "5";
  Options.DefaultFastMath = getFlagValue(Parsed, OPT_default_fast_math);
  Options.PgoUse = getFlagValue(Parsed, OPT_pgo_use);
  Options.PgoSample = getFlagValue(Parsed, OPT_pgo_sample);
  if (Options.PgoSample.empty())
    Options.PgoSample = getFlagValue(Parsed, OPT_pgo_sample_use);
  Options.PgoKind = getFlagValue(Parsed, OPT_pgo_kind);
  Options.Subsystem = getValue(Parsed, OPT_subsystem).str();
  Options.DeploymentTarget = getValue(Parsed, OPT_deployment_target).str();
  if (!Options.Subsystem.empty() && Options.Subsystem != "console" &&
      Options.Subsystem != "windows")
    return createStringError(
        inconvertibleErrorCode(),
        "invalid subsystem '%s'; expected console or windows",
        Options.Subsystem.c_str());
  if (!Options.PgoKind.empty()) {
    if (Options.PgoKind == "ir") {
      // `--pgo-kind=ir` selects IR profiles. Without an explicit use profile
      // or sample profile it retains the generate shorthand.
      if (Options.PgoUse.empty() && Options.PgoSample.empty())
        Options.PgoGenerate = true;
    } else if (Options.PgoKind == "cs") {
      Options.PgoContextSensitive = true;
      if (Options.PgoUse.empty() && Options.PgoSample.empty())
        Options.PgoGenerate = true;
    } else if (Options.PgoKind == "sample") {
      if (Options.PgoSample.empty())
        return createStringError(inconvertibleErrorCode(),
                                 "--pgo-kind=sample requires --pgo-sample-use");
    } else {
      return createStringError(inconvertibleErrorCode(),
                               "unknown PGO kind '%s'",
                               Options.PgoKind.c_str());
    }
  }
  Options.Iface = getValue(Parsed, OPT_iface).str();
  Options.Pgo = getValue(Parsed, OPT_pgo).str();
  Options.CStandard = getFlagValue(Parsed, OPT_std);
  Options.NoEmitHeader = hasArg(Parsed, OPT_no_emit_header);
  Options.Freestanding = hasArg(Parsed, OPT_freestanding);
  Options.EmitHeaderPath = getValue(Parsed, OPT_emit_header).str();
  Options.EmitHeaderDir = getValue(Parsed, OPT_emit_header_dir).str();
  Options.EmitInterfacePath = getValue(Parsed, OPT_emit_interface).str();
  Options.CacheDir = getValue(Parsed, OPT_cache_dir).str();
  Options.EmitHeaderFlag =
      !Options.EmitHeaderPath.empty() || !Options.EmitHeaderDir.empty();

  for (const opt::Arg *Arg : Parsed) {
    switch (Arg->getOption().getID()) {
    case OPT_INPUT:
      Options.Inputs.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_I:
      Options.SearchPaths.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_isystem:
      Options.SystemSearchPaths.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_cfg:
      Options.CFG.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_sanitize:
      Options.Sanitizers.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_dialect:
      Options.Dialect = StringRef(Arg->getValue()).str();
      break;
    case OPT_package:
      Options.Packages.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_module_root:
      Options.ModuleRoots.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_D:
    case OPT_c_define:
      Options.CDefines.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_c_include:
      Options.CIncludePaths.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_l:
      Options.LinkLibraries.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_link_object:
      Options.LinkObjects.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_L:
      Options.LinkSearchPaths.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_link_arg:
      Options.LinkArgs.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_rpath:
      Options.RPaths.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_path_remap:
    case OPT_ffile_prefix_map:
    case OPT_fdebug_prefix_map:
      Options.PathRemaps.push_back(StringRef(Arg->getValue()).str());
      break;
    case OPT_O:
      Options.OptLevel = StringRef(Arg->getValue()).str();
      break;
    case OPT_R:
      Options.RemarkGroups.push_back(Arg->getValue());
      break;
    case OPT_Rpass:
      Options.RpassRemarks.push_back(Arg->getValue());
      break;
    case OPT_Rpass_missed:
      Options.RpassMissedRemarks.push_back(Arg->getValue());
      break;
    case OPT_Rpass_analysis:
      Options.RpassAnalysisRemarks.push_back(Arg->getValue());
      break;
    case OPT_fsave_optimization_record_EQ:
      Options.OptimizationRecordFormatSet = true;
      Options.OptimizationRecordFormat = Arg->getValue();
      Options.SaveOptimizationRecord = true;
      break;
    case OPT_foptimization_record_file:
      Options.OptimizationRecordFile = Arg->getValue();
      Options.SaveOptimizationRecord = !StringRef(Arg->getValue()).empty();
      break;
    case OPT_foptimization_record_passes:
      Options.OptimizationRecordPasses = Arg->getValue();
      Options.SaveOptimizationRecord = true;
      break;
    // The save and hotness flags have negated forms, so they are handled in
    // command line order rather than through independent hasArg queries.
    case OPT_fsave_optimization_record:
      Options.SaveOptimizationRecord = true;
      break;
    case OPT_fno_save_optimization_record:
      Options.SaveOptimizationRecord = false;
      break;
    case OPT_fdiagnostics_show_hotness:
      Options.DiagnosticsShowHotness = true;
      break;
    case OPT_fno_diagnostics_show_hotness:
      Options.DiagnosticsShowHotness = false;
      break;

    default:
      break;
    }
  }

  // The compile subcommand only disables linking; it does not select an
  // output mode on its own, so it may be combined with -S or --emit-llvm.
  unsigned OutputModes = 0;
  OutputModes += !Options.EmitLLVM ? 0 : 1;
  OutputModes += !Options.EmitLLVMText ? 0 : 1;
  OutputModes += !Options.EmitAsm ? 0 : 1;
  OutputModes += !Options.EmitObj ? 0 : 1;
  if (OutputModes > 1)
    return createStringError(
        inconvertibleErrorCode(),
        "conflicting output modes: choose one of --emit-llvm, "
        "--emit-llvm-text, --emit-asm, or --emit-obj");
  if (Options.Shared && Options.StaticLib)
    return createStringError(
        inconvertibleErrorCode(),
        "--shared and --static-lib are mutually exclusive");
  if ((Options.Shared || Options.StaticLib) &&
      (OutputModes != 0 || Options.Check || Options.Compile))
    return createStringError(
        inconvertibleErrorCode(),
        "cannot combine --shared or --static-lib with an output mode, "
        "--check, or --compile");
  if (!Options.Subsystem.empty() &&
      (Options.Shared || Options.StaticLib || OutputModes != 0 ||
       Options.Check || Options.Compile))
    return createStringError(inconvertibleErrorCode(),
                             "--subsystem requires linking an executable");
  if (!Options.DeploymentTarget.empty()) {
    if (!all_of(Options.DeploymentTarget, [](char Character) {
          return isDigit(Character) || Character == '.';
        }))
      return createStringError(
          inconvertibleErrorCode(),
          "invalid deployment target '%s'; expected a numeric version",
          Options.DeploymentTarget.c_str());
    llvm::Triple Target(Options.Target.empty() ? sys::getDefaultTargetTriple()
                                               : Options.Target);
    if (!Target.isOSDarwin())
      return createStringError(
          inconvertibleErrorCode(),
          "--deployment-target is only supported for macOS targets");
  }
  if (!Options.RPaths.empty()) {
    llvm::Triple Target(Options.Target.empty() ? sys::getDefaultTargetTriple()
                                               : Options.Target);
    if (Target.isOSWindows())
      return createStringError(inconvertibleErrorCode(),
                               "--rpath is not supported for Windows targets");
  }
  if (Options.PgoGenerate &&
      (!Options.PgoUse.empty() || !Options.PgoSample.empty()))
    return createStringError(
        inconvertibleErrorCode(),
        "--pgo-generate cannot be combined with --pgo-use or --pgo-sample");
  if (!Options.PgoUse.empty() && !Options.PgoSample.empty())
    return createStringError(
        inconvertibleErrorCode(),
        "--pgo-use and --pgo-sample are mutually exclusive");
  if (!Options.Pgo.empty() && Options.Pgo != "merge" && Options.Pgo != "show") {
    return createStringError(inconvertibleErrorCode(),
                             "invalid pgo command '%s'; expected merge or show",
                             Options.Pgo.c_str());
  }
  if (!Options.OptLevel.empty() && Options.OptLevel != "0" &&
      Options.OptLevel != "1" && Options.OptLevel != "2" &&
      Options.OptLevel != "3" && Options.OptLevel != "s" &&
      Options.OptLevel != "z") {
    return createStringError(
        inconvertibleErrorCode(),
        "invalid optimization level '%s'; expected 0, 1, 2, 3, s, or z",
        Options.OptLevel.c_str());
  }
  if (!Options.LTO.empty() && Options.LTO != "full" && Options.LTO != "thin" &&
      Options.LTO != "false" && Options.LTO != "none") {
    return createStringError(
        inconvertibleErrorCode(),
        "invalid LTO mode '%s'; expected full, thin, false, or none",
        Options.LTO.c_str());
  }
  if (!Options.Strip.empty() && Options.Strip != "debug" &&
      Options.Strip != "all" && Options.Strip != "true" &&
      Options.Strip != "false" && Options.Strip != "none") {
    return createStringError(
        inconvertibleErrorCode(),
        "invalid strip mode '%s'; expected debug, all, true, false, or none",
        Options.Strip.c_str());
  }
  if (!Options.CodegenUnits.empty()) {
    unsigned Count = 0;
    if (StringRef(Options.CodegenUnits).getAsInteger(10, Count) || Count == 0)
      return createStringError(
          inconvertibleErrorCode(),
          "invalid codegen unit count '%s'; expected a positive integer",
          Options.CodegenUnits.c_str());
  }
  if (!Options.DwarfVersion.empty()) {
    unsigned Version = 0;
    if (StringRef(Options.DwarfVersion).getAsInteger(10, Version) ||
        Version < 2 || Version > 5)
      return createStringError(
          inconvertibleErrorCode(),
          "invalid DWARF version '%s'; expected 2, 3, 4, or 5",
          Options.DwarfVersion.c_str());
  }

  // The first `--` forwards arguments to a program run by the package tool.
  // Later `--` arguments belong to the guest and must be preserved.
  bool AfterDashDash = false;
  for (size_t I = 0; I != Args.size(); ++I) {
    if (!AfterDashDash) {
      if (StringRef(Args[I]) == "--")
        AfterDashDash = true;
      continue;
    }
    Options.RunArgs.push_back(Args[I]);
  }

  StringMap<StringRef> CfgValues;
  for (const std::string &Definition : Options.CFG) {
    StringRef Name(Definition);
    StringRef Value = "1";
    size_t Equals = Name.find('=');
    if (Equals != StringRef::npos) {
      Value = Name.drop_front(Equals + 1);
      Name = Name.take_front(Equals);
    }
    if (Name == "feature")
      continue;
    auto Inserted = CfgValues.try_emplace(Name, Value);
    if (!Inserted.second && Inserted.first->second != Value)
      return createStringError(inconvertibleErrorCode(), "duplicate --cfg '%s'",
                               Name.str().c_str());
  }
  // Testing is a configuration predicate, so `--test` behaves as if
  // `--cfg test` had been passed for both conditional compilation and the
  // configuration recorded in module caches.
  if (Options.Test && !is_contained(Options.CFG, "test"))
    Options.CFG.push_back("test");
  auto ValidatePattern = [](StringRef Pattern,
                            StringRef Option) -> llvm::Error {
    llvm::Regex Regex(Pattern);
    std::string Error;
    if (!Regex.isValid(Error))
      return createStringError(inconvertibleErrorCode(),
                               "invalid regular expression for %s: %s",
                               Option.str().c_str(), Error.c_str());
    return llvm::Error::success();
  };
  for (const std::string &Pattern : Options.RpassRemarks)
    if (llvm::Error Error = ValidatePattern(Pattern, "-Rpass="))
      return Error;
  for (const std::string &Pattern : Options.RpassMissedRemarks)
    if (llvm::Error Error = ValidatePattern(Pattern, "-Rpass-missed="))
      return Error;
  for (const std::string &Pattern : Options.RpassAnalysisRemarks)
    if (llvm::Error Error = ValidatePattern(Pattern, "-Rpass-analysis="))
      return Error;
  if (!Options.OptimizationRecordPasses.empty())
    if (llvm::Error Error = ValidatePattern(Options.OptimizationRecordPasses,
                                            "-foptimization-record-passes="))
      return Error;
  return Options;
}

void printOptionsHelp(raw_ostream &Os, bool ShowHidden) {
  const opt::OptTable &Table = getOptionTable();
  const char *Usage = "pllvm [options] <input>";
  Table.printHelp(Os, Usage, "pllvm", ShowHidden);
}

} // namespace pllvm
