// SPDX-License-Identifier: Apache-2.0
#include "pllvm/SemIR/SemIR.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/Support/ErrorHandling.h"

namespace pllvm {
namespace semir {

NameId NameStore::add(llvm::StringRef name) {
  auto it = Lookup.find(name);
  if (it != Lookup.end())
    return NameId(it->second);
  uint32_t index = static_cast<uint32_t>(Names.size());
  Names.push_back(name.str());
  Lookup[name] = index;
  return NameId(index);
}

llvm::StringRef NameStore::get(NameId id) const {
  if (!id.isValid() || id.getRawEncoding() >= Names.size())
    return {};
  return Names[id.getRawEncoding()];
}

TypeId TypeStore::add(Type type) {
  uint32_t index = static_cast<uint32_t>(Types.size());
  Types.push_back(type);
  return TypeId(index);
}

TypeId TypeStore::addVoid() {
  Type type;
  type.Kind = TypeKind::Void;
  return add(type);
}

TypeId TypeStore::addX86AMX() {
  Type type;
  type.Kind = TypeKind::X86AMX;
  return add(type);
}

TypeId TypeStore::addInteger(unsigned bits) {
  Type type;
  type.Kind = TypeKind::Integer;
  type.Data0 = bits;
  return add(type);
}

TypeId TypeStore::addByte(unsigned bits) {
  Type type;
  type.Kind = TypeKind::Byte;
  type.Data0 = bits;
  return add(type);
}

TypeId TypeStore::addFloat(FloatKind kind) {
  Type type;
  type.Kind = TypeKind::Float;
  type.Data0 = static_cast<uint32_t>(kind);
  return add(type);
}

TypeId TypeStore::addPointer(TypeId pointee, unsigned addressSpace) {
  Type type;
  type.Kind = TypeKind::Pointer;
  type.Data0 = pointee.getRawEncoding();
  type.Data1 = addressSpace;
  return add(type);
}

TypeId TypeStore::addArray(TypeId element, uint64_t count) {
  Type type;
  type.Kind = TypeKind::Array;
  type.Data0 = element.getRawEncoding();
  type.Data1 = static_cast<uint32_t>(count);
  return add(type);
}

TypeId TypeStore::addVector(TypeId element, uint64_t count, bool scalable) {
  Type type;
  type.Kind = TypeKind::Vector;
  type.Data0 = element.getRawEncoding();
  type.Data1 = static_cast<uint32_t>(count);
  type.Flags = scalable ? 1 : 0;
  return add(type);
}

TypeId TypeStore::addStruct(llvm::ArrayRef<TypeId> fields, bool packed,
                            NameId name) {
  uint32_t start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(fields.begin(), fields.end());
  Type type;
  type.Kind = TypeKind::Struct;
  type.Data0 = start;
  type.Data1 = static_cast<uint32_t>(fields.size());
  type.Data2 = name.getRawEncoding();
  type.Data3 = Id<TypeIdTag>::Invalid;
  type.Flags = packed ? 1 : 0;
  return add(type);
}

TypeId TypeStore::addNamedStruct(NameId name) {
  Type type;
  type.Kind = TypeKind::Struct;
  type.Data2 = name.getRawEncoding();
  type.Data3 = Id<TypeIdTag>::Invalid;
  type.Flags = 2; // opaque
  return add(type);
}

void TypeStore::setStructBody(TypeId id, llvm::ArrayRef<TypeId> fields,
                              bool packed) {
  Type &type = get(id);
  uint32_t start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(fields.begin(), fields.end());
  type.Kind = TypeKind::Struct;
  type.Data0 = start;
  type.Data1 = static_cast<uint32_t>(fields.size());
  type.Flags = packed ? 1 : 0;
}

void TypeStore::setStructOpaque(TypeId id, bool opaque) {
  Type &type = get(id);
  if (opaque)
    type.Flags |= 2;
  else
    type.Flags &= ~2;
}

void TypeStore::setStructModule(TypeId id, NameId module) {
  get(id).Data3 = module.isValid() ? module.getRawEncoding() : ~0u;
}

TypeId TypeStore::addTargetExt(NameId name, llvm::ArrayRef<TypeId> types,
                               llvm::ArrayRef<uint32_t> integers) {
  uint32_t typeStart = static_cast<uint32_t>(TypeList.size());
  TypeList.append(types.begin(), types.end());
  uint32_t integerStart = static_cast<uint32_t>(TargetExtIntegers.size());
  TargetExtIntegers.append(integers.begin(), integers.end());
  Type type;
  type.Kind = TypeKind::TargetExt;
  type.Data0 = name.getRawEncoding();
  type.Data1 = typeStart;
  type.Data2 = static_cast<uint32_t>(types.size());
  type.Data3 = integerStart;
  if (integers.size() > 0xffff)
    llvm_unreachable("target extension integer parameter count overflow");
  type.Reserved = static_cast<uint16_t>(integers.size());
  return add(type);
}

TypeId TypeStore::addFunction(TypeId result, llvm::ArrayRef<TypeId> params,
                              bool varArg) {
  uint32_t start = static_cast<uint32_t>(TypeList.size());
  TypeList.append(params.begin(), params.end());
  Type type;
  type.Kind = TypeKind::Function;
  type.Data0 = result.getRawEncoding();
  type.Data1 = start;
  type.Data2 = static_cast<uint32_t>(params.size());
  type.Flags = varArg ? 1 : 0;
  return add(type);
}

ConstantId ConstantStore::addInteger(TypeId type, const llvm::APInt &value) {
  uint32_t index = static_cast<uint32_t>(Integers.size());
  Integers.push_back(value);
  Constant constant;
  constant.Kind = ConstantKind::Integer;
  constant.Type = type;
  constant.Data0 = index;
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addFloat(TypeId type, const llvm::APFloat &value) {
  uint32_t index = static_cast<uint32_t>(Floats.size());
  Floats.push_back(value);
  Constant constant;
  constant.Kind = ConstantKind::Float;
  constant.Type = type;
  constant.Data0 = index;
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addSimple(ConstantKind kind, TypeId type) {
  Constant constant;
  constant.Kind = kind;
  constant.Type = type;
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addString(TypeId type, llvm::StringRef value) {
  uint32_t index = static_cast<uint32_t>(Strings.size());
  Strings.push_back(value.str());
  Constant constant;
  constant.Kind = ConstantKind::String;
  constant.Type = type;
  constant.Data0 = index;
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addAggregate(ConstantKind kind, TypeId type,
                                       llvm::ArrayRef<ConstantId> elements) {
  uint32_t start = static_cast<uint32_t>(Elements.size());
  Elements.append(elements.begin(), elements.end());
  Constant constant;
  constant.Kind = kind;
  constant.Type = type;
  constant.Data0 = start;
  constant.Data1 = static_cast<uint32_t>(elements.size());
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addGlobal(TypeId type, GlobalId global) {
  Constant constant;
  constant.Kind = ConstantKind::Global;
  constant.Type = type;
  constant.Data0 = global.getRawEncoding();
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addInlineAsm(TypeId type, llvm::StringRef asmString,
                                       llvm::StringRef constraints,
                                       bool sideEffects) {
  uint32_t asmIndex = static_cast<uint32_t>(Strings.size());
  Strings.push_back(asmString.str());
  uint32_t constraintIndex = static_cast<uint32_t>(Strings.size());
  Strings.push_back(constraints.str());
  Constant constant;
  constant.Kind = ConstantKind::InlineAsm;
  constant.Type = type;
  constant.Data0 = asmIndex;
  constant.Data1 = constraintIndex;
  constant.Data2 = sideEffects ? 1 : 0;
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addFunction(TypeId type, FunctionId function) {
  Constant constant;
  constant.Kind = ConstantKind::Function;
  constant.Type = type;
  constant.Data0 = function.getRawEncoding();
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

ConstantId ConstantStore::addExpr(TypeId type, unsigned opcode,
                                  llvm::ArrayRef<ConstantId> operands) {
  uint32_t start = static_cast<uint32_t>(Elements.size());
  Elements.append(operands.begin(), operands.end());
  Constant constant;
  constant.Kind = ConstantKind::Expr;
  constant.Type = type;
  constant.Data0 = opcode;
  constant.Data1 = start;
  constant.Data2 = static_cast<uint32_t>(operands.size());
  uint32_t id = static_cast<uint32_t>(Constants.size());
  Constants.push_back(constant);
  return ConstantId(id);
}

const llvm::APInt &ConstantStore::getInteger(ConstantId id) const {
  return Integers[get(id).Data0];
}

const llvm::APFloat &ConstantStore::getFloat(ConstantId id) const {
  return Floats[get(id).Data0];
}

llvm::StringRef ConstantStore::getString(ConstantId id) const {
  return Strings[get(id).Data0];
}
llvm::StringRef ConstantStore::getInlineAsmConstraints(ConstantId id) const {
  return Strings[Constants[id.getRawEncoding()].Data1];
}

void ConstantStore::remapFunctions(llvm::ArrayRef<uint32_t> remap) {
  for (Constant &constant : Constants) {
    if (constant.Kind != ConstantKind::Function)
      continue;
    if (constant.Data0 < remap.size() && remap[constant.Data0] != ~0u)
      constant.Data0 = remap[constant.Data0];
  }
}

llvm::ArrayRef<ConstantId> ConstantStore::getElements(ConstantId id) const {
  const Constant &constant = get(id);
  uint32_t start =
      constant.Kind == ConstantKind::Expr ? constant.Data1 : constant.Data0;
  uint32_t count =
      constant.Kind == ConstantKind::Expr ? constant.Data2 : constant.Data1;
  if (start > Elements.size() || count > Elements.size() - start)
    return {};
  return llvm::ArrayRef<ConstantId>(Elements).slice(start, count);
}

ValueId ValueStore::add(ValueKind kind, TypeId type, uint32_t data) {
  uint32_t index = static_cast<uint32_t>(Values.size());
  Value value;
  value.Kind = kind;
  value.Type = type;
  value.Data = data;
  Values.push_back(value);
  return ValueId(index);
}

InstId InstStore::add(Opcode kind, TypeId type,
                      llvm::ArrayRef<ValueId> operands, NodeId parseNode,
                      uint16_t flags) {
  uint32_t instIndex = static_cast<uint32_t>(Insts.size());
  uint32_t operandStart = static_cast<uint32_t>(Operands.size());
  Operands.append(operands.begin(), operands.end());
  OperandRange range;
  range.Start = operandStart;
  range.Count = static_cast<uint32_t>(operands.size());
  OperandRanges.push_back(range);

  Inst inst;
  inst.Kind = kind;
  inst.Flags = flags;
  inst.Type = type;
  inst.Operands = instIndex;
  inst.ParseNode = parseNode;
  Insts.push_back(inst);
  Extras.emplace_back();
  ReturnAttributes.emplace_back();
  ArgumentAttributes.emplace_back();
  return InstId(instIndex);
}

void InstStore::addMetadataAttachment(InstId id,
                                      MetadataAttachment attachment) {
  InstExtra &extra = getExtra(id);
  extra.MetadataStart = static_cast<uint32_t>(MetadataAttachments.size());
  MetadataAttachments.push_back(attachment);
  extra.MetadataCount = 1;
}

void InstStore::addOperandBundle(InstId id, NameId tag,
                                 llvm::ArrayRef<ValueId> inputs) {
  InstExtra &extra = getExtra(id);
  OperandBundle bundle;
  bundle.Tag = tag;
  bundle.InputStart = static_cast<uint32_t>(BundleInputs.size());
  bundle.InputCount = static_cast<uint32_t>(inputs.size());
  BundleInputs.append(inputs.begin(), inputs.end());
  if (extra.BundleCount == 0)
    extra.BundleStart = static_cast<uint32_t>(OperandBundles.size());
  ++extra.BundleCount;
  OperandBundles.push_back(bundle);
}

void InstStore::addAttribute(InstId id, AttributeId attribute) {
  InstExtra &extra = getExtra(id);
  if (extra.AttributeCount == 0)
    extra.AttributeStart = static_cast<uint32_t>(InstructionAttributes.size());
  ++extra.AttributeCount;
  InstructionAttributes.push_back(attribute);
}

llvm::ArrayRef<AttributeId> InstStore::getAttributes(InstId id) const {
  const InstExtra &extra = getExtra(id);
  return llvm::ArrayRef<AttributeId>(InstructionAttributes)
      .slice(extra.AttributeStart, extra.AttributeCount);
}

void InstStore::setReturnAttributes(InstId id,
                                    llvm::ArrayRef<AttributeId> attributes) {
  if (id.getRawEncoding() >= ReturnAttributes.size())
    return;
  ReturnAttributes[id.getRawEncoding()].assign(attributes.begin(),
                                               attributes.end());
}

llvm::ArrayRef<AttributeId> InstStore::getReturnAttributes(InstId id) const {
  if (id.getRawEncoding() >= ReturnAttributes.size())
    return {};
  return ReturnAttributes[id.getRawEncoding()];
}

void InstStore::setArgumentAttributes(InstId id, size_t argument,
                                      llvm::ArrayRef<AttributeId> attributes) {
  if (id.getRawEncoding() >= ArgumentAttributes.size())
    return;
  auto &arguments = ArgumentAttributes[id.getRawEncoding()];
  if (arguments.size() <= argument)
    arguments.resize(argument + 1);
  arguments[argument].assign(attributes.begin(), attributes.end());
}

llvm::ArrayRef<AttributeId>
InstStore::getArgumentAttributes(InstId id, size_t argument) const {
  if (id.getRawEncoding() >= ArgumentAttributes.size())
    return {};
  const auto &arguments = ArgumentAttributes[id.getRawEncoding()];
  if (argument >= arguments.size())
    return {};
  return arguments[argument];
}

llvm::ArrayRef<OperandBundle> InstStore::getOperandBundles(InstId id) const {
  const InstExtra &extra = getExtra(id);
  return llvm::ArrayRef<OperandBundle>(OperandBundles)
      .slice(extra.BundleStart, extra.BundleCount);
}

void InstStore::setIndices(InstId id, llvm::ArrayRef<unsigned> indices) {
  InstExtra &extra = getExtra(id);
  extra.IndexStart = static_cast<uint32_t>(Indices.size());
  extra.IndexCount = static_cast<uint32_t>(indices.size());
  Indices.append(indices.begin(), indices.end());
}

llvm::ArrayRef<unsigned> InstStore::getIndices(InstId id) const {
  const InstExtra &extra = getExtra(id);
  return llvm::ArrayRef<unsigned>(Indices).slice(extra.IndexStart,
                                                 extra.IndexCount);
}

void InstStore::setOperands(InstId id, llvm::ArrayRef<ValueId> operands) {
  OperandRange &range = OperandRanges[id.getRawEncoding()];
  range.Start = static_cast<uint32_t>(Operands.size());
  range.Count = static_cast<uint32_t>(operands.size());
  Operands.append(operands.begin(), operands.end());
}

llvm::ArrayRef<ValueId> InstStore::getOperands(InstId id) const {
  const OperandRange &range = OperandRanges[id.getRawEncoding()];
  return llvm::ArrayRef<ValueId>(Operands).slice(range.Start, range.Count);
}

uint32_t InstStore::getOperandCount(InstId id) const {
  return OperandRanges[id.getRawEncoding()].Count;
}

BlockId BlockStore::add(NameId name, FunctionId parent) {
  Block block;
  block.Name = name;
  block.Parent = parent;
  uint32_t id = static_cast<uint32_t>(Blocks.size());
  Blocks.push_back(std::move(block));
  return BlockId(id);
}

AttributeId AttributeStore::add(Attribute attribute) {
  uint32_t id = static_cast<uint32_t>(Attributes.size());
  Attributes.push_back(attribute);
  return AttributeId(id);
}

MetadataId MetadataStore::add(Metadata metadata) {
  uint32_t id = static_cast<uint32_t>(MetadataNodes.size());
  MetadataNodes.push_back(metadata);
  return MetadataId(id);
}

} // namespace semir
} // namespace pllvm
