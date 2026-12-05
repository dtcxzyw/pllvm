// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JIT.h"

#include "JITRuntime.h"

#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"
#include "pllvm/Meta/ValueABI.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/Twine.h"
#include "llvm/ExecutionEngine/Orc/AbsoluteSymbols.h"
#include "llvm/ExecutionEngine/Orc/Core.h"
#include "llvm/ExecutionEngine/Orc/ExecutorProcessControl.h"
#include "llvm/ExecutionEngine/Orc/LLJIT.h"
#include "llvm/ExecutionEngine/Orc/ThreadSafeModule.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Mangler.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/Threading.h"

#include <atomic>
#include <string>

namespace pllvm::meta {

namespace {

std::atomic<uint64_t> JITCallCount{0};

} // namespace

/// Copies the pending builder error into an owning string. Query the length
/// first so long diagnostics are preserved rather than truncated.
static std::string takePendingBuilderError() {
  size_t Length = static_cast<size_t>(pllvmPendingError(nullptr, 0));
  if (Length == 0)
    return {};
  std::string Message(Length + 1, '\0');
  pllvmPendingError(Message.data(), Message.size());
  Message.resize(Length);
  return Message;
}

static void initializeNativeTarget() {
  static llvm::once_flag Flag;
  llvm::call_once(Flag, [] {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
  });
}

namespace {

template <auto Function> struct BuilderThunk;

template <typename Result, typename... Args,
          Result (*Function)(void *, Args...)>
struct BuilderThunk<Function> {
  static Result call(Args... CallArgs) {
    return Function(builder::Builder::getCurrent(), CallArgs...);
  }
};

} // namespace

static void registerBuilderSymbols(llvm::orc::LLJIT &Jit) {
  llvm::orc::ExecutionSession &Session = Jit.getExecutionSession();
  const llvm::DataLayout &DL = Jit.getDataLayout();
  llvm::orc::SymbolMap Symbols;
  Symbols.reserve(600);
  auto Add = [&](llvm::StringRef Name, auto *Function) {
    llvm::orc::ExecutorAddr Address =
        llvm::orc::ExecutorAddr::fromPtr(Function);
    auto Define = [&](llvm::StringRef Symbol) {
      Symbols[Session.intern(Symbol)] = {Address,
                                         llvm::JITSymbolFlags::Exported};
    };
    Define(Name);
    // Mach-O and 32-bit COFF object files prefix global symbols. JITLink looks
    // up the mangled spelling, so register both names.
    llvm::SmallString<64> Mangled;
    llvm::Mangler::getNameWithPrefix(Mangled, Name, DL);
    if (llvm::StringRef(Mangled) != Name)
      Define(Mangled);
  };
  auto AddBoth = [&](llvm::StringRef Dotted, llvm::StringRef Plain,
                     auto *Function) {
    Add(Dotted, Function);
    Add(Plain, Function);
    if (Dotted.starts_with("pllvm.")) {
      llvm::SmallString<64> Meta("pllvm.meta.");
      Meta.append(Dotted.begin() + 6, Dotted.end());
      Add(Meta, Function);
    }
  };
  AddBoth("pllvm.current_module", "pllvm_current_module", &pllvmCurrentModule);
  AddBoth("pllvm.set_current_builder", "pllvm_builder_set_current",
          &pllvmBuilderSetCurrent);
  AddBoth("pllvm.integer_type", "pllvm_integer_type", &pllvmIntegerType);
  AddBoth("pllvm.float_type", "pllvm_builder_float_type",
          &BuilderThunk<&pllvmBuilderFloatType>::call);
  AddBoth("pllvm.pointer_type", "pllvm_builder_pointer_type",
          &BuilderThunk<&pllvmBuilderPointerType>::call);
  AddBoth("pllvm.array_type", "pllvm_builder_array_type",
          &BuilderThunk<&pllvmBuilderArrayType>::call);
  AddBoth("pllvm.vector_type", "pllvm_builder_vector_type",
          &BuilderThunk<&pllvmBuilderVectorType>::call);
  AddBoth("pllvm.struct_type", "pllvm_builder_struct_type",
          &BuilderThunk<&pllvmBuilderStructType>::call);
  AddBoth("pllvm.struct_type_named", "pllvm_builder_struct_type_named",
          &BuilderThunk<&pllvmBuilderStructTypeNamed>::call);
  AddBoth("pllvm.constant_float_bits", "pllvm_builder_constant_float_bits",
          &BuilderThunk<&pllvmBuilderConstantFloatBits>::call);
  AddBoth("pllvm.function_type", "pllvm_function_type", &pllvmFunctionType);
  AddBoth("pllvm.function", "pllvm_function", &pllvmFunction);
  AddBoth("pllvm.global", "pllvm_global", &pllvmGlobal);
  AddBoth("pllvm.block", "pllvm_block", &pllvmBlock);
  AddBoth("pllvm.param", "pllvm_param", &pllvmParam);
  AddBoth("pllvm.add", "pllvm_add", &pllvmAdd);
  AddBoth("pllvm.sub", "pllvm_sub", &pllvmSub);
  AddBoth("pllvm.mul", "pllvm_mul", &pllvmMul);
  AddBoth("pllvm.attribute", "pllvm_attribute", &pllvmAttribute);
  AddBoth("pllvm.metadata_string", "pllvm_metadata_string",
          &pllvmMetadataString);
  AddBoth("pllvm.metadata_int", "pllvm_metadata_int", &pllvmMetadataInt);
  AddBoth("pllvm.instruction", "pllvm_instruction", &pllvmInstruction);
  AddBoth("pllvm.attribute_string", "pllvm_attribute_string",
          &pllvmAttributeString);
  AddBoth("pllvm.attribute_int", "pllvm_attribute_int", &pllvmAttributeInt);
  AddBoth("pllvm.attribute_type", "pllvm_attribute_type", &pllvmAttributeType);
  AddBoth("pllvm.metadata_node", "pllvm_metadata_node", &pllvmMetadataNode);
  AddBoth("pllvm.attach_metadata", "pllvm_attach_metadata",
          &pllvmAttachMetadata);
  AddBoth("pllvm.named_metadata", "pllvm_named_metadata", &pllvmNamedMetadata);
  AddBoth("pllvm.ret", "pllvm_ret", &pllvmRet);
  AddBoth("pllvm.global_in_address_space",
          "pllvm_builder_global_in_address_space",
          &BuilderThunk<&pllvmBuilderGlobalInAddressSpace>::call);
  AddBoth("pllvm.constant_float", "pllvm_builder_constant_float",
          &BuilderThunk<&pllvmBuilderConstantFloat>::call);
  AddBoth("pllvm.constant_expr", "pllvm_builder_constant_expr",
          &BuilderThunk<&pllvmBuilderConstantExpr>::call);
  AddBoth("pllvm.alias", "pllvm_builder_alias",
          &BuilderThunk<&pllvmBuilderAlias>::call);
  AddBoth("pllvm.ifunc", "pllvm_builder_ifunc",
          &BuilderThunk<&pllvmBuilderIfunc>::call);
  AddBoth("pllvm.set_function_linkage", "pllvm_builder_set_function_linkage",
          &BuilderThunk<&pllvmBuilderSetFunctionLinkage>::call);
  AddBoth("pllvm.set_function_visibility",
          "pllvm_builder_set_function_visibility",
          &BuilderThunk<&pllvmBuilderSetFunctionVisibility>::call);
  AddBoth("pllvm.set_function_calling_conv",
          "pllvm_builder_set_function_calling_conv",
          &BuilderThunk<&pllvmBuilderSetFunctionCallingConv>::call);
  AddBoth("pllvm.set_function_dso_local",
          "pllvm_builder_set_function_dso_local",
          &BuilderThunk<&pllvmBuilderSetFunctionDsoLocal>::call);
  AddBoth("pllvm.set_function_unnamed_addr",
          "pllvm_builder_set_function_unnamed_addr",
          &BuilderThunk<&pllvmBuilderSetFunctionUnnamedAddr>::call);
  AddBoth("pllvm.set_function_section", "pllvm_builder_set_function_section",
          &BuilderThunk<&pllvmBuilderSetFunctionSection>::call);
  AddBoth("pllvm.set_function_comdat", "pllvm_builder_set_function_comdat",
          &BuilderThunk<&pllvmBuilderSetFunctionComdat>::call);
  AddBoth("pllvm.set_global_linkage", "pllvm_builder_set_global_linkage",
          &BuilderThunk<&pllvmBuilderSetGlobalLinkage>::call);
  AddBoth("pllvm.set_global_visibility", "pllvm_builder_set_global_visibility",
          &BuilderThunk<&pllvmBuilderSetGlobalVisibility>::call);
  AddBoth("pllvm.set_global_thread_local",
          "pllvm_builder_set_global_thread_local",
          &BuilderThunk<&pllvmBuilderSetGlobalThreadLocal>::call);
  AddBoth("pllvm.set_global_dso_local", "pllvm_builder_set_global_dso_local",
          &BuilderThunk<&pllvmBuilderSetGlobalDsoLocal>::call);
  AddBoth("pllvm.set_global_unnamed_addr",
          "pllvm_builder_set_global_unnamed_addr",
          &BuilderThunk<&pllvmBuilderSetGlobalUnnamedAddr>::call);
  AddBoth("pllvm.set_global_section", "pllvm_builder_set_global_section",
          &BuilderThunk<&pllvmBuilderSetGlobalSection>::call);
  AddBoth("pllvm.set_global_comdat", "pllvm_builder_set_global_comdat",
          &BuilderThunk<&pllvmBuilderSetGlobalComdat>::call);
  AddBoth("pllvm.set_global_alignment", "pllvm_builder_set_global_alignment",
          &BuilderThunk<&pllvmBuilderSetGlobalAlignment>::call);
  AddBoth("pllvm.set_global_externally_initialized",
          "pllvm_builder_set_global_externally_initialized",
          &BuilderThunk<&pllvmBuilderSetGlobalExternallyInitialized>::call);
  AddBoth("pllvm.set_global_initializer",
          "pllvm_builder_set_global_initializer",
          &BuilderThunk<&pllvmBuilderSetGlobalInitializer>::call);
  AddBoth("pllvm.add_return_attr", "pllvm_builder_add_return_attr",
          &BuilderThunk<&pllvmBuilderAddReturnAttr>::call);
  AddBoth("pllvm.add_param_attr", "pllvm_builder_add_param_attr",
          &BuilderThunk<&pllvmBuilderAddParamAttr>::call);
  AddBoth("pllvm.add_global_attr", "pllvm_builder_add_global_attr",
          &BuilderThunk<&pllvmBuilderAddGlobalAttr>::call);
  AddBoth("pllvm.constant_string", "pllvm_builder_constant_string",
          &BuilderThunk<&pllvmBuilderConstantString>::call);
  AddBoth("pllvm.constant_array", "pllvm_builder_constant_array",
          &BuilderThunk<&pllvmBuilderConstantArray>::call);
  AddBoth("pllvm.constant_struct", "pllvm_builder_constant_struct",
          &BuilderThunk<&pllvmBuilderConstantStruct>::call);
  AddBoth("pllvm.constant_vector", "pllvm_builder_constant_vector",
          &BuilderThunk<&pllvmBuilderConstantVector>::call);
  AddBoth("pllvm.constant_inline_asm", "pllvm_builder_constant_inline_asm",
          &BuilderThunk<&pllvmBuilderConstantInlineAsm>::call);
  AddBoth("pllvm.constant_block_address",
          "pllvm_builder_constant_block_address",
          &BuilderThunk<&pllvmBuilderConstantBlockAddress>::call);
  AddBoth("pllvm.metadata_distinct_node",
          "pllvm_builder_metadata_distinct_node",
          &BuilderThunk<&pllvmBuilderMetadataDistinctNode>::call);
  AddBoth("pllvm.metadata_float", "pllvm_builder_metadata_float",
          &BuilderThunk<&pllvmBuilderMetadataFloat>::call);
  AddBoth("pllvm.metadata_null", "pllvm_builder_metadata_null",
          &BuilderThunk<&pllvmBuilderMetadataNull>::call);
  AddBoth("pllvm.metadata_global", "pllvm_builder_metadata_global",
          &BuilderThunk<&pllvmBuilderMetadataGlobal>::call);
  AddBoth("pllvm.attach_value_metadata", "pllvm_builder_attach_value_metadata",
          &BuilderThunk<&pllvmBuilderAttachValueMetadata>::call);

  AddBoth("pllvm.add_function_attr", "pllvm_builder_add_function_attr",
          &BuilderThunk<&pllvmBuilderAddFunctionAttr>::call);
  AddBoth("pllvm.add_module_flag", "pllvm_builder_add_module_flag",
          &BuilderThunk<&pllvmBuilderAddModuleFlag>::call);
  AddBoth("pllvm.constant_int", "pllvm_builder_constant_int",
          &BuilderThunk<&pllvmBuilderConstantInt>::call);
  AddBoth("pllvm.function_name", "pllvm_builder_function_name",
          &BuilderThunk<&pllvmBuilderFunctionName>::call);
  AddBoth("pllvm.is_valid", "pllvm_builder_is_valid",
          &BuilderThunk<&pllvmBuilderIsValid>::call);
  AddBoth("pllvm.erase_function", "pllvm_builder_erase_function",
          &BuilderThunk<&pllvmBuilderEraseFunction>::call);
  AddBoth("pllvm.print", "pllvm_builder_print",
          &BuilderThunk<&pllvmBuilderPrint>::call);
  AddBoth("pllvm.last_error", "pllvm_builder_last_error",
          &BuilderThunk<&pllvmBuilderLastError>::call);
  AddBoth("pllvm.clear_error", "pllvm_builder_clear_error",
          &BuilderThunk<&pllvmBuilderClearError>::call);
  AddBoth("pllvm.di_file", "pllvm_di_file", &pllvmDiFile);
  AddBoth("pllvm.di_compile_unit", "pllvm_di_compile_unit",
          &pllvmDiCompileUnit);
  AddBoth("pllvm.di_basic_type", "pllvm_di_basic_type", &pllvmDiBasicType);
  AddBoth("pllvm.di_subroutine_type", "pllvm_di_subroutine_type",
          &pllvmDiSubroutineType);
  AddBoth("pllvm.di_composite_type", "pllvm_di_composite_type",
          &pllvmDiCompositeType);
  AddBoth("pllvm.di_member_type", "pllvm_di_member_type", &pllvmDiMemberType);
  AddBoth("pllvm.di_derived_type", "pllvm_di_derived_type",
          &pllvmDiDerivedType);
  AddBoth("pllvm.di_subprogram", "pllvm_di_subprogram", &pllvmDiSubprogram);
  AddBoth("pllvm.di_location", "pllvm_di_location", &pllvmDiLocation);
  AddBoth("pllvm.di_lexical_block", "pllvm_di_lexical_block",
          &pllvmDiLexicalBlock);
  AddBoth("pllvm.di_local_variable", "pllvm_di_local_variable",
          &pllvmDiLocalVariable);
  AddBoth("pllvm.attach_debug_location", "pllvm_attach_debug_location",
          &pllvmAttachDebugLocation);
  AddBoth("pllvm.attach_subprogram", "pllvm_attach_subprogram",
          &pllvmAttachSubprogram);
  AddBoth("pllvm.finalize_debug_info", "pllvm_finalize_debug_info",
          &pllvmFinalizeDebugInfo);
  AddBoth("pllvm.metadata_kind", "pllvm_metadata_kind", &pllvmMetadataKind);
  AddBoth("pllvm.metadata_operand_count", "pllvm_metadata_operand_count",
          &pllvmMetadataOperandCount);
  AddBoth("pllvm.metadata_operand", "pllvm_metadata_operand",
          &pllvmMetadataOperand);
  AddBoth("pllvm.metadata_string_value", "pllvm_metadata_string_value",
          &pllvmMetadataStringValue);
  AddBoth("pllvm.metadata_int_value", "pllvm_metadata_int_value",
          &pllvmMetadataIntValue);
  AddBoth("pllvm.instruction_metadata", "pllvm_instruction_metadata",
          &pllvmInstructionMetadata);
  AddBoth("pllvm.erase_instruction", "pllvm_builder_erase_instruction",
          &BuilderThunk<&pllvmBuilderEraseInstruction>::call);
  AddBoth("pllvm.erase_block", "pllvm_builder_erase_block",
          &BuilderThunk<&pllvmBuilderEraseBlock>::call);
  AddBoth("pllvm.erase_global", "pllvm_builder_erase_global",
          &BuilderThunk<&pllvmBuilderEraseGlobal>::call);
  AddBoth("pllvm.erase_metadata", "pllvm_builder_erase_metadata",
          &BuilderThunk<&pllvmBuilderEraseMetadata>::call);
  AddBoth("pllvm.erase_named_metadata", "pllvm_builder_erase_named_metadata",
          &BuilderThunk<&pllvmBuilderEraseNamedMetadata>::call);
  AddBoth("pllvm.replace_all_uses", "pllvm_builder_replace_all_uses",
          &BuilderThunk<&pllvmBuilderReplaceAllUses>::call);
  AddBoth("pllvm.module_triple", "pllvm_builder_module_triple",
          &BuilderThunk<&pllvmBuilderModuleTriple>::call);
  AddBoth("pllvm.module_data_layout", "pllvm_builder_module_data_layout",
          &BuilderThunk<&pllvmBuilderModuleDataLayout>::call);
  AddBoth("pllvm.set_module_data_layout",
          "pllvm_builder_set_module_data_layout",
          &BuilderThunk<&pllvmBuilderSetModuleDataLayout>::call);
  AddBoth("pllvm.add_call_function_attr",
          "pllvm_builder_add_call_function_attr",
          &BuilderThunk<&pllvmBuilderAddCallFunctionAttr>::call);
  AddBoth("pllvm.add_call_return_attr", "pllvm_builder_add_call_return_attr",
          &BuilderThunk<&pllvmBuilderAddCallReturnAttr>::call);
  AddBoth("pllvm.add_call_param_attr", "pllvm_builder_add_call_param_attr",
          &BuilderThunk<&pllvmBuilderAddCallParamAttr>::call);
  AddBoth("pllvm.add_operand_bundle", "pllvm_builder_add_operand_bundle",
          &BuilderThunk<&pllvmBuilderAddOperandBundle>::call);
  AddBoth("pllvm.error", "pllvm_error", &pllvmError);
  AddBoth("pllvm.verify_module", "pllvm_verify_module", &pllvmVerifyModule);

  AddBoth("pllvm.value_integer", "pllvm_meta_value_integer",
          &pllvmMetaValueInteger);
  AddBoth("pllvm.value_integer_width", "pllvm_meta_value_integer_width",
          &pllvmMetaValueIntegerWidth);
  AddBoth("pllvm.value_float", "pllvm_meta_value_float", &pllvmMetaValueFloat);
  AddBoth("pllvm.value_string", "pllvm_meta_value_string",
          &pllvmMetaValueString);
  AddBoth("pllvm.value_symbol", "pllvm_meta_value_symbol",
          &pllvmMetaValueSymbol);
  AddBoth("pllvm.value_list", "pllvm_meta_value_list", &pllvmMetaValueList);
  AddBoth("pllvm.value_aggregate", "pllvm_meta_value_aggregate",
          &pllvmMetaValueAggregate);
  AddBoth("pllvm.value_handle", "pllvm_meta_value_handle",
          &pllvmMetaValueHandle);
  AddBoth("pllvm.value_type", "pllvm_meta_value_type", &pllvmMetaValueType);
  AddBoth("pllvm.value_code", "pllvm_meta_value_code", &pllvmMetaValueCode);
  AddBoth("pllvm.value_kind", "pllvm_meta_value_kind", &pllvmMetaValueKind);
  AddBoth("pllvm.value_integer_data", "pllvm_meta_value_integer_data",
          &pllvmMetaValueIntegerData);
  AddBoth("pllvm.value_float_data", "pllvm_meta_value_float_data",
          &pllvmMetaValueFloatData);
  AddBoth("pllvm.value_text_data", "pllvm_meta_value_text_data",
          &pllvmMetaValueTextData);
  AddBoth("pllvm.value_text_length", "pllvm_meta_value_text_length",
          &pllvmMetaValueTextLength);
  AddBoth("pllvm.value_element_count", "pllvm_meta_value_element_count",
          &pllvmMetaValueElementCount);
  AddBoth("pllvm.value_element", "pllvm_meta_value_element",
          &pllvmMetaValueElement);
  AddBoth("pllvm.quote_begin", "pllvm_meta_quote_begin", &pllvmMetaQuoteBegin);
  AddBoth("pllvm.quote_append", "pllvm_meta_quote_append",
          &pllvmMetaQuoteAppend);
  AddBoth("pllvm.quote_splice", "pllvm_meta_quote_splice",
          &pllvmMetaQuoteSplice);
  AddBoth("pllvm.quote_merge", "pllvm_meta_quote_merge", &pllvmMetaQuoteMerge);
  AddBoth("pllvm.quote_merge_values", "pllvm_meta_quote_merge_values",
          &pllvmMetaQuoteMergeValues);
  AddBoth("pllvm.quote_finish", "pllvm_meta_quote_finish",
          &pllvmMetaQuoteFinish);
  AddBoth("pllvm.quote_size", "pllvm_meta_quote_size", &pllvmMetaQuoteSize);
  AddBoth("pllvm.quote_text", "pllvm_meta_quote_text", &pllvmMetaQuoteText);

  AddBoth("pllvm.type_kind", "pllvm_type_kind", &pllvmTypeKind);
  AddBoth("pllvm.type_size", "pllvm_type_size", &pllvmTypeSize);
  AddBoth("pllvm.type_align", "pllvm_type_align", &pllvmTypeAlign);
  AddBoth("pllvm.struct_field_count", "pllvm_struct_field_count",
          &pllvmStructFieldCount);
  AddBoth("pllvm.struct_field", "pllvm_struct_field", &pllvmStructField);
  AddBoth("pllvm.array_length", "pllvm_array_length", &pllvmArrayLength);
  AddBoth("pllvm.array_element", "pllvm_array_element", &pllvmArrayElement);
  AddBoth("pllvm.function_return", "pllvm_function_return",
          &pllvmFunctionReturn);
  AddBoth("pllvm.function_param_count", "pllvm_function_param_count",
          &pllvmFunctionParamCount);
  AddBoth("pllvm.function_param", "pllvm_function_param", &pllvmFunctionParam);
  AddBoth("pllvm.function_vararg", "pllvm_function_vararg",
          &pllvmFunctionVararg);
  AddBoth("pllvm.type_name", "pllvm_type_name", &pllvmTypeName);
  AddBoth("pllvm.br", "pllvm_br", &pllvmBr);
  AddBoth("pllvm.cond_br", "pllvm_cond_br", &pllvmCondBr);
  AddBoth("pllvm.icmp", "pllvm_icmp", &pllvmIcmp);
  AddBoth("pllvm.fcmp", "pllvm_fcmp", &pllvmFcmp);
  AddBoth("pllvm.fneg", "pllvm_fneg", &pllvmFneg);
  AddBoth("pllvm.call", "pllvm_call", &pllvmCall);
  AddBoth("pllvm.alloca", "pllvm_alloca", &pllvmAlloca);
  AddBoth("pllvm.load", "pllvm_load", &pllvmLoad);
  AddBoth("pllvm.store", "pllvm_store", &pllvmStore);
  AddBoth("pllvm.gep", "pllvm_gep", &pllvmGep);
  AddBoth("pllvm.cast", "pllvm_cast", &pllvmCast);
  AddBoth("pllvm.select", "pllvm_select", &pllvmSelect);
  AddBoth("pllvm.phi", "pllvm_phi", &pllvmPhi);
  AddBoth("pllvm.switch", "pllvm_switch", &pllvmSwitch);
  AddBoth("pllvm.indirect_br", "pllvm_indirect_br", &pllvmIndirectBr);
  AddBoth("pllvm.invoke", "pllvm_invoke", &pllvmInvoke);
  AddBoth("pllvm.callbr", "pllvm_callbr", &pllvmCallbr);
  AddBoth("pllvm.resume", "pllvm_resume", &pllvmResume);
  AddBoth("pllvm.unreachable", "pllvm_unreachable", &pllvmUnreachable);
  AddBoth("pllvm.fence", "pllvm_fence", &pllvmFence);
  AddBoth("pllvm.cmpxchg", "pllvm_cmpxchg", &pllvmCmpxchg);
  AddBoth("pllvm.atomicrmw", "pllvm_atomicrmw", &pllvmAtomicrmw);
  AddBoth("pllvm.extract_element", "pllvm_extract_element",
          &pllvmExtractElement);
  AddBoth("pllvm.insert_element", "pllvm_insert_element", &pllvmInsertElement);
  AddBoth("pllvm.shuffle_vector", "pllvm_shuffle_vector", &pllvmShuffleVector);
  AddBoth("pllvm.extract_value", "pllvm_extract_value", &pllvmExtractValue);
  AddBoth("pllvm.insert_value", "pllvm_insert_value", &pllvmInsertValue);
  AddBoth("pllvm.va_arg", "pllvm_va_arg", &pllvmVaArg);
  AddBoth("pllvm.landing_pad", "pllvm_landing_pad", &pllvmLandingPad);
  AddBoth("pllvm.catch_pad", "pllvm_catch_pad", &pllvmCatchPad);
  AddBoth("pllvm.cleanup_pad", "pllvm_cleanup_pad", &pllvmCleanupPad);
  AddBoth("pllvm.catch_switch", "pllvm_catch_switch", &pllvmCatchSwitch);
  AddBoth("pllvm.catch_ret", "pllvm_catch_ret", &pllvmCatchRet);
  AddBoth("pllvm.cleanup_ret", "pllvm_cleanup_ret", &pllvmCleanupRet);
  AddBoth("pllvm.freeze", "pllvm_freeze", &pllvmFreeze);
  AddBoth("pllvm.constant_zero", "pllvm_constant_zero", &pllvmConstantZero);
  AddBoth("pllvm.constant_null", "pllvm_constant_null", &pllvmConstantNull);
  AddBoth("pllvm.undef", "pllvm_undef", &pllvmUndef);
  AddBoth("pllvm.poison", "pllvm_poison", &pllvmPoison);
  if (llvm::Error Error = Jit.getMainJITDylib().define(
          llvm::orc::absoluteSymbols(std::move(Symbols)))) {
    llvm::consumeError(std::move(Error));
  }
}

struct JIT::Impl {
  std::unique_ptr<llvm::orc::LLJIT> JIT;
  llvm::orc::ThreadSafeContext Context;
};

JIT::JIT(std::unique_ptr<Impl> ImplPtr) : P(std::move(ImplPtr)) {}

JIT::~JIT() = default;

llvm::Expected<std::unique_ptr<JIT>> JIT::create() {
  initializeNativeTarget();
  auto JitOrErr = llvm::orc::LLJITBuilder().create();
  if (!JitOrErr)
    return JitOrErr.takeError();
  auto ImplPtr = std::make_unique<Impl>();
  ImplPtr->JIT = std::move(*JitOrErr);
  ImplPtr->Context =
      llvm::orc::ThreadSafeContext(std::make_unique<llvm::LLVMContext>());
  registerBuilderSymbols(*ImplPtr->JIT);
  registerJITRuntimeSymbols(*ImplPtr->JIT);
  return std::unique_ptr<JIT>(new JIT(std::move(ImplPtr)));
}

llvm::LLVMContext &JIT::getContext() {
  llvm::LLVMContext *Context = nullptr;
  P->Context.withContextDo(
      [&](llvm::LLVMContext *LlvmContext) { Context = LlvmContext; });
  assert(Context && "JIT context must be initialized");
  return *Context;
}

llvm::Error JIT::addModule(std::unique_ptr<llvm::Module> ModulePtr) {
  if (!ModulePtr)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "cannot add a null module to the JIT");
  if (&ModulePtr->getContext() != &getContext())
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "JIT module was built in a different LLVMContext");
  return P->JIT->addIRModule(
      P->JIT->getMainJITDylib(),
      llvm::orc::ThreadSafeModule(std::move(ModulePtr), P->Context));
}

llvm::Expected<uint64_t> JIT::lookup(llvm::StringRef Name) {
  auto SymbolOrErr = P->JIT->lookup(Name);
  if (!SymbolOrErr)
    return SymbolOrErr.takeError();
  return SymbolOrErr->getValue();
}

llvm::Expected<int64_t> JIT::callInt(llvm::StringRef Name,
                                     llvm::ArrayRef<int64_t> Arguments) {
  auto AddressOrErr = lookup(Name);
  if (!AddressOrErr)
    return AddressOrErr.takeError();
  using FunctionType = int64_t (*)(int64_t, int64_t, int64_t, int64_t);
  auto *FunctionPtr = reinterpret_cast<FunctionType>(*AddressOrErr);
  int64_t Values[4] = {0, 0, 0, 0};
  for (size_t I = 0; I != Arguments.size() && I != 4; ++I)
    Values[I] = Arguments[I];
  pllvmResetPendingError();
  int64_t Result = FunctionPtr(Values[0], Values[1], Values[2], Values[3]);
  ++JITCallCount;
  if (std::string Error = takePendingBuilderError(); !Error.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Error.c_str());
  return Result;
}

llvm::Expected<uint64_t> JIT::callUInt(llvm::StringRef Name,
                                       llvm::ArrayRef<uint64_t> Arguments) {
  auto AddressOrErr = lookup(Name);
  if (!AddressOrErr)
    return AddressOrErr.takeError();
  return callUInt(*AddressOrErr, Arguments);
}

llvm::Expected<uint64_t> JIT::callUInt(uint64_t Address,
                                       llvm::ArrayRef<uint64_t> Arguments) {
  using FunctionType = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
  auto *FunctionPtr = reinterpret_cast<FunctionType>(Address);
  uint64_t Values[4] = {0, 0, 0, 0};
  for (size_t I = 0; I != Arguments.size() && I != 4; ++I)
    Values[I] = Arguments[I];
  pllvmResetPendingError();
  uint64_t Result = FunctionPtr(Values[0], Values[1], Values[2], Values[3]);
  ++JITCallCount;
  if (std::string Error = takePendingBuilderError(); !Error.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Error.c_str());
  return Result;
}

uint64_t JIT::getCallCount() { return JITCallCount.load(); }

void JIT::resetCallCount() { JITCallCount.store(0); }

} // namespace pllvm::meta
