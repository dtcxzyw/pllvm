// SPDX-License-Identifier: Apache-2.0
#include "LoweringInternal.h"
#include "pllvm/Support/Diagnostics.h"
#include "llvm/ADT/APFloat.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

#include <memory>
#include <string>
#include <utility>

namespace pllvm::lowering {

llvm::GlobalValue::LinkageTypes toLLVMLinkage(semir::Linkage Linkage) {
  switch (Linkage) {
  case semir::Linkage::External:
    return llvm::GlobalValue::ExternalLinkage;
  case semir::Linkage::AvailableExternally:
    return llvm::GlobalValue::AvailableExternallyLinkage;
  case semir::Linkage::LinkOnceAny:
    return llvm::GlobalValue::LinkOnceAnyLinkage;
  case semir::Linkage::LinkOnceODR:
    return llvm::GlobalValue::LinkOnceODRLinkage;
  case semir::Linkage::WeakAny:
    return llvm::GlobalValue::WeakAnyLinkage;
  case semir::Linkage::WeakODR:
    return llvm::GlobalValue::WeakODRLinkage;
  case semir::Linkage::Appending:
    return llvm::GlobalValue::AppendingLinkage;
  case semir::Linkage::Internal:
    return llvm::GlobalValue::InternalLinkage;
  case semir::Linkage::Private:
    return llvm::GlobalValue::PrivateLinkage;
  case semir::Linkage::ExternalWeak:
    return llvm::GlobalValue::ExternalWeakLinkage;
  case semir::Linkage::Common:
    return llvm::GlobalValue::CommonLinkage;
  }
  return llvm::GlobalValue::ExternalLinkage;
}

const llvm::fltSemantics &getFloatSemantics(semir::FloatKind Kind) {
  switch (Kind) {
  case semir::FloatKind::Half:
    return llvm::APFloat::IEEEhalf();
  case semir::FloatKind::BFloat:
    return llvm::APFloat::BFloat();
  case semir::FloatKind::Float:
    return llvm::APFloat::IEEEsingle();
  case semir::FloatKind::Double:
    return llvm::APFloat::IEEEdouble();
  case semir::FloatKind::X86_FP80:
    return llvm::APFloat::x87DoubleExtended();
  case semir::FloatKind::FP128:
    return llvm::APFloat::IEEEquad();
  case semir::FloatKind::PPC_FP128:
    return llvm::APFloat::PPCDoubleDouble();
  }
  llvm_unreachable("unknown float kind");
}

llvm::GlobalValue::ThreadLocalMode toLLVMTLSModel(semir::TLSModel Model) {
  switch (Model) {
  case semir::TLSModel::GeneralDynamic:
    return llvm::GlobalValue::GeneralDynamicTLSModel;
  case semir::TLSModel::LocalDynamic:
    return llvm::GlobalValue::LocalDynamicTLSModel;
  case semir::TLSModel::InitialExec:
    return llvm::GlobalValue::InitialExecTLSModel;
  case semir::TLSModel::LocalExec:
    return llvm::GlobalValue::LocalExecTLSModel;
  }
  return llvm::GlobalValue::GeneralDynamicTLSModel;
}

llvm::GlobalValue::VisibilityTypes
toLLVMVisibility(semir::Visibility Visibility) {
  switch (Visibility) {
  case semir::Visibility::Default:
    return llvm::GlobalValue::DefaultVisibility;
  case semir::Visibility::Hidden:
    return llvm::GlobalValue::HiddenVisibility;
  case semir::Visibility::Protected:
    return llvm::GlobalValue::ProtectedVisibility;
  }
  return llvm::GlobalValue::DefaultVisibility;
}

static bool hasModuleFlag(llvm::Module &Module, llvm::StringRef Key) {
  llvm::NamedMDNode *Flags = Module.getModuleFlagsMetadata();
  if (!Flags)
    return false;
  for (llvm::MDNode *Flag : Flags->operands()) {
    if (Flag->getNumOperands() < 3)
      continue;
    auto *Name = llvm::dyn_cast_or_null<llvm::MDString>(Flag->getOperand(1));
    if (Name && Name->getString() == Key)
      return true;
  }
  return false;
}

void Lowering::setPendingError(llvm::Error Error) {
  if (!PendingError)
    PendingError = std::move(Error);
  else
    llvm::consumeError(std::move(Error));
}

void Lowering::lowerFunction(semir::FunctionId Id) {
  semir::Function &Function = Sem.Functions[Id.getRawEncoding()];
  llvm::Function *LlvmFn = Functions[Id.getRawEncoding()];
  if (!LlvmFn)
    return;
  LlvmFn->setLinkage(
      static_cast<llvm::GlobalValue::LinkageTypes>(Function.Link));
  LlvmFn->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Function.Vis));
  LlvmFn->setCallingConv(static_cast<llvm::CallingConv::ID>(Function.CC));
  LlvmFn->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
          Function.DLLStorage));
  LlvmFn->setDSOLocal(Function.DsoLocal ||
                      Function.Link == semir::Linkage::Internal ||
                      Function.Link == semir::Linkage::Private ||
                      Function.Vis != semir::Visibility::Default);
  LlvmFn->setUnnamedAddr(
      Function.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
      : Function.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
  for (const semir::MetadataAttachment &Attachment :
       Function.MetadataAttachments)
    if (auto *Metadata =
            llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
      LlvmFn->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);
  applyAttributes(Function, LlvmFn);
  if (Function.Section.isValid())
    LlvmFn->setSection(Sem.Names.get(Function.Section));
  if (Function.Partition.isValid())
    LlvmFn->setPartition(Sem.Names.get(Function.Partition));
  if (Function.GC.isValid())
    LlvmFn->setGC(Sem.Names.get(Function.GC).str());
  if (Function.PrefixData.isValid())
    LlvmFn->setPrefixData(getConstant(Function.PrefixData));
  if (Function.PrologueData.isValid())
    LlvmFn->setPrologueData(getConstant(Function.PrologueData));
  if (Function.PersonalityIsNull)
    LlvmFn->setPersonalityFn(
        llvm::ConstantPointerNull::get(llvm::PointerType::get(Context, 0)));
  else if (Function.Personality.isValid()) {
    llvm::StringRef Personality = Sem.Names.get(Function.Personality);
    for (size_t Index = 0; Index != Sem.Functions.size(); ++Index)
      if (Sem.Names.get(Sem.Functions[Index].Name) == Personality) {
        LlvmFn->setPersonalityFn(
            getFunction(semir::FunctionId(static_cast<uint32_t>(Index))));
        break;
      }
  }
  if (Function.TargetCpu.isValid() && !LlvmFn->hasFnAttribute("target-cpu"))
    LlvmFn->addFnAttr("target-cpu", Sem.Names.get(Function.TargetCpu));
  if (Function.TargetFeatures.isValid() &&
      !LlvmFn->hasFnAttribute("target-features"))
    LlvmFn->addFnAttr("target-features",
                      Sem.Names.get(Function.TargetFeatures));
  if (Function.TuneCpu.isValid() && !LlvmFn->hasFnAttribute("tune-cpu"))
    LlvmFn->addFnAttr("tune-cpu", Sem.Names.get(Function.TuneCpu));
  if (Function.Comdat.isValid()) {
    auto It = Comdats.find(Sem.Names.get(Function.Comdat));
    if (It != Comdats.end())
      LlvmFn->setComdat(It->second);
  }
  if (Function.IsDeclaration)
    return;

  llvm::DISubprogram *Subprogram = nullptr;
  if (DebugBuilder) {
    for (const semir::MetadataAttachment &Attachment :
         Function.MetadataAttachments) {
      if (Sem.Names.get(Attachment.Kind) != "dbg")
        continue;
      const semir::Metadata &Record = Sem.Metadata.get(Attachment.ID);
      if (Record.Kind != semir::MetadataKind::Debug)
        continue;
      const semir::DebugMetadata &Node =
          Sem.DebugMetadata.get(semir::DebugMetadataId(Record.Data0));
      if (Node.Kind == semir::DebugMetadataKind::Subprogram)
        Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
            getDebugNode(semir::DebugMetadataId(Record.Data0)));
    }
    if (Function.DebugSubprogram.isValid() && !Subprogram)
      Subprogram = llvm::dyn_cast_or_null<llvm::DISubprogram>(
          getDebugNode(Function.DebugSubprogram));
    bool ExplicitSubprogram = Function.DebugSubprogram.isValid();
    for (const semir::MetadataAttachment &Attachment :
         Function.MetadataAttachments)
      if (Sem.Names.get(Attachment.Kind) == "dbg")
        ExplicitSubprogram = true;
    if (!Subprogram) {
      llvm::DISubroutineType *SubroutineType =
          getDebugSubroutineType(LlvmFn->getFunctionType());
      unsigned Line = Function.DebugLine ? Function.DebugLine : 1;
      // The generated signature is complete, including variadic parameters.
      Subprogram = DebugBuilder->createFunction(
          DebugFile, Sem.Names.get(Function.Name), Sem.Names.get(Function.Name),
          DebugFile, Line, SubroutineType, Line, llvm::DINode::FlagPrototyped,
          llvm::DISubprogram::SPFlagDefinition);
    }
    LlvmFn->setSubprogram(Subprogram);
    Subprograms[LlvmFn] = Subprogram;
    SuppressAutoDebugInfo = ExplicitSubprogram;
  }

  PendingPhiValues.clear();
  DebugValues.clear();
  PendingEdgeDebugValues.clear();
  Values.resize(Sem.Values.size(), nullptr);
  for (size_t I = 0; I != Function.Params.size(); ++I) {
    if (I < LlvmFn->arg_size()) {
      uint32_t ParamIndex = Function.Params[I].getRawEncoding();
      if (ParamIndex >= Values.size()) {
        setPendingError(
            llvm::createStringError(llvm::inconvertibleErrorCode(),
                                    "value id " + llvm::Twine(ParamIndex) +
                                        " is outside the value table"));
        return;
      }
      Values[ParamIndex] = LlvmFn->getArg(I);
      if (I < Function.ParamNames.size() && Function.ParamNames[I].isValid())
        LlvmFn->getArg(I)->setName(Sem.Names.get(Function.ParamNames[I]));
    }
  }
  llvm::SmallVector<semir::BlockId, 0> BlockOrder;
  llvm::DenseSet<uint32_t> UnreachableBlocks;
  orderBlocks(Function, BlockOrder, UnreachableBlocks);
  if (PendingError)
    return;
  for (semir::BlockId BlockId : BlockOrder)
    lowerBlock(Function, BlockId, LlvmFn,
               !UnreachableBlocks.contains(BlockId.getRawEncoding()));
  if (PendingError)
    return;
  for (const PendingPhiValue &Pending : PendingPhiValues) {
    llvm::Value *Incoming = getValue(Pending.Value);
    if (!Incoming)
      Incoming = llvm::UndefValue::get(Pending.Phi->getType());
    Pending.Phi->setIncomingValue(Pending.Index, Incoming);
  }
  PendingPhiValues.clear();
  if (DebugBuilder && !SuppressAutoDebugInfo) {
    if (llvm::DISubprogram *Subprogram = Subprograms.lookup(LlvmFn)) {
      emitParameterDebugInfo(Function, LlvmFn, Subprogram);
      emitUseDebugInfo(LlvmFn, Subprogram);
    }
  }
  DebugValues.clear();
  SuppressAutoDebugInfo = false;
  if (llvm::Error Error = verifyLoweredFunction(Function, *LlvmFn)) {
    emitIROnError();
    setPendingError(std::move(Error));
  }
}

void Lowering::emitIROnError() {
  if (Options.EmitIROnError.empty())
    return;
  std::error_code Error;
  llvm::raw_fd_ostream Stream(Options.EmitIROnError, Error,
                              llvm::sys::fs::OF_None);
  if (Error)
    return;
  Out->print(Stream, nullptr);
}

llvm::Error Lowering::verifyLoweredFunction(semir::Function &Function,
                                            llvm::Function &LlvmFn) {
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  if (!llvm::verifyFunction(LlvmFn, &Stream))
    return llvm::Error::success();
  Stream.flush();

  llvm::StringRef Message = llvm::StringRef(Text).trim();
  SourceLocation Location = Function.DebugSource;
  for (const auto &Entry : LoweredInsts) {
    std::string Printed;
    llvm::raw_string_ostream PrintedStream(Printed);
    Entry.first->print(PrintedStream);
    PrintedStream.flush();
    if (Printed.empty() || !Message.contains(Printed))
      continue;
    semir::InstId Inst = Entry.second;
    if (Inst.getRawEncoding() < Sem.InstDebugLocs.size()) {
      SourceLocation Candidate =
          Sem.InstDebugLocs[Inst.getRawEncoding()].Source;
      if (Candidate.isValid())
        Location = Candidate;
    }
    break;
  }

  llvm::StringRef Name = Sem.Names.get(Function.Name);
  if (Options.Diagnostics && Options.Sources && Location.isValid() &&
      Options.Sources->hasBuffer(Location.getFile())) {
    Options.Diagnostics->report(DiagnosticID::err_verify_function, Location,
                                {Name.str(), Message.str()});
  }
  return llvm::createStringError(
      llvm::inconvertibleErrorCode(),
      llvm::Twine("verification failed in function '") + Name +
          "': " + Message);
}

llvm::Expected<std::unique_ptr<llvm::Module>> Lowering::run() {
  if (!Options.TargetTriple.empty())
    Out->setTargetTriple(llvm::Triple(Options.TargetTriple));
  if (!Options.DataLayout.empty())
    Out->setDataLayout(Options.DataLayout);
  if (!Options.ModuleName.empty())
    Out->setModuleIdentifier(Options.ModuleName);
  if (!Options.SourceFilename.empty())
    Out->setSourceFileName(Options.SourceFilename);

  Types.resize(Sem.Types.size(), nullptr);
  Values.resize(Sem.Values.size(), nullptr);
  Constants.resize(Sem.Constants.size(), nullptr);
  FirstResultValue.assign(Sem.Insts.size(), ~0u);
  NextResultValue.assign(Sem.Values.size(), ~0u);
  for (size_t I = 0; I != Sem.Values.size(); ++I) {
    const semir::Value &Value = Sem.Values.get(semir::ValueId(I));
    if (Value.Kind != semir::ValueKind::Instruction ||
        Value.Data >= FirstResultValue.size())
      continue;
    NextResultValue[I] = FirstResultValue[Value.Data];
    FirstResultValue[Value.Data] = static_cast<uint32_t>(I);
  }
  for (size_t I = 0; I != Sem.Types.size(); ++I)
    (void)getType(semir::TypeId(static_cast<uint32_t>(I)));
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  if (Options.DebugInfo || Options.DebugLineTablesOnly ||
      !Sem.DebugMetadata.empty()) {
    DebugBuilder = std::make_unique<llvm::DIBuilder>(*Out);
    llvm::StringRef Filename = Sem.SourceFilename;
    if (Filename.empty())
      Filename = "pllvm";
    llvm::StringRef Directory = llvm::sys::path::parent_path(Filename);
    if (Directory.empty())
      Directory = ".";
    Filename = llvm::sys::path::filename(Filename);
    if (!Options.DebugCompilationDir.empty())
      Directory = Options.DebugCompilationDir;
    for (size_t I = 0; I != Sem.DebugMetadata.size(); ++I) {
      auto Id = semir::DebugMetadataId(static_cast<uint32_t>(I));
      if (Sem.DebugMetadata.get(Id).Kind !=
          semir::DebugMetadataKind::CompileUnit)
        continue;
      CompileUnit =
          llvm::dyn_cast_or_null<llvm::DICompileUnit>(getDebugNode(Id));
      if (CompileUnit)
        DebugFile = CompileUnit->getFile();
      break;
    }
    if (!DebugFile)
      DebugFile = DebugBuilder->createFile(Filename, Directory);
    if (!CompileUnit)
      CompileUnit = DebugBuilder->createCompileUnit(
          llvm::DISourceLanguageName(llvm::dwarf::DW_LANG_C_plus_plus_14),
          DebugFile, "pllvm", false, "", 0,
          Options.SplitDwarf ? Options.SplitDwarfFile : llvm::StringRef(),
          Options.DebugLineTablesOnly ? llvm::DICompileUnit::LineTablesOnly
                                      : llvm::DICompileUnit::FullDebug,
          0, !Options.SplitDwarf, false,
          Options.DebugPubnames
              ? llvm::DICompileUnit::DebugNameTableKind::GNU
              : llvm::DICompileUnit::DebugNameTableKind::Default);
  }

  // Functions first so calls and function constants resolve.
  Functions.resize(Sem.Functions.size(), nullptr);
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    semir::Function &Function = Sem.Functions[I];
    if (Function.IsPlaceholder)
      continue;
    llvm::Type *Type = getType(Function.Type);
    auto *FunctionType = llvm::dyn_cast<llvm::FunctionType>(Type);
    if (!FunctionType)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     llvm::Twine("function '") +
                                         Sem.Names.get(Function.Name) +
                                         "' has a non-function type");
    llvm::Function *LlvmFn = llvm::Function::Create(
        FunctionType, toLLVMLinkage(Function.Link), Function.AddressSpace,
        Sem.Names.get(Function.Name), Out.get());
    Functions[I] = LlvmFn;
  }

  // Create the blocks of every function before any body is lowered. A
  // `blockaddress` constant can name a block in a function that is lowered
  // later, and `BlockAddress::get` requires the block to exist already.
  Blocks.resize(Sem.Blocks.size(), nullptr);
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    semir::Function &Function = Sem.Functions[I];
    if (Function.IsPlaceholder || Function.IsDeclaration)
      continue;
    for (semir::BlockId BlockId : Function.Blocks) {
      semir::Block &Block = Sem.Blocks.get(BlockId);
      Blocks[BlockId.getRawEncoding()] = llvm::BasicBlock::Create(
          Context, Sem.Names.get(Block.Name), Functions[I]);
    }
  }

  // Comdats.
  for (const semir::Comdat &Comdat : Sem.Comdats) {
    llvm::Comdat *LlvmComdat =
        Out->getOrInsertComdat(Sem.Names.get(Comdat.Name));
    llvm::StringRef Kind = Sem.Names.get(Comdat.Kind);
    if (Kind == "exactmatch")
      LlvmComdat->setSelectionKind(llvm::Comdat::ExactMatch);
    else if (Kind == "largest")
      LlvmComdat->setSelectionKind(llvm::Comdat::Largest);
    else if (Kind == "nodeduplicate")
      LlvmComdat->setSelectionKind(llvm::Comdat::NoDeduplicate);
    else if (Kind == "samesize")
      LlvmComdat->setSelectionKind(llvm::Comdat::SameSize);
    Comdats[Sem.Names.get(Comdat.Name)] = LlvmComdat;
  }

  // Globals.
  Globals.resize(Sem.Globals.size(), nullptr);
  for (size_t I = 0; I != Sem.Globals.size(); ++I) {
    semir::Global &Global = Sem.Globals[I];
    llvm::Type *Type = getType(Global.Type);
    auto *Variable = new llvm::GlobalVariable(
        *Out, Type, Global.IsConstant, toLLVMLinkage(Global.Link), nullptr,
        Sem.Names.get(Global.Name), nullptr,
        Global.IsThreadLocal ? toLLVMTLSModel(Global.TLS)
                             : llvm::GlobalVariable::NotThreadLocal,
        Global.AddressSpace);
    Variable->setVisibility(toLLVMVisibility(Global.Vis));
    Variable->setDLLStorageClass(
        static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
            Global.DLLStorage));
    Variable->setDSOLocal(Global.DsoLocal ||
                          Global.Link == semir::Linkage::Internal ||
                          Global.Link == semir::Linkage::Private ||
                          Global.Vis != semir::Visibility::Default);
    Variable->setExternallyInitialized(Global.ExternallyInitialized);
    Variable->setUnnamedAddr(
        Global.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
        : Global.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                  : llvm::GlobalValue::UnnamedAddr::None);
    if (!Global.Attributes.empty()) {
      llvm::AttributeSet Set = getAttributeSet(Global.Attributes);
      Variable->setAttributes(Set);
    }
    if (Global.Alignment)
      Variable->setAlignment(llvm::Align(Global.Alignment));
    if (Global.Section.isValid())
      Variable->setSection(Sem.Names.get(Global.Section));
    if (Global.Partition.isValid())
      Variable->setPartition(Sem.Names.get(Global.Partition));
    if (Global.Comdat.isValid()) {
      auto It = Comdats.find(Sem.Names.get(Global.Comdat));
      if (It != Comdats.end())
        Variable->setComdat(It->second);
    }
    if (Global.SanitizerMetadata) {
      llvm::GlobalValue::SanitizerMetadata Metadata;
      Metadata.NoAddress = (Global.SanitizerMetadata & 1) != 0;
      Metadata.NoHWAddress = (Global.SanitizerMetadata & 2) != 0;
      Metadata.Memtag = (Global.SanitizerMetadata & 4) != 0;
      Metadata.IsDynInit = (Global.SanitizerMetadata & 8) != 0;
      Variable->setSanitizerMetadata(Metadata);
    }
    if (Global.CodeModel >= 0)
      Variable->setCodeModel(
          static_cast<llvm::CodeModel::Model>(Global.CodeModel));
    Globals[I] = Variable;
    if (DebugBuilder)
      emitGlobalDebugInfo(Global, Variable);
  }

  // Aliases before function bodies so source-level references resolve.
  Aliases.resize(Sem.Aliases.size(), nullptr);
  for (size_t I = 0; I != Sem.Aliases.size(); ++I) {
    const semir::Alias &Alias = Sem.Aliases[I];
    llvm::Value *Value = getValue(Alias.Aliasee);
    if (Alias.IsIFunc) {
      if (auto *Resolver = llvm::dyn_cast_or_null<llvm::Constant>(Value)) {
        llvm::GlobalIFunc *Created = llvm::GlobalIFunc::create(
            getType(Alias.Type), 0, toLLVMLinkage(Alias.Link),
            Sem.Names.get(Alias.Name), Resolver, Out.get());
        Created->setVisibility(toLLVMVisibility(Alias.Vis));
        Created->setDLLStorageClass(
            static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
                Alias.DLLStorage));
        Created->setDSOLocal(Alias.DsoLocal ||
                             Alias.Link == semir::Linkage::Internal ||
                             Alias.Link == semir::Linkage::Private ||
                             Alias.Vis != semir::Visibility::Default);
        Created->setUnnamedAddr(
            Alias.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
            : Alias.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                     : llvm::GlobalValue::UnnamedAddr::None);
        if (Alias.IsThreadLocal)
          Created->setThreadLocalMode(toLLVMTLSModel(Alias.TLS));
        if (Alias.Partition.isValid())
          Created->setPartition(Sem.Names.get(Alias.Partition));
        Aliases[I] = Created;
      }
      continue;
    }
    if (auto *Constant = llvm::dyn_cast_or_null<llvm::Constant>(Value)) {
      llvm::GlobalAlias *Created = llvm::GlobalAlias::create(
          getType(Alias.Type), 0, toLLVMLinkage(Alias.Link),
          Sem.Names.get(Alias.Name), Constant, Out.get());
      Created->setVisibility(toLLVMVisibility(Alias.Vis));
      Created->setDLLStorageClass(
          static_cast<llvm::GlobalValue::DLLStorageClassTypes>(
              Alias.DLLStorage));
      Created->setDSOLocal(Alias.DsoLocal ||
                           Alias.Link == semir::Linkage::Internal ||
                           Alias.Link == semir::Linkage::Private ||
                           Alias.Vis != semir::Visibility::Default);
      if (Alias.IsThreadLocal)
        Created->setThreadLocalMode(toLLVMTLSModel(Alias.TLS));
      if (Alias.Partition.isValid())
        Created->setPartition(Sem.Names.get(Alias.Partition));
      Created->setUnnamedAddr(
          Alias.UnnamedAddr == 1   ? llvm::GlobalValue::UnnamedAddr::Global
          : Alias.UnnamedAddr == 2 ? llvm::GlobalValue::UnnamedAddr::Local
                                   : llvm::GlobalValue::UnnamedAddr::None);
      Aliases[I] = Created;
    }
  }

  // Attach global-variable metadata only after every global, alias, and ifunc
  // exists. Metadata nodes reference other global values by name, and a node
  // that names a later definition would otherwise be built with the operand
  // dropped, which changes the metadata and can fail verification.
  for (size_t I = 0; I != Sem.Globals.size(); ++I)
    for (const semir::MetadataAttachment &Attachment :
         Sem.Globals[I].MetadataAttachments)
      if (auto *Metadata =
              llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
        Globals[I]->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);

  // An ifunc may carry metadata; a plain alias may not. `GlobalAlias` has no
  // public metadata API, so look the attachment owner up as an ifunc.
  for (size_t I = 0; I != Sem.Aliases.size(); ++I) {
    auto *IFunc = llvm::dyn_cast_or_null<llvm::GlobalIFunc>(Aliases[I]);
    if (!IFunc)
      continue;
    for (const semir::MetadataAttachment &Attachment :
         Sem.Aliases[I].MetadataAttachments)
      if (auto *Metadata =
              llvm::dyn_cast_or_null<llvm::MDNode>(getMetadata(Attachment.ID)))
        IFunc->setMetadata(Sem.Names.get(Attachment.Kind), Metadata);
  }

  // Function bodies before global initializers so blockaddress constants can
  // refer to blocks.
  for (size_t I = 0; I != Sem.Functions.size(); ++I) {
    if (PendingError)
      break;
    if (!Sem.Functions[I].IsPlaceholder)
      lowerFunction(semir::FunctionId(I));
  }
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  for (size_t I = 0; I != Sem.Globals.size(); ++I) {
    semir::Global &Global = Sem.Globals[I];
    if (Global.IsDeclaration)
      continue;
    Globals[I]->setInitializer(getConstant(Global.Init));
  }
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }

  // The C importer creates a wrapper for every declaration whose native ABI
  // differs from its logical signature. Each wrapper calls its C symbol, so an
  // unused wrapper would require linking a library the program never uses.
  // Remove the wrappers the module does not reference; iterate because a
  // wrapper can be referenced only by another wrapper that is itself unused.
  bool RemovedWrapper = true;
  while (RemovedWrapper) {
    RemovedWrapper = false;
    llvm::SmallVector<llvm::Function *, 32> UnusedWrappers;
    for (llvm::Function &Function : *Out)
      if (Function.getName().starts_with(semir::CAbiWrapperPrefix) &&
          Function.hasNUses(0))
        UnusedWrappers.push_back(&Function);
    for (llvm::Function *Function : UnusedWrappers) {
      Function->eraseFromParent();
      RemovedWrapper = true;
    }
  }

  // Link-once symbols can be discarded and merged only when the object format
  // provides COMDAT sections. Attach the conventional `any` COMDAT
  // automatically so IR and `.pll` sources do not have to spell it out.
  llvm::Triple ObjectTriple = Options.TargetTriple.empty()
                                  ? Out->getTargetTriple()
                                  : llvm::Triple(Options.TargetTriple);
  if (ObjectTriple.isOSBinFormatELF() || ObjectTriple.isOSBinFormatCOFF()) {
    auto AttachComdat = [&](llvm::GlobalObject &Value) {
      if (Value.isDeclaration() || !Value.hasLinkOnceLinkage() ||
          Value.hasComdat())
        return;
      Value.setComdat(Out->getOrInsertComdat(Value.getName()));
    };
    for (llvm::Function &Function : *Out)
      AttachComdat(Function);
    for (llvm::GlobalVariable &Global : Out->globals())
      AttachComdat(Global);
  }

  for (const semir::NameId Assembly : Sem.ModuleAsm)
    Out->appendModuleInlineAsm(Sem.Names.get(Assembly));

  for (size_t I = 0; I != Sem.Metadata.size(); ++I) {
    const semir::Metadata &Node =
        Sem.Metadata.get(semir::MetadataId(static_cast<uint32_t>(I)));
    if (Node.Kind != semir::MetadataKind::Named)
      continue;
    llvm::StringRef Name = Sem.Names.get(Node.Name);
    if (DebugBuilder && Name == "llvm.dbg.cu")
      continue;
    llvm::NamedMDNode *Named = Out->getOrInsertNamedMetadata(Name);
    for (semir::MetadataId Operand : Node.Operands)
      if (llvm::Metadata *Metadata = getMetadata(Operand))
        if (auto *Tuple = llvm::dyn_cast<llvm::MDNode>(Metadata))
          Named->addOperand(Tuple);
  }

  for (const semir::Module::ModuleFlag &Flag : Sem.ModuleFlags) {
    if (llvm::Metadata *Metadata = getMetadata(Flag.Metadata))
      Out->addModuleFlag(
          static_cast<llvm::Module::ModFlagBehavior>(Flag.Behavior),
          Sem.Names.get(Flag.Name), Metadata);
  }

  if (DebugBuilder) {
    if (Options.DebugCodeView) {
      if (!hasModuleFlag(*Out, "CodeView"))
        Out->addModuleFlag(llvm::Module::Warning, "CodeView", 1);
    } else if (!hasModuleFlag(*Out, "Dwarf Version")) {
      Out->addModuleFlag(llvm::Module::Max, "Dwarf Version",
                         Options.DwarfVersion);
    }
    if (!hasModuleFlag(*Out, "Debug Info Version"))
      Out->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                         llvm::DEBUG_METADATA_VERSION);
    DebugBuilder->finalize();
  }

  std::string Error;
  llvm::raw_string_ostream Stream(Error);
  if (PendingError) {
    emitIROnError();
    llvm::Error Error = std::move(PendingError);
    return Error;
  }
  if (llvm::verifyModule(*Out, &Stream)) {
    Stream.flush();
    emitIROnError();
    if (Options.Diagnostics) {
      Options.Diagnostics->report(DiagnosticID::err_verify_failed,
                                  SourceLocation(),
                                  {llvm::StringRef(Error).trim().str()});
    }
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   llvm::Twine("module verification failed: ") +
                                       Error);
  }
  std::unique_ptr<llvm::Module> Result = std::move(Out);
  return Result;
}

Lowering::Lowering(semir::Module &Module, llvm::LLVMContext &Context,
                   const LoweringOptions &Options,
                   std::unique_ptr<llvm::Module> Output)
    : Sem(Module), Context(Context), Options(Options), Out(std::move(Output)) {
  InvalidAttribute.Flags = AttributeInitialized;
}

Lowering::~Lowering() = default;

} // namespace pllvm::lowering

namespace pllvm {

llvm::Expected<std::unique_ptr<llvm::Module>>
lowerToLLVM(semir::Module &Module, llvm::LLVMContext &Context,
            const LoweringOptions &Options) {
  std::unique_ptr<llvm::Module> Output =
      std::make_unique<llvm::Module>("pllvm", Context);
  lowering::Lowering Lowering(Module, Context, Options, std::move(Output));
  return Lowering.run();
}

} // namespace pllvm
