// SPDX-License-Identifier: Apache-2.0

#include "SemaInternal.h"

namespace pllvm {

void Sema::Impl::collectCDeclarations() {
  CRecords.clear();
  CEnums.clear();
  CTypedefs.clear();
  llvm::StringMap<std::string> TypeNames;

  auto Primitive = [](llvm::StringRef Spelling, std::string &Base) {
    if (Spelling == "i8")
      Base = "int8_t";
    else if (Spelling == "i16")
      Base = "int16_t";
    else if (Spelling == "i32")
      Base = "int32_t";
    else if (Spelling == "i64")
      Base = "int64_t";
    else if (Spelling == "u8")
      Base = "uint8_t";
    else if (Spelling == "u16")
      Base = "uint16_t";
    else if (Spelling == "u32")
      Base = "uint32_t";
    else if (Spelling == "u64")
      Base = "uint64_t";
    else if (Spelling == "f32")
      Base = "float";
    else if (Spelling == "f64")
      Base = "double";
    else if (Spelling == "bool")
      Base = "_Bool";
    else if (Spelling == "char")
      Base = "char";
    else if (Spelling == "uchar")
      Base = "unsigned char";
    else if (Spelling == "void")
      Base = "void";
    else if (Spelling == "usize")
      Base = "uintptr_t";
    else if (Spelling == "isize")
      Base = "intptr_t";
    else
      return false;
    return true;
  };

  auto Declaration = [](const CFieldInfo &Type, llvm::StringRef Name) {
    std::string Result = Type.Base;
    Result += ' ';
    Result += Type.Prefix;
    Result += Name;
    Result += Type.Suffix;
    return Result;
  };

  std::function<bool(uint32_t &, uint32_t, CFieldInfo &)> ParseCType;
  ParseCType = [&](uint32_t &Cursor, uint32_t Limit,
                   CFieldInfo &Result) -> bool {
    if (Cursor >= Limit)
      return false;
    llvm::StringRef Spelling =
        this->syntax().Tokens.getSpelling(TokenIndex(Cursor));
    if (Spelling == "ptr") {
      ++Cursor;
      if (Cursor < Limit && this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::Less)) {
        ++Cursor;
        CFieldInfo Inner;
        if (!ParseCType(Cursor, Limit, Inner) || Cursor >= Limit ||
            !this->syntax()
                 .Tokens.getToken(TokenIndex(Cursor))
                 .is(TokenKind::Greater))
          return false;
        ++Cursor;
        Result.Base = Inner.Base;
        Result.Prefix = Inner.Prefix + "*";
        Result.Suffix = Inner.Suffix;
      } else {
        Result.Base = "void";
        Result.Prefix = "*";
      }
      return true;
    }
    if (Spelling == "[") {
      ++Cursor;
      if (Cursor >= Limit || !this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Integer))
        return false;
      llvm::StringRef Count =
          this->syntax().Tokens.getSpelling(TokenIndex(Cursor++));
      if (Cursor >= Limit ||
          this->syntax().Tokens.getSpelling(TokenIndex(Cursor)) != "x")
        return false;
      ++Cursor;
      CFieldInfo Inner;
      if (!ParseCType(Cursor, Limit, Inner) || Cursor >= Limit ||
          !this->syntax()
               .Tokens.getToken(TokenIndex(Cursor))
               .is(TokenKind::RBracket))
        return false;
      ++Cursor;
      Result.Base = Inner.Base;
      Result.Prefix = Inner.Prefix;
      Result.Suffix = ("[" + Count + "]" + llvm::StringRef(Inner.Suffix)).str();
      return true;
    }
    if (Spelling == "struct" || Spelling == "union" || Spelling == "enum") {
      if (Cursor + 1 >= Limit || !this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor + 1))
                                      .is(TokenKind::Identifier))
        return false;
      Result.Base = (Spelling + " " +
                     this->syntax().Tokens.getSpelling(TokenIndex(Cursor + 1)))
                        .str();
      Cursor += 2;
      return true;
    }
    if (Primitive(Spelling, Result.Base)) {
      ++Cursor;
      return true;
    }
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Cursor))
             .is(TokenKind::Identifier))
      return false;
    Result.Base = Spelling.starts_with("%") ? Spelling.drop_front().str()
                                            : Spelling.str();
    ++Cursor;
    return true;
  };

  auto ParseTypeName = [&](uint32_t Cursor, uint32_t Limit,
                           llvm::StringRef Attribute, NodeId Item,
                           std::string &Name) -> bool {
    if (Cursor >= Limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::LParen))
      return false;
    ++Cursor;
    if (Cursor >= Limit || !this->syntax()
                                .Tokens.getToken(TokenIndex(Cursor))
                                .is(TokenKind::String)) {
      error(DiagnosticID::err_invalid_attribute, Item,
            {("#" + Attribute + " requires a string C name").str()});
      return false;
    }
    Name = unquote(this->syntax().Tokens.getSpelling(TokenIndex(Cursor)));
    return true;
  };

  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::TypeDefinition)
      continue;
    if (!isEnabled(Item))
      continue;
    uint32_t Position =
        this->syntax().Tree.getTokenIndex(Item).getRawEncoding();
    if (Position == 0)
      continue;
    uint32_t Close = Position - 1;
    if (!this->syntax()
             .Tokens.getToken(TokenIndex(Close))
             .is(TokenKind::RBracket))
      continue;
    unsigned Depth = 0;
    uint32_t Open = Close;
    for (; Open > 0; --Open) {
      if (this->syntax()
              .Tokens.getToken(TokenIndex(Open))
              .is(TokenKind::RBracket))
        ++Depth;
      else if (this->syntax()
                   .Tokens.getToken(TokenIndex(Open))
                   .is(TokenKind::LBracket)) {
        if (--Depth == 0)
          break;
      }
    }
    if (Open == 0 || Close <= Open)
      continue;
    uint32_t Limit = Close;
    std::string TargetName =
        stripSigil(this->syntax().Tokens.getSpelling(TokenIndex(Position)));

    for (const char *AttributeName :
         {"c_struct", "c_union", "c_enum", "c_typedef"}) {
      if (!hasAttribute(Item, AttributeName))
        continue;
      uint32_t Cursor = Open + 1;
      while (Cursor < Limit && this->syntax().Tokens.getSpelling(
                                   TokenIndex(Cursor)) != AttributeName)
        ++Cursor;
      if (Cursor + 2 >= Limit)
        continue;
      std::string Name;
      if (!ParseTypeName(Cursor + 1, Limit, AttributeName, Item, Name))
        continue;
      Cursor += 3;
      if (!isValidCName(Name)) {
        error(DiagnosticID::err_c_abi, Item, {"invalid C name '" + Name + "'"});
        continue;
      }
      auto Existing = TypeNames.find(Name);
      if (Existing != TypeNames.end()) {
        error(DiagnosticID::err_duplicate_definition, Item, {Name});
        continue;
      }
      TypeNames[Name] = TargetName;
      std::string CTypeName =
          llvm::StringRef(AttributeName) == "c_enum" ? "enum " + Name : Name;
      Module.CTypeNames[TargetName] = CTypeName;
      if (auto Target = NamedTypes.find(TargetName); Target != NamedTypes.end())
        Module.CTypeNamesByType[Target->second.getRawEncoding()] = CTypeName;
      if (llvm::StringRef(AttributeName) != "c_enum")
        CIdentifierNames[Name] = cNameKind(AttributeName);

      if (llvm::StringRef(AttributeName) == "c_typedef") {
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Comma))
          ++Cursor;
        CFieldInfo Type;
        if (!ParseCType(Cursor, Limit, Type)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"invalid c_typedef type"});
          continue;
        }
        Module.CDeclarations.push_back("typedef " + Declaration(Type, Name) +
                                       ";");
        CTypedefs.push_back({Item, Name, TargetName, std::move(Type)});
        continue;
      }

      while (Cursor < Limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::LBrace))
        ++Cursor;
      if (Cursor >= Limit) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {("#" + llvm::Twine(AttributeName) + " requires a field list")
                   .str()});
        continue;
      }
      ++Cursor;

      if (llvm::StringRef(AttributeName) == "c_enum") {
        CEnumInfo Info;
        Info.Node = Item;
        Info.Name = Name;
        Info.Target = TargetName;
        std::string Output = "enum " + Name + " {";
        bool First = true;
        llvm::StringSet<> MemberNames;
        while (Cursor < Limit && !this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::RBrace)) {
          if (!this->syntax()
                   .Tokens.getToken(TokenIndex(Cursor))
                   .is(TokenKind::Identifier)) {
            ++Cursor;
            continue;
          }
          CEnumMember Member;
          Member.Name =
              this->syntax().Tokens.getSpelling(TokenIndex(Cursor)).str();
          ++Cursor;
          if (!isValidCName(Member.Name)) {
            error(DiagnosticID::err_c_abi, Item,
                  {"invalid C enumerator name '" + Member.Name + "'"});
          } else if (!MemberNames.insert(Member.Name).second) {
            error(DiagnosticID::err_duplicate_definition, Item, {Member.Name});
          } else if (auto Clash = CIdentifierNames.find(Member.Name);
                     Clash != CIdentifierNames.end()) {
            error(DiagnosticID::err_c_abi, Item,
                  {"C name '" + Member.Name + "' is already used by " +
                   Clash->second});
          } else {
            CIdentifierNames[Member.Name] = "a C enumerator";
          }
          std::string ValueText;
          if (Cursor < Limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Equal)) {
            ++Cursor;
            bool Negative = false;
            if (Cursor < Limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::Minus)) {
              Negative = true;
              ++Cursor;
            }
            if (Cursor < Limit && this->syntax()
                                      .Tokens.getToken(TokenIndex(Cursor))
                                      .is(TokenKind::Integer)) {
              llvm::StringRef Digits =
                  this->syntax().Tokens.getSpelling(TokenIndex(Cursor));
              uint64_t Magnitude = 0;
              if (Digits.getAsInteger(0, Magnitude)) {
                error(DiagnosticID::err_c_abi, Item,
                      {"invalid C enum value '" + Digits.str() + "'"});
              } else {
                int64_t Value = static_cast<int64_t>(Magnitude);
                if (Negative)
                  Value = -Value;
                Member.Value = Value;
                ValueText = (Negative ? "-" : "") + Digits.str();
              }
              ++Cursor;
            } else {
              error(DiagnosticID::err_c_abi, Item,
                    {"C enum values must be integer literals"});
            }
          }
          if (!First)
            Output += ", ";
          Output += Member.Name;
          if (!ValueText.empty())
            Output += " = " + ValueText;
          First = false;
          Info.Members.push_back(std::move(Member));
          if (Cursor < Limit && this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Comma))
            ++Cursor;
        }
        if (Cursor >= Limit) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"unterminated c_enum field list"});
          continue;
        }
        Output += "};";
        Module.CDeclarations.push_back(std::move(Output));
        CEnums.push_back(std::move(Info));
        continue;
      }

      CRecordInfo Info;
      Info.Node = Item;
      Info.Name = Name;
      Info.Target = TargetName;
      Info.Union = llvm::StringRef(AttributeName) == "c_union";
      for (uint32_t I = Open + 1; I < Limit; ++I) {
        TokenKind Kind = this->syntax().Tokens.getToken(TokenIndex(I)).Kind;
        if (Kind == TokenKind::LBrace)
          break;
        if (this->syntax().Tokens.getSpelling(TokenIndex(I)) == "packed")
          Info.Packed = true;
      }
      std::string Output = "typedef ";
      Output += Info.Union ? "union " : "struct ";
      if (Info.Packed)
        Output += "__attribute__((packed)) ";
      Output += Name + " {";
      llvm::StringSet<> FieldNames;
      while (Cursor < Limit && !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::RBrace)) {
        if (!this->syntax()
                 .Tokens.getToken(TokenIndex(Cursor))
                 .is(TokenKind::Identifier)) {
          ++Cursor;
          continue;
        }
        CFieldInfo Field;
        Field.Name =
            this->syntax().Tokens.getSpelling(TokenIndex(Cursor)).str();
        ++Cursor;
        if (!isValidCName(Field.Name)) {
          error(DiagnosticID::err_c_abi, Item,
                {"invalid C field name '" + Field.Name + "'"});
        } else if (!FieldNames.insert(Field.Name).second) {
          error(DiagnosticID::err_duplicate_definition, Item, {Field.Name});
        }
        if (Cursor >= Limit || !this->syntax()
                                    .Tokens.getToken(TokenIndex(Cursor))
                                    .is(TokenKind::Colon)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"expected ':' after C field name '" + Field.Name + "'"});
          continue;
        }
        ++Cursor;
        if (!ParseCType(Cursor, Limit, Field)) {
          error(DiagnosticID::err_invalid_attribute, Item,
                {"invalid C type for field '" + Field.Name + "'"});
          break;
        }
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::At)) {
          ++Cursor;
          unsigned Bits = 0;
          if (Cursor >= Limit ||
              !this->syntax()
                   .Tokens.getToken(TokenIndex(Cursor))
                   .is(TokenKind::Integer) ||
              this->syntax()
                  .Tokens.getSpelling(TokenIndex(Cursor))
                  .getAsInteger(10, Bits) ||
              Bits == 0) {
            error(DiagnosticID::err_c_abi, Item,
                  {"invalid bitfield width for field '" + Field.Name + "'"});
          } else {
            Field.BitWidth = Bits;
          }
          ++Cursor;
        }
        Output += " " + Declaration(Field, Field.Name);
        if (Field.BitWidth)
          Output += " : " + llvm::Twine(*Field.BitWidth).str();
        Output += ";";
        Info.Fields.push_back(std::move(Field));
        if (Cursor < Limit && this->syntax()
                                  .Tokens.getToken(TokenIndex(Cursor))
                                  .is(TokenKind::Comma))
          ++Cursor;
      }
      if (Cursor >= Limit) {
        error(DiagnosticID::err_invalid_attribute, Item,
              {"unterminated C record field list"});
        continue;
      }
      Output += "} " + Name + ";";
      Module.CDeclarations.push_back(std::move(Output));
      if (llvm::StringRef(AttributeName) == "c_union") {
        // Unions and structs share validation, but the C tag differs.
      }
      CRecords.push_back(std::move(Info));
    }
  }
}

llvm::Type *
Sema::Impl::getCDataLLVMType(semir::TypeId Type, llvm::LLVMContext &Context,
                             llvm::DenseMap<uint32_t, llvm::Type *> &Cache,
                             llvm::DenseSet<uint32_t> &Active,
                             std::string &Error) {
  auto Cached = Cache.find(Type.getRawEncoding());
  if (Cached != Cache.end())
    return Cached->second;
  const semir::Type &Record = Module.Types.get(Type);
  llvm::Type *Result = nullptr;
  switch (Record.Kind) {
  case semir::TypeKind::Void:
    Result = llvm::Type::getVoidTy(Context);
    break;
  case semir::TypeKind::Integer:
    Result = llvm::Type::getIntNTy(Context, Record.Data0);
    break;
  case semir::TypeKind::Float:
    switch (static_cast<semir::FloatKind>(Record.Data0)) {
    case semir::FloatKind::Half:
      Result = llvm::Type::getHalfTy(Context);
      break;
    case semir::FloatKind::BFloat:
      Result = llvm::Type::getBFloatTy(Context);
      break;
    case semir::FloatKind::Float:
      Result = llvm::Type::getFloatTy(Context);
      break;
    case semir::FloatKind::Double:
      Result = llvm::Type::getDoubleTy(Context);
      break;
    case semir::FloatKind::X86_FP80:
      Result = llvm::Type::getX86_FP80Ty(Context);
      break;
    case semir::FloatKind::FP128:
      Result = llvm::Type::getFP128Ty(Context);
      break;
    case semir::FloatKind::PPC_FP128:
      Result = llvm::Type::getPPC_FP128Ty(Context);
      break;
    }
    break;
  case semir::TypeKind::Pointer:
    Result = llvm::PointerType::get(Context, Record.Data1);
    break;
  case semir::TypeKind::Array: {
    llvm::Type *Element = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                           Cache, Active, Error);
    if (!Element)
      return nullptr;
    Result = llvm::ArrayType::get(Element, Record.Data1);
    break;
  }
  case semir::TypeKind::Vector: {
    llvm::Type *Element = getCDataLLVMType(semir::TypeId(Record.Data0), Context,
                                           Cache, Active, Error);
    if (!Element)
      return nullptr;
    if ((Record.Flags & 1) != 0)
      Result = llvm::ScalableVectorType::get(Element, Record.Data1);
    else
      Result = llvm::FixedVectorType::get(Element, Record.Data1);
    break;
  }
  case semir::TypeKind::Struct: {
    if ((Record.Flags & 2) != 0) {
      Error = "C API types cannot be opaque";
      return nullptr;
    }
    if (!Active.insert(Type.getRawEncoding()).second) {
      Error = "C API types cannot be recursive by value";
      return nullptr;
    }
    llvm::SmallVector<llvm::Type *, 8> Fields;
    for (semir::TypeId Field :
         Module.Types.getTypeList(Record.Data0, Record.Data1)) {
      llvm::Type *Element =
          getCDataLLVMType(Field, Context, Cache, Active, Error);
      if (!Element) {
        Active.erase(Type.getRawEncoding());
        return nullptr;
      }
      Fields.push_back(Element);
    }
    Result = llvm::StructType::get(Context, Fields, (Record.Flags & 1) != 0);
    Active.erase(Type.getRawEncoding());
    break;
  }
  default:
    Error = "type is not a C data type";
    return nullptr;
  }
  Cache[Type.getRawEncoding()] = Result;
  return Result;
}

llvm::Error Sema::Impl::validateCGlobalType(semir::TypeId Type, NodeId Node) {
  (void)Node;
  llvm::LLVMContext Context;
  llvm::DenseMap<uint32_t, llvm::Type *> Cache;
  llvm::DenseSet<uint32_t> Active;
  std::string TypeError;
  llvm::Type *LlvmType =
      getCDataLLVMType(Type, Context, Cache, Active, TypeError);
  if (!LlvmType)
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        TypeError.empty() ? "C global type is not representable in C"
                          : TypeError);
  if (LlvmType->isVoidTy() || LlvmType->isFunctionTy() ||
      LlvmType->isLabelTy() || LlvmType->isTokenTy() ||
      LlvmType->isMetadataTy() || LlvmType->isVectorTy())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "C global type is not representable in C");
  if (auto *Record = llvm::dyn_cast<llvm::StructType>(LlvmType))
    if (Record->getNumElements() == 0)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "C global type cannot be an empty struct");
  return llvm::Error::success();
}

void Sema::Impl::validateCApi() {
  if (CRecords.empty() && CEnums.empty() && CTypedefs.empty())
    return;

  std::string Source = "typedef __INT8_TYPE__ int8_t;\n"
                       "typedef __UINT8_TYPE__ uint8_t;\n"
                       "typedef __INT16_TYPE__ int16_t;\n"
                       "typedef __UINT16_TYPE__ uint16_t;\n"
                       "typedef __INT32_TYPE__ int32_t;\n"
                       "typedef __UINT32_TYPE__ uint32_t;\n"
                       "typedef __INT64_TYPE__ int64_t;\n"
                       "typedef __UINT64_TYPE__ uint64_t;\n"
                       "typedef __INTPTR_TYPE__ intptr_t;\n"
                       "typedef __UINTPTR_TYPE__ uintptr_t;\n";
  for (semir::NameId Include : Module.CIncludes)
    Source += "#include " + Module.Names.get(Include).str() + "\n";
  for (const std::string &Declaration : Module.CDeclarations)
    Source += Declaration + "\n";

  codegen::CImportLayouts Layouts;
  if (!getCImporter().queryLayouts(Source, Layouts))
    return;

  llvm::StringMap<const codegen::CImportLayoutRecord *> Records;
  llvm::StringMap<const codegen::CImportLayoutRecord *> Unions;
  llvm::StringMap<const codegen::CImportLayoutEnum *> Enums;
  llvm::StringMap<const codegen::CImportLayoutTypedef *> Typedefs;
  for (const codegen::CImportLayoutRecord &Info : Layouts.Records) {
    llvm::StringMap<const codegen::CImportLayoutRecord *> &Table =
        Info.Union ? Unions : Records;
    Table.try_emplace(Info.Name, &Info);
  }
  for (const codegen::CImportLayoutEnum &Info : Layouts.Enums)
    Enums.try_emplace(Info.Name, &Info);
  for (const codegen::CImportLayoutTypedef &Info : Layouts.Typedefs)
    Typedefs.try_emplace(Info.Name, &Info);

  llvm::LLVMContext Context;
  llvm::DataLayout DataLayout(Options.DataLayout);
  llvm::DenseMap<uint32_t, llvm::Type *> TypeCache;
  llvm::DenseSet<uint32_t> ActiveTypes;

  auto LayoutOf = [&](semir::TypeId Type, uint64_t &Size, uint64_t &Align,
                      const llvm::StructLayout *&StructLayout,
                      std::string &Message) -> bool {
    Message.clear();
    llvm::Type *LlvmType =
        getCDataLLVMType(Type, Context, TypeCache, ActiveTypes, Message);
    if (!LlvmType)
      return false;
    StructLayout = nullptr;
    if (auto *Record = llvm::dyn_cast<llvm::StructType>(LlvmType)) {
      StructLayout = DataLayout.getStructLayout(Record);
      Size = StructLayout->getSizeInBytes();
      Align = StructLayout->getAlignment().value();
    } else {
      Size = DataLayout.getTypeAllocSize(LlvmType);
      Align = DataLayout.getABITypeAlign(LlvmType).value();
    }
    return true;
  };

  auto TargetType = [&](llvm::StringRef Name) -> semir::TypeId {
    auto Found = NamedTypes.find(Name);
    return Found == NamedTypes.end() ? semir::TypeId() : Found->second;
  };

  for (const CRecordInfo &Info : CRecords) {
    const auto &Table = Info.Union ? Unions : Records;
    auto Found = Table.find(Info.Name);
    if (Found == Table.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C declaration for '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutRecord &CLayout = *Found->second;
    semir::TypeId Type = TargetType(Info.Target);
    if (!Type.isValid()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"unknown pllvm type for C declaration '" + Info.Name + "'"});
      continue;
    }
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("cannot validate C declaration '") + Info.Name +
             "': " + Message});
      continue;
    }
    uint64_t Csize = CLayout.Size;
    uint64_t Calign = CLayout.Align;
    if (Csize != Size || Calign != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C declaration '") + Info.Name + "' has size " +
             llvm::Twine(Csize).str() + " and alignment " +
             llvm::Twine(Calign).str() + ", but the pllvm type has size " +
             llvm::Twine(Size).str() + " and alignment " +
             llvm::Twine(Align).str()});
      continue;
    }
    if (CLayout.Fields.size() != Info.Fields.size()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C declaration '") + Info.Name + "' has " +
             llvm::Twine(CLayout.Fields.size()).str() + " fields, but " +
             llvm::Twine(Info.Fields.size()).str() + " were declared"});
      continue;
    }
    if (Info.Union) {
      bool Mismatch = false;
      for (const codegen::CImportLayoutField &Field : CLayout.Fields)
        Mismatch |= Field.OffsetBits != 0;
      if (Mismatch)
        error(DiagnosticID::err_c_abi, Info.Node,
              {std::string("C union field offset mismatch in '") + Info.Name +
               "'"});
      continue;
    }
    bool HasBitField = false;
    for (const codegen::CImportLayoutField &Field : CLayout.Fields)
      HasBitField |= Field.BitWidth >= 0;
    if (HasBitField) {
      bool Mismatch = false;
      for (size_t I = 0; I != Info.Fields.size(); ++I) {
        if (!Info.Fields[I].BitWidth)
          continue;
        const codegen::CImportLayoutField &Field = CLayout.Fields[I];
        if (Field.BitWidth < 0 ||
            *Info.Fields[I].BitWidth != static_cast<unsigned>(Field.BitWidth))
          Mismatch = true;
        if (Field.OffsetBits + static_cast<uint64_t>(Field.BitWidth) >
            Csize * 8)
          Mismatch = true;
      }
      if (Mismatch)
        error(
            DiagnosticID::err_c_abi, Info.Node,
            {std::string("C bitfield layout mismatch in '") + Info.Name + "'"});
      continue;
    }
    if (StructLayout) {
      bool Mismatch = false;
      for (size_t I = 0; I != Info.Fields.size(); ++I) {
        uint64_t Expected = StructLayout->getElementOffset(I) * 8;
        if (CLayout.Fields[I].OffsetBits != Expected) {
          Mismatch = true;
          break;
        }
      }
      if (Mismatch) {
        error(DiagnosticID::err_c_abi, Info.Node,
              {std::string("C declaration '") + Info.Name +
               "' field offsets do not match the pllvm type"});
      }
    }
  }

  for (const CEnumInfo &Info : CEnums) {
    auto Found = Enums.find(Info.Name);
    if (Found == Enums.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C enum declaration for '" + Info.Name + "'"});
      continue;
    }
    semir::TypeId Type = TargetType(Info.Target);
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!Type.isValid() ||
        !LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot validate C enum '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutEnum &CLayout = *Found->second;
    if (CLayout.Size != Size || CLayout.Align != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C enum '") + Info.Name +
             "' layout does not match the pllvm type"});
      continue;
    }
    bool Mismatch = CLayout.Members.size() != Info.Members.size();
    for (size_t I = 0; !Mismatch && I != Info.Members.size(); ++I) {
      const codegen::CImportLayoutEnumMember &Member = CLayout.Members[I];
      if (Member.Name != Info.Members[I].Name)
        Mismatch = true;
      if (Info.Members[I].Value && *Info.Members[I].Value != Member.Value)
        Mismatch = true;
    }
    if (Mismatch)
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C enum '") + Info.Name +
             "' values do not match the annotation"});
  }

  for (const CTypedefInfo &Info : CTypedefs) {
    auto Found = Typedefs.find(Info.Name);
    if (Found == Typedefs.end()) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot find C typedef '" + Info.Name + "'"});
      continue;
    }
    semir::TypeId Type = TargetType(Info.Target);
    uint64_t Size = 0;
    uint64_t Align = 0;
    const llvm::StructLayout *StructLayout = nullptr;
    std::string Message;
    if (!Type.isValid() ||
        !LayoutOf(Type, Size, Align, StructLayout, Message)) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {"cannot validate C typedef '" + Info.Name + "'"});
      continue;
    }
    const codegen::CImportLayoutTypedef &CLayout = *Found->second;
    if (CLayout.Size != Size || CLayout.Align != Align) {
      error(DiagnosticID::err_c_abi, Info.Node,
            {std::string("C typedef '") + Info.Name +
             "' layout does not match the pllvm type"});
    }
  }
}

void Sema::Impl::importCHeaders() {
  for (NodeId Item : Parsed.Items) {
    if (this->syntax().Tree.getNodeKind(Item) != NodeKind::MetaImportC)
      continue;
    if (!isEnabled(Item))
      continue;
    TokenCursor Cursor(this->syntax().Tokens,
                       this->syntax().Tree.getTokenIndex(Item),
                       this->syntax().Tree.getEndTokenIndex(Item));
    bool IsPublic = Cursor.consumeKeyword("pub");
    if (!Cursor.consumeKeyword("importC"))
      continue;
    llvm::SmallVector<std::string, 0> Headers;
    if (Cursor.at(TokenKind::LBracket)) {
      Cursor.advance();
      while (!Cursor.atEnd() && !Cursor.at(TokenKind::RBracket)) {
        if (Cursor.at(TokenKind::String)) {
          Headers.push_back(unquote(Cursor.spelling()));
          Cursor.advance();
        }
        if (!Cursor.consume(TokenKind::Comma))
          break;
      }
      Cursor.consume(TokenKind::RBracket);
    } else if (Cursor.at(TokenKind::String)) {
      Headers.push_back(unquote(Cursor.spelling()));
      Cursor.advance();
    } else {
      error(DiagnosticID::err_expected_token, Cursor.getIndex(),
            {"header string", Cursor.spelling().str()});
      continue;
    }
    std::string NameSpace;
    if (Cursor.consumeKeyword("as") && Cursor.at(TokenKind::Identifier)) {
      NameSpace = Cursor.spelling().str();
      Cursor.advance();
    }
    if (NameSpace.empty()) {
      error(DiagnosticID::err_c_abi, Cursor.getIndex(),
            {"importC requires an 'as' namespace"});
      continue;
    }
    CurrentCImportPublic = IsPublic;
    getCImporter().importHeaders(Headers, NameSpace);
    CurrentCImportPublic = false;
  }
}

void Sema::Impl::createCExportWrappers() {
  for (FunctionInfo &Info : FunctionInfos) {
    if (!Info.HasBody || !Info.ID.isValid())
      continue;
    semir::Function &Function = Module.Functions[Info.ID.getRawEncoding()];
    if (!Function.HasCExport || Function.IsDeclaration)
      continue;
    std::string SourceName = Module.Names.get(Function.Name).str();
    std::string ExportName = Function.CExportName.isValid()
                                 ? Module.Names.get(Function.CExportName).str()
                                 : SourceName;
    if (llvm::StringRef(ExportName).starts_with("_pllvm_")) {
      Diagnostics.report(DiagnosticID::err_reserved_symbol, SourceLocation(),
                         {ExportName});
      continue;
    }
    auto Existing = FunctionNames.find(ExportName);
    if ((Existing != FunctionNames.end() && Existing->second != Info.ID) ||
        GlobalNames.count(ExportName) || AliasNames.contains(ExportName) ||
        Comdats.count(ExportName)) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export name '" + ExportName +
                          "' conflicts with an existing symbol"});
      continue;
    }
    if (!Function.CExportName.isValid())
      Function.CExportName = Module.Names.add(ExportName);
    const semir::Type &FunctionType = Module.Types.get(Function.Type);
    semir::TypeId ReturnType(FunctionType.Data0);
    llvm::ArrayRef<semir::TypeId> Params =
        Module.Types.getTypeList(FunctionType.Data1, FunctionType.Data2);
    auto HasTargetExt = [&](semir::TypeId Type) {
      return Module.Types.get(Type).Kind == semir::TypeKind::TargetExt;
    };
    bool TargetExt = HasTargetExt(ReturnType);
    for (semir::TypeId Param : Params)
      TargetExt |= HasTargetExt(Param);
    if (TargetExt) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"C export does not support target extension types"});
      continue;
    }
    codegen::CImporter &Importer = getCImporter();
    bool Aggregate = Importer.isCAbiAggregate(ReturnType);
    for (semir::TypeId Param : Params)
      Aggregate |= Importer.isCAbiAggregate(Param);
    if ((FunctionType.Flags & 1) != 0 && Aggregate) {
      Diagnostics.report(DiagnosticID::err_c_abi, SourceLocation(),
                         {"cannot export variadic C function '" + ExportName +
                          "' with aggregate parameters or return"});
      continue;
    }
    codegen::CAbiInfo ReturnAbi;
    llvm::SmallVector<codegen::CAbiInfo, 0> ParameterAbi;
    if (!Importer.classifyCAbiSignature(ReturnType, Params, ReturnAbi,
                                        ParameterAbi))
      continue;
    if (!Aggregate) {
      if (ExportName != SourceName)
        Function.Name = Module.Names.add(ExportName);
      Importer.addCAbiAttributes(Function, ReturnAbi, ParameterAbi);
      continue;
    }
    Importer.createCExportWrapper(Info.ID, ParameterAbi, ReturnAbi);
  }
}

} // namespace pllvm
