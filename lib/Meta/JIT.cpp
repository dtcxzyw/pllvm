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
    if (dotted.starts_with("pllvm.")) {
      std::string meta = ("pllvm.meta." + dotted.drop_front(6)).str();
      add(meta, function);
    }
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
  addBoth("pllvm.global_in_address_space",
          "pllvm_builder_global_in_address_space",
          &pllvm_builder_global_in_address_space);
  addBoth("pllvm.constant_float", "pllvm_builder_constant_float",
          &pllvm_builder_constant_float);
  addBoth("pllvm.constant_expr", "pllvm_builder_constant_expr",
          &pllvm_builder_constant_expr);
  addBoth("pllvm.alias", "pllvm_builder_alias", &pllvm_builder_alias);
  addBoth("pllvm.ifunc", "pllvm_builder_ifunc", &pllvm_builder_ifunc);
  addBoth("pllvm.set_function_linkage", "pllvm_builder_set_function_linkage",
          &pllvm_builder_set_function_linkage);
  addBoth("pllvm.set_function_visibility",
          "pllvm_builder_set_function_visibility",
          &pllvm_builder_set_function_visibility);
  addBoth("pllvm.set_function_calling_conv",
          "pllvm_builder_set_function_calling_conv",
          &pllvm_builder_set_function_calling_conv);
  addBoth("pllvm.set_function_dso_local",
          "pllvm_builder_set_function_dso_local",
          &pllvm_builder_set_function_dso_local);
  addBoth("pllvm.set_function_unnamed_addr",
          "pllvm_builder_set_function_unnamed_addr",
          &pllvm_builder_set_function_unnamed_addr);
  addBoth("pllvm.set_function_section", "pllvm_builder_set_function_section",
          &pllvm_builder_set_function_section);
  addBoth("pllvm.set_function_comdat", "pllvm_builder_set_function_comdat",
          &pllvm_builder_set_function_comdat);
  addBoth("pllvm.set_global_linkage", "pllvm_builder_set_global_linkage",
          &pllvm_builder_set_global_linkage);
  addBoth("pllvm.set_global_visibility", "pllvm_builder_set_global_visibility",
          &pllvm_builder_set_global_visibility);
  addBoth("pllvm.set_global_thread_local",
          "pllvm_builder_set_global_thread_local",
          &pllvm_builder_set_global_thread_local);
  addBoth("pllvm.set_global_dso_local", "pllvm_builder_set_global_dso_local",
          &pllvm_builder_set_global_dso_local);
  addBoth("pllvm.set_global_unnamed_addr",
          "pllvm_builder_set_global_unnamed_addr",
          &pllvm_builder_set_global_unnamed_addr);
  addBoth("pllvm.set_global_section", "pllvm_builder_set_global_section",
          &pllvm_builder_set_global_section);
  addBoth("pllvm.set_global_comdat", "pllvm_builder_set_global_comdat",
          &pllvm_builder_set_global_comdat);
  addBoth("pllvm.set_global_alignment", "pllvm_builder_set_global_alignment",
          &pllvm_builder_set_global_alignment);
  addBoth("pllvm.set_global_externally_initialized",
          "pllvm_builder_set_global_externally_initialized",
          &pllvm_builder_set_global_externally_initialized);
  addBoth("pllvm.set_global_initializer",
          "pllvm_builder_set_global_initializer",
          &pllvm_builder_set_global_initializer);
  addBoth("pllvm.add_return_attr", "pllvm_builder_add_return_attr",
          &pllvm_builder_add_return_attr);
  addBoth("pllvm.add_param_attr", "pllvm_builder_add_param_attr",
          &pllvm_builder_add_param_attr);
  addBoth("pllvm.add_global_attr", "pllvm_builder_add_global_attr",
          &pllvm_builder_add_global_attr);
  addBoth("pllvm.constant_string", "pllvm_builder_constant_string",
          &pllvm_builder_constant_string);
  addBoth("pllvm.constant_array", "pllvm_builder_constant_array",
          &pllvm_builder_constant_array);
  addBoth("pllvm.constant_struct", "pllvm_builder_constant_struct",
          &pllvm_builder_constant_struct);
  addBoth("pllvm.constant_vector", "pllvm_builder_constant_vector",
          &pllvm_builder_constant_vector);
  addBoth("pllvm.constant_inline_asm", "pllvm_builder_constant_inline_asm",
          &pllvm_builder_constant_inline_asm);
  addBoth("pllvm.constant_block_address",
          "pllvm_builder_constant_block_address",
          &pllvm_builder_constant_block_address);
  addBoth("pllvm.metadata_distinct_node",
          "pllvm_builder_metadata_distinct_node",
          &pllvm_builder_metadata_distinct_node);
  addBoth("pllvm.metadata_float", "pllvm_builder_metadata_float",
          &pllvm_builder_metadata_float);
  addBoth("pllvm.metadata_null", "pllvm_builder_metadata_null",
          &pllvm_builder_metadata_null);
  addBoth("pllvm.metadata_global", "pllvm_builder_metadata_global",
          &pllvm_builder_metadata_global);
  addBoth("pllvm.attach_value_metadata", "pllvm_builder_attach_value_metadata",
          &pllvm_builder_attach_value_metadata);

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

  addBoth("pllvm.type_kind", "pllvm_type_kind", &pllvm_type_kind);
  addBoth("pllvm.type_size", "pllvm_type_size", &pllvm_type_size);
  addBoth("pllvm.type_align", "pllvm_type_align", &pllvm_type_align);
  addBoth("pllvm.struct_field_count", "pllvm_struct_field_count",
          &pllvm_struct_field_count);
  addBoth("pllvm.struct_field", "pllvm_struct_field", &pllvm_struct_field);
  addBoth("pllvm.array_length", "pllvm_array_length", &pllvm_array_length);
  addBoth("pllvm.array_element", "pllvm_array_element", &pllvm_array_element);
  addBoth("pllvm.function_return", "pllvm_function_return",
          &pllvm_function_return);
  addBoth("pllvm.function_param_count", "pllvm_function_param_count",
          &pllvm_function_param_count);
  addBoth("pllvm.function_param", "pllvm_function_param",
          &pllvm_function_param);
  addBoth("pllvm.function_vararg", "pllvm_function_vararg",
          &pllvm_function_vararg);
  addBoth("pllvm.type_name", "pllvm_type_name", &pllvm_type_name);
  addBoth("pllvm.br", "pllvm_br", &pllvm_br);
  addBoth("pllvm.cond_br", "pllvm_cond_br", &pllvm_cond_br);
  addBoth("pllvm.icmp", "pllvm_icmp", &pllvm_icmp);
  addBoth("pllvm.fcmp", "pllvm_fcmp", &pllvm_fcmp);
  addBoth("pllvm.fneg", "pllvm_fneg", &pllvm_fneg);
  addBoth("pllvm.call", "pllvm_call", &pllvm_call);
  addBoth("pllvm.alloca", "pllvm_alloca", &pllvm_alloca);
  addBoth("pllvm.load", "pllvm_load", &pllvm_load);
  addBoth("pllvm.store", "pllvm_store", &pllvm_store);
  addBoth("pllvm.gep", "pllvm_gep", &pllvm_gep);
  addBoth("pllvm.cast", "pllvm_cast", &pllvm_cast);
  addBoth("pllvm.select", "pllvm_select", &pllvm_select);
  addBoth("pllvm.phi", "pllvm_phi", &pllvm_phi);
  addBoth("pllvm.switch", "pllvm_switch", &pllvm_switch);
  addBoth("pllvm.indirect_br", "pllvm_indirect_br", &pllvm_indirect_br);
  addBoth("pllvm.invoke", "pllvm_invoke", &pllvm_invoke);
  addBoth("pllvm.callbr", "pllvm_callbr", &pllvm_callbr);
  addBoth("pllvm.resume", "pllvm_resume", &pllvm_resume);
  addBoth("pllvm.unreachable", "pllvm_unreachable", &pllvm_unreachable);
  addBoth("pllvm.fence", "pllvm_fence", &pllvm_fence);
  addBoth("pllvm.cmpxchg", "pllvm_cmpxchg", &pllvm_cmpxchg);
  addBoth("pllvm.atomicrmw", "pllvm_atomicrmw", &pllvm_atomicrmw);
  addBoth("pllvm.extract_element", "pllvm_extract_element",
          &pllvm_extract_element);
  addBoth("pllvm.insert_element", "pllvm_insert_element",
          &pllvm_insert_element);
  addBoth("pllvm.shuffle_vector", "pllvm_shuffle_vector",
          &pllvm_shuffle_vector);
  addBoth("pllvm.extract_value", "pllvm_extract_value", &pllvm_extract_value);
  addBoth("pllvm.insert_value", "pllvm_insert_value", &pllvm_insert_value);
  addBoth("pllvm.va_arg", "pllvm_va_arg", &pllvm_va_arg);
  addBoth("pllvm.landing_pad", "pllvm_landing_pad", &pllvm_landing_pad);
  addBoth("pllvm.catch_pad", "pllvm_catch_pad", &pllvm_catch_pad);
  addBoth("pllvm.cleanup_pad", "pllvm_cleanup_pad", &pllvm_cleanup_pad);
  addBoth("pllvm.catch_switch", "pllvm_catch_switch", &pllvm_catch_switch);
  addBoth("pllvm.catch_ret", "pllvm_catch_ret", &pllvm_catch_ret);
  addBoth("pllvm.cleanup_ret", "pllvm_cleanup_ret", &pllvm_cleanup_ret);
  addBoth("pllvm.freeze", "pllvm_freeze", &pllvm_freeze);
  addBoth("pllvm.constant_zero", "pllvm_constant_zero", &pllvm_constant_zero);
  addBoth("pllvm.constant_null", "pllvm_constant_null", &pllvm_constant_null);
  addBoth("pllvm.undef", "pllvm_undef", &pllvm_undef);
  addBoth("pllvm.poison", "pllvm_poison", &pllvm_poison);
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
