// SPDX-License-Identifier: Apache-2.0
#include "CImportInternal.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"

#include <algorithm>
#include <functional>
#include <string>

namespace pllvm::codegen {

bool CImporter::Impl::buildCAbiSource(semir::TypeId ReturnType,
                                      llvm::ArrayRef<semir::TypeId> Params,
                                      std::string &Source, std::string &Error) {
  llvm::DenseMap<uint32_t, std::string> Names;
  std::string Declarations;
  unsigned Counter = 0;
  bool Supported = true;

  auto Fail = [&](llvm::StringRef Message) {
    if (Supported)
      Error = Message.str();
    Supported = false;
    return std::string("void");
  };
  std::function<std::string(semir::TypeId)> TypeName =
      [&](semir::TypeId Id) -> std::string {
    if (!Supported)
      return "void";
    const semir::Type &Type = Module.Types.get(Id);
    switch (Type.Kind) {
    case semir::TypeKind::Void:
      return "void";
    case semir::TypeKind::Integer:
      switch (Type.Data0) {
      case 1:
        return "_Bool";
      case 8:
        return "signed char";
      case 16:
        return "short";
      case 32:
        return "int";
      case 64:
        return "long long";
      case 128:
        return "__int128";
      default:
        return Fail("C export does not support integer width i" +
                    llvm::Twine(Type.Data0).str());
      }
    case semir::TypeKind::Float:
      switch (static_cast<semir::FloatKind>(Type.Data0)) {
      case semir::FloatKind::Float:
        return "float";
      case semir::FloatKind::Double:
        return "double";
      case semir::FloatKind::X86_FP80:
        return "long double";
      default:
        return Fail("C export does not support this floating-point type");
      }
    case semir::TypeKind::Pointer:
      return "void *";
    case semir::TypeKind::Array: {
      std::string Element = TypeName(semir::TypeId(Type.Data0));
      if (!Supported)
        return "void";
      std::string Name = "__pllvm_abi_array_" + llvm::Twine(Counter++).str();
      Declarations += "typedef " + Element + " " + Name + "[" +
                      llvm::Twine(Type.Data1).str() + "];\n";
      return Name;
    }
    case semir::TypeKind::Struct: {
      if (Type.Flags & 2)
        return Fail("C export does not support opaque structs");
      auto Existing = Names.find(Id.getRawEncoding());
      if (Existing != Names.end())
        return Existing->second;
      std::string Name = "__pllvm_abi_struct_" + llvm::Twine(Counter++).str();
      Names[Id.getRawEncoding()] = Name;
      llvm::ArrayRef<semir::TypeId> Fields =
          Module.Types.getTypeList(Type.Data0, Type.Data1);
      if (Fields.empty())
        return Fail("C export does not support empty structs");
      llvm::SmallVector<std::string, 4> FieldNames;
      for (semir::TypeId Field : Fields)
        FieldNames.push_back(TypeName(Field));
      if (!Supported)
        return "void";
      bool Packed = (Type.Flags & 1) != 0;
      if (Packed)
        Declarations += "#pragma pack(push, 1)\n";
      Declarations += "typedef struct { ";
      for (size_t I = 0; I != FieldNames.size(); ++I) {
        if (I)
          Declarations += " ";
        Declarations += FieldNames[I] + " f" + llvm::Twine(I).str() + ";";
      }
      Declarations += " } " + Name + ";\n";
      if (Packed)
        Declarations += "#pragma pack(pop)\n";
      return Name;
    }
    case semir::TypeKind::Vector:
      return Fail("C export does not support vector types");
    default:
      return Fail("C export does not support this type");
    }
  };

  semir::TypeKind ReturnKind = Module.Types.get(ReturnType).Kind;
  if (ReturnKind == semir::TypeKind::Array ||
      ReturnKind == semir::TypeKind::Vector) {
    Error = "C export does not support array or vector returns";
    return false;
  }
  std::string ReturnName = TypeName(ReturnType);
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  std::string Signature = ReturnName + " __pllvm_export_abi(";
  if (Params.empty())
    Signature += "void";
  for (size_t I = 0; I != Params.size(); ++I) {
    semir::TypeKind Kind = Module.Types.get(Params[I]).Kind;
    if (Kind == semir::TypeKind::Array || Kind == semir::TypeKind::Vector) {
      Error = "C export does not support array or vector parameters";
      Source = Declarations;
      return false;
    }
    if (I)
      Signature += ", ";
    Signature += TypeName(Params[I]) + " p" + llvm::Twine(I).str();
  }
  if (!Supported) {
    Source = Declarations;
    return false;
  }
  Signature += ");\n";
  Source = Declarations + Signature;
  return true;
}

void CImporter::Impl::createCExportWrapper(
    semir::FunctionId SourceId, llvm::ArrayRef<CAbiInfo> ParameterAbi,
    CAbiInfo ReturnAbi) {
  semir::Function &Source = Module.Functions[SourceId.getRawEncoding()];
  std::string SourceName = Module.Names.get(Source.Name).str();
  std::string ExportName = Source.CExportName.isValid()
                               ? Module.Names.get(Source.CExportName).str()
                               : SourceName;
  const semir::Type SourceFunctionType = Module.Types.get(Source.Type);
  semir::TypeId LogicalReturn(SourceFunctionType.Data0);
  llvm::ArrayRef<semir::TypeId> SourceParams = Module.Types.getTypeList(
      SourceFunctionType.Data1, SourceFunctionType.Data2);
  llvm::SmallVector<semir::TypeId, 8> LogicalParams(SourceParams.begin(),
                                                    SourceParams.end());
  bool VarArg = (SourceFunctionType.Flags & 1) != 0;

  semir::TypeId SourceType = Source.Type;
  static unsigned ExportCounter = 0;
  std::string InternalName =
      ("__pllvm_c_export_" + llvm::Twine(ExportCounter++) + "_" + SourceName)
          .str();
  Source.Name = Module.Names.add(InternalName);
  Source.Link = semir::Linkage::Internal;
  Source.CExportName = Module.Names.add(ExportName);

  llvm::SmallVector<semir::TypeId, 8> AbiParams;
  AbiParams.reserve(ParameterAbi.size() + 1);
  if (ReturnAbi.SRet)
    AbiParams.push_back(Module.Types.addPointer(0));
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      AbiParams.push_back(Module.Types.addPointer(0));
    } else if (!Info.Aggregate) {
      AbiParams.push_back(Info.LogicalType);
    } else {
      for (const CAbiPart &Part : Info.ParamParts)
        AbiParams.push_back(Part.Type);
    }
  }
  semir::TypeId AbiReturn =
      ReturnAbi.SRet || ReturnAbi.Ignored
          ? Module.VoidType
          : (ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType);
  semir::TypeId AbiType =
      Module.Types.addFunction(AbiReturn, AbiParams, VarArg);

  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(ExportName);
  Wrapper.Type = AbiType;
  Wrapper.Link = semir::Linkage::External;
  Wrapper.IsDeclaration = false;
  Wrapper.IsExternal = true;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(std::move(Wrapper));
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  Stored.Params.reserve(AbiParams.size());
  Stored.ParamNames.reserve(AbiParams.size());
  Stored.ParamAttributes.reserve(AbiParams.size());
  for (size_t I = 0; I != AbiParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, AbiParams[I], static_cast<uint32_t>(I));
    Stored.Params.push_back(Value);
    Stored.ParamNames.push_back(
        Module.Names.add(("arg" + llvm::Twine(I)).str()));
    Stored.ParamAttributes.emplace_back();
  }
  semir::BlockId BlockId =
      Module.Blocks.add(Module.Names.add("entry"), WrapperId);
  Stored.Blocks.push_back(BlockId);

  auto AddInstruction = [&](semir::Opcode Opcode, semir::TypeId Type,
                            llvm::ArrayRef<semir::ValueId> Operands,
                            uint32_t Extra0 = 0) {
    semir::InstId Inst = Module.Insts.add(Opcode, Type, Operands, NodeId());
    Module.Insts.getExtra(Inst).Extra0 = Extra0;
    Module.Blocks.addInstruction(BlockId, Inst);
    if (Type.isValid() &&
        Module.Types.get(Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(semir::ValueKind::Instruction,
                                               Type, Inst.getRawEncoding());
      return std::make_pair(Inst, Value);
    }
    return std::make_pair(Inst, semir::ValueId());
  };
  auto IntegerConstant = [&](semir::TypeId Type, uint64_t Value) {
    semir::ConstantId Constant = Module.Constants.addInteger(
        Type, llvm::APInt(Module.Types.get(Type).Data0, Value));
    return Module.Values.add(semir::ValueKind::Constant, Type,
                             Constant.getRawEncoding());
  };
  auto MakeAlloca = [&](semir::TypeId Type, uint64_t Alignment) {
    semir::TypeId Pointer = Module.Types.addPointer(0);
    auto Result = AddInstruction(semir::Opcode::Alloca, Pointer, {},
                                 Type.getRawEncoding());
    Module.Insts.getExtra(Result.first).Alignment =
        static_cast<uint32_t>(std::max<uint64_t>(Alignment, 1));
    return Result.second;
  };
  auto MakeAggregateAlloca = [&](semir::TypeId Logical, uint64_t Alignment,
                                 uint64_t StorageSize) {
    if (StorageSize <= getTypeSize(Logical))
      return MakeAlloca(Logical, std::max<uint64_t>(Alignment, 8));
    semir::TypeId Byte = Module.Types.addInteger(8);
    semir::TypeId Storage = Module.Types.addArray(Byte, StorageSize);
    return MakeAlloca(Storage, std::max<uint64_t>(Alignment, 8));
  };
  auto Store = [&](semir::ValueId Value, semir::ValueId Pointer) {
    AddInstruction(semir::Opcode::Store, Module.VoidType, {Value, Pointer});
  };
  auto Load = [&](semir::TypeId Type, semir::ValueId Pointer) {
    return AddInstruction(semir::Opcode::Load, Type, {Pointer}).second;
  };
  semir::TypeId I8Type = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8Type.getRawEncoding())
        .second;
  };

  size_t AbiIndex = 0;
  auto AddAttribute = [&](size_t Index, semir::AttributeKind Kind,
                          llvm::StringRef Name, semir::TypeId Type,
                          uint64_t Value) {
    if (Index >= Stored.ParamAttributes.size())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = Kind;
    Attribute.Name = Module.Names.add(Name);
    Attribute.Type = Type;
    Attribute.Value = Value;
    Stored.ParamAttributes[Index].push_back(Module.Attributes.add(Attribute));
  };
  if (ReturnAbi.SRet) {
    AddAttribute(AbiIndex, semir::AttributeKind::Type, "sret", LogicalReturn,
                 0);
    AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                 semir::TypeId(), ReturnAbi.Align);
    ++AbiIndex;
  }
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      if (Info.ByVal) {
        AddAttribute(AbiIndex, semir::AttributeKind::Type, "byval",
                     Info.LogicalType, 0);
        AddAttribute(AbiIndex, semir::AttributeKind::Integer, "align",
                     semir::TypeId(), Info.Align);
      }
      ++AbiIndex;
      continue;
    }
    if (Info.Aggregate) {
      if (Info.InReg)
        AddAttribute(AbiIndex, semir::AttributeKind::Enum, "inreg",
                     semir::TypeId(), 0);
      if (Info.AlignStack)
        AddAttribute(AbiIndex, semir::AttributeKind::Integer, "alignstack",
                     semir::TypeId(), 8);
      AbiIndex += Info.ParamParts.size();
      continue;
    }
    if (Info.InReg)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "inreg",
                   semir::TypeId(), 0);
    if (Info.SignExt)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "signext",
                   semir::TypeId(), 0);
    if (Info.ZeroExt)
      AddAttribute(AbiIndex, semir::AttributeKind::Enum, "zeroext",
                   semir::TypeId(), 0);
    ++AbiIndex;
  }
  if (!ReturnAbi.Aggregate && !ReturnAbi.SRet && !ReturnAbi.Ignored) {
    auto AddReturnAttribute = [&](llvm::StringRef Name) {
      semir::Attribute Attribute;
      Attribute.Kind = semir::AttributeKind::Enum;
      Attribute.Name = Module.Names.add(Name);
      Stored.ReturnAttributes.push_back(Module.Attributes.add(Attribute));
    };
    if (ReturnAbi.InReg)
      AddReturnAttribute("inreg");
    if (ReturnAbi.SignExt)
      AddReturnAttribute("signext");
    if (ReturnAbi.ZeroExt)
      AddReturnAttribute("zeroext");
  }

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  CallArguments.reserve(LogicalParams.size() + 1);
  AbiIndex = ReturnAbi.SRet ? 1 : 0;
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Info = ParameterAbi[I];
    if (Info.Ignored)
      continue;
    if (!Info.Aggregate) {
      CallArguments.push_back(Stored.Params[AbiIndex++]);
      continue;
    }
    if (Info.Indirect) {
      CallArguments.push_back(Load(Info.LogicalType, Stored.Params[AbiIndex]));
      ++AbiIndex;
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Info.LogicalType, Info.Align, Info.StorageSize);
    for (const CAbiPart &Part : Info.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      Store(Stored.Params[AbiIndex++], Pointer);
    }
    CallArguments.push_back(Load(Info.LogicalType, Memory));
  }

  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, SourceType,
      Module.Constants.addFunction(SourceType, SourceId).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.reserve(CallArguments.size() + 1);
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  auto Call = AddInstruction(semir::Opcode::Call, LogicalReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = SourceType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  auto ReturnVoid = [&]() {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  };
  if (ReturnAbi.Ignored) {
    // The C prototype returns void; the source function's value is discarded.
    ReturnVoid();
  } else if (ReturnAbi.SRet) {
    Store(Call.second, Stored.Params[0]);
    ReturnVoid();
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      ReturnVoid();
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      Store(Call.second, Memory);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        semir::ValueId Result = Load(Part.Type, Pointer);
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
      } else {
        semir::ValueId Aggregate = Module.Values.add(
            semir::ValueKind::Constant, ReturnAbi.AbiReturn,
            Module.Constants
                .addSimple(semir::ConstantKind::Poison, ReturnAbi.AbiReturn)
                .getRawEncoding());
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          semir::ValueId Element = Load(Part.Type, Pointer);
          Aggregate =
              AddInstruction(semir::Opcode::InsertValue, ReturnAbi.AbiReturn,
                             {Aggregate, Element}, static_cast<uint32_t>(Index))
                  .second;
        }
        AddInstruction(semir::Opcode::Ret, Module.VoidType, {Aggregate});
      }
    }
  } else if (Module.Types.get(LogicalReturn).Kind == semir::TypeKind::Void) {
    ReturnVoid();
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
}

} // namespace pllvm::codegen
