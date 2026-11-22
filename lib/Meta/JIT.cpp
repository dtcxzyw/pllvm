// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JIT.h"

#include "pllvm/IR/BuilderABI.h"

#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/ExecutorProcessControl.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/TargetSelect.h"

#include <atomic>

namespace pllvm::meta {

namespace {

std::atomic<uint64_t> JITCallCount{0};

void initializeNativeTarget() {
  static bool initialized = false;
  if (initialized)
    return;
  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  llvm::InitializeNativeTargetAsmParser();
  initialized = true;
}

void registerBuilderSymbols(llvm::orc::LLJIT &jit) {
  llvm::orc::ExecutionSession &session = jit.getExecutionSession();
  llvm::orc::SymbolMap symbols;
  auto add = [&](llvm::StringRef name, auto *function) {
    llvm::orc::ExecutorAddr address =
        llvm::orc::ExecutorAddr::fromPtr(function);
    symbols[session.intern(name)] = {address, llvm::JITSymbolFlags::Exported};
  };
  auto addBoth = [&](llvm::StringRef dotted, llvm::StringRef plain,
                     auto *function) {
    add(dotted, function);
    add(plain, function);
  };
  addBoth("pllvm.current_module", "pllvm_current_module",
          &pllvm_current_module);
  addBoth("pllvm.integer_type", "pllvm_integer_type", &pllvm_integer_type);
  addBoth("pllvm.function_type", "pllvm_function_type", &pllvm_function_type);
  addBoth("pllvm.function", "pllvm_function", &pllvm_function);
  addBoth("pllvm.global", "pllvm_global", &pllvm_global);
  addBoth("pllvm.block", "pllvm_block", &pllvm_block);
  addBoth("pllvm.param", "pllvm_param", &pllvm_param);
  addBoth("pllvm.add", "pllvm_add", &pllvm_add);
  addBoth("pllvm.sub", "pllvm_sub", &pllvm_sub);
  addBoth("pllvm.mul", "pllvm_mul", &pllvm_mul);
  addBoth("pllvm.attribute", "pllvm_attribute", &pllvm_attribute);
  addBoth("pllvm.metadata_string", "pllvm_metadata_string",
          &pllvm_metadata_string);
  addBoth("pllvm.metadata_int", "pllvm_metadata_int", &pllvm_metadata_int);
  addBoth("pllvm.instruction", "pllvm_instruction", &pllvm_instruction);
  addBoth("pllvm.attribute_string", "pllvm_attribute_string",
          &pllvm_attribute_string);
  addBoth("pllvm.attribute_int", "pllvm_attribute_int", &pllvm_attribute_int);
  addBoth("pllvm.attribute_type", "pllvm_attribute_type",
          &pllvm_attribute_type);
  addBoth("pllvm.metadata_node", "pllvm_metadata_node", &pllvm_metadata_node);
  addBoth("pllvm.attach_metadata", "pllvm_attach_metadata",
          &pllvm_attach_metadata);
  addBoth("pllvm.named_metadata", "pllvm_named_metadata",
          &pllvm_named_metadata);
  addBoth("pllvm.ret", "pllvm_ret", &pllvm_ret);
  addBoth("pllvm.di_file", "pllvm_di_file", &pllvm_di_file);
  addBoth("pllvm.di_compile_unit", "pllvm_di_compile_unit",
          &pllvm_di_compile_unit);
  addBoth("pllvm.di_basic_type", "pllvm_di_basic_type", &pllvm_di_basic_type);
  addBoth("pllvm.di_subroutine_type", "pllvm_di_subroutine_type",
          &pllvm_di_subroutine_type);
  addBoth("pllvm.di_composite_type", "pllvm_di_composite_type",
          &pllvm_di_composite_type);
  addBoth("pllvm.di_member_type", "pllvm_di_member_type",
          &pllvm_di_member_type);
  addBoth("pllvm.di_derived_type", "pllvm_di_derived_type",
          &pllvm_di_derived_type);
  addBoth("pllvm.di_subprogram", "pllvm_di_subprogram", &pllvm_di_subprogram);
  addBoth("pllvm.di_location", "pllvm_di_location", &pllvm_di_location);
  addBoth("pllvm.di_lexical_block", "pllvm_di_lexical_block",
          &pllvm_di_lexical_block);
  addBoth("pllvm.di_local_variable", "pllvm_di_local_variable",
          &pllvm_di_local_variable);
  addBoth("pllvm.attach_debug_location", "pllvm_attach_debug_location",
          &pllvm_attach_debug_location);
  addBoth("pllvm.attach_subprogram", "pllvm_attach_subprogram",
          &pllvm_attach_subprogram);
  addBoth("pllvm.finalize_debug_info", "pllvm_finalize_debug_info",
          &pllvm_finalize_debug_info);
  addBoth("pllvm.metadata_kind", "pllvm_metadata_kind", &pllvm_metadata_kind);
  addBoth("pllvm.metadata_operand_count", "pllvm_metadata_operand_count",
          &pllvm_metadata_operand_count);
  addBoth("pllvm.metadata_operand", "pllvm_metadata_operand",
          &pllvm_metadata_operand);
  addBoth("pllvm.metadata_string_value", "pllvm_metadata_string_value",
          &pllvm_metadata_string_value);
  addBoth("pllvm.metadata_int_value", "pllvm_metadata_int_value",
          &pllvm_metadata_int_value);
  addBoth("pllvm.instruction_metadata", "pllvm_instruction_metadata",
          &pllvm_instruction_metadata);
  addBoth("pllvm.error", "pllvm_error", &pllvm_error);
  addBoth("pllvm.verify_module", "pllvm_verify_module", &pllvm_verify_module);
  if (llvm::Error error = jit.getMainJITDylib().define(
          llvm::orc::absoluteSymbols(std::move(symbols)))) {
    llvm::consumeError(std::move(error));
  }
}

} // namespace

struct JIT::Impl {
  std::unique_ptr<llvm::orc::LLJIT> JIT;
  llvm::orc::ThreadSafeContext Context;
};

JIT::JIT(std::unique_ptr<Impl> impl) : P(std::move(impl)) {}

JIT::~JIT() = default;

llvm::Expected<std::unique_ptr<JIT>> JIT::create() {
  initializeNativeTarget();
  auto jitOrErr = llvm::orc::LLJITBuilder().create();
  if (!jitOrErr)
    return jitOrErr.takeError();
  auto impl = std::make_unique<Impl>();
  impl->JIT = std::move(*jitOrErr);
  impl->Context =
      llvm::orc::ThreadSafeContext(std::make_unique<llvm::LLVMContext>());
  registerBuilderSymbols(*impl->JIT);
  return std::unique_ptr<JIT>(new JIT(std::move(impl)));
}

llvm::LLVMContext &JIT::getContext() {
  llvm::LLVMContext *context = nullptr;
  P->Context.withContextDo([&](llvm::LLVMContext *value) { context = value; });
  assert(context && "JIT context must be initialized");
  return *context;
}

llvm::Error JIT::addModule(std::unique_ptr<llvm::Module> module) {
  if (!module)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot add a null module to the JIT");
  if (&module->getContext() != &getContext())
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "JIT module was built in a different LLVMContext");
  return P->JIT->addIRModule(
      P->JIT->getMainJITDylib(),
      llvm::orc::ThreadSafeModule(std::move(module), P->Context));
}

llvm::Expected<uint64_t> JIT::lookup(llvm::StringRef name) {
  auto symbolOrErr = P->JIT->lookup(name);
  if (!symbolOrErr)
    return symbolOrErr.takeError();
  return symbolOrErr->getValue();
}

llvm::Expected<int64_t> JIT::callInt(llvm::StringRef name,
                                     llvm::ArrayRef<int64_t> arguments) {
  auto addressOrErr = lookup(name);
  if (!addressOrErr)
    return addressOrErr.takeError();
  using Function = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  auto *function = reinterpret_cast<Function>(*addressOrErr);
  int64_t values[4] = {0, 0, 0, 0};
  for (size_t i = 0; i != arguments.size() && i != 4; ++i)
    values[i] = arguments[i];
  int64_t result = function(values[0], values[1], values[2], values[3]);
  ++JITCallCount;
  return result;
}

llvm::Expected<uint64_t> JIT::callUInt(llvm::StringRef name,
                                       llvm::ArrayRef<uint64_t> arguments) {
  auto addressOrErr = lookup(name);
  if (!addressOrErr)
    return addressOrErr.takeError();
  using Function = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
  auto *function = reinterpret_cast<Function>(*addressOrErr);
  uint64_t values[4] = {0, 0, 0, 0};
  for (size_t i = 0; i != arguments.size() && i != 4; ++i)
    values[i] = arguments[i];
  uint64_t result = function(values[0], values[1], values[2], values[3]);
  ++JITCallCount;
  return result;
}

uint64_t JIT::getCallCount() { return JITCallCount.load(); }

void JIT::resetCallCount() { JITCallCount.store(0); }

} // namespace pllvm::meta
