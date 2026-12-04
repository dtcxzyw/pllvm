// SPDX-License-Identifier: Apache-2.0
#include "BuilderInternal.h"

#include "llvm/IR/DIBuilder.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm::builder {

namespace {

thread_local Builder *CurrentBuilder = nullptr;

} // namespace

Builder::Builder(llvm::LLVMContext &Context, llvm::StringRef ModuleName,
                 llvm::StringRef Triple)
    : P(std::make_unique<Impl>()),
      Module(std::make_unique<llvm::Module>(ModuleName, Context)) {
  if (!Triple.empty())
    Module->setTargetTriple(llvm::Triple(Triple));
}

Builder::~Builder() {
  if (CurrentBuilder == this)
    CurrentBuilder = nullptr;
}

Builder *Builder::createWithOwnedContext(llvm::StringRef ModuleName,
                                         llvm::StringRef Triple) {
  auto *Builder =
      new class Builder(*new llvm::LLVMContext(), ModuleName, Triple);
  Builder->OwnedContext =
      std::unique_ptr<llvm::LLVMContext>(&Builder->Module->getContext());
  return Builder;
}

Handle Builder::module() const { return makeHandle(ObjectKind::Module, 0); }

bool Builder::isValidHandle(Handle Handle) const {
  return P->Store.isValid(Handle);
}

bool Builder::verify(std::string &Error) {
  finalizeDebugInfoImpl();
  llvm::raw_string_ostream Stream(Error);
  bool Broken = llvm::verifyModule(*Module, &Stream);
  Stream.flush();
  return !Broken;
}

std::string Builder::print() {
  finalizeDebugInfoImpl();
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  Module->print(Stream, nullptr);
  return Text;
}

llvm::StringRef Builder::lastError() const { return P->Error; }

void Builder::setError(llvm::StringRef Message) { P->setError(Message); }

void Builder::clearError() { P->Error.clear(); }

std::unique_ptr<llvm::Module> Builder::takeModule() {
  finalizeDebugInfoImpl();
  DebugBuilder.reset();
  std::unique_ptr<llvm::Module> Result = std::move(Module);
  return Result;
}

Builder *Builder::setCurrent() {
  Builder *Previous = CurrentBuilder;
  CurrentBuilder = this;
  return Previous;
}

Builder *Builder::getCurrent() { return CurrentBuilder; }

} // namespace pllvm::builder
