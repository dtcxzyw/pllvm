// SPDX-License-Identifier: Apache-2.0

#include "SemaProcMacroContext.h"

namespace pllvm {

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcTypeConstructorCall(ProcMacroContext &Context,
                                        llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.integer_type") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    uint64_t Bits = procInt(Args[0]);
    if (Bits == 0 || Bits > (1u << 23)) {
      reportBuilderError(Location, {"integer type width is out of range"});
      return Result;
    }
    return toHandle(Module.Types.addInteger(static_cast<unsigned>(Bits)));
  }
  if (Callee == "@pllvm.float_type") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    uint64_t Kind = procInt(Args[0]);
    if (Kind > static_cast<uint64_t>(semir::FloatKind::PPC_FP128)) {
      reportBuilderError(Location, {"float type kind is out of range"});
      return Result;
    }
    return toHandle(Module.Types.addFloat(static_cast<semir::FloatKind>(Kind)));
  }
  if (Callee == "@pllvm.pointer_type") {
    unsigned AddressSpace = Args.empty() ? 0 : procInt(Args[0]);
    return toHandle(Module.Types.addPointer(AddressSpace));
  }
  if (Callee == "@pllvm.array_type") {
    if (!Context.require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::ArrayElement, Location);
    return toHandle(Module.Types.addArray(Element, procInt(Args[1])));
  }
  if (Callee == "@pllvm.vector_type") {
    if (!Context.require(2) || Args[0].ValueKind != ProcValue::Kind::Type ||
        Args[1].ValueKind != ProcValue::Kind::Integer)
      return Result;
    bool Scalable = Args.size() > 2 && procInt(Args[2]) != 0;
    if (procInt(Args[1]) == 0) {
      reportBuilderError(Location, {"vector length must be nonzero"});
      return Result;
    }
    semir::TypeId Element(Args[0].ID);
    validateTypePosition(Element, TypePosition::VectorElement, Location);
    return toHandle(
        Module.Types.addVector(Element, procInt(Args[1]), Scalable));
  }
  if (Callee == "@pllvm.struct_type") {
    if (!Context.require(2) ||
        !Context.listElementsAre(0, ProcValue::Kind::Type) ||
        !Context.listIdsInRange(0, Module.Types.size()) ||
        Args[1].ValueKind != ProcValue::Kind::Integer) {
      reportBuilderError(Location,
                         {"struct_type expects a type list and packed flag"});
      return Result;
    }
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      if (!validateTypePosition(Field, TypePosition::StructField, Location))
        return Result;
      Fields.push_back(Field);
    }
    return toHandle(
        Module.Types.addStruct(Fields, procInt(Args[1]) != 0, semir::NameId()));
  }
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcConstantCall(ProcMacroContext &Context,
                                 llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.constant_apint" ||
      Callee == "@pllvm.constant_float_bits") {
    if (!Context.require(2) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(static_cast<uint32_t>(Args[0].ID));
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_apint") {
      unsigned Bits = 64;
      if (Module.Types.get(Type).Kind == semir::TypeKind::Integer ||
          Module.Types.get(Type).Kind == semir::TypeKind::Byte)
        Bits = Module.Types.get(Type).Data0;
      llvm::StringRef Text = Context.symbolText(1);
      if (Text.starts_with("0x") || Text.starts_with("0X"))
        Text = Text.drop_front(2);
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Text, 16));
    } else {
      unsigned Width =
          Args.size() > 2 ? static_cast<unsigned>(procInt(Args[2])) : 64;
      llvm::APInt Bits(Width ? Width : 64, procInt(Args[1]));
      const semir::Type &TypeRecord = Module.Types.get(Type);
      if (TypeRecord.Kind != semir::TypeKind::Float) {
        reportBuilderError(
            Location, {"constant_float_bits requires a floating-point type"});
        return Result;
      }
      llvm::APFloat Value(
          getFloatSemantics(static_cast<semir::FloatKind>(TypeRecord.Data0)),
          Bits);
      Constant = Module.Constants.addFloat(Type, Value);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  if (Callee == "@pllvm.constant_int" || Callee == "@pllvm.constant_zero" ||
      Callee == "@pllvm.undef" || Callee == "@pllvm.poison") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Type)
      return Result;
    semir::TypeId Type(Args[0].ID);
    semir::ConstantId Constant;
    if (Callee == "@pllvm.constant_int") {
      uint64_t Value = Args.size() > 1 ? procInt(Args[1]) : 0;
      unsigned Bits = Module.Types.get(Type).Kind == semir::TypeKind::Integer
                          ? Module.Types.get(Type).Data0
                          : 64;
      Constant = Module.Constants.addInteger(Type, llvm::APInt(Bits, Value));
    } else if (Callee == "@pllvm.constant_zero") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Zero, Type);
    } else if (Callee == "@pllvm.undef") {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Undef, Type);
    } else {
      Constant = Module.Constants.addSimple(semir::ConstantKind::Poison, Type);
    }
    semir::ValueId Value = Module.Values.add(semir::ValueKind::Constant, Type,
                                             Constant.getRawEncoding());
    Result.ValueKind = ProcValue::Kind::Value;
    Result.ID = Value.getRawEncoding();
    return Result;
  }
  return std::nullopt;
}

std::optional<Sema::Impl::ProcValue>
Sema::Impl::evalProcTypeDefinitionCall(ProcMacroContext &Context,
                                       llvm::StringRef Callee) {
  auto &Args = Context.Args;
  TokenIndex Location = Context.Location;
  ProcValue Result;
  if (Callee == "@pllvm.void_type" || Callee == "@pllvm.label_type" ||
      Callee == "@pllvm.token_type" || Callee == "@pllvm.metadata_type" ||
      Callee == "@pllvm.x86_amx_type") {
    if (Callee == "@pllvm.void_type")
      return toHandle(Module.VoidType);
    if (Callee == "@pllvm.label_type")
      return toHandle(Module.LabelType);
    if (Callee == "@pllvm.token_type")
      return toHandle(Module.TokenType);
    if (Callee == "@pllvm.metadata_type")
      return toHandle(Module.MetadataType);
    return toHandle(Module.Types.addX86AMX());
  }
  if (Callee == "@pllvm.byte_type") {
    if (!Context.require(1) || Args[0].ValueKind != ProcValue::Kind::Integer)
      return Result;
    uint64_t Bits = procInt(Args[0]);
    if (Bits == 0 || Bits > (1u << 23)) {
      reportBuilderError(Location, {"byte type width is out of range"});
      return Result;
    }
    return toHandle(Module.Types.addByte(static_cast<unsigned>(Bits)));
  }
  if (Callee == "@pllvm.target_ext_type") {
    if (!Context.require(1) ||
        (Args.size() > 1 &&
         (!Context.listElementsAre(1, ProcValue::Kind::Type) ||
          !Context.listIdsInRange(1, Module.Types.size()))) ||
        (Args.size() > 2 &&
         !Context.listElementsAre(2, ProcValue::Kind::Integer))) {
      reportBuilderError(Location,
                         {"target_ext_type expects a name and type lists"});
      return Result;
    }
    llvm::SmallVector<semir::TypeId, 0> Types;
    llvm::SmallVector<uint32_t, 0> Integers;
    if (Args.size() > 1 && Args[1].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[1].Elements) {
        if (Id >= Module.Types.size()) {
          reportBuilderError(Location,
                             {"target extension type parameter is invalid"});
          return Result;
        }
        Types.push_back(semir::TypeId(static_cast<uint32_t>(Id)));
      }
    if (Args.size() > 2 && Args[2].ValueKind == ProcValue::Kind::List)
      for (uint64_t Id : Args[2].Elements)
        Integers.push_back(static_cast<uint32_t>(Id));
    return toHandle(Module.Types.addTargetExt(
        Module.Names.add(Context.symbolText(0)), Types, Integers));
  }
  if (Callee == "@pllvm.struct_type_named") {
    if (!Context.require(3) ||
        !Context.listElementsAre(0, ProcValue::Kind::Type) ||
        !Context.listIdsInRange(0, Module.Types.size()) ||
        Args[1].ValueKind != ProcValue::Kind::Integer ||
        Args[2].ValueKind != ProcValue::Kind::String || Args[2].Text.empty()) {
      reportBuilderError(
          Location,
          {"struct_type_named expects a type list, packed flag, and name"});
      return Result;
    }
    semir::NameId Name = Module.Names.add(Args[2].Text);
    semir::TypeId Type = Module.Types.addNamedStruct(Name);
    if (!Options.ModulePath.empty())
      Module.Types.setStructModule(Type, Module.Names.add(Options.ModulePath));
    llvm::SmallVector<semir::TypeId, 0> Fields;
    for (uint64_t Id : Args[0].Elements) {
      semir::TypeId Field(static_cast<uint32_t>(Id));
      if (!validateTypePosition(Field, TypePosition::StructField, Location))
        return Result;
      Fields.push_back(Field);
    }
    Module.Types.setStructBody(Type, Fields, procInt(Args[1]) != 0);
    if (!NamedTypes.count(Args[2].Text)) {
      NamedTypes[Args[2].Text] = Type;
      Module.ExportedTypes.push_back({Name, Type});
    }
    return toHandle(Type);
  }
  return std::nullopt;
}

} // namespace pllvm
