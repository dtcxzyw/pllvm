// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Driver/Options.h"

#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Option/OptTable.h"
#include "llvm/Option/Option.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm {

namespace {

using namespace llvm::opt;

#define OPTTABLE_CODE
#include "Options.inc"
#undef OPTTABLE_CODE

enum OptionID : unsigned {
  OPT_INVALID = 0,
#define OPTION(PREFIX, NAME, ID, KIND, GROUP, ALIAS, ALIASARGS, FLAGS, VIS,    \
               ...)                                                            \
  OPT_##ID,
#include "Options.inc"
#undef OPTION
  OPT_LAST
};

class PlLvmOptTable : public llvm::opt::OptTable {
public:
  explicit PlLvmOptTable(const Tables &tables) : OptTable(tables) {}
};

const llvm::opt::OptTable &getOptionTable() {
  static PlLvmOptTable table(optionTables());
  return table;
}

llvm::StringRef getValue(const llvm::opt::InputArgList &args,
                         llvm::opt::OptSpecifier id) {
  if (const llvm::opt::Arg *arg = args.getLastArg(id))
    return arg->getValue();
  return {};
}

std::string getFlagValue(const llvm::opt::InputArgList &args,
                         llvm::opt::OptSpecifier id) {
  std::string value = getValue(args, id).str();
  if (!value.empty() && value.front() == '=')
    value.erase(0, 1);
  return value;
}

bool hasArg(const llvm::opt::InputArgList &args, llvm::opt::OptSpecifier id) {
  return args.hasArg(id);
}

} // namespace

llvm::Expected<Options> Options::parse(llvm::ArrayRef<const char *> args,
                                       llvm::StringRef programName) {
  const llvm::opt::OptTable &table = getOptionTable();
  llvm::SmallVector<const char *, 32> normalized;
  normalized.reserve(args.size());
  for (const char *arg : args) {
    // clang spells bare `-gz` as zlib compression; the option parser needs a
    // value for the joined form.
    if (llvm::StringRef(arg) == "-gz")
      normalized.push_back("-gz=zlib");
    else
      normalized.push_back(arg);
  }
  unsigned missingIndex = 0;
  unsigned missingCount = 0;
  llvm::opt::InputArgList parsed =
      table.ParseArgs(normalized, missingIndex, missingCount);
  if (missingCount) {
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(), "%s: missing argument for option '%s'",
        programName.str().c_str(), normalized[missingIndex]);
  }

  for (const llvm::opt::Arg *arg : parsed) {
    if (arg->getOption().getID() == OPT_UNKNOWN) {
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(), "%s: unknown argument '%s'",
          programName.str().c_str(), arg->getSpelling().str().c_str());
    }
  }

  Options options;
  options.Help = hasArg(parsed, OPT_help);
  options.HelpHidden = hasArg(parsed, OPT_help_hidden);
  options.Version = hasArg(parsed, OPT_version);
  options.Compile = hasArg(parsed, OPT_compile);
  options.Demangle = hasArg(parsed, OPT_demangle);
  options.EmitLLVM = hasArg(parsed, OPT_emit_llvm);
  options.EmitLLVMText = hasArg(parsed, OPT_emit_llvm_text);
  options.DumpParseTree = hasArg(parsed, OPT_dump_parse_tree);
  options.DumpSemIR = hasArg(parsed, OPT_dump_semir);
  options.EmitAsm = hasArg(parsed, OPT_emit_asm) || hasArg(parsed, OPT_S);
  options.EmitObj = hasArg(parsed, OPT_emit_obj) || hasArg(parsed, OPT_c);
  options.Check = hasArg(parsed, OPT_check);
  options.DebugInfo = hasArg(parsed, OPT_g) || hasArg(parsed, OPT_gdwarf_4) ||
                      hasArg(parsed, OPT_gdwarf_5) || hasArg(parsed, OPT_gz) ||
                      hasArg(parsed, OPT_gsplit_dwarf) ||
                      hasArg(parsed, OPT_gpubnames) ||
                      hasArg(parsed, OPT_gcodeview);
  options.DebugLineTablesOnly =
      hasArg(parsed, OPT_gline_tables_only) || hasArg(parsed, OPT_gmlt);
  options.SplitDwarfKind = getFlagValue(parsed, OPT_split_dwarf_kind);
  if (!options.SplitDwarfKind.empty() && options.SplitDwarfKind != "packed" &&
      options.SplitDwarfKind != "unpacked") {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown split debug info kind '%s'",
                                   options.SplitDwarfKind.c_str());
  }
  options.SplitDwarf = hasArg(parsed, OPT_split_dwarf) ||
                       hasArg(parsed, OPT_gsplit_dwarf) ||
                       options.SplitDwarfKind == "unpacked";
  if (options.SplitDwarfKind.empty() && options.SplitDwarf)
    options.SplitDwarfKind = "unpacked";
  if (options.SplitDwarfKind == "packed")
    options.DebugInfo = true;
  options.DebugPubnames = hasArg(parsed, OPT_gpubnames);
  options.DebugCodeView = hasArg(parsed, OPT_gcodeview);
  options.DebugCompression = getValue(parsed, OPT_gz).str();
  if (!options.DebugCompression.empty() &&
      options.DebugCompression.front() == '=')
    options.DebugCompression.erase(0, 1);
  options.DebugCompilationDir =
      getValue(parsed, OPT_fdebug_compilation_dir).str();
  options.DefaultNounwind = hasArg(parsed, OPT_default_nounwind);
  options.DefaultNoundef = hasArg(parsed, OPT_default_noundef);
  llvm::StringRef templateDepth = getValue(parsed, OPT_template_depth);
  if (!templateDepth.empty())
    templateDepth.getAsInteger(10, options.TemplateDepth);
  options.PgoGenerate = hasArg(parsed, OPT_pgo_generate);
  options.PgoContextSensitive =
      hasArg(parsed, OPT_pgo_context_sensitive) || hasArg(parsed, OPT_pgo_cs);
  options.Verbose = hasArg(parsed, OPT_v);
  options.Quiet = hasArg(parsed, OPT_quiet);
  options.Offline = hasArg(parsed, OPT_offline);
  options.Release = hasArg(parsed, OPT_release);
  options.Lib = hasArg(parsed, OPT_lib);
  options.Bin = hasArg(parsed, OPT_bin);
  options.Build = hasArg(parsed, OPT_build);
  options.Run = hasArg(parsed, OPT_run);
  options.Tree = hasArg(parsed, OPT_tree);
  options.Clean = hasArg(parsed, OPT_clean);
  options.Vendor = hasArg(parsed, OPT_vendor);
  options.Fetch = hasArg(parsed, OPT_fetch);
  options.Update = hasArg(parsed, OPT_update);

  options.Output = getValue(parsed, OPT_o).str();
  options.Target = getValue(parsed, OPT_target).str();
  options.TargetCPU = getValue(parsed, OPT_target_cpu).str();
  options.TargetFeatures = getValue(parsed, OPT_target_features).str();
  options.TuneCPU = getValue(parsed, OPT_tune_cpu).str();
  options.ModulePath = getValue(parsed, OPT_module_path).str();
  options.OptLevel = getValue(parsed, OPT_opt_level).str();
  options.CodegenUnits = getValue(parsed, OPT_codegen_units).str();
  options.LTO = getValue(parsed, OPT_lto).str();
  options.Strip = getValue(parsed, OPT_strip).str();
  options.DwarfVersion = getValue(parsed, OPT_dwarf_version).str();
  if (options.DwarfVersion.empty() && hasArg(parsed, OPT_gdwarf_4))
    options.DwarfVersion = "4";
  if (options.DwarfVersion.empty() && hasArg(parsed, OPT_gdwarf_5))
    options.DwarfVersion = "5";
  options.DefaultFastMath = getFlagValue(parsed, OPT_default_fast_math);
  options.PgoUse = getFlagValue(parsed, OPT_pgo_use);
  options.PgoSample = getFlagValue(parsed, OPT_pgo_sample);
  if (options.PgoSample.empty())
    options.PgoSample = getFlagValue(parsed, OPT_pgo_sample_use);
  options.PgoKind = getFlagValue(parsed, OPT_pgo_kind);
  if (!options.PgoKind.empty()) {
    if (options.PgoKind == "ir") {
      // `--pgo-kind=ir` selects IR profiles. Without an explicit use profile
      // or sample profile it retains the generate shorthand.
      if (options.PgoUse.empty() && options.PgoSample.empty())
        options.PgoGenerate = true;
    } else if (options.PgoKind == "cs") {
      options.PgoContextSensitive = true;
      if (options.PgoUse.empty() && options.PgoSample.empty())
        options.PgoGenerate = true;
    } else if (options.PgoKind == "sample") {
      if (options.PgoSample.empty())
        return llvm::createStringError(
            llvm::inconvertibleErrorCode(),
            "--pgo-kind=sample requires --pgo-sample-use");
    } else {
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unknown PGO kind '%s'",
                                     options.PgoKind.c_str());
    }
  }
  options.Iface = getValue(parsed, OPT_iface).str();
  options.Pgo = getValue(parsed, OPT_pgo).str();
  options.NewCommand = getValue(parsed, OPT_new_command).str();
  options.AddDependency = getValue(parsed, OPT_add).str();
  options.RemoveDependency = getValue(parsed, OPT_remove).str();
  options.CStandard = getFlagValue(parsed, OPT_std);
  options.NoEmitHeader = hasArg(parsed, OPT_no_emit_header);
  options.Freestanding = hasArg(parsed, OPT_freestanding);
  options.EmitHeaderPath = getValue(parsed, OPT_emit_header).str();
  options.EmitHeaderDir = getValue(parsed, OPT_emit_header_dir).str();
  options.EmitInterfacePath = getValue(parsed, OPT_emit_interface).str();
  options.CacheDir = getValue(parsed, OPT_cache_dir).str();
  options.EmitHeaderFlag =
      !options.EmitHeaderPath.empty() || !options.EmitHeaderDir.empty();

  for (const llvm::opt::Arg *arg : parsed) {
    switch (arg->getOption().getID()) {
    case OPT_INPUT:
      options.Inputs.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_I:
      options.SearchPaths.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_isystem:
      options.SystemSearchPaths.push_back(
          llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_cfg:
      options.CFG.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_sanitize:
      options.Sanitizers.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_dialect:
      options.Dialect = llvm::StringRef(arg->getValue()).str();
      break;
    case OPT_package:
      options.Packages.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_D:
    case OPT_c_define:
      options.CDefines.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_c_include:
      options.CIncludePaths.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_l:
      options.LinkLibraries.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_link_object:
      options.LinkObjects.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_L:
      options.LinkSearchPaths.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_path_remap:
    case OPT_ffile_prefix_map:
    case OPT_fdebug_prefix_map:
      options.PathRemaps.push_back(llvm::StringRef(arg->getValue()).str());
      break;
    case OPT_O:
      options.OptLevel = llvm::StringRef(arg->getValue()).str();
      break;
    default:
      break;
    }
  }

  unsigned outputModes = 0;
  outputModes += !options.EmitLLVM ? 0 : 1;
  outputModes += !options.EmitLLVMText ? 0 : 1;
  outputModes += !options.EmitAsm ? 0 : 1;
  outputModes += !(options.EmitObj || options.Compile) ? 0 : 1;
  if (outputModes > 1)
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "conflicting output modes: choose one of --emit-llvm, "
        "--emit-llvm-text, --emit-asm, or --emit-obj/--compile");
  if (options.PgoGenerate &&
      (!options.PgoUse.empty() || !options.PgoSample.empty()))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "--pgo-generate cannot be combined with --pgo-use or --pgo-sample");
  if (!options.PgoUse.empty() && !options.PgoSample.empty())
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "--pgo-use and --pgo-sample are mutually exclusive");

  // `--` forwards arguments to a program run by the package tool.
  bool afterDashDash = false;
  for (size_t i = 0; i != args.size(); ++i) {
    if (llvm::StringRef(args[i]) == "--") {
      afterDashDash = true;
      continue;
    }
    if (afterDashDash)
      options.RunArgs.push_back(args[i]);
  }

  llvm::StringMap<std::string> cfgValues;
  for (const std::string &definition : options.CFG) {
    llvm::StringRef name(definition);
    llvm::StringRef value = "1";
    size_t equals = name.find('=');
    if (equals != llvm::StringRef::npos) {
      value = name.drop_front(equals + 1);
      name = name.take_front(equals);
    }
    if (name == "feature")
      continue;
    auto inserted = cfgValues.try_emplace(name, value.str());
    if (!inserted.second && inserted.first->second != value)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "duplicate --cfg '%s'",
                                     name.str().c_str());
  }
  return options;
}

void printOptionsHelp(llvm::raw_ostream &os, bool showHidden) {
  const llvm::opt::OptTable &table = getOptionTable();
  const char *usage = "pllvm [options] <input>";
  table.printHelp(os, usage, "pllvm", showHidden);
}

} // namespace pllvm
