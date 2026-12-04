// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/ModRef.h"

namespace pllvm::builder {

static bool validLinkage(unsigned Linkage) {
  return Linkage <= llvm::GlobalValue::CommonLinkage;
}

static bool validVisibility(unsigned Visibility) {
  return Visibility <= llvm::GlobalValue::ProtectedVisibility;
}

static bool validDLLStorage(unsigned Storage) {
  return Storage <= llvm::GlobalValue::DLLExportStorageClass;
}

static bool validUnnamedAddr(unsigned Kind) { return Kind <= 2; }

Handle Builder::function(Handle Type, llvm::StringRef Name, unsigned Linkage) {
  auto *FunctionType =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(Type));
  if (!FunctionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return InvalidHandle;
  }
  auto *Function = llvm::Function::Create(
      FunctionType, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Module.get());
  return P->Store.addFunction(Function);
}

Handle Builder::functionInAddressSpace(Handle Type, llvm::StringRef Name,
                                       unsigned Linkage,
                                       unsigned AddressSpace) {
  auto *FunctionType =
      llvm::dyn_cast_or_null<llvm::FunctionType>(P->Store.type(Type));
  if (!FunctionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  auto *Function = llvm::Function::Create(
      FunctionType, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage),
      AddressSpace, Name, Module.get());
  return P->Store.addFunction(Function);
}

Handle Builder::global(Handle Type, llvm::StringRef Name, bool IsConstant) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *Global = new llvm::GlobalVariable(*Module, ValueType, IsConstant,
                                          llvm::GlobalValue::ExternalLinkage,
                                          nullptr, Name);
  return P->Store.addGlobal(Global);
}

Handle Builder::globalInAddressSpace(Handle Type, llvm::StringRef Name,
                                     bool IsConstant, unsigned AddressSpace) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *Global = new llvm::GlobalVariable(
      *Module, ValueType, IsConstant, llvm::GlobalValue::ExternalLinkage,
      nullptr, Name, nullptr, llvm::GlobalValue::NotThreadLocal, AddressSpace);
  return P->Store.addGlobal(Global);
}

Handle Builder::alias(Handle Type, llvm::StringRef Name, Handle Aliasee,
                      unsigned Linkage) {
  llvm::Type *AliasType = P->Store.type(Type);
  llvm::Constant *Target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Aliasee));
  if (!AliasType || !Target) {
    P->setError("alias requires a type and a constant aliasee");
    return InvalidHandle;
  }
  llvm::GlobalAlias *Alias = llvm::GlobalAlias::create(
      AliasType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Target, Module.get());
  return P->Store.addValue(Alias);
}

Handle Builder::ifunc(Handle Type, llvm::StringRef Name, Handle Resolver,
                      unsigned Linkage) {
  llvm::Type *IfuncType = P->Store.type(Type);
  llvm::Constant *Target =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Resolver));
  if (!IfuncType || !Target) {
    P->setError("ifunc requires a type and a constant resolver");
    return InvalidHandle;
  }
  llvm::GlobalIFunc *Ifunc = llvm::GlobalIFunc::create(
      IfuncType, 0, static_cast<llvm::GlobalValue::LinkageTypes>(Linkage), Name,
      Target, Module.get());
  return P->Store.addValue(Ifunc);
}

bool Builder::setFunctionLinkage(Handle FunctionHandle, unsigned Linkage) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  Function->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setFunctionVisibility(Handle FunctionHandle,
                                    unsigned Visibility) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validVisibility(Visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  Function->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setFunctionCallingConv(Handle FunctionHandle,
                                     unsigned Convention) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setCallingConv(static_cast<llvm::CallingConv::ID>(Convention));
  return true;
}

bool Builder::setFunctionDSOLocal(Handle FunctionHandle, bool DsoLocal) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setFunctionUnnamedAddr(Handle FunctionHandle, unsigned Kind) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Function->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setFunctionSection(Handle FunctionHandle,
                                 llvm::StringRef Section) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setSection(Section);
  return true;
}

bool Builder::setFunctionComdat(Handle FunctionHandle, llvm::StringRef Name) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (Name.empty()) {
    Function->setComdat(nullptr);
    return true;
  }
  Function->setComdat(Module->getOrInsertComdat(Name));
  return true;
}

bool Builder::setFunctionPartition(Handle FunctionHandle,
                                   llvm::StringRef Partition) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setPartition(Partition);
  return true;
}

bool Builder::setFunctionDLLStorage(Handle FunctionHandle, unsigned Storage) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  if (!validDLLStorage(Storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  Function->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(Storage));
  return true;
}

bool Builder::setFunctionPersonality(Handle FunctionHandle,
                                     Handle Personality) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  auto *Value =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Personality));
  if (!Function || !Value) {
    P->setError("personality requires a function and a constant");
    return false;
  }
  Function->setPersonalityFn(Value);
  return true;
}

bool Builder::setFunctionGC(Handle FunctionHandle, llvm::StringRef Gc) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setGC(Gc.str());
  return true;
}

bool Builder::setFunctionPrefixData(Handle FunctionHandle, Handle Data) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  auto *Value = llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Data));
  if (!Function || !Value) {
    P->setError("prefix data requires a function and a constant");
    return false;
  }
  Function->setPrefixData(Value);
  return true;
}

bool Builder::setFunctionPrologueData(Handle FunctionHandle, Handle Data) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  auto *Value = llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(Data));
  if (!Function || !Value) {
    P->setError("prologue data requires a function and a constant");
    return false;
  }
  Function->setPrologueData(Value);
  return true;
}

bool Builder::setFunctionAlignment(Handle FunctionHandle, uint64_t Alignment) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setAlignment(llvm::Align(Alignment ? Alignment : 1));
  return true;
}

bool Builder::setFunctionPreferredAlignment(Handle FunctionHandle,
                                            uint64_t Alignment) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->setPreferredAlignment(llvm::MaybeAlign(Alignment));
  return true;
}

bool Builder::setFunctionTargetCPU(Handle FunctionHandle, llvm::StringRef Cpu) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("target-cpu", Cpu);
  return true;
}

bool Builder::setFunctionTargetFeatures(Handle FunctionHandle,
                                        llvm::StringRef Features) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("target-features", Features);
  return true;
}

bool Builder::setFunctionTuneCPU(Handle FunctionHandle, llvm::StringRef Cpu) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  Function->addFnAttr("tune-cpu", Cpu);
  return true;
}

bool Builder::setGlobalPartition(Handle GlobalHandle,
                                 llvm::StringRef Partition) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setPartition(Partition);
  return true;
}

bool Builder::setGlobalDLLStorage(Handle GlobalHandle, unsigned Storage) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validDLLStorage(Storage)) {
    P->setError("invalid DLL storage class");
    return false;
  }
  Global->setDLLStorageClass(
      static_cast<llvm::GlobalValue::DLLStorageClassTypes>(Storage));
  return true;
}

static llvm::GlobalValue *aliasValue(llvm::Value *Value) {
  if (llvm::isa_and_nonnull<llvm::GlobalAlias>(Value) ||
      llvm::isa_and_nonnull<llvm::GlobalIFunc>(Value))
    return llvm::cast<llvm::GlobalValue>(Value);
  return nullptr;
}

bool Builder::setAliasLinkage(Handle AliasHandle, unsigned Linkage) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setAliasVisibility(Handle AliasHandle, unsigned Visibility) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setAliasDSOLocal(Handle AliasHandle, bool DsoLocal) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setAliasUnnamedAddr(Handle AliasHandle, unsigned Kind) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Alias->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setAliasPartition(Handle AliasHandle, llvm::StringRef Partition) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setPartition(Partition);
  return true;
}

bool Builder::setAliasThreadLocal(Handle AliasHandle, bool ThreadLocal,
                                  unsigned Model) {
  llvm::GlobalValue *Alias = aliasValue(P->Store.value(AliasHandle));
  if (!Alias) {
    P->setError("invalid alias handle");
    return false;
  }
  Alias->setThreadLocal(ThreadLocal);
  if (ThreadLocal)
    Alias->setThreadLocalMode(
        static_cast<llvm::GlobalValue::ThreadLocalMode>(Model));
  return true;
}

bool Builder::setGlobalLinkage(Handle GlobalHandle, unsigned Linkage) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validLinkage(Linkage)) {
    P->setError("invalid linkage");
    return false;
  }
  Global->setLinkage(static_cast<llvm::GlobalValue::LinkageTypes>(Linkage));
  return true;
}

bool Builder::setGlobalVisibility(Handle GlobalHandle, unsigned Visibility) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validVisibility(Visibility)) {
    P->setError("invalid visibility");
    return false;
  }
  Global->setVisibility(
      static_cast<llvm::GlobalValue::VisibilityTypes>(Visibility));
  return true;
}

bool Builder::setGlobalThreadLocal(Handle GlobalHandle, bool ThreadLocal,
                                   unsigned Model) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setThreadLocalMode(
      ThreadLocal ? static_cast<llvm::GlobalValue::ThreadLocalMode>(Model + 1)
                  : llvm::GlobalValue::NotThreadLocal);
  return true;
}

bool Builder::setGlobalDSOLocal(Handle GlobalHandle, bool DsoLocal) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setDSOLocal(DsoLocal);
  return true;
}

bool Builder::setGlobalUnnamedAddr(Handle GlobalHandle, unsigned Kind) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (!validUnnamedAddr(Kind)) {
    P->setError("invalid unnamed address kind");
    return false;
  }
  Global->setUnnamedAddr(static_cast<llvm::GlobalValue::UnnamedAddr>(Kind));
  return true;
}

bool Builder::setGlobalSection(Handle GlobalHandle, llvm::StringRef Section) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setSection(Section);
  return true;
}

bool Builder::setGlobalComdat(Handle GlobalHandle, llvm::StringRef Name) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (Name.empty()) {
    Global->setComdat(nullptr);
    return true;
  }
  Global->setComdat(Module->getOrInsertComdat(Name));
  return true;
}

bool Builder::setGlobalAlignment(Handle GlobalHandle, uint64_t Alignment) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  if (Alignment != 0 && !llvm::isPowerOf2_64(Alignment)) {
    P->setError("global alignment must be a power of two");
    return false;
  }
  Global->setAlignment(Alignment ? llvm::Align(Alignment) : llvm::Align());
  return true;
}

bool Builder::setGlobalExternallyInitialized(Handle GlobalHandle, bool Value) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  Global->setExternallyInitialized(Value);
  return true;
}

bool Builder::setGlobalInitializer(Handle GlobalHandle, Handle ValueHandle) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  llvm::Constant *Value =
      llvm::dyn_cast_or_null<llvm::Constant>(P->Store.value(ValueHandle));
  if (!Global || !Value) {
    P->setError("setGlobalInitializer requires a constant value");
    return false;
  }
  if (Value->getType() != Global->getValueType()) {
    P->setError("global initializer type mismatch");
    return false;
  }
  Global->setInitializer(Value);
  return true;
}

Handle Builder::block(Handle FunctionHandle, llvm::StringRef Name) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return InvalidHandle;
  }
  llvm::BasicBlock *Block =
      llvm::BasicBlock::Create(Module->getContext(), Name, Function);
  return P->Store.addBlock(Block);
}

Handle Builder::parameter(Handle BlockHandle, Handle Type,
                          llvm::StringRef Name) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  if (!P->Store.type(Type)) {
    P->setError("invalid parameter type handle");
    return InvalidHandle;
  }
  llvm::Function *Function = Block->getParent();
  unsigned &Index = P->ParameterCounts[Function];
  if (Index >= Function->arg_size()) {
    P->setError("function has no remaining parameter slots");
    return InvalidHandle;
  }
  llvm::Argument *Argument = Function->getArg(Index++);
  if (!Name.empty())
    Argument->setName(Name);
  return P->Store.addValue(Argument);
}

Handle Builder::attributeEnum(llvm::StringRef Name) {
  llvm::Attribute Attribute = llvm::Attribute::get(Module->getContext(), Name);
  return P->Store.addAttribute(Attribute);
}

bool Builder::addFunctionAttribute(Handle FunctionHandle, Handle Attribute) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function || !P->Store.hasAttribute(Attribute)) {
    P->setError("invalid function attribute handle");
    return false;
  }
  Function->addFnAttr(P->Store.attribute(Attribute));
  return true;
}

bool Builder::addReturnAttribute(Handle FunctionHandle, Handle Attribute) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function || !P->Store.hasAttribute(Attribute)) {
    P->setError("invalid return attribute handle");
    return false;
  }
  Function->addRetAttr(P->Store.attribute(Attribute));
  return true;
}

bool Builder::addParameterAttribute(Handle FunctionHandle, unsigned Index,
                                    Handle Attribute) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function || Index >= Function->arg_size() ||
      !P->Store.hasAttribute(Attribute)) {
    P->setError("invalid parameter attribute handle");
    return false;
  }
  Function->addParamAttr(Index, P->Store.attribute(Attribute));
  return true;
}

bool Builder::addGlobalAttribute(Handle GlobalHandle, Handle Attribute) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global || !P->Store.hasAttribute(Attribute)) {
    P->setError("invalid global attribute handle");
    return false;
  }
  llvm::AttrBuilder Builder(Module->getContext());
  Builder.addAttribute(P->Store.attribute(Attribute));
  Global->addAttributes(Builder);
  return true;
}

bool Builder::addCallSiteAttribute(Handle CallHandle, Handle AttributeHandle) {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(CallHandle));
  if (!Call || !P->Store.hasAttribute(AttributeHandle)) {
    P->setError("call-site attribute requires a call and an attribute");
    return false;
  }
  Call->addFnAttr(P->Store.attribute(AttributeHandle));
  return true;
}

bool Builder::eraseFunction(Handle FunctionHandle) {
  llvm::Function *Function = P->Store.function(FunctionHandle);
  if (!Function) {
    P->setError("invalid function handle");
    return false;
  }
  for (llvm::BasicBlock &Block : *Function)
    for (size_t I = 0; I != P->Store.blocks().size(); ++I)
      if (P->Store.blocks()[I] == &Block)
        P->Store.blocks()[I] = nullptr;
  for (llvm::BasicBlock &Block : *Function)
    for (llvm::Instruction &Instruction : Block)
      for (size_t I = 0; I != P->Store.values().size(); ++I)
        if (P->Store.values()[I] == &Instruction)
          P->Store.values()[I] = nullptr;
  for (llvm::Argument &Argument : Function->args())
    for (size_t I = 0; I != P->Store.values().size(); ++I)
      if (P->Store.values()[I] == &Argument)
        P->Store.values()[I] = nullptr;
  P->Store.functions()[slotOf(FunctionHandle)] = nullptr;
  Function->eraseFromParent();
  return true;
}

bool Builder::eraseInstruction(Handle InstructionHandle) {
  auto *Instruction = llvm::dyn_cast_or_null<llvm::Instruction>(
      P->Store.value(InstructionHandle));
  if (!Instruction) {
    P->setError("invalid instruction handle");
    return false;
  }
  if (kindOf(InstructionHandle) == static_cast<uint32_t>(ObjectKind::Value))
    P->Store.values()[slotOf(InstructionHandle)] = nullptr;
  Instruction->eraseFromParent();
  return true;
}

bool Builder::eraseBlock(Handle BlockHandle) {
  llvm::BasicBlock *Block = P->Store.block(BlockHandle);
  if (!Block) {
    P->setError("invalid block handle");
    return false;
  }
  for (llvm::Instruction &Instruction : *Block)
    for (size_t I = 0; I != P->Store.values().size(); ++I)
      if (P->Store.values()[I] == &Instruction)
        P->Store.values()[I] = nullptr;
  P->Store.blocks()[slotOf(BlockHandle)] = nullptr;
  Block->eraseFromParent();
  return true;
}

bool Builder::eraseGlobal(Handle GlobalHandle) {
  llvm::GlobalVariable *Global = P->Store.global(GlobalHandle);
  if (!Global) {
    P->setError("invalid global handle");
    return false;
  }
  P->Store.globals()[slotOf(GlobalHandle)] = nullptr;
  Global->eraseFromParent();
  return true;
}

bool Builder::replaceAllUsesWith(Handle ValueHandle, Handle ReplacementHandle) {
  llvm::Value *Value = P->Store.value(ValueHandle);
  llvm::Value *Replacement = P->Store.value(ReplacementHandle);
  if (!Value || !Replacement) {
    P->setError("replaceAllUsesWith requires two values");
    return false;
  }
  if (Value->getType() != Replacement->getType()) {
    P->setError("replacement value has a different type");
    return false;
  }
  Value->replaceAllUsesWith(Replacement);
  return true;
}

bool Builder::addCallFunctionAttribute(Handle CallHandle, Handle Attribute) {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(CallHandle));
  if (!Call || !P->Store.hasAttribute(Attribute)) {
    P->setError("call-site function attribute requires a call and attribute");
    return false;
  }
  Call->addFnAttr(P->Store.attribute(Attribute));
  return true;
}

bool Builder::addCallReturnAttribute(Handle CallHandle, Handle Attribute) {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(CallHandle));
  if (!Call || !P->Store.hasAttribute(Attribute)) {
    P->setError("call-site return attribute requires a call and attribute");
    return false;
  }
  Call->addRetAttr(P->Store.attribute(Attribute));
  return true;
}

bool Builder::addCallParameterAttribute(Handle CallHandle, unsigned Index,
                                        Handle Attribute) {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(CallHandle));
  if (!Call || !P->Store.hasAttribute(Attribute) || Index >= Call->arg_size()) {
    P->setError("call-site parameter attribute requires a valid call, index, "
                "and attribute");
    return false;
  }
  Call->addParamAttr(Index, P->Store.attribute(Attribute));
  return true;
}

unsigned Builder::functionArgumentCount(Handle FunctionHandle) const {
  auto *Function = P->Store.function(FunctionHandle);
  return Function ? Function->arg_size() : 0;
}

Handle Builder::functionArgument(Handle FunctionHandle, unsigned Index) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function || Index >= Function->arg_size())
    return InvalidHandle;
  return P->Store.addValue(Function->getArg(Index));
}

unsigned Builder::functionBlockCount(Handle FunctionHandle) const {
  auto *Function = P->Store.function(FunctionHandle);
  return Function ? Function->size() : 0;
}

Handle Builder::functionBlock(Handle FunctionHandle, unsigned Index) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function || Index >= Function->size())
    return InvalidHandle;
  llvm::BasicBlock *Block = &*std::next(Function->begin(), Index);
  return P->Store.addBlock(Block);
}

unsigned Builder::blockInstructionCount(Handle BlockHandle) const {
  auto *Block = P->Store.block(BlockHandle);
  return Block ? Block->size() : 0;
}

Handle Builder::blockInstruction(Handle BlockHandle, unsigned Index) const {
  auto *Block = P->Store.block(BlockHandle);
  if (!Block || Index >= Block->size())
    return InvalidHandle;
  auto It = Block->begin();
  std::advance(It, Index);
  return P->Store.addValue(&*It);
}

unsigned Builder::valueUseCount(Handle ValueHandle) const {
  llvm::Value *Value = P->Store.value(ValueHandle);
  return Value ? static_cast<unsigned>(Value->getNumUses()) : 0;
}

Handle Builder::valueUse(Handle ValueHandle, unsigned Index) const {
  llvm::Value *Value = P->Store.value(ValueHandle);
  if (!Value || Index >= Value->getNumUses())
    return InvalidHandle;
  auto It = Value->user_begin();
  std::advance(It, Index);
  llvm::User *User = *It;
  return P->Store.addValue(User);
}

unsigned Builder::functionAttributeCount(Handle FunctionHandle) const {
  auto *Function = P->Store.function(FunctionHandle);
  return Function ? Function->getAttributes().getFnAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::functionAttribute(Handle FunctionHandle, unsigned Index) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function ||
      Index >= Function->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &Attribute =
      Function->getAttributes().getFnAttrs().begin()[Index];
  return P->Store.addAttribute(Attribute);
}

unsigned Builder::returnAttributeCount(Handle FunctionHandle) const {
  auto *Function = P->Store.function(FunctionHandle);
  return Function ? Function->getAttributes().getRetAttrs().getNumAttributes()
                  : 0;
}

Handle Builder::returnAttribute(Handle FunctionHandle, unsigned Index) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function ||
      Index >= Function->getAttributes().getRetAttrs().getNumAttributes())
    return InvalidHandle;
  const llvm::Attribute &Attribute =
      Function->getAttributes().getRetAttrs().begin()[Index];
  return P->Store.addAttribute(Attribute);
}

unsigned Builder::parameterAttributeCount(Handle FunctionHandle,
                                          unsigned Parameter) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function || Parameter >= Function->arg_size())
    return 0;
  return Function->getAttributes().getParamAttrs(Parameter).getNumAttributes();
}

Handle Builder::parameterAttribute(Handle FunctionHandle, unsigned Parameter,
                                   unsigned Index) const {
  auto *Function = P->Store.function(FunctionHandle);
  if (!Function || Parameter >= Function->arg_size())
    return InvalidHandle;
  llvm::AttributeSet Attributes =
      Function->getAttributes().getParamAttrs(Parameter);
  if (Index >= Attributes.getNumAttributes())
    return InvalidHandle;
  return P->Store.addAttribute(Attributes.begin()[Index]);
}

unsigned Builder::globalAttributeCount(Handle) const { return 0; }

Handle Builder::globalAttribute(Handle, unsigned) const {
  return InvalidHandle;
}

unsigned Builder::instructionAttributeCount(Handle InstructionHandle) const {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(InstructionHandle));
  return Call ? Call->getAttributes().getFnAttrs().getNumAttributes() : 0;
}

Handle Builder::instructionAttribute(Handle InstructionHandle,
                                     unsigned Index) const {
  auto *Call =
      llvm::dyn_cast_or_null<llvm::CallBase>(P->Store.value(InstructionHandle));
  if (!Call || Index >= Call->getAttributes().getFnAttrs().getNumAttributes())
    return InvalidHandle;
  return P->Store.addAttribute(
      Call->getAttributes().getFnAttrs().begin()[Index]);
}

llvm::StringRef Builder::functionName(Handle FunctionHandle) const {
  auto *Function = P->Store.function(FunctionHandle);
  return Function ? Function->getName() : llvm::StringRef();
}

Handle Builder::lookupFunction(llvm::StringRef Name) const {
  llvm::Function *Function = Module->getFunction(Name);
  if (!Function)
    return InvalidHandle;
  for (size_t I = 0; I != P->Store.functions().size(); ++I)
    if (P->Store.functions()[I] == Function)
      return makeHandle(ObjectKind::Function, static_cast<uint32_t>(I));
  return P->Store.addValue(Function);
}

Handle Builder::lookupGlobal(llvm::StringRef Name) const {
  llvm::GlobalVariable *Global = Module->getNamedGlobal(Name);
  if (!Global)
    return InvalidHandle;
  for (size_t I = 0; I != P->Store.globals().size(); ++I)
    if (P->Store.globals()[I] == Global)
      return makeHandle(ObjectKind::Global, static_cast<uint32_t>(I));
  return P->Store.addValue(Global);
}

Handle Builder::attributeString(llvm::StringRef Name, llvm::StringRef Value) {
  return P->Store.addAttribute(
      llvm::Attribute::get(Module->getContext(), Name, Value));
}

Handle Builder::attributeInteger(llvm::StringRef Name, uint64_t Value) {
  llvm::Attribute Attribute;
  if (Name == "align")
    Attribute = llvm::Attribute::getWithAlignment(
        Module->getContext(), llvm::Align(Value ? Value : 1));
  else if (Name == "stackalign")
    Attribute = llvm::Attribute::getWithStackAlignment(
        Module->getContext(), llvm::Align(Value ? Value : 1));
  else if (Name == "dereferenceable")
    Attribute = llvm::Attribute::getWithDereferenceableBytes(
        Module->getContext(), Value);
  else if (Name == "dereferenceable_or_null")
    Attribute = llvm::Attribute::getWithDereferenceableOrNullBytes(
        Module->getContext(), Value);
  else if (Name == "allocsize")
    Attribute = llvm::Attribute::getWithAllocSizeArgs(
        Module->getContext(), static_cast<unsigned>(Value), std::nullopt);
  else if (Name == "nofpclass")
    Attribute = llvm::Attribute::getWithNoFPClass(
        Module->getContext(), static_cast<llvm::FPClassTest>(Value));
  else if (Name == "uwtable")
    Attribute = llvm::Attribute::getWithUWTableKind(
        Module->getContext(), static_cast<llvm::UWTableKind>(Value));
  else if (Name == "allockind")
    Attribute = llvm::Attribute::getWithAllocKind(
        Module->getContext(), static_cast<llvm::AllocFnKind>(Value));
  else if (Name == "memory")
    Attribute = llvm::Attribute::getWithMemoryEffects(
        Module->getContext(),
        llvm::MemoryEffects::createFromIntValue(static_cast<uint32_t>(Value)));
  else {
    llvm::Attribute::AttrKind Kind = llvm::Attribute::getAttrKindFromName(Name);
    if (Kind != llvm::Attribute::None)
      Attribute = llvm::Attribute::get(Module->getContext(), Kind, Value);
    else
      Attribute = llvm::Attribute::get(Module->getContext(), Name);
  }
  return P->Store.addAttribute(Attribute);
}

Handle Builder::attributeType(llvm::StringRef Name, Handle Type) {
  llvm::Type *ValueType = P->Store.type(Type);
  if (!ValueType) {
    P->setError("invalid attribute type handle");
    return InvalidHandle;
  }
  llvm::Attribute Attribute = llvm::Attribute::get(Module->getContext(), Name);
  if (Name == "byval")
    Attribute =
        llvm::Attribute::getWithByValType(Module->getContext(), ValueType);
  else if (Name == "byref")
    Attribute =
        llvm::Attribute::getWithByRefType(Module->getContext(), ValueType);
  else if (Name == "sret")
    Attribute =
        llvm::Attribute::getWithStructRetType(Module->getContext(), ValueType);
  else if (Name == "preallocated")
    Attribute = llvm::Attribute::getWithPreallocatedType(Module->getContext(),
                                                         ValueType);
  else if (Name == "elementtype")
    Attribute = llvm::Attribute::get(Module->getContext(),
                                     llvm::Attribute::ElementType, ValueType);
  return P->Store.addAttribute(Attribute);
}

Handle Builder::attributeAlignment(uint64_t Alignment) {
  return attributeInteger("align", Alignment);
}

Handle Builder::attributeMemory(unsigned Kind) {
  llvm::MemoryEffects Effects = llvm::MemoryEffects::none();
  switch (Kind) {
  case 1:
    Effects = llvm::MemoryEffects::readOnly();
    break;
  case 2:
    Effects = llvm::MemoryEffects::writeOnly();
    break;
  case 3:
    Effects = llvm::MemoryEffects::argMemOnly();
    break;
  case 4:
    Effects = llvm::MemoryEffects::inaccessibleMemOnly();
    break;
  case 5:
    Effects = llvm::MemoryEffects::otherMemOnly();
    break;
  default:
    Effects = llvm::MemoryEffects::none();
    break;
  }
  return P->Store.addAttribute(
      llvm::Attribute::getWithMemoryEffects(Module->getContext(), Effects));
}

Handle Builder::attributeCaptures(unsigned Captures) {
  llvm::CaptureInfo Info =
      Captures ? llvm::CaptureInfo::all() : llvm::CaptureInfo::none();
  return P->Store.addAttribute(
      llvm::Attribute::getWithCaptureInfo(Module->getContext(), Info));
}

Handle Builder::attributeAllocSize(llvm::ArrayRef<uint32_t> Sizes) {
  if (Sizes.empty() || Sizes.size() > 2) {
    P->setError("allocsize expects one or two indices");
    return InvalidHandle;
  }
  return P->Store.addAttribute(llvm::Attribute::getWithAllocSizeArgs(
      Module->getContext(), Sizes[0],
      Sizes.size() == 2 ? std::optional<unsigned>(Sizes[1]) : std::nullopt));
}

Handle Builder::attributeAllocFamily(llvm::StringRef Family) {
  return attributeString("alloc-family", Family);
}

Handle Builder::attributeRange(uint64_t Start, uint64_t End) {
  llvm::ConstantRange Range(llvm::APInt(64, Start), llvm::APInt(64, End));
  return P->Store.addAttribute(llvm::Attribute::get(
      Module->getContext(), llvm::Attribute::Range, Range));
}

Handle Builder::attributeVScaleRange(uint32_t Min, uint32_t Max) {
  return P->Store.addAttribute(
      llvm::Attribute::getWithVScaleRangeArgs(Module->getContext(), Min, Max));
}

Handle Builder::attributeUWTable(unsigned Kind) {
  return P->Store.addAttribute(llvm::Attribute::getWithUWTableKind(
      Module->getContext(), static_cast<llvm::UWTableKind>(Kind)));
}

Handle Builder::attributeNoFPClass(uint64_t Mask) {
  return P->Store.addAttribute(llvm::Attribute::getWithNoFPClass(
      Module->getContext(), static_cast<llvm::FPClassTest>(Mask)));
}

Handle Builder::attributeDenormal(llvm::StringRef Mode) {
  return attributeString("denormal-fp-math", Mode);
}

Handle Builder::attributeAllocKind(uint64_t Mask) {
  return P->Store.addAttribute(llvm::Attribute::getWithAllocKind(
      Module->getContext(), static_cast<llvm::AllocFnKind>(Mask)));
}

} // namespace pllvm::builder
