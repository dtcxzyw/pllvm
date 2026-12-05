// SPDX-License-Identifier: Apache-2.0
#include "CImportInternal.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/Type.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/CodeGen/CGFunctionInfo.h"
#include "clang/CodeGen/CodeGenABITypes.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Type.h"

#include <algorithm>
#include <optional>
#include <string>

namespace pllvm::codegen {

static uint64_t scalarSignatureKey(semir::TypeId ReturnType,
                                   llvm::ArrayRef<semir::TypeId> Params) {
  uint64_t Key = ReturnType.getRawEncoding();
  Key = llvm::hash_combine(Key, Params.size());
  for (semir::TypeId Param : Params)
    Key = llvm::hash_combine(Key, Param.getRawEncoding());
  return Key;
}

bool CImporter::Impl::isCAbiAggregate(semir::TypeId Type) const {
  semir::TypeKind Kind = Module.Types.get(Type).Kind;
  return Kind == semir::TypeKind::Struct || Kind == semir::TypeKind::Array ||
         Kind == semir::TypeKind::Vector;
}

void CImporter::Impl::warnFallback(llvm::StringRef Name,
                                   llvm::StringRef Reason) {
  Diagnostics.report(DiagnosticID::warn_c_abi_fallback, SourceLocation(),
                     {Name.str(), Reason.str()});
}

bool CImporter::Impl::classifyValue(const clang::CodeGen::ABIArgInfo &Info,
                                    bool IsReturn, clang::QualType CType,
                                    semir::TypeId Logical, CAbiInfo &Result) {
  Result = CAbiInfo();
  Result.LogicalType = Logical;
  if (Logical.isValid() &&
      Module.Types.get(Logical).Kind != semir::TypeKind::Void) {
    Result.Size = getTypeSize(Logical);
    Result.Align = AST ? AST->getTypeAlignInChars(CType).getQuantity() : 1;
  } else {
    Result.Size = 0;
    Result.Align = 1;
  }
  Result.StorageSize = Result.Size;
  Result.Aggregate = Logical.isValid() && isCAbiAggregate(Logical);
  if (Info.isIgnore()) {
    Result.Ignored = true;
    return true;
  }
  if (Info.isExtend()) {
    Result.SignExt = Info.isSignExt();
    Result.ZeroExt = Info.isZeroExt();
    Result.InReg = Info.getInReg();
    if (!IsReturn && CType->isBooleanType() && TargetTriple.isX86() &&
        TargetTriple.isArch64Bit() && !TargetTriple.isOSWindows()) {
      Result.SignExt = false;
      Result.ZeroExt = false;
    }
    return true;
  }
  if (Info.isIndirect() || Info.isIndirectAliased()) {
    Result.InReg = Info.getInReg();
    Result.Indirect = true;
    Result.SRet = IsReturn;
    Result.ByVal = Info.isIndirect();
    Result.Align = Info.getIndirectAlign().getQuantity();
    Result.StorageSize = std::max(Result.StorageSize, Result.Size);
    return true;
  }
  if (Info.isInAlloca())
    return false;
  if (Info.isExpand()) {
    auto *Record = CType->getAs<clang::RecordType>();
    if (!Record)
      return false;
    const clang::ASTRecordLayout &Layout =
        AST->getASTRecordLayout(Record->getDecl()->getDefinition());
    llvm::SmallVectorImpl<CAbiPart> &Parts =
        IsReturn ? Result.ReturnParts : Result.ParamParts;
    Parts.reserve(Parts.size() + Record->getDecl()->getNumFields());
    for (clang::FieldDecl *Field : Record->getDecl()->fields()) {
      Parts.push_back(
          CAbiPart{convertCType(Field->getType()),
                   static_cast<uint64_t>(
                       Layout.getFieldOffset(Field->getFieldIndex()) / 8)});
    }
    Result.AbiReturn = Logical;
    return true;
  }
  if (Info.isDirect() || Info.isTargetSpecific() || Info.isCoerceAndExpand()) {
    if (Info.isDirect() || Info.isTargetSpecific())
      Result.InReg = Info.getInReg();
    llvm::Type *Coerced = Info.getCoerceToType();
    if (!Coerced) {
      if (Result.Aggregate) {
        llvm::SmallVectorImpl<CAbiPart> &Parts =
            IsReturn ? Result.ReturnParts : Result.ParamParts;
        Parts.push_back(CAbiPart{Logical, 0});
        Result.AbiReturn = Logical;
        if (IsReturn)
          Result.ParamParts = Result.ReturnParts;
      }
      return true;
    }
    if (TargetTriple.isAArch64() && Result.Aggregate) {
      unsigned Members = 0;
      if (isHFA(Logical, Members) && Members <= 4)
        Result.AlignStack = true;
    }
    bool OK = fillCoercedParts(Coerced, Logical, Result, IsReturn);
    if (OK && IsReturn)
      Result.ParamParts = Result.ReturnParts;
    return OK;
  }
  return false;
}

bool CImporter::Impl::sameShape(semir::TypeId A, semir::TypeId B) const {
  if (A == B)
    return true;
  const semir::Type &TA = Module.Types.get(A);
  const semir::Type &TB = Module.Types.get(B);
  if (TA.Kind != TB.Kind)
    return false;
  if (TA.Kind == semir::TypeKind::Struct) {
    if (TA.Data1 != TB.Data1)
      return false;
    auto FieldsA = Module.Types.getTypeList(TA.Data0, TA.Data1);
    auto FieldsB = Module.Types.getTypeList(TB.Data0, TB.Data1);
    for (size_t I = 0; I != FieldsA.size(); ++I)
      if (!sameShape(FieldsA[I], FieldsB[I]))
        return false;
    return true;
  }
  if (TA.Kind == semir::TypeKind::Array)
    return TA.Data1 == TB.Data1 &&
           sameShape(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  if (TA.Kind == semir::TypeKind::Vector)
    return TA.Data1 == TB.Data1 &&
           sameShape(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  return true;
}

bool CImporter::Impl::structurallyEqual(semir::TypeId A,
                                        semir::TypeId B) const {
  if (A == B)
    return true;
  const semir::Type &TA = Module.Types.get(A);
  const semir::Type &TB = Module.Types.get(B);
  if (TA.Kind != TB.Kind)
    return false;
  switch (TA.Kind) {
  case semir::TypeKind::Void:
  case semir::TypeKind::Label:
  case semir::TypeKind::Token:
  case semir::TypeKind::Metadata:
  case semir::TypeKind::X86AMX:
    return true;
  case semir::TypeKind::Integer:
  case semir::TypeKind::Byte:
  case semir::TypeKind::Float:
    return TA.Data0 == TB.Data0;
  case semir::TypeKind::Pointer:
    return TA.Data1 == TB.Data1;
  case semir::TypeKind::Array:
    return TA.Data1 == TB.Data1 &&
           structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  case semir::TypeKind::Vector:
    return TA.Data1 == TB.Data1 && (TA.Flags & 1) == (TB.Flags & 1) &&
           structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0));
  case semir::TypeKind::Struct: {
    if ((TA.Flags & 3) != (TB.Flags & 3) || TA.Data1 != TB.Data1)
      return false;
    auto FieldsA = Module.Types.getTypeList(TA.Data0, TA.Data1);
    auto FieldsB = Module.Types.getTypeList(TB.Data0, TB.Data1);
    for (size_t I = 0; I != FieldsA.size(); ++I)
      if (!structurallyEqual(FieldsA[I], FieldsB[I]))
        return false;
    return true;
  }
  case semir::TypeKind::Function: {
    if ((TA.Flags & 1) != (TB.Flags & 1) ||
        !structurallyEqual(semir::TypeId(TA.Data0), semir::TypeId(TB.Data0)))
      return false;
    auto ParamsA = Module.Types.getTypeList(TA.Data1, TA.Data2);
    auto ParamsB = Module.Types.getTypeList(TB.Data1, TB.Data2);
    if (ParamsA.size() != ParamsB.size())
      return false;
    for (size_t I = 0; I != ParamsA.size(); ++I)
      if (!structurallyEqual(ParamsA[I], ParamsB[I]))
        return false;
    return true;
  }
  case semir::TypeKind::TargetExt: {
    if (Module.Names.get(semir::NameId(TA.Data0)) !=
        Module.Names.get(semir::NameId(TB.Data0)))
      return false;
    auto ParamsA = Module.Types.getTypeList(TA.Data1, TA.Data2);
    auto ParamsB = Module.Types.getTypeList(TB.Data1, TB.Data2);
    if (ParamsA.size() != ParamsB.size())
      return false;
    for (size_t I = 0; I != ParamsA.size(); ++I)
      if (!structurallyEqual(ParamsA[I], ParamsB[I]))
        return false;
    return Module.Types.getTargetExtIntegers(A) ==
           Module.Types.getTargetExtIntegers(B);
  }
  }
  return false;
}

bool CImporter::Impl::isHFA(semir::TypeId Type, unsigned &Members) const {
  std::optional<semir::FloatKind> Base;
  return isHFAImpl(Type, Members, Base);
}

bool CImporter::Impl::isHFAImpl(semir::TypeId Type, unsigned &Members,
                                std::optional<semir::FloatKind> &Base) const {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind == semir::TypeKind::Float) {
    // A homogeneous aggregate uses one floating-point type throughout; mixing
    // float and double members is an ordinary composite, not an HFA.
    semir::FloatKind Kind = static_cast<semir::FloatKind>(Record.Data0);
    if (Base && *Base != Kind)
      return false;
    Base = Kind;
    Members = 1;
    return true;
  }
  if (Record.Kind == semir::TypeKind::Array) {
    unsigned ElementMembers = 0;
    if (!isHFAImpl(semir::TypeId(Record.Data0), ElementMembers, Base))
      return false;
    Members = static_cast<unsigned>(Record.Data1) * ElementMembers;
    return Members != 0 && Members <= 4;
  }
  if (Record.Kind != semir::TypeKind::Struct)
    return false;
  unsigned Count = 0;
  for (semir::TypeId Field :
       Module.Types.getTypeList(Record.Data0, Record.Data1)) {
    unsigned FieldMembers = 0;
    if (!isHFAImpl(Field, FieldMembers, Base))
      return false;
    Count += FieldMembers;
  }
  Members = Count;
  return Count != 0 && Count <= 4;
}

bool CImporter::Impl::fillCoercedParts(llvm::Type *Coerced,
                                       semir::TypeId Logical, CAbiInfo &Result,
                                       bool IsReturn) {
  semir::TypeId CoercedType = convertLLVMType(Coerced);
  if (!CoercedType.isValid())
    return false;
  if (IsReturn)
    Result.AbiReturn = CoercedType;
  llvm::SmallVectorImpl<CAbiPart> &Parts =
      IsReturn ? Result.ReturnParts : Result.ParamParts;
  const llvm::DataLayout &DataLayout = dataLayout();
  if (auto *Struct = llvm::dyn_cast<llvm::StructType>(Coerced)) {
    Parts.reserve(Parts.size() + Struct->getNumElements());
    unsigned HFAMembers = 0;
    if (TargetTriple.isRISCV() &&
        Module.Types.get(Logical).Kind == semir::TypeKind::Struct &&
        isHFA(Logical, HFAMembers)) {
      llvm::ArrayRef<semir::TypeId> Fields = Module.Types.getTypeList(
          Module.Types.get(Logical).Data0, Module.Types.get(Logical).Data1);
      if (Fields.size() == 1) {
        if (IsReturn)
          Result.AbiReturn = Fields.front();
        Parts.push_back(CAbiPart{Fields.front(), 0});
        return true;
      }
      if (IsReturn)
        Result.AbiReturn = CoercedType;
      const llvm::StructLayout *Layout = DataLayout.getStructLayout(Struct);
      for (unsigned I = 0; I != Fields.size() && I != Struct->getNumElements();
           ++I)
        Parts.push_back(CAbiPart{Fields[I], Layout->getElementOffset(I)});
      return true;
    }
    // A named coerce struct is the record type clang passes as one argument
    // (for example an ARM HFA). A literal coerce struct is expanded into one
    // argument per element (the x86, mips64, and loongarch64 convention).
    if (!TargetTriple.isRISCV() && Struct->hasName() &&
        sameShape(Logical, CoercedType)) {
      if (IsReturn)
        Result.AbiReturn = Logical;
      Parts.push_back(CAbiPart{Logical, 0});
      return true;
    }
    const llvm::StructLayout *Layout = DataLayout.getStructLayout(Struct);
    for (unsigned I = 0; I != Struct->getNumElements(); ++I) {
      semir::TypeId Element = convertLLVMType(Struct->getElementType(I));
      if (!Element.isValid())
        return false;
      Parts.push_back(CAbiPart{Element, Layout->getElementOffset(I)});
    }
  } else {
    Parts.push_back(CAbiPart{CoercedType, 0});
  }
  Result.StorageSize = std::max(Result.StorageSize, getTypeSize(CoercedType));
  if (IsReturn)
    Result.ParamParts = Result.ReturnParts;
  return true;
}

bool CImporter::Impl::classifyFunctionAbi(
    clang::FunctionDecl *Function, semir::TypeId LogicalReturn,
    llvm::ArrayRef<semir::TypeId> LogicalParams, CAbiInfo &ReturnAbi,
    llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  if (!Parsed || !Parsed->CGM || !AST)
    return false;
  auto *Proto = Function->getType()->getAs<clang::FunctionProtoType>();
  if (!Proto)
    return false;
  // Clang's ABI classification asks for the layout of every by-value record,
  // which is undefined for an incomplete type. C allows declaring a function
  // that takes or returns an incomplete record as long as it is never used, so
  // fall back to the logical signature instead of calling into codegen.
  auto IsIncompleteByValue = [](clang::QualType Type) {
    return !Type->isVoidType() && Type->isIncompleteType();
  };
  if (IsIncompleteByValue(Proto->getReturnType()))
    return false;
  for (clang::QualType Param : Proto->getParamTypes())
    if (IsIncompleteByValue(Param))
      return false;
  clang::CanQual<clang::FunctionProtoType> FunctionType =
      AST->getCanonicalType(Function->getType())
          .getAs<clang::FunctionProtoType>();
  const clang::CodeGen::CGFunctionInfo &FI =
      clang::CodeGen::arrangeFreeFunctionType(*Parsed->CGM, FunctionType);
  ReturnAbi = CAbiInfo();
  ReturnAbi.LogicalType = LogicalReturn;
  if (!classifyValue(FI.getReturnInfo(), true, Proto->getReturnType(),
                     LogicalReturn, ReturnAbi))
    return false;
  ParameterAbi.clear();
  ParameterAbi.resize(LogicalParams.size());
  for (unsigned I = 0; I != FI.arg_size() && I != LogicalParams.size(); ++I) {
    clang::QualType CType = Proto->getParamType(I);
    if (!classifyValue(FI.arguments()[I].info, false, CType, LogicalParams[I],
                       ParameterAbi[I]))
      return false;
  }
  return ParameterAbi.size() == FI.arg_size();
}

semir::FunctionId CImporter::Impl::createCAbiWrapper(
    semir::FunctionId RealFunction, semir::TypeId RealType,
    llvm::ArrayRef<semir::TypeId> LogicalParams,
    llvm::ArrayRef<CAbiInfo> ParameterAbi, CAbiInfo ReturnAbi,
    llvm::StringRef SourceName) {
  static unsigned WrapperCounter = 0;
  std::string WrapperName = (llvm::Twine(semir::CAbiWrapperPrefix) +
                             llvm::Twine(WrapperCounter++) + "_" + SourceName)
                                .str();
  semir::Function Wrapper;
  Wrapper.Name = Module.Names.add(WrapperName);
  Wrapper.Type =
      Module.Types.addFunction(ReturnAbi.LogicalType, LogicalParams, false);
  Wrapper.Link = Hooks.exportsDeclarations() ? semir::Linkage::LinkOnceODR
                                             : semir::Linkage::Internal;
  semir::FunctionId WrapperId(static_cast<uint32_t>(Module.Functions.size()));
  Module.Functions.push_back(std::move(Wrapper));
  semir::Function &Stored = Module.Functions[WrapperId.getRawEncoding()];
  Stored.Params.reserve(LogicalParams.size());
  Stored.ParamNames.reserve(LogicalParams.size());
  Stored.ParamAttributes.reserve(LogicalParams.size());
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    semir::ValueId Value = Module.Values.add(
        semir::ValueKind::Argument, LogicalParams[I], static_cast<uint32_t>(I));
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
  semir::TypeId I8 = Module.Types.addInteger(8);
  auto Gep = [&](semir::ValueId Pointer, uint64_t Offset) {
    semir::ValueId Index = IntegerConstant(Module.Types.addInteger(64), Offset);
    semir::TypeId PointerType = Module.Types.addPointer(0);
    return AddInstruction(semir::Opcode::GetElementPtr, PointerType,
                          {Pointer, Index}, I8.getRawEncoding())
        .second;
  };

  llvm::SmallVector<semir::ValueId, 8> CallArguments;
  CallArguments.reserve(LogicalParams.size() + 1);
  if (ReturnAbi.SRet)
    CallArguments.push_back(MakeAggregateAlloca(
        ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize));
  for (size_t I = 0; I != LogicalParams.size(); ++I) {
    const CAbiInfo &Abi = ParameterAbi[I];
    if (Abi.Ignored)
      continue;
    if (!Abi.Aggregate) {
      CallArguments.push_back(Stored.Params[I]);
      continue;
    }
    semir::ValueId Memory =
        MakeAggregateAlloca(Abi.LogicalType, Abi.Align, Abi.StorageSize);
    Store(Stored.Params[I], Memory);
    if (Abi.Indirect) {
      CallArguments.push_back(Memory);
      continue;
    }
    for (const CAbiPart &Part : Abi.ParamParts) {
      semir::ValueId Pointer =
          Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
      CallArguments.push_back(Load(Part.Type, Pointer));
    }
  }

  semir::Function &Real = Module.Functions[RealFunction.getRawEncoding()];
  semir::ValueId CalleeValue = Module.Values.add(
      semir::ValueKind::Constant, Real.Type,
      Module.Constants.addFunction(Real.Type, RealFunction).getRawEncoding());
  llvm::SmallVector<semir::ValueId, 8> CallOperands;
  CallOperands.reserve(CallArguments.size() + 1);
  CallOperands.push_back(CalleeValue);
  CallOperands.append(CallArguments.begin(), CallArguments.end());
  semir::TypeId CallReturn =
      ReturnAbi.SRet || ReturnAbi.Ignored
          ? Module.VoidType
          : (ReturnAbi.Aggregate ? ReturnAbi.AbiReturn : ReturnAbi.LogicalType);
  auto Call = AddInstruction(semir::Opcode::Call, CallReturn, CallOperands);
  Module.Insts.getExtra(Call.first).Extra0 = RealType.getRawEncoding();
  Module.Insts.getExtra(Call.first).Extra1 =
      static_cast<uint32_t>(CallArguments.size());

  if (ReturnAbi.Ignored) {
    if (Module.Types.get(ReturnAbi.LogicalType).Kind == semir::TypeKind::Void) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
    } else {
      // The C ABI discards this return value, but the wrapper's pllvm
      // signature still returns the logical type, so produce an arbitrary
      // value of it.
      semir::ValueId Undef = Module.Values.add(
          semir::ValueKind::Constant, ReturnAbi.LogicalType,
          Module.Constants
              .addSimple(semir::ConstantKind::Poison, ReturnAbi.LogicalType)
              .getRawEncoding());
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Undef});
    }
  } else if (ReturnAbi.SRet) {
    semir::ValueId Result = Load(ReturnAbi.LogicalType, CallArguments[0]);
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
  } else if (ReturnAbi.Aggregate) {
    if (ReturnAbi.ReturnParts.empty()) {
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
    } else {
      semir::ValueId Memory = MakeAggregateAlloca(
          ReturnAbi.LogicalType, ReturnAbi.Align, ReturnAbi.StorageSize);
      if (ReturnAbi.ReturnParts.size() == 1) {
        const CAbiPart &Part = ReturnAbi.ReturnParts[0];
        semir::ValueId Pointer =
            Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
        Store(Call.second, Pointer);
      } else {
        for (size_t Index = 0; Index != ReturnAbi.ReturnParts.size(); ++Index) {
          const CAbiPart &Part = ReturnAbi.ReturnParts[Index];
          semir::ValueId Value =
              AddInstruction(semir::Opcode::ExtractValue, Part.Type,
                             {Call.second}, static_cast<uint32_t>(Index))
                  .second;
          semir::ValueId Pointer =
              Part.Offset == 0 ? Memory : Gep(Memory, Part.Offset);
          Store(Value, Pointer);
        }
      }
      semir::ValueId Result = Load(ReturnAbi.LogicalType, Memory);
      AddInstruction(semir::Opcode::Ret, Module.VoidType, {Result});
    }
  } else if (Module.Types.get(ReturnAbi.LogicalType).Kind ==
             semir::TypeKind::Void) {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {});
  } else {
    AddInstruction(semir::Opcode::Ret, Module.VoidType, {Call.second});
  }
  Hooks.addFunction(SourceName, WrapperId);
  return WrapperId;
}

void CImporter::Impl::addABIAttributes(semir::Function &Function,
                                       const CAbiInfo &ReturnAbi,
                                       llvm::ArrayRef<CAbiInfo> ParameterAbi) {
  auto Add = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                 llvm::StringRef Name) {
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Enum;
    Attribute.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attribute));
  };
  const semir::Type &FunctionType = Module.Types.get(Function.Type);
  size_t NumParams =
      Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2).size();
  Function.ParamAttributes.resize(NumParams);
  size_t AbiIndex = 0;
  if (ReturnAbi.SRet) {
    semir::Attribute Sret;
    Sret.Kind = semir::AttributeKind::Type;
    Sret.Name = Module.Names.add("sret");
    Sret.Type = ReturnAbi.LogicalType;
    Function.ParamAttributes[AbiIndex].push_back(Module.Attributes.add(Sret));
    semir::Attribute Align;
    Align.Kind = semir::AttributeKind::Integer;
    Align.Name = Module.Names.add("align");
    Align.Value = ReturnAbi.Align;
    Function.ParamAttributes[AbiIndex].push_back(Module.Attributes.add(Align));
    ++AbiIndex;
  }
  for (const CAbiInfo &Info : ParameterAbi) {
    if (Info.Ignored)
      continue;
    if (Info.Indirect) {
      if (Info.ByVal) {
        semir::Attribute Byval;
        Byval.Kind = semir::AttributeKind::Type;
        Byval.Name = Module.Names.add("byval");
        Byval.Type = Info.LogicalType;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Byval));
        semir::Attribute Align;
        Align.Kind = semir::AttributeKind::Integer;
        Align.Name = Module.Names.add("align");
        Align.Value = Info.Align;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Align));
      }
      ++AbiIndex;
      continue;
    }
    if (Info.Aggregate) {
      if (Info.InReg)
        Add(Function.ParamAttributes[AbiIndex], "inreg");
      if (Info.AlignStack) {
        semir::Attribute Align;
        Align.Kind = semir::AttributeKind::Integer;
        Align.Name = Module.Names.add("alignstack");
        Align.Value = 8;
        Function.ParamAttributes[AbiIndex].push_back(
            Module.Attributes.add(Align));
      }
      AbiIndex += Info.ParamParts.size();
      continue;
    }
    if (Info.InReg)
      Add(Function.ParamAttributes[AbiIndex], "inreg");
    if (Info.SignExt)
      Add(Function.ParamAttributes[AbiIndex], "signext");
    if (Info.ZeroExt)
      Add(Function.ParamAttributes[AbiIndex], "zeroext");
    ++AbiIndex;
  }
  if (!ReturnAbi.Aggregate && !ReturnAbi.SRet && !ReturnAbi.Ignored) {
    if (ReturnAbi.InReg)
      Add(Function.ReturnAttributes, "inreg");
    if (ReturnAbi.SignExt)
      Add(Function.ReturnAttributes, "signext");
    if (ReturnAbi.ZeroExt)
      Add(Function.ReturnAttributes, "zeroext");
  }
}

std::pair<bool, bool> CImporter::Impl::targetExtension(semir::TypeId Type,
                                                       bool IsReturn) {
  const semir::Type &Record = Module.Types.get(Type);
  if (Record.Kind != semir::TypeKind::Integer)
    return {false, false};
  // Classify every integer width the C ABI can extend. Targets whose registers
  // are wider than the value extend 32-bit arguments and returns too (riscv64,
  // mips64, s390x, and ppc64 do), so a fixed 32-bit cutoff misses them. Widths
  // wider than 64 bits are never extended by any supported ABI, and widths C
  // cannot spell have no classification.
  switch (Record.Data0) {
  case 1:
  case 8:
  case 16:
  case 32:
  case 64:
    break;
  default:
    return {false, false};
  }
  uint64_t Key = (static_cast<uint64_t>(Type.getRawEncoding()) << 1) |
                 static_cast<uint64_t>(IsReturn);
  auto Cached = ExtensionCache.find(Key);
  if (Cached != ExtensionCache.end())
    return Cached->second;
  codegen::CAbiInfo ReturnAbi;
  llvm::SmallVector<codegen::CAbiInfo, 1> ParameterAbi;
  bool Classified = false;
  if (IsReturn) {
    Classified = classifyCAbiSignature(Type, {}, ReturnAbi, ParameterAbi);
  } else {
    Classified =
        classifyCAbiSignature(Module.VoidType, {Type}, ReturnAbi, ParameterAbi);
  }
  std::pair<bool, bool> Result{false, false};
  if (Classified) {
    const CAbiInfo &Info = IsReturn ? ReturnAbi : ParameterAbi[0];
    Result = {Info.SignExt, Info.ZeroExt};
  }
  return ExtensionCache.try_emplace(Key, Result).first->second;
}

void CImporter::Impl::addTargetExtensionAttributes(semir::Function &Function) {
  if (Function.IsDeclaration || Function.HasCExport || Function.IsImported)
    return;
  const semir::Type &FunctionType = Module.Types.get(Function.Type);
  if (FunctionType.Kind != semir::TypeKind::Function)
    return;
  auto Add = [&](llvm::SmallVectorImpl<semir::AttributeId> &Attrs,
                 std::pair<bool, bool> Extension) {
    for (semir::AttributeId Id : Attrs) {
      llvm::StringRef Name = Module.Names.get(Module.Attributes.get(Id).Name);
      if (Name == "signext" || Name == "zeroext")
        return;
    }
    llvm::StringRef Name;
    if (Extension.first)
      Name = "signext";
    else if (Extension.second)
      Name = "zeroext";
    if (Name.empty())
      return;
    semir::Attribute Attribute;
    Attribute.Kind = semir::AttributeKind::Enum;
    Attribute.Name = Module.Names.add(Name);
    Attrs.push_back(Module.Attributes.add(Attribute));
  };
  Add(Function.ReturnAttributes,
      targetExtension(semir::TypeId(FunctionType.Data0), true));
  llvm::ArrayRef<semir::TypeId> Params =
      Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2);
  if (Function.ParamAttributes.size() < Params.size())
    Function.ParamAttributes.resize(Params.size());
  for (size_t I = 0; I != Params.size(); ++I)
    Add(Function.ParamAttributes[I], targetExtension(Params[I], false));
}

static bool containsX86FP80(const semir::Module &Module, semir::TypeId Type) {
  const semir::Type &Record = Module.Types.get(Type);
  switch (Record.Kind) {
  case semir::TypeKind::Float:
    return static_cast<semir::FloatKind>(Record.Data0) ==
           semir::FloatKind::X86_FP80;
  case semir::TypeKind::Array:
  case semir::TypeKind::Vector:
    return containsX86FP80(Module, semir::TypeId(Record.Data0));
  case semir::TypeKind::Struct:
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1))
      if (containsX86FP80(Module, Field))
        return true;
    return false;
  default:
    return false;
  }
}

bool CImporter::Impl::classifyCAbiSignature(
    semir::TypeId ReturnType, llvm::ArrayRef<semir::TypeId> Params,
    CAbiInfo &ReturnAbi, llvm::SmallVectorImpl<CAbiInfo> &ParameterAbi) {
  bool Cacheable = !isCAbiAggregate(ReturnType);
  for (semir::TypeId Param : Params)
    Cacheable &= !isCAbiAggregate(Param);
  uint64_t CacheKey = 0;
  if (Cacheable) {
    CacheKey = scalarSignatureKey(ReturnType, Params);
    auto Cached = ScalarSignatures.find(CacheKey);
    if (Cached != ScalarSignatures.end())
      for (const ScalarSignature &Entry : Cached->second)
        if (Entry.ReturnType == ReturnType &&
            llvm::equal(Entry.Params, Params)) {
          ReturnAbi = Entry.ReturnAbi;
          ParameterAbi.assign(Entry.ParameterAbi.begin(),
                              Entry.ParameterAbi.end());
          return true;
        }
  }
  size_t TypesBefore = Module.Types.size();
  // Classification can append to the module type list, so keep a stable copy
  // when Params views that list.
  llvm::SmallVector<semir::TypeId, 8> LogicalParams(Params.begin(),
                                                    Params.end());
  std::string Source;
  std::string Error;
  if (!buildCAbiSource(ReturnType, Params, Source, Error)) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot export C ABI signature: " + Error});
    return false;
  }
  std::unique_ptr<ParsedUnit> Unit = parseExportSource(Source);
  if (!Unit) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"cannot classify the C ABI of an exported function"});
    return false;
  }
  Parsed = Unit.get();
  AST = &Unit->Unit->getASTContext();
  // `long double` names x86_fp80 only on targets whose C long double uses the
  // x87 format. Elsewhere the header would promise a different ABI.
  bool HasX86FP80 = containsX86FP80(Module, ReturnType);
  for (semir::TypeId Param : Params)
    HasX86FP80 |= containsX86FP80(Module, Param);
  if (HasX86FP80 && &AST->getTargetInfo().getLongDoubleFormat() !=
                        &llvm::APFloat::x87DoubleExtended()) {
    Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                       {"C export does not support x86_fp80 on a target whose "
                        "long double is not x87 extended"});
    Parsed = nullptr;
    AST = nullptr;
    return false;
  }
  clang::FunctionDecl *Function = nullptr;
  for (clang::Decl *Decl : AST->getTranslationUnitDecl()->decls()) {
    auto *Candidate = llvm::dyn_cast<clang::FunctionDecl>(Decl);
    if (Candidate && Candidate->getName() == "__pllvm_export_abi") {
      Function = Candidate;
      break;
    }
  }
  bool Supported = Function != nullptr;
  if (Supported)
    Supported = classifyFunctionAbi(Function, ReturnType, LogicalParams,
                                    ReturnAbi, ParameterAbi);
  bool CleanDiagnostics = !Unit->Diagnostics->hasErrorOccurred();
  Parsed = nullptr;
  AST = nullptr;
  if (!Supported) {
    warnFallback("exported aggregate",
                 "the target ABI has no representable lowering; leaving the "
                 "source signature unchanged");
    return false;
  }
  // Reusing the result is only safe when classification did not intern new
  // types; otherwise the anonymous aggregate types must be appended to the
  // module once per signature, as they were before.
  if (Cacheable && CleanDiagnostics && Module.Types.size() == TypesBefore) {
    ScalarSignature Entry;
    Entry.ReturnType = ReturnType;
    Entry.Params.assign(Params.begin(), Params.end());
    Entry.ReturnAbi = ReturnAbi;
    Entry.ParameterAbi.assign(ParameterAbi.begin(), ParameterAbi.end());
    ScalarSignatures[CacheKey].push_back(std::move(Entry));
  }
  return true;
}

} // namespace pllvm::codegen
