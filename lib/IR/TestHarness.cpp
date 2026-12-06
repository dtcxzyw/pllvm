// SPDX-License-Identifier: Apache-2.0

#include "TestHarness.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/Error.h"

namespace pllvm {

/// Installs a constant global, replacing an existing declaration. A harness
/// module declares the registry symbols for its own use, and compiling that
/// module with `--test` must define them instead of renaming the definition.
static llvm::Error installConstantGlobal(
    llvm::Module &LLVM, llvm::StringRef Name, llvm::Constant *Initializer,
    llvm::GlobalValue::LinkageTypes Linkage, llvm::Align Alignment) {
  llvm::GlobalVariable *Existing = LLVM.getNamedGlobal(Name);
  if (!Existing) {
    auto *Global = new llvm::GlobalVariable(LLVM, Initializer->getType(),
                                            /*isConstant=*/true, Linkage,
                                            Initializer, Name);
    Global->setAlignment(Alignment);
    return llvm::Error::success();
  }
  if (Existing->hasInitializer())
    return llvm::Error::success();
  if (Existing->getValueType() != Initializer->getType())
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "reserved symbol '%s' has an incompatible type", Name.str().c_str());
  Existing->setInitializer(Initializer);
  Existing->setLinkage(Linkage);
  Existing->setConstant(true);
  Existing->setAlignment(Alignment);
  return llvm::Error::success();
}

llvm::Error emitTestRegistry(const semir::Module &Module, llvm::Module &LLVM) {
  llvm::LLVMContext &Context = LLVM.getContext();
  llvm::PointerType *PointerType = llvm::PointerType::getUnqual(Context);
  llvm::Type *Int32Type = llvm::Type::getInt32Ty(Context);
  llvm::Type *Int64Type = llvm::Type::getInt64Ty(Context);
  // A harness module declares the registry with a named struct type. Reuse
  // the declared element type so an existing declaration can be turned into a
  // definition without changing the symbol's type.
  llvm::StructType *EntryType = nullptr;
  if (auto *Existing = LLVM.getNamedGlobal("pllvm.test.registry"))
    if (auto *Array = llvm::dyn_cast<llvm::ArrayType>(Existing->getValueType()))
      EntryType = llvm::dyn_cast<llvm::StructType>(Array->getElementType());
  if (EntryType && (EntryType->getNumElements() != 3 ||
                    EntryType->getElementType(0) != PointerType ||
                    EntryType->getElementType(1) != PointerType ||
                    EntryType->getElementType(2) != Int32Type))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "reserved symbol 'pllvm.test.registry' has an incompatible type");
  if (!EntryType)
    EntryType =
        llvm::StructType::get(Context, {PointerType, PointerType, Int32Type});

  llvm::SmallVector<llvm::Constant *, 8> Entries;
  unsigned Index = 0;
  for (const semir::Function &Function : Module.Functions) {
    if (!Function.IsTest || Function.IsDeclaration)
      continue;
    llvm::StringRef Name = Module.Names.get(Function.Name);
    llvm::Function *TestFunction = LLVM.getFunction(Name);
    if (!TestFunction)
      return llvm::createStringError(
          llvm::inconvertibleErrorCode(),
          "test function '%s' is missing from the lowered module",
          Name.str().c_str());

    auto *NameType =
        llvm::ArrayType::get(llvm::Type::getInt8Ty(Context), Name.size() + 1);
    auto *NameValue = new llvm::GlobalVariable(
        LLVM, NameType, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
        llvm::ConstantDataArray::getString(Context, Name),
        (llvm::Twine(".pllvm.test.name.") + llvm::Twine(Index)).str());
    NameValue->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
    NameValue->setAlignment(llvm::Align(1));

    uint32_t Flags = Function.IsTestIgnored ? 1 : 0;
    Entries.push_back(llvm::ConstantStruct::get(
        EntryType,
        {NameValue, TestFunction, llvm::ConstantInt::get(Int32Type, Flags)}));
    ++Index;
  }

  // The harness reads only `pllvm.test.count` entries. Keep a valid array type
  // even when a test binary has no tests so both registry symbols still exist
  // for the harness to reference.
  llvm::Constant *Initializer;
  if (Entries.empty()) {
    Initializer = llvm::ConstantArray::get(
        llvm::ArrayType::get(EntryType, 1),
        {llvm::ConstantStruct::get(EntryType,
                                   {llvm::ConstantPointerNull::get(PointerType),
                                    llvm::ConstantPointerNull::get(PointerType),
                                    llvm::ConstantInt::get(Int32Type, 0)})});
  } else {
    Initializer = llvm::ConstantArray::get(
        llvm::ArrayType::get(EntryType, Entries.size()), Entries);
  }
  // Empty registries are weak so a harness object and a test object that has
  // no tests can both provide one. A non-empty registry is the definition the
  // harness must bind to.
  llvm::GlobalValue::LinkageTypes Linkage =
      Entries.empty() ? llvm::GlobalValue::WeakAnyLinkage
                      : llvm::GlobalValue::ExternalLinkage;
  if (llvm::Error Error = installConstantGlobal(
          LLVM, "pllvm.test.registry", Initializer, Linkage, llvm::Align(8)))
    return Error;
  return installConstantGlobal(LLVM, "pllvm.test.count",
                               llvm::ConstantInt::get(Int64Type, Index),
                               Linkage, llvm::Align(8));
}

} // namespace pllvm
