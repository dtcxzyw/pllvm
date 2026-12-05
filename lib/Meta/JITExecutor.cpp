// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JITExecutor.h"

#include "EngineCache.h"
#include "JITExecutorInternal.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"

#include <memory>
#include <string>
#include <utility>

extern "C" void pllvmMetaJitResetError();

namespace pllvm::meta {

llvm::Error Compiler::compile(const FunctionDefinition &Definition,
                              llvm::ArrayRef<Value> Arguments,
                              llvm::StringRef FunctionName,
                              unsigned &ParameterCount, bool &VarArg) {
  CompileError.clear();
  I8 = Builder.integerType(8);
  I1 = Builder.integerType(1);
  I64 = Builder.integerType(64);
  Ptr = Builder.pointerType();
  if (I8 == builder::InvalidHandle || I1 == builder::InvalidHandle ||
      I64 == builder::InvalidHandle || Ptr == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT types");
  Emitter = std::make_unique<BuilderEmitter>(RuntimeRef, Builder, I64, Ptr, I8,
                                             I1, FunctionName);
  builder::Handle FunctionType = Builder.functionType(I64, {Ptr});
  builder::Handle Function = Builder.function(FunctionType, FunctionName);
  if (Function == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT function");
  builder::Handle Entry = Builder.block(Function, "entry");
  if (Entry == builder::InvalidHandle)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot create meta JIT entry");
  auto Compiled = compileBody(Definition, Function, Entry, Arguments,
                              ParameterCount, VarArg);
  if (!Compiled) {
    std::string Error = llvm::toString(Compiled.takeError());
    if (!CompileError.empty())
      Error = CompileError;
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Error.c_str());
  }
  if (!*Compiled)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta function has no return");
  for (const DeferredPhiIncoming &Deferred : DeferredPhiIncomings) {
    auto Found = Values.find(Deferred.Name);
    if (Found == Values.end())
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "unresolved phi incoming value '" +
                                         Deferred.Name + "'");
    if (!Builder.setPhiIncoming(Deferred.Phi, Deferred.Index, Found->second))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "cannot resolve phi incoming value '" +
                                         Deferred.Name + "'");
  }
  std::string Error;
  if (!Builder.verify(Error))
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT verification: " + Error);
  return llvm::Error::success();
}

JITExecutor::JITExecutor(Runtime &Runtime, DiagnosticEngine &Diagnostics)
    : RuntimeRef(Runtime) {
  (void)Diagnostics;
}

llvm::Expected<Value> JITExecutor::execute(const FunctionDefinition &Definition,
                                           llvm::ArrayRef<Value> Arguments) {
  EngineCache Cache;
  return executeWithCache(RuntimeRef, Cache, Definition, Arguments);
}

llvm::Expected<Value> executeWithCache(Runtime &Runtime, EngineCache &Cache,
                                       const FunctionDefinition &Definition,
                                       llvm::ArrayRef<Value> Arguments) {
  if (!Cache.Jit) {
    auto JitOrErr = JIT::create();
    if (!JitOrErr)
      return JitOrErr.takeError();
    Cache.Jit = std::move(*JitOrErr);
  }

  llvm::SmallString<128> Key;
  appendDefinitionKey(Key, Definition);
  auto Cached = Cache.Functions.find(Key);
  uint64_t Address = 0;
  if (Cached != Cache.Functions.end()) {
    // The parameter count is fixed by the definition, so a cached body only
    // accepts the argument count it was compiled with.
    if (Arguments.size() < Cached->second.ParameterCount ||
        (!Cached->second.VarArg &&
         Cached->second.ParameterCount != Arguments.size()))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "meta argument count mismatch");
    Address = Cached->second.Address;
  } else {
    llvm::SmallString<32> SymbolName;
    llvm::raw_svector_ostream(SymbolName)
        << "__pllvm_meta_jit_" << Cache.NextFunctionId++;
    builder::Builder Builder(Cache.Jit->getContext(), "pllvm-meta");
    Compiler Compiler(Runtime, Builder);
    unsigned ParameterCount = 0;
    bool VarArg = false;
    auto Compiled = Compiler.compile(Definition, Arguments, SymbolName,
                                     ParameterCount, VarArg);
    if (Compiled)
      return Compiled;
    auto Module = Builder.takeModule();
    if (llvm::Error Error = Cache.Jit->addModule(std::move(Module)))
      return Error;
    // Resolve the entry once so warm executions do not repeat the symbol
    // lookup.
    auto AddressOrErr = Cache.Jit->lookup(SymbolName);
    if (!AddressOrErr)
      return AddressOrErr.takeError();
    Address = *AddressOrErr;
    Cache.Functions.try_emplace(
        Key, CompiledDefinition{Address, ParameterCount, VarArg});
  }

  llvm::SmallVector<uint64_t, 8> Boxed;
  Boxed.reserve(Arguments.size());
  for (const Value &Argument : Arguments)
    Boxed.push_back(boxValue(Argument));
  pllvmMetaJitResetError();
  auto Result = Cache.Jit->callUInt(
      Address,
      {static_cast<uint64_t>(reinterpret_cast<uintptr_t>(Boxed.data()))});
  if (!Result)
    return Result.takeError();
  if (std::string ErrorMessage = takePendingMetaJitError();
      !ErrorMessage.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   ErrorMessage.c_str());
  if (Definition.ReturnKind == ValueKind::Void)
    return Value{};
  Value *MetaValue = getValue(*Result);
  if (!MetaValue)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "meta JIT returned an invalid value");
  Value ResultValue = *MetaValue;
  if (Definition.ReturnKind == ValueKind::Integer &&
      ResultValue.Kind == ValueKind::Integer && Definition.ReturnBits != 0)
    ResultValue.Integer =
        ResultValue.Integer.sextOrTrunc(Definition.ReturnBits);
  return ResultValue;
}

} // namespace pllvm::meta
