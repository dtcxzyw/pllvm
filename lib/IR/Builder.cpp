// SPDX-License-Identifier: Apache-2.0
#include "pllvm/IR/Builder.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

namespace pllvm::builder {

namespace {

constexpr uint32_t kindOf(Handle handle) {
  return static_cast<uint32_t>(handle >> 32);
}
constexpr uint32_t slotOf(Handle handle) {
  return static_cast<uint32_t>(handle & 0xffffffffu) - 1;
}

Handle makeHandle(ObjectKind kind, uint32_t index) {
  return (static_cast<uint64_t>(kind) << 32) | (index + 1);
}

template <typename T>
T *lookup(llvm::SmallVectorImpl<T *> &objects, Handle handle, ObjectKind kind) {
  if (handle == InvalidHandle || kindOf(handle) != static_cast<uint32_t>(kind))
    return nullptr;
  uint32_t index = slotOf(handle);
  if (index >= objects.size())
    return nullptr;
  return objects[index];
}

thread_local Builder *CurrentBuilder = nullptr;

} // namespace

struct Builder::Impl {
  llvm::SmallVector<llvm::Type *, 0> Types;
  llvm::SmallVector<llvm::Function *, 0> Functions;
  llvm::SmallVector<llvm::GlobalVariable *, 0> Globals;
  llvm::SmallVector<llvm::BasicBlock *, 0> Blocks;
  llvm::SmallVector<llvm::Value *, 0> Values;
  llvm::SmallVector<llvm::Attribute, 0> Attributes;
  llvm::SmallVector<llvm::Metadata *, 0> Metadata;
  std::string Error;
  llvm::DenseMap<const llvm::Function *, unsigned> ParameterCounts;

  template <typename T>
  T *get(llvm::SmallVectorImpl<T *> &objects, Handle handle, ObjectKind kind) {
    return lookup(objects, handle, kind);
  }

  void setError(llvm::StringRef message) { Error = message.str(); }

  Handle addValue(llvm::Value *value) {
    if (!value)
      return InvalidHandle;
    Values.push_back(value);
    return makeHandle(ObjectKind::Value,
                      static_cast<uint32_t>(Values.size() - 1));
  }
};

Builder::Builder(llvm::LLVMContext &context, llvm::StringRef moduleName,
                 llvm::StringRef triple)
    : P(std::make_unique<Impl>()),
      Module(std::make_unique<llvm::Module>(moduleName, context)) {
  if (!triple.empty())
    Module->setTargetTriple(llvm::Triple(triple));
}

Builder::~Builder() {
  if (CurrentBuilder == this)
    CurrentBuilder = nullptr;
}

Builder *Builder::createWithOwnedContext(llvm::StringRef moduleName,
                                         llvm::StringRef triple) {
  auto *builder = new Builder(*new llvm::LLVMContext(), moduleName, triple);
  builder->OwnedContext =
      std::unique_ptr<llvm::LLVMContext>(&builder->Module->getContext());
  return builder;
}

Handle Builder::module() const { return makeHandle(ObjectKind::Module, 0); }

Handle Builder::integerType(unsigned bits) {
  if (bits == 0 || bits > (1u << 23)) {
    P->setError("invalid integer bit width");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::IntegerType::get(Module->getContext(), bits));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::floatType(unsigned kind) {
  llvm::Type *type = nullptr;
  switch (kind) {
  case 0:
    type = llvm::Type::getHalfTy(Module->getContext());
    break;
  case 1:
    type = llvm::Type::getBFloatTy(Module->getContext());
    break;
  case 2:
    type = llvm::Type::getFloatTy(Module->getContext());
    break;
  case 3:
    type = llvm::Type::getDoubleTy(Module->getContext());
    break;
  case 4:
    type = llvm::Type::getX86_FP80Ty(Module->getContext());
    break;
  case 5:
    type = llvm::Type::getFP128Ty(Module->getContext());
    break;
  case 6:
    type = llvm::Type::getPPC_FP128Ty(Module->getContext());
    break;
  default:
    P->setError("unknown floating-point kind");
    return InvalidHandle;
  }
  P->Types.push_back(type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::pointerType(unsigned addressSpace) {
  P->Types.push_back(
      llvm::PointerType::get(Module->getContext(), addressSpace));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::arrayType(Handle element, uint64_t count) {
  llvm::Type *type = P->get(P->Types, element, ObjectKind::Type);
  if (!type) {
    P->setError("invalid array element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(llvm::ArrayType::get(type, count));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::vectorType(Handle element, uint64_t count, bool scalable) {
  llvm::Type *type = P->get(P->Types, element, ObjectKind::Type);
  if (!type) {
    P->setError("invalid vector element type handle");
    return InvalidHandle;
  }
  P->Types.push_back(scalable ? static_cast<llvm::Type *>(
                                    llvm::ScalableVectorType::get(type, count))
                              : static_cast<llvm::Type *>(
                                    llvm::FixedVectorType::get(type, count)));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::structType(llvm::ArrayRef<Handle> fields, bool packed,
                           llvm::StringRef name) {
  llvm::SmallVector<llvm::Type *, 8> fieldTypes;
  for (Handle field : fields) {
    llvm::Type *type = P->get(P->Types, field, ObjectKind::Type);
    if (!type) {
      P->setError("invalid struct field type handle");
      return InvalidHandle;
    }
    fieldTypes.push_back(type);
  }
  llvm::StructType *type =
      name.empty()
          ? llvm::StructType::get(Module->getContext(), fieldTypes, packed)
          : llvm::StructType::create(Module->getContext(), name);
  if (!name.empty())
    type->setBody(fieldTypes, packed);
  P->Types.push_back(type);
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::functionType(Handle result, llvm::ArrayRef<Handle> params,
                             bool varArg) {
  llvm::Type *returnType = P->get(P->Types, result, ObjectKind::Type);
  if (!returnType) {
    P->setError("invalid function result type handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Type *, 8> parameterTypes;
  for (Handle parameter : params) {
    llvm::Type *type = P->get(P->Types, parameter, ObjectKind::Type);
    if (!type) {
      P->setError("invalid function parameter type handle");
      return InvalidHandle;
    }
    parameterTypes.push_back(type);
  }
  P->Types.push_back(
      llvm::FunctionType::get(returnType, parameterTypes, varArg));
  return makeHandle(ObjectKind::Type,
                    static_cast<uint32_t>(P->Types.size() - 1));
}

Handle Builder::function(Handle type, llvm::StringRef name, unsigned linkage) {
  auto *functionType = llvm::dyn_cast_or_null<llvm::FunctionType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!functionType) {
    P->setError("function handle requires a function type");
    return InvalidHandle;
  }
  auto *function = llvm::Function::Create(
      functionType, static_cast<llvm::GlobalValue::LinkageTypes>(linkage), name,
      Module.get());
  P->Functions.push_back(function);
  return makeHandle(ObjectKind::Function,
                    static_cast<uint32_t>(P->Functions.size() - 1));
}

Handle Builder::global(Handle type, llvm::StringRef name, bool isConstant) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid global type handle");
    return InvalidHandle;
  }
  auto *global = new llvm::GlobalVariable(*Module, valueType, isConstant,
                                          llvm::GlobalValue::ExternalLinkage,
                                          nullptr, name);
  P->Globals.push_back(global);
  return makeHandle(ObjectKind::Global,
                    static_cast<uint32_t>(P->Globals.size() - 1));
}

Handle Builder::block(Handle functionHandle, llvm::StringRef name) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return InvalidHandle;
  }
  llvm::BasicBlock *block =
      llvm::BasicBlock::Create(Module->getContext(), name, function);
  P->Blocks.push_back(block);
  return makeHandle(ObjectKind::Block,
                    static_cast<uint32_t>(P->Blocks.size() - 1));
}

Handle Builder::parameter(Handle blockHandle, Handle type,
                          llvm::StringRef name) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  if (!block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  if (!P->get(P->Types, type, ObjectKind::Type)) {
    P->setError("invalid parameter type handle");
    return InvalidHandle;
  }
  llvm::Function *function = block->getParent();
  unsigned &index = P->ParameterCounts[function];
  if (index >= function->arg_size()) {
    P->setError("function has no remaining parameter slots");
    return InvalidHandle;
  }
  llvm::Argument *argument = function->getArg(index++);
  if (!name.empty())
    argument->setName(name);
  return P->addValue(argument);
}

Handle Builder::attributeEnum(llvm::StringRef name) {
  llvm::Attribute attribute = llvm::Attribute::get(Module->getContext(), name);
  P->Attributes.push_back(attribute);
  return makeHandle(ObjectKind::Attribute,
                    static_cast<uint32_t>(P->Attributes.size() - 1));
}

bool Builder::addFunctionAttribute(Handle functionHandle, Handle attribute) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function ||
      kindOf(attribute) != static_cast<uint32_t>(ObjectKind::Attribute) ||
      slotOf(attribute) >= P->Attributes.size()) {
    P->setError("invalid function attribute handle");
    return false;
  }
  function->addFnAttr(P->Attributes[slotOf(attribute)]);
  return true;
}

Handle Builder::metadataString(llvm::StringRef text) {
  llvm::MDString *metadata = llvm::MDString::get(Module->getContext(), text);
  P->Metadata.push_back(metadata);
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

Handle Builder::metadataInteger(uint32_t value) {
  llvm::Metadata *metadata =
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
          llvm::Type::getInt32Ty(Module->getContext()), value));
  P->Metadata.push_back(metadata);
  return makeHandle(ObjectKind::Metadata,
                    static_cast<uint32_t>(P->Metadata.size() - 1));
}

bool Builder::addModuleFlag(Handle metadata, llvm::StringRef name,
                            unsigned behavior) {
  if (kindOf(metadata) != static_cast<uint32_t>(ObjectKind::Metadata) ||
      slotOf(metadata) >= P->Metadata.size()) {
    P->setError("invalid metadata handle");
    return false;
  }
  Module->addModuleFlag(static_cast<llvm::Module::ModFlagBehavior>(behavior),
                        name, P->Metadata[slotOf(metadata)]);
  return true;
}

llvm::StringRef Builder::functionName(Handle functionHandle) const {
  auto *function = lookup(const_cast<Impl *>(P.get())->Functions,
                          functionHandle, ObjectKind::Function);
  return function ? function->getName() : llvm::StringRef();
}

bool Builder::eraseFunction(Handle functionHandle) {
  llvm::Function *function =
      P->get(P->Functions, functionHandle, ObjectKind::Function);
  if (!function) {
    P->setError("invalid function handle");
    return false;
  }
  function->eraseFromParent();
  P->Functions[slotOf(functionHandle)] = nullptr;
  return true;
}

Handle Builder::constantInteger(Handle type, uint64_t value) {
  auto *integerType = llvm::dyn_cast_or_null<llvm::IntegerType>(
      P->get(P->Types, type, ObjectKind::Type));
  if (!integerType) {
    P->setError("constantInteger requires an integer type");
    return InvalidHandle;
  }
  return P->addValue(llvm::ConstantInt::get(
      integerType, llvm::APInt(integerType->getBitWidth(), value, true)));
}

Handle Builder::constantZero(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid constant type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::Constant::getNullValue(valueType));
}

Handle Builder::constantNull(Handle type) { return constantZero(type); }

Handle Builder::undef(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid undef type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::UndefValue::get(valueType));
}

Handle Builder::poison(Handle type) {
  llvm::Type *valueType = P->get(P->Types, type, ObjectKind::Type);
  if (!valueType) {
    P->setError("invalid poison type handle");
    return InvalidHandle;
  }
  return P->addValue(llvm::PoisonValue::get(valueType));
}

Handle Builder::instruction(unsigned opcode, Handle blockHandle,
                            llvm::ArrayRef<Handle> operands, Handle resultType,
                            llvm::StringRef name) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  if (!block) {
    P->setError("invalid block handle");
    return InvalidHandle;
  }
  llvm::SmallVector<llvm::Value *, 8> values;
  for (Handle operand : operands) {
    llvm::Value *value = P->get(P->Values, operand, ObjectKind::Value);
    if (!value &&
        kindOf(operand) == static_cast<uint32_t>(ObjectKind::Function))
      value = P->get(P->Functions, operand, ObjectKind::Function);
    if (!value) {
      P->setError("invalid operand handle");
      return InvalidHandle;
    }
    values.push_back(value);
  }
  llvm::Type *type = P->get(P->Types, resultType, ObjectKind::Type);
  llvm::IRBuilder<> builder(block);
  llvm::Value *result = nullptr;
  switch (opcode) {
  case llvm::Instruction::Add:
    result = builder.CreateAdd(values[0], values[1], name);
    break;
  case llvm::Instruction::Sub:
    result = builder.CreateSub(values[0], values[1], name);
    break;
  case llvm::Instruction::Mul:
    result = builder.CreateMul(values[0], values[1], name);
    break;
  case llvm::Instruction::UDiv:
    result = builder.CreateUDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::SDiv:
    result = builder.CreateSDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::URem:
    result = builder.CreateURem(values[0], values[1], name);
    break;
  case llvm::Instruction::SRem:
    result = builder.CreateSRem(values[0], values[1], name);
    break;
  case llvm::Instruction::And:
    result = builder.CreateAnd(values[0], values[1], name);
    break;
  case llvm::Instruction::Or:
    result = builder.CreateOr(values[0], values[1], name);
    break;
  case llvm::Instruction::Xor:
    result = builder.CreateXor(values[0], values[1], name);
    break;
  case llvm::Instruction::Shl:
    result = builder.CreateShl(values[0], values[1], name);
    break;
  case llvm::Instruction::LShr:
    result = builder.CreateLShr(values[0], values[1], name);
    break;
  case llvm::Instruction::AShr:
    result = builder.CreateAShr(values[0], values[1], name);
    break;
  case llvm::Instruction::FAdd:
    result = builder.CreateFAdd(values[0], values[1], name);
    break;
  case llvm::Instruction::FSub:
    result = builder.CreateFSub(values[0], values[1], name);
    break;
  case llvm::Instruction::FMul:
    result = builder.CreateFMul(values[0], values[1], name);
    break;
  case llvm::Instruction::FDiv:
    result = builder.CreateFDiv(values[0], values[1], name);
    break;
  case llvm::Instruction::FRem:
    result = builder.CreateFRem(values[0], values[1], name);
    break;
  case llvm::Instruction::ZExt:
    result = builder.CreateZExt(values[0], type, name);
    break;
  case llvm::Instruction::SExt:
    result = builder.CreateSExt(values[0], type, name);
    break;
  case llvm::Instruction::Trunc:
    result = builder.CreateTrunc(values[0], type, name);
    break;
  case llvm::Instruction::PtrToInt:
    result = builder.CreatePtrToInt(values[0], type, name);
    break;
  case llvm::Instruction::IntToPtr:
    result = builder.CreateIntToPtr(values[0], type, name);
    break;
  case llvm::Instruction::BitCast:
    result = builder.CreateBitCast(values[0], type, name);
    break;
  case llvm::Instruction::Load:
    result = builder.CreateLoad(type, values[0], name);
    break;
  case llvm::Instruction::Store:
    result = builder.CreateStore(values[0], values[1]);
    break;
  case llvm::Instruction::Select:
    result = builder.CreateSelect(values[0], values[1], values[2], name);
    break;
  case llvm::Instruction::Freeze:
    result = builder.CreateFreeze(values[0], name);
    break;
  case llvm::Instruction::Ret:
    result =
        values.empty() ? builder.CreateRetVoid() : builder.CreateRet(values[0]);
    break;
  case llvm::Instruction::UncondBr:
    result = builder.CreateBr(llvm::cast<llvm::BasicBlock>(values[0]));
    break;
  case llvm::Instruction::CondBr:
    result =
        builder.CreateCondBr(values[0], llvm::cast<llvm::BasicBlock>(values[1]),
                             llvm::cast<llvm::BasicBlock>(values[2]));
    break;
  case llvm::Instruction::Call: {
    if (values.empty()) {
      P->setError("call requires a callee");
      return InvalidHandle;
    }
    llvm::Value *callee = values[0];
    llvm::FunctionType *functionType = nullptr;
    if (auto *function = llvm::dyn_cast<llvm::Function>(callee))
      functionType = function->getFunctionType();
    else if (auto *function = llvm::dyn_cast<llvm::Function>(values[0]))
      functionType = function->getFunctionType();
    if (!functionType) {
      P->setError("call callee has no function type");
      return InvalidHandle;
    }
    llvm::SmallVector<llvm::Value *, 8> arguments(values.begin() + 1,
                                                  values.end());
    result = builder.CreateCall(functionType, callee, arguments, name);
    break;
  }
  default:
    P->setError("unsupported builder opcode");
    return InvalidHandle;
  }
  if (!result)
    return InvalidHandle;
  if (llvm::isa<llvm::Instruction>(result) && result->getType()->isVoidTy())
    return InvalidHandle;
  return P->addValue(result);
}

Handle Builder::ret(Handle blockHandle, Handle value) {
  return instruction(llvm::Instruction::Ret, blockHandle,
                     value == InvalidHandle ? llvm::ArrayRef<Handle>()
                                            : llvm::ArrayRef<Handle>(&value, 1),
                     InvalidHandle);
}

Handle Builder::br(Handle blockHandle, Handle target) {
  return instruction(llvm::Instruction::UncondBr, blockHandle,
                     llvm::ArrayRef<Handle>(&target, 1), InvalidHandle);
}

Handle Builder::condBr(Handle blockHandle, Handle condition, Handle trueTarget,
                       Handle falseTarget) {
  Handle operands[] = {condition, trueTarget, falseTarget};
  return instruction(llvm::Instruction::CondBr, blockHandle, operands,
                     InvalidHandle);
}

Handle Builder::add(Handle block, Handle lhs, Handle rhs,
                    llvm::StringRef name) {
  Handle operands[] = {lhs, rhs};
  return instruction(llvm::Instruction::Add, block, operands, InvalidHandle,
                     name);
}

Handle Builder::sub(Handle block, Handle lhs, Handle rhs,
                    llvm::StringRef name) {
  Handle operands[] = {lhs, rhs};
  return instruction(llvm::Instruction::Sub, block, operands, InvalidHandle,
                     name);
}

Handle Builder::mul(Handle block, Handle lhs, Handle rhs,
                    llvm::StringRef name) {
  Handle operands[] = {lhs, rhs};
  return instruction(llvm::Instruction::Mul, block, operands, InvalidHandle,
                     name);
}

Handle Builder::icmp(unsigned predicate, Handle blockHandle, Handle lhs,
                     Handle rhs) {
  llvm::BasicBlock *block = P->get(P->Blocks, blockHandle, ObjectKind::Block);
  llvm::Value *left = P->get(P->Values, lhs, ObjectKind::Value);
  llvm::Value *right = P->get(P->Values, rhs, ObjectKind::Value);
  if (!block || !left || !right) {
    P->setError("invalid icmp operand");
    return InvalidHandle;
  }
  llvm::IRBuilder<> builder(block);
  return P->addValue(builder.CreateICmp(
      static_cast<llvm::CmpInst::Predicate>(predicate), left, right));
}

Handle Builder::call(Handle block, Handle callee,
                     llvm::ArrayRef<Handle> arguments, llvm::StringRef name) {
  llvm::SmallVector<Handle, 8> operands;
  operands.push_back(callee);
  operands.append(arguments.begin(), arguments.end());
  return instruction(llvm::Instruction::Call, block, operands, InvalidHandle,
                     name);
}

bool Builder::verify(std::string &error) {
  llvm::raw_string_ostream stream(error);
  bool broken = llvm::verifyModule(*Module, &stream);
  stream.flush();
  return !broken;
}

std::string Builder::print() {
  std::string text;
  llvm::raw_string_ostream stream(text);
  Module->print(stream, nullptr);
  return text;
}

llvm::StringRef Builder::lastError() const { return P->Error; }

void Builder::setError(llvm::StringRef message) { P->setError(message); }

void Builder::clearError() { P->Error.clear(); }

std::unique_ptr<llvm::Module> Builder::takeModule() {
  return std::move(Module);
}

Builder *Builder::setCurrent() {
  Builder *previous = CurrentBuilder;
  CurrentBuilder = this;
  return previous;
}

Builder *Builder::getCurrent() { return CurrentBuilder; }

//===----------------------------------------------------------------------===//
// C ABI for JIT-compiled meta code and external builder clients.
//===----------------------------------------------------------------------===//

extern "C" {

void *pllvm_builder_create(const char *name, size_t nameLength,
                           const char *triple, size_t tripleLength) {
  return Builder::createWithOwnedContext(
      llvm::StringRef(name ? name : "", nameLength),
      llvm::StringRef(triple ? triple : "", tripleLength));
}

void pllvm_builder_destroy(void *opaque) {
  delete static_cast<Builder *>(opaque);
}

uint64_t pllvm_builder_module(void *opaque) {
  return opaque ? static_cast<Builder *>(opaque)->module() : InvalidHandle;
}

uint64_t pllvm_builder_integer_type(void *opaque, unsigned bits) {
  return opaque ? static_cast<Builder *>(opaque)->integerType(bits)
                : InvalidHandle;
}

uint64_t pllvm_builder_float_type(void *opaque, unsigned kind) {
  return opaque ? static_cast<Builder *>(opaque)->floatType(kind)
                : InvalidHandle;
}

uint64_t pllvm_builder_pointer_type(void *opaque, unsigned addressSpace) {
  return opaque ? static_cast<Builder *>(opaque)->pointerType(addressSpace)
                : InvalidHandle;
}

uint64_t pllvm_builder_array_type(void *opaque, uint64_t element,
                                  uint64_t count) {
  return opaque ? static_cast<Builder *>(opaque)->arrayType(element, count)
                : InvalidHandle;
}

uint64_t pllvm_builder_vector_type(void *opaque, uint64_t element,
                                   uint64_t count, int scalable) {
  return opaque ? static_cast<Builder *>(opaque)->vectorType(element, count,
                                                             scalable != 0)
                : InvalidHandle;
}

uint64_t pllvm_builder_struct_type(void *opaque, const uint64_t *fields,
                                   size_t count, int packed) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->structType(
      llvm::ArrayRef<uint64_t>(fields, count), packed != 0);
}

uint64_t pllvm_builder_function_type(void *opaque, uint64_t result,
                                     const uint64_t *params, size_t count,
                                     int varArg) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->functionType(
      result, llvm::ArrayRef<uint64_t>(params, count), varArg != 0);
}

uint64_t pllvm_builder_function(void *opaque, uint64_t type, const char *name,
                                size_t nameLength, unsigned linkage) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->function(
      type, llvm::StringRef(name ? name : "", nameLength), linkage);
}

uint64_t pllvm_builder_global(void *opaque, uint64_t type, const char *name,
                              size_t nameLength, int isConstant) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->global(
      type, llvm::StringRef(name ? name : "", nameLength), isConstant != 0);
}

uint64_t pllvm_builder_block(void *opaque, uint64_t function, const char *name,
                             size_t nameLength) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->block(
      function, llvm::StringRef(name ? name : "", nameLength));
}

uint64_t pllvm_builder_param(void *opaque, uint64_t block, uint64_t type,
                             const char *name, size_t nameLength) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->parameter(
      block, type, llvm::StringRef(name ? name : "", nameLength));
}

uint64_t pllvm_builder_constant_int(void *opaque, uint64_t type,
                                    uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->constantInteger(type, value)
                : InvalidHandle;
}

uint64_t pllvm_builder_instruction(void *opaque, unsigned opcode,
                                   uint64_t block, const uint64_t *operands,
                                   size_t count, uint64_t type) {
  if (!opaque)
    return InvalidHandle;
  return static_cast<Builder *>(opaque)->instruction(
      opcode, block, llvm::ArrayRef<uint64_t>(operands, count), type);
}

uint64_t pllvm_builder_ret(void *opaque, uint64_t block, uint64_t value) {
  return opaque ? static_cast<Builder *>(opaque)->ret(block, value)
                : InvalidHandle;
}

int pllvm_builder_verify(void *opaque) {
  if (!opaque)
    return 0;
  std::string error;
  return static_cast<Builder *>(opaque)->verify(error) ? 1 : 0;
}

uint64_t pllvm_builder_attribute_enum(void *opaque, const char *name,
                                      size_t nameLength) {
  return opaque ? static_cast<Builder *>(opaque)->attributeEnum(
                      llvm::StringRef(name ? name : "", nameLength))
                : InvalidHandle;
}

int pllvm_builder_add_function_attr(void *opaque, uint64_t function,
                                    uint64_t attribute) {
  return opaque && static_cast<Builder *>(opaque)->addFunctionAttribute(
                       function, attribute)
             ? 1
             : 0;
}

uint64_t pllvm_builder_metadata_int(void *opaque, uint32_t value) {
  return opaque ? static_cast<Builder *>(opaque)->metadataInteger(value)
                : InvalidHandle;
}

uint64_t pllvm_builder_metadata_string(void *opaque, const char *text,
                                       size_t textLength) {
  return opaque ? static_cast<Builder *>(opaque)->metadataString(
                      llvm::StringRef(text ? text : "", textLength))
                : InvalidHandle;
}

int pllvm_builder_add_module_flag(void *opaque, uint64_t metadata,
                                  const char *name, size_t nameLength,
                                  unsigned behavior) {
  return opaque && static_cast<Builder *>(opaque)->addModuleFlag(
                       metadata, llvm::StringRef(name ? name : "", nameLength),
                       behavior)
             ? 1
             : 0;
}

uint64_t pllvm_builder_function_name(void *opaque, uint64_t function,
                                     char *buffer, size_t capacity) {
  if (!opaque)
    return 0;
  llvm::StringRef name = static_cast<Builder *>(opaque)->functionName(function);
  if (buffer && capacity)
    std::memcpy(buffer, name.data(), std::min(name.size(), capacity - 1));
  if (buffer && capacity)
    buffer[std::min(name.size(), capacity - 1)] = '\0';
  return name.size();
}

// JIT-facing functions use the current builder. The JIT registers aliases with
// dots as well, matching the documented @pllvm.* spelling.
uint64_t pllvm_current_module() {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->module() : InvalidHandle;
}

uint64_t pllvm_integer_type(unsigned bits) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->integerType(bits) : InvalidHandle;
}

uint64_t pllvm_function_type(uint64_t result, const uint64_t *params,
                             size_t count, int varArg) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->functionType(
                   result, llvm::ArrayRef<uint64_t>(params, count), varArg != 0)
             : InvalidHandle;
}

uint64_t pllvm_function(uint64_t type, const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->function(
                       type, llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_global(uint64_t type, const char *name, size_t nameLength,
                      int isConstant) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->global(type,
                               llvm::StringRef(name ? name : "", nameLength),
                               isConstant != 0)
             : InvalidHandle;
}

uint64_t pllvm_block(uint64_t function, const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->block(function,
                                  llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_param(uint64_t block, uint64_t type, const char *name,
                     size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder
             ? builder->parameter(block, type,
                                  llvm::StringRef(name ? name : "", nameLength))
             : InvalidHandle;
}

uint64_t pllvm_add(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->add(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_sub(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->sub(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_mul(uint64_t block, uint64_t lhs, uint64_t rhs, const char *name,
                   size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->mul(block, lhs, rhs,
                                llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_attribute(const char *name, size_t nameLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->attributeEnum(
                       llvm::StringRef(name ? name : "", nameLength))
                 : InvalidHandle;
}

uint64_t pllvm_metadata_int(uint32_t value) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->metadataInteger(value) : InvalidHandle;
}

uint64_t pllvm_metadata_string(const char *text, size_t textLength) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->metadataString(
                       llvm::StringRef(text ? text : "", textLength))
                 : InvalidHandle;
}

uint64_t pllvm_ret(uint64_t block, uint64_t value) {
  Builder *builder = Builder::getCurrent();
  return builder ? builder->ret(block, value) : InvalidHandle;
}

uint64_t pllvm_error(const char *message, size_t length) {
  Builder *builder = Builder::getCurrent();
  if (!builder)
    return 0;
  // Reuse the builder error channel; empty input clears it.
  if (!message || length == 0)
    builder->clearError();
  else
    builder->setError(llvm::StringRef(message, length));
  return 0;
}

uint64_t pllvm_verify_module() {
  Builder *builder = Builder::getCurrent();
  if (!builder)
    return 0;
  std::string error;
  return builder->verify(error) ? 1 : 0;
}

} // extern "C"

} // namespace pllvm::builder
