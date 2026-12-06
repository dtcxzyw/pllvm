// SPDX-License-Identifier: Apache-2.0
#include "DriverInternal.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>
#include <string>
#include <vector>

namespace pllvm::driver {

codegen::TargetSettings makeTargetSettings(const Options &Options) {
  codegen::TargetSettings Settings;
  Settings.Triple = Options.Target;
  Settings.CPU = Options.TargetCPU;
  Settings.Features = Options.TargetFeatures;
  Settings.TuneCPU = Options.TuneCPU;
  Settings.DebugCompression = Options.DebugCompression;
  Settings.DeploymentTarget = Options.DeploymentTarget;
  return Settings;
}

bool debugUsesCodeView(const Options &Options) {
  if ((!Options.DebugInfo && !Options.DebugLineTablesOnly) ||
      !Options.DwarfVersion.empty())
    return false;
  llvm::Triple Triple(Options.Target.empty()
                          ? llvm::sys::getDefaultTargetTriple()
                          : Options.Target);
  return Triple.isOSWindows();
}

static std::string expandTargetFeatures(llvm::StringRef TripleName,
                                        llvm::StringRef Cpu,
                                        llvm::StringRef Features) {
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  Features.split(Parts, ',');
  std::vector<std::string> ExplicitFeatures;
  std::vector<std::string> FeatureVector;
  for (llvm::StringRef Part : Parts) {
    Part = Part.trim();
    if (Part.empty())
      continue;
    std::string Text = Part.str();
    ExplicitFeatures.push_back(Text);
    FeatureVector.push_back(Text);
  }
  clang::DiagnosticOptions DiagnosticOptions;
  clang::DiagnosticsEngine Diagnostics(new clang::DiagnosticIDs(),
                                       DiagnosticOptions,
                                       new clang::IgnoringDiagConsumer());
  clang::TargetOptions TargetOptions;
  TargetOptions.Triple = TripleName.str();
  TargetOptions.CPU = Cpu.str();
  TargetOptions.Features = FeatureVector;
  std::unique_ptr<clang::TargetInfo> Target(
      clang::TargetInfo::CreateTargetInfo(Diagnostics, TargetOptions));
  if (!Target)
    return Features.str();
  llvm::StringMap<bool> FeatureMap;
  Target->initFeatureMap(FeatureMap, Diagnostics, Cpu, FeatureVector);
  std::string Expanded;
  for (const auto &Entry : FeatureMap) {
    if (!Entry.second)
      continue;
    if (!Expanded.empty())
      Expanded += ",";
    Expanded += "+";
    Expanded += Entry.first().str();
  }
  for (const std::string &Feature : ExplicitFeatures) {
    llvm::SmallVector<llvm::StringRef, 32> ExpandedParts;
    llvm::StringRef(Expanded).split(ExpandedParts, ',');
    if (!llvm::is_contained(ExpandedParts, Feature)) {
      if (!Expanded.empty())
        Expanded += ",";
      Expanded += Feature;
    }
  }
  return Expanded;
}

TargetConfiguration::TargetConfiguration(const pllvm::Options &Options)
    : Options(Options) {}

llvm::StringRef TargetConfiguration::triple() const {
  if (!TargetTripleReady) {
    TargetTripleCache = Options.Target;
    if (TargetTripleCache.empty())
      TargetTripleCache = llvm::sys::getDefaultTargetTriple();
    TargetTripleReady = true;
  }
  return TargetTripleCache;
}

llvm::StringRef TargetConfiguration::expandedFeatures() const {
  if (!ExpandedFeaturesReady) {
    ExpandedFeaturesCache = expandTargetFeatures(triple(), Options.TargetCPU,
                                                 Options.TargetFeatures);
    ExpandedFeaturesReady = true;
  }
  return ExpandedFeaturesCache;
}

const Config &TargetConfiguration::moduleConfig() const {
  if (!ModuleConfigReady) {
    Config Configuration;
    Configuration.setTarget(triple());
    Configuration.setTargetCPU(Options.TargetCPU);
    Configuration.setTargetFeatures(expandedFeatures());
    llvm::Triple ParsedTriple(triple());
    if (Options.Freestanding)
      Configuration.define("freestanding");
    else if (ParsedTriple.getOS() != llvm::Triple::UnknownOS)
      Configuration.define("hosted");
    for (const std::string &Definition : Options.CFG) {
      size_t Equals = Definition.find('=');
      if (Equals == std::string::npos) {
        Configuration.define(Definition);
        continue;
      }
      llvm::StringRef Name = llvm::StringRef(Definition).take_front(Equals);
      llvm::StringRef Value =
          llvm::StringRef(Definition).drop_front(Equals + 1);
      if (Name == "feature")
        Configuration.defineFeature(Value);
      else
        Configuration.define(Name, Value);
    }
    ModuleConfigCache = std::move(Configuration);
    ModuleConfigReady = true;
  }
  return *ModuleConfigCache;
}

unsigned TargetConfiguration::dwarfVersion() const {
  if (!DwarfVersionReady) {
    if (!Options.DwarfVersion.empty()) {
      unsigned Version = 4;
      llvm::StringRef(Options.DwarfVersion).getAsInteger(10, Version);
      DwarfVersionCache = Version;
    }
    DwarfVersionReady = true;
  }
  return DwarfVersionCache;
}

uint16_t TargetConfiguration::defaultFastMathFlags() const {
  if (!DefaultFastMathFlagsReady) {
    uint16_t Flags = 0;
    llvm::SmallVector<llvm::StringRef, 8> Parts;
    llvm::StringRef(Options.DefaultFastMath).split(Parts, ',');
    for (llvm::StringRef Part : Parts) {
      Part = Part.trim();
      if (Part == "fast")
        Flags |= 0x7f;
      else if (Part == "nnan")
        Flags |= 1 << 1;
      else if (Part == "ninf")
        Flags |= 1 << 2;
      else if (Part == "nsz")
        Flags |= 1 << 3;
      else if (Part == "arcp")
        Flags |= 1 << 4;
      else if (Part == "contract")
        Flags |= 1 << 5;
      else if (Part == "afn")
        Flags |= 1 << 6;
      else if (Part == "reassoc")
        Flags |= 1;
    }
    DefaultFastMathFlagsCache = Flags;
    DefaultFastMathFlagsReady = true;
  }
  return DefaultFastMathFlagsCache;
}

llvm::Expected<std::string> TargetConfiguration::dataLayout() const {
  codegen::initializeTargets();
  auto MachineOrErr = codegen::createTargetMachine(
      makeTargetSettings(Options),
      codegen::parseOptimizationLevel(Options.OptLevel));
  if (!MachineOrErr)
    return MachineOrErr.takeError();
  return (*MachineOrErr)->createDataLayout().getStringRepresentation();
}

} // namespace pllvm::driver
