// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_SEMA_SEMAINTERNAL_H
#define PLLVM_SEMA_SEMAINTERNAL_H

#include "pllvm/Sema/Sema.h"

#include "pllvm/CodeGen/CImport.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/IR.h"
#include "pllvm/Meta/Engine.h"
#include "pllvm/Meta/Interpreter.h"
#include "pllvm/Meta/JIT.h"
#include "pllvm/Meta/Reflection.h"
#include "pllvm/Meta/ValueABI.h"
#include "pllvm/Parse/ConstantParser.h"
#include "pllvm/Parse/InstructionParser.h"
#include "pllvm/Parse/Lexer.h"
#include "pllvm/Parse/Parser.h"
#include "pllvm/Parse/TypeParser.h"

#include "pllvm/Support/Config.h"
#include "pllvm/Support/Mangling.h"
#include "pllvm/Support/Version.h"
#include "pllvm/Syntax/Attributes.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"

#include "clang/Basic/Diagnostic.h"
#include "clang/Basic/DiagnosticIDs.h"
#include "clang/Basic/DiagnosticOptions.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Basic/TargetOptions.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/TargetParser/Host.h"
#include "llvm/TargetParser/Triple.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/FloatingPointMode.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/Dwarf.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/Signals.h"
#include "llvm/Support/TargetSelect.h"

#include <algorithm>
#include <functional>
#include <memory>

using namespace llvm;

namespace pllvm {

enum FastMathFlag : uint16_t {
  FMFNone = 0,
  FMFReassoc = 1 << 0,
  FMFNoNaNs = 1 << 1,
  FMFNoInfs = 1 << 2,
  FMFNoSignedZeros = 1 << 3,
  FMFAllowReciprocal = 1 << 4,
  FMFAllowContract = 1 << 5,
  FMFApproxFunc = 1 << 6,
  FMFFast = FMFReassoc | FMFNoNaNs | FMFNoInfs | FMFNoSignedZeros |
            FMFAllowReciprocal | FMFAllowContract | FMFApproxFunc,
};

class TokenCursor {
public:
  TokenCursor(const TokenizedBuffer &Tokens, TokenIndex Begin, TokenIndex End)
      : Tokens(&Tokens), Current(Begin), End(End) {}

  bool atEnd() const {
    return Current.getRawEncoding() > End.getRawEncoding() ||
           Tokens->getToken(Current).Kind == TokenKind::Eof;
  }
  const Token &peek(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return eofToken();
    return Tokens->getToken(TokenIndex(Index));
  }
  TokenIndex peekIndex(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      Index = End.getRawEncoding();
    return TokenIndex(Index);
  }
  StringRef spelling(size_t Offset = 0) const {
    uint32_t Index = Current.getRawEncoding() + static_cast<uint32_t>(Offset);
    if (Index > End.getRawEncoding())
      return {};
    return Tokens->getSpelling(TokenIndex(Index));
  }
  bool at(TokenKind Kind) const { return peek().Kind == Kind; }
  bool atKeyword(StringRef Text) const {
    return peek().Kind == TokenKind::Identifier && spelling() == Text;
  }
  void advance() {
    if (!atEnd())
      Current = TokenIndex(Current.getRawEncoding() + 1);
  }
  void advance(size_t Count) {
    for (size_t I = 0; I != Count; ++I)
      advance();
  }
  void advanceTo(TokenIndex Target) {
    while (!atEnd() && getIndex() < Target)
      advance();
  }
  TokenIndex previousIndex() const {
    uint32_t Index = getIndex().getRawEncoding();
    return TokenIndex(Index == 0 ? 0 : Index - 1);
  }
  bool consume(TokenKind Kind) {
    if (!at(Kind))
      return false;
    advance();
    return true;
  }
  bool consumeKeyword(StringRef Text) {
    if (!atKeyword(Text))
      return false;
    advance();
    return true;
  }
  TokenIndex getIndex() const { return Current; }
  TokenIndex getEnd() const { return End; }
  const TokenizedBuffer &getTokens() const { return *Tokens; }

private:
  const TokenizedBuffer *Tokens;
  TokenIndex Current;
  TokenIndex End;
};

bool isMetadataNodeKind(semir::MetadataKind Kind);
void addRequiredFeature(SmallVectorImpl<StringRef> &Features,
                        StringRef Feature);
SmallVector<StringRef, 2> explicitIntrinsicFeatures(StringRef Name,
                                                    StringRef Arch);
std::string unquote(StringRef Text);
bool isCIdentifier(StringRef Name);
bool isCKeyword(StringRef Name);
bool isReservedCName(StringRef Name);
bool isValidCName(StringRef Name);
std::string cNameKind(StringRef Attribute);
std::string stripSigil(StringRef Text);
StringRef stripSigilRef(StringRef Text, std::string &Storage);
bool isIntegerTypeName(StringRef Name);
bool isByteTypeName(StringRef Name);
bool isFloatTypeName(StringRef Name);
bool isKnownTemplateConstraint(StringRef Name);
bool isTypeStart(const Token &Token);
bool isTypeKeyword(StringRef Spelling);
semir::FloatKind getFloatKind(StringRef Name);
const fltSemantics &getFloatSemantics(semir::FloatKind Kind);
std::optional<unsigned> getPredicate(StringRef Name, bool IsFloat);
bool isValidAlignment(uint64_t Value);
bool isIntegerIndexType(const semir::Module &Module, semir::TypeId Type);
bool isUnresolvedNamedType(const semir::Module &Module, semir::TypeId Type);
APInt parseMetadataInteger(StringRef Text, unsigned Width);
void collectChildNodes(const ParseTree &Tree, NodeId Id,
                       SmallVectorImpl<NodeId> &Children);

struct Sema::Impl : codegen::CImportHooks,
                    meta::InterpreterHost,
                    InstructionParserHost,
                    TypeParserHost {
  SourceManager &SourceManagerRef;
  ParsedFile &Parsed;
  ParsedFile *ActiveFile = nullptr;

  ParsedFile &syntax() { return ActiveFile ? *ActiveFile : Parsed; }
  const ParsedFile &syntax() const { return ActiveFile ? *ActiveFile : Parsed; }
  DiagnosticEngine &Diagnostics;
  SemaOptions Options;
  /// Pointer width of the effective target, computed once because type size
  /// and alignment queries are frequent.
  unsigned PointerWidth = 32;
  semir::Module Module;
  Config ConfigData;

  codegen::CImporter &getCImporter() {
    if (!CImporterState) {
      codegen::CImportOptions ImportOptions;
      ImportOptions.TargetTriple = Options.TargetTriple;
      ImportOptions.SourceDirectory = Options.SourceDirectory;
      ImportOptions.IncludePaths.append(Options.CIncludePaths.begin(),
                                        Options.CIncludePaths.end());
      ImportOptions.SystemIncludePaths.append(
          Options.CSystemIncludePaths.begin(),
          Options.CSystemIncludePaths.end());
      ImportOptions.Defines.append(Options.CDefines.begin(),
                                   Options.CDefines.end());
      ImportOptions.Standard = Options.CStandard;
      ImportOptions.CacheDir = Options.CCacheDir;
      ImportOptions.Verbose = Options.Verbose;
      CImporterState = std::make_unique<codegen::CImporter>(
          Module, std::move(ImportOptions), *this, Diagnostics);
    }
    return *CImporterState;
  }

  struct TemplateDef;
  const MetaFunctionDefinition *
  findMetaFunction(StringRef Name) const override {
    auto Found = MetaFunctions.find(Name);
    return Found == MetaFunctions.end() ? nullptr : &Found->second;
  }

  std::optional<APInt> findMetaConstant(StringRef Name) const override {
    const ConstValue *Binding = findLocalConst(Name);
    if (!Binding) {
      auto Found = ConstValues.find(Name);
      if (Found != ConstValues.end())
        Binding = &Found->second;
    }
    if (!Binding)
      return std::nullopt;
    const semir::Constant &Constant = Module.Constants.get(Binding->Value);
    if (Constant.Kind != semir::ConstantKind::Integer)
      return std::nullopt;
    return Module.Constants.getInteger(Binding->Value);
  }

  semir::TypeId parseTypeRange(TokenIndex Begin, TokenIndex End,
                               TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::TypeId Type = parseType(Cursor);
    Next = Cursor.getIndex();
    return Type;
  }
  semir::ValueId parseValueRange(semir::TypeId Type, TokenIndex Begin,
                                 TokenIndex End, TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::ValueId Value = parseValue(Type, Cursor);
    Next = Cursor.getIndex();
    return Value;
  }
  semir::ConstantId parseConstantRange(semir::TypeId Type, TokenIndex Begin,
                                       TokenIndex End,
                                       TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    semir::ConstantId Constant = parseConstant(Type, Cursor);
    Next = Cursor.getIndex();
    return Constant;
  }
  semir::ConstantId parseTemplateIntExpression(semir::TypeId Type,
                                               TokenIndex Begin, TokenIndex End,
                                               TokenIndex &Next) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    if (Cursor.at(TokenKind::MetaName) &&
        Cursor.peek(1).Kind != TokenKind::Plus &&
        Cursor.peek(1).Kind != TokenKind::Minus &&
        Cursor.peek(1).Kind != TokenKind::Star &&
        Cursor.peek(1).Kind != TokenKind::Slash &&
        Cursor.peek(1).Kind != TokenKind::Percent &&
        Cursor.peek(1).Kind != TokenKind::LessLess &&
        Cursor.peek(1).Kind != TokenKind::GreaterGreater &&
        Cursor.peek(1).Kind != TokenKind::Ampersand &&
        Cursor.peek(1).Kind != TokenKind::Pipe &&
        Cursor.peek(1).Kind != TokenKind::Caret) {
      std::string Name = stripSigil(Cursor.spelling());
      Cursor.advance();
      Next = Cursor.getIndex();
      if (auto Constant = getConstValue(Name))
        return *Constant;
    }
    APInt Value = parseMetaIntExpr(Cursor, 1024);
    Next = Cursor.getIndex();
    unsigned Bits = 64;
    if (Type.isValid() &&
        Module.Types.get(Type).Kind == semir::TypeKind::Integer)
      Bits = Module.Types.get(Type).Data0;
    bool InRange = Value.isNegative() ? Value.getSignificantBits() <= Bits
                                      : Value.getActiveBits() <= Bits;
    if (!InRange) {
      SmallString<40> Text;
      Value.toString(Text, 10, true);
      error(DiagnosticID::err_integer_range, Begin,
            {Text.str().str(), std::to_string(Bits)});
      Value = Value.trunc(Bits);
    }
    return Module.Constants.addInteger(Type, Value.sextOrTrunc(Bits));
  }
  void parseAttributeRange(
      TokenIndex Begin, TokenIndex End,
      SmallVectorImpl<semir::AttributeId> &Attributes) override {
    TokenCursor Cursor(this->syntax().Tokens, Begin, End);
    parseAttributes(Cursor, Attributes, false);
  }
  void reportError(DiagnosticID Id, TokenIndex Location,
                   ArrayRef<std::string> Args) override {
    error(Id, Location, Args);
  }
  semir::FunctionId findFunction(StringRef Name) override {
    auto Found = FunctionNames.find(Name);
    if (Found != FunctionNames.end())
      return Found->second;
    auto Dependency = TemplateDependencyFunctions.find(Name);
    if (Dependency != TemplateDependencyFunctions.end())
      return Dependency->second;
    if (importTemplateDependencyFunction(Name))
      return TemplateDependencyFunctions[Name];
    return semir::FunctionId();
  }
  semir::FunctionId findOrCreateDeferredFunction(StringRef Name,
                                                 semir::TypeId ReturnType,
                                                 TokenIndex Location) override {
    auto Existing = DeferredFunctions.find(Name);
    if (Existing != DeferredFunctions.end())
      return Existing->second;
    if (CImporterState && CImporterState->isSkippedMacro(Name))
      error(DiagnosticID::err_c_abi, Location,
            {"function-like C macro '" + Name.str() +
             "' cannot be imported; write a wrapper function"});
    semir::TypeId Type = Module.Types.addFunction(ReturnType, {}, true);
    semir::Function Function;
    Function.Name = Module.Names.add(Name);
    Function.Type = Type;
    Function.IsDeclaration = true;
    Function.IsExternal = true;
    Function.IsPlaceholder = true;
    semir::FunctionId Id(static_cast<uint32_t>(Module.Functions.size()));
    Module.Functions.push_back(Function);
    DeferredFunctions[Name] = Id;
    DeferredLocations[Id.getRawEncoding()] = Location;
    return Id;
  }
  const TemplateDef *findTemplateDefinition(StringRef Name);
  bool hasTemplate(StringRef Name) override {
    return findTemplateDefinition(Name) != nullptr;
  }
  bool templateParamIsType(StringRef Name, size_t Index) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition || Index >= Definition->Params.size())
      return false;
    return Definition->Params[Index].ParamKind == TemplateParam::Kind::Type;
  }
  semir::TypeId templateParamType(StringRef Name, size_t Index) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition || Index >= Definition->Params.size())
      return semir::TypeId();
    return Definition->Params[Index].Type;
  }
  semir::FunctionId instantiateTemplate(StringRef Name,
                                        ArrayRef<semir::TypeId> TypeArgs,
                                        ArrayRef<semir::ConstantId> ValueArgs,
                                        TokenIndex Location) override {
    const TemplateDef *Definition = findTemplateDefinition(Name);
    if (!Definition)
      return semir::FunctionId();
    return instantiateTemplate(*Definition, TypeArgs, ValueArgs, Location);
  }
  StringRef functionTargetCPU() override {
    return ActiveFunctionInfo ? getFunctionTargetCPU(*ActiveFunctionInfo)
                              : StringRef();
  }
  StringRef functionTargetFeatures() override {
    return ActiveFunctionInfo ? getFunctionTargetFeatures(*ActiveFunctionInfo)
                              : StringRef();
  }
  semir::ValueId emitInstruction(const InstructionEmission &Emission) override {
    ParseTree &Tree = this->syntax().Tree;
    TokenIndex Location = Emission.OpcodeToken.isValid() ? Emission.OpcodeToken
                                                         : Emission.Location;
    if (!Emission.ResultName.empty() &&
        (NamedValues.count(Emission.ResultName) ||
         NamedBlocks.count(Emission.ResultName)))
      error(DiagnosticID::err_duplicate_definition, Emission.Location,
            {Emission.ResultName});
    if (Emission.Alignment != 0 && !isValidAlignment(Emission.Alignment))
      error(DiagnosticID::err_invalid_attribute, Location,
            {"alignment must be a non-zero power of two"});
#if LLVM_VERSION_MAJOR < 24
    if (Emission.Kind == semir::Opcode::BitExtract) {
      error(DiagnosticID::err_invalid_instruction, Location,
            {"bitextract requires LLVM 24"});
      return {};
    }
    if (Emission.Kind == semir::Opcode::BitInsert) {
      error(DiagnosticID::err_invalid_instruction, Location,
            {"bitinsert requires LLVM 24"});
      return {};
    }
    if ((Emission.Kind == semir::Opcode::Load ||
         Emission.Kind == semir::Opcode::Store) &&
        (Emission.Flags & semir::InstFlagElementwise) != 0) {
      error(DiagnosticID::err_invalid_instruction, Location,
            {"elementwise load and store require LLVM 24"});
      return {};
    }
#endif
    if (Emission.Kind == semir::Opcode::GetElementPtr) {
      for (size_t I = 1; I < Emission.Operands.size(); ++I) {
        semir::ValueId Operand = Emission.Operands[I];
        if (!Operand.isValid())
          continue;
        semir::TypeId OperandType = Module.Values.get(Operand).Type;
        if (!isIntegerIndexType(Module, OperandType))
          error(DiagnosticID::err_invalid_gep, Location,
                {"index must have an integer type, but got '" +
                 typeSpelling(OperandType) + "'"});
      }
    }
    uint32_t FirstChild = static_cast<uint32_t>(Tree.size());
    TokenIndex End = Location;
    std::pair<TokenIndex, TokenIndex> TypeRange = Emission.TypeRange;
    if (!TypeRange.first.isValid())
      TypeRange = {Location, Location};
    if (Emission.Type.isValid()) {
      (void)Tree.addNode(NodeKind::Type, TypeRange.first, TypeRange.second,
                         static_cast<uint32_t>(Tree.size()));
      if (TypeRange.second.getRawEncoding() > End.getRawEncoding())
        End = TypeRange.second;
    }
    for (size_t I = 0; I != Emission.Operands.size(); ++I) {
      semir::ValueId Operand = Emission.Operands[I];
      OperandRole Role = OperandRole::Value;
      if (Operand.isValid()) {
        const semir::Value &Value = Module.Values.get(Operand);
        if (Value.Kind == semir::ValueKind::BasicBlock)
          Role = OperandRole::Block;
        else if (Value.Kind == semir::ValueKind::Function)
          Role = OperandRole::Function;
        else if (Value.Kind == semir::ValueKind::Constant)
          Role = OperandRole::Constant;
      }
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.OperandRanges.size()
              ? Emission.OperandRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      if (!Range.first.isValid())
        Range = {Location, Location};
      NodeId OperandNode =
          Tree.addNode(NodeKind::Operand, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(OperandNode).Flags = static_cast<uint16_t>(Role);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    auto AddAttributeNode = [&](TokenIndex Begin, TokenIndex AttributeEnd) {
      NodeId AttributeNode =
          Tree.addNode(NodeKind::Attribute, Begin, AttributeEnd,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(AttributeNode).Flags =
          static_cast<uint16_t>(OperandRole::Attribute);
      if (AttributeEnd.getRawEncoding() > End.getRawEncoding())
        End = AttributeEnd;
    };
    for (size_t I = 0; I != Emission.Attributes.size(); ++I)
      AddAttributeNode(I < Emission.AttributeRanges.size()
                           ? Emission.AttributeRanges[I].first
                           : Location,
                       I < Emission.AttributeRanges.size()
                           ? Emission.AttributeRanges[I].second
                           : Location);
    for (size_t I = 0; I != Emission.ReturnAttributes.size(); ++I)
      AddAttributeNode(I < Emission.ReturnAttributeRanges.size()
                           ? Emission.ReturnAttributeRanges[I].first
                           : Location,
                       I < Emission.ReturnAttributeRanges.size()
                           ? Emission.ReturnAttributeRanges[I].second
                           : Location);
    for (size_t ArgumentIndex = 0;
         ArgumentIndex != Emission.ArgumentAttributes.size(); ++ArgumentIndex) {
      ArrayRef<semir::AttributeId> Argument =
          Emission.ArgumentAttributes[ArgumentIndex];
      for (size_t I = 0; I != Argument.size(); ++I) {
        bool HasRange =
            ArgumentIndex < Emission.ArgumentAttributeRanges.size() &&
            I < Emission.ArgumentAttributeRanges[ArgumentIndex].size();
        AddAttributeNode(
            HasRange ? Emission.ArgumentAttributeRanges[ArgumentIndex][I].first
                     : Location,
            HasRange ? Emission.ArgumentAttributeRanges[ArgumentIndex][I].second
                     : Location);
      }
    }
    for (size_t I = 0; I != Emission.Metadata.size(); ++I) {
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.MetadataRanges.size()
              ? Emission.MetadataRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      NodeId MetadataNode =
          Tree.addNode(NodeKind::Metadata, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(MetadataNode).Flags =
          static_cast<uint16_t>(OperandRole::Metadata);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    for (size_t I = 0; I != Emission.Bundles.size(); ++I) {
      std::pair<TokenIndex, TokenIndex> Range =
          I < Emission.BundleRanges.size()
              ? Emission.BundleRanges[I]
              : std::pair<TokenIndex, TokenIndex>{Location, Location};
      NodeId BundleNode =
          Tree.addNode(NodeKind::OperandBundle, Range.first, Range.second,
                       static_cast<uint32_t>(Tree.size()));
      Tree.getNode(BundleNode).Flags =
          static_cast<uint16_t>(OperandRole::Bundle);
      if (Range.second.getRawEncoding() > End.getRawEncoding())
        End = Range.second;
    }
    NodeId SyntaxNode =
        Tree.addNode(NodeKind::InstructionSyntax, Location, End, FirstChild);
    Tree.getNode(SyntaxNode).Flags = static_cast<uint16_t>(Emission.Kind);

    semir::InstId Inst =
        Module.Insts.add(Emission.Kind, Emission.Type, Emission.Operands,
                         SyntaxNode, Emission.Flags);
    Module.InstNames.resize(Module.Insts.size());
    if (!Emission.ResultName.empty())
      Module.InstNames[Inst.getRawEncoding()] =
          Module.Names.add(Emission.ResultName);
    semir::InstExtra &Extra = Module.Insts.getExtra(Inst);
    Extra.FastMathFlags = Emission.FastMathFlags;
    Extra.Predicate = Emission.Predicate;
    Extra.CallingConv = Emission.CallingConv;
    Extra.TailCallKind = Emission.TailCallKind;
    Extra.Alignment = Emission.Alignment;
    Extra.CallAddressSpace = Emission.CallAddressSpace;
    Extra.Extra0 = Emission.Extra0;
    Extra.Extra1 = Emission.Extra1;
    Extra.Extra2 = Emission.Extra2;
    if (!Emission.Indices.empty())
      Module.Insts.setIndices(Inst, Emission.Indices);
    for (const InstructionBundle &Bundle : Emission.Bundles)
      Module.Insts.addOperandBundle(Inst, Bundle.Tag, Bundle.Inputs);
    for (semir::AttributeId Attribute : Emission.Attributes)
      Module.Insts.addAttribute(Inst, Attribute);
    Module.Insts.setReturnAttributes(Inst, Emission.ReturnAttributes);
    for (size_t I = 0; I != Emission.ArgumentAttributes.size(); ++I)
      Module.Insts.setArgumentAttributes(Inst, I,
                                         Emission.ArgumentAttributes[I]);
    for (const semir::MetadataAttachment &Attachment : Emission.Metadata)
      Module.Insts.addMetadataAttachment(Inst, Attachment);
    if (Emission.Location.isValid()) {
      SourceLocation SourceLocation =
          this->syntax().Tokens.getLocation(Emission.Location);
      LineCol LineCol = SourceManagerRef.getLineCol(SourceLocation);
      Module.InstDebugLocs.resize(Module.Insts.size());
      Module.InstDebugLocs[Inst.getRawEncoding()] = {
          LineCol.Line, LineCol.Column, SourceLocation};
    }
    if (Emission.InsertIndex >= Module.Blocks.get(Emission.Block).Insts.size())
      Module.Blocks.addInstruction(Emission.Block, Inst);
    else
      Module.Blocks.insertInstruction(Emission.Block, Emission.InsertIndex,
                                      Inst);
    if (Emission.Type.isValid() &&
        Module.Types.get(Emission.Type).Kind != semir::TypeKind::Void) {
      semir::ValueId Value = Module.Values.add(
          semir::ValueKind::Instruction, Emission.Type, Inst.getRawEncoding());
      if (!Emission.ResultName.empty()) {
        // The duplicate is already diagnosed. Still register the later value
        // so forward references resolve and do not produce cascading unknown
        // symbol errors.
        NamedValues[Emission.ResultName] = Value;
        resolveDeferredLocal(Module.Blocks.get(Emission.Block).Parent,
                             Emission.ResultName, Value);
      }
      return Value;
    }
    if (!Emission.ResultName.empty())
      error(DiagnosticID::err_invalid_instruction, Emission.Location,
            {"a void instruction cannot produce a value"});
    return semir::ValueId();
  }

  bool hasFunction(StringRef Name) const override {
    return FunctionNames.count(Name) != 0;
  }
  void addFunction(StringRef Name, semir::FunctionId Id) override {
    FunctionNames[Name] = Id;
    if (CurrentCImportPublic)
      Module.Functions[Id.getRawEncoding()].IsExported = true;
  }
  bool hasGlobal(StringRef Name) const override {
    return GlobalNames.count(Name) != 0;
  }
  void addGlobal(StringRef Name, semir::GlobalId Id) override {
    GlobalNames[Name] = Id;
    if (CurrentCImportPublic)
      Module.Globals[Id.getRawEncoding()].IsExported = true;
  }
  bool hasConstant(StringRef Name) const override {
    return findLocalConst(Name) || ConstValues.count(Name) != 0;
  }
  void addConstant(StringRef Name, semir::TypeId Type,
                   semir::ConstantId Value) override {
    storeConstant(Name, ConstValue{Type, Value}, TokenIndex());
  }
  void addNamedType(StringRef Name, semir::TypeId Type) override {
    NamedTypes[Name] = Type;
    if (!CurrentCImportPublic)
      return;
    for (const semir::ExportedType &Exported : Module.ExportedTypes)
      if (Exported.Type == Type)
        return;
    Module.ExportedTypes.push_back({Module.Names.add(Name), Type});
  }
  void applyFunctionDefaults(semir::Function &Function) override {
    applyDefaultAttributes(Function, true);
  }
  bool exportsDeclarations() const override { return CurrentCImportPublic; }

  struct FunctionInfo {
    semir::FunctionId ID;
    NodeId Node;
    TokenIndex BodyOpen;
    TokenIndex BodyEnd;
    bool HasBody = false;
    /// Source file for an imported inline definition; null for local code.
    ParsedFile *File = nullptr;
    /// Module that defined an imported inline function, used to resolve
    /// declarations the body references.
    const semir::Module *SourceModule = nullptr;
    StringMap<semir::MetadataId> MetadataDefs;
    SmallVector<std::string, 0> ParamNames;
  };

  SmallVector<FunctionInfo, 0> FunctionInfos;
  SmallVector<NodeId, 0> TypeDefinitionNodes;
  StringMap<NodeId> TypeDefinitionNodesByName;
  StringSet<> ParsedTypeBodies;
  StringSet<> TypeBodiesInProgress;
  StringMap<NodeId> ConstDefinitionNodes;
  StringSet<> ConstsInProgress;
  DenseMap<unsigned, SmallVector<semir::AttributeId, 0>> AttributeGroups;
  StringMap<semir::TypeId> NamedTypes;
  StringMap<semir::FunctionId> FunctionNames;
  StringMap<semir::GlobalId> GlobalNames;
  StringSet<> AliasNames;
  StringMap<semir::AliasId> AliasIds;
  StringSet<> ImportedSymbols;
  StringSet<> UsedImportedSymbols;
  StringMap<semir::ValueId> NamedValues;
  /// Block labels are looked up for every branch and, unlike named values,
  /// their keys are not needed after the function body is lowered.  Keep the
  /// owning label strings in a vector that is reserved up front and use a dense
  /// map from those stable views to block ids, so registering a block does not
  /// allocate a hash-map entry.
  std::vector<std::string> NamedBlockLabels;
  DenseMap<StringRef, semir::BlockId> NamedBlocks;
  struct DeferredLocalUse {
    semir::ValueId Placeholder;
    TokenIndex Location;
  };
  /// Phi operands may refer to values defined later in the textual function
  /// body, as long as the definition dominates the incoming edge.  Keep one
  /// placeholder per unresolved use, grouped by function and symbol.
  DenseMap<uint32_t, StringMap<SmallVector<DeferredLocalUse, 2>>>
      DeferredLocalUses;
  semir::FunctionId CurrentFunction;
  StringMap<semir::ComdatId> Comdats;
  std::unique_ptr<codegen::CImporter> CImporterState;
  /// Set while importing the declarations of a `pub importC` statement.
  bool CurrentCImportPublic = false;
  const FunctionInfo *ActiveFunctionInfo = nullptr;
  bool FileFastMathSeen = false;
  uint16_t FileFastMathFlags = 0;
  struct CFieldInfo {
    std::string Name;
    std::string Base;
    std::string Prefix;
    std::string Suffix;
    std::optional<unsigned> BitWidth;
  };
  struct CRecordInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    bool Union = false;
    bool Packed = false;
    SmallVector<CFieldInfo, 0> Fields;
  };
  struct CEnumMember {
    std::string Name;
    std::optional<int64_t> Value;
  };
  struct CEnumInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    SmallVector<CEnumMember, 0> Members;
  };
  struct CTypedefInfo {
    NodeId Node;
    std::string Name;
    std::string Target;
    CFieldInfo Type;
  };
  SmallVector<CRecordInfo, 0> CRecords;
  SmallVector<CEnumInfo, 0> CEnums;
  SmallVector<CTypedefInfo, 0> CTypedefs;
  StringMap<std::string> CLinkNames;
  StringMap<std::string> CIdentifierNames;
  StringMap<semir::MetadataId> MetadataDefs;
  struct ConstValue {
    semir::TypeId Type;
    semir::ConstantId Value;
  };
  struct ConstScope {
    StringMap<ConstValue> Values;
  };
  StringMap<ConstValue> ConstValues;
  SmallVector<ConstScope, 4> LocalConstScopes;

  struct TemplateParam {
    enum class Kind { Type, Integer, Float, String } ParamKind = Kind::Type;
    std::string Name;
    semir::TypeId Type;
    std::string Constraint;
  };
  struct TemplateDef {
    std::string Name;
    ParsedFile *File = nullptr;
    std::string DefiningModule;
    const semir::Module *SourceModule = nullptr;
    bool Imported = false;
    NodeId Node;
    TokenIndex ReturnBegin;
    TokenIndex ReturnEnd;
    TokenIndex ParamsBegin;
    TokenIndex ParamsEnd;
    TokenIndex BodyOpen;
    TokenIndex BodyClose;
    SmallVector<TemplateParam, 0> Params;
    SmallVector<semir::AttributeId, 0> Attributes;
    bool HasFastMathDefaults = false;
    uint16_t FastMathFlags = 0;
    semir::NameId TargetCpu;
    semir::NameId TargetFeatures;
    semir::NameId TuneCpu;
    StringMap<semir::MetadataId> MetadataDefs;
  };
  StringMap<TemplateDef> Templates;
  const semir::Module *ActiveTemplateModule = nullptr;
  StringMap<semir::TypeId> TemplateDependencyTypes;
  StringMap<semir::ConstantId> TemplateDependencyConstants;
  StringMap<semir::FunctionId> TemplateDependencyFunctions;
  StringMap<semir::FunctionId> DeferredFunctions;
  DenseMap<uint32_t, TokenIndex> DeferredLocations;
  StringSet<> TemplateDependencyTemplates;
  DenseMap<uint32_t, semir::TypeId> TemplateTypeImportCache;
  DenseMap<uint32_t, semir::ConstantId> TemplateConstantImportCache;
  SmallVector<std::unique_ptr<ParsedFile>, 0> ImportedFiles;
  const ParseTree *TypeIndexTree = nullptr;
  size_t TypeIndexSize = 0;
  /// Type node with the widest token range that starts at each token, indexed
  /// by the token so that a lookup does not hash a dense small integer.  A
  /// slot holds the raw node encoding plus one and is zero when the token
  /// starts no type.  Nodes are appended in postorder, so a wider node
  /// sharing a start token is always indexed after the narrower ones.
  /// Narrower nodes that start at the same token are descendants of this node
  /// and are found in its subtree when a cursor ends inside it.
  SmallVector<uint32_t, 0> WidestTypeNodeAt;

  struct ProcValue {
    enum class Kind {
      Invalid,
      Module,
      Function,
      Global,
      Metadata,
      DebugMetadata,
      Block,
      Value,
      Attribute,
      Alias,
      Type,
      InsertionPoint,
      Symbol,
      String,
      Integer,
      Float,
      List,
      Code,
    } ValueKind = Kind::Invalid;
    uint64_t ID = 0;
    APInt Integer{64, 0};
    APFloat Float{APFloat::IEEEdouble()};
    std::string Text;
    SmallVector<uint64_t, 0> Elements;
    SmallVector<Kind, 0> ElementKinds;
    std::shared_ptr<const meta::CodeFragment> Fragment;
  };
  static uint64_t procInt(const ProcValue &Value) {
    return Value.Integer.getLimitedValue();
  }
  using ProcMacroDef = ProcMacroDefinition;
  using MetaFunctionDef = MetaFunctionDefinition;
  StringMap<ProcMacroDef> ProcMacros;
  StringMap<MetaFunctionDef> MetaFunctions;
  StringMap<meta::Value> MetaFunctionCache;
  semir::BlockId ActiveProcBlock;
  uint32_t ActiveProcInsertionPoint = ~0u;
  TokenIndex ActiveProcInvocation;
  struct InsertionPoint {
    semir::BlockId Block;
    size_t Index = 0;
  };
  SmallVector<InsertionPoint, 8> InsertionPoints;
  semir::BlockId ActiveSplitContinuation;
  uint32_t CurrentInsertionPoint = ~0u;
  bool RanProcMacro = false;
  TokenIndex LastProcMacroLocation;

  // Token buffers of the compile-time functions currently being executed.
  // A function defined in another module carries token indices from that
  // module, so diagnostics must fall back to the invocation site.
  struct ExecutionScopeState {
    const TokenizedBuffer *Tokens = nullptr;
    TokenIndex Invocation;
  };
  SmallVector<ExecutionScopeState, 4> ExecutionScopes;

  TokenIndex normalizeExecutionLocation(TokenIndex Location) const {
    if (ExecutionScopes.empty())
      return Location;
    const ExecutionScopeState &Scope = ExecutionScopes.back();
    if (Scope.Tokens != &this->syntax().Tokens)
      return Scope.Invocation;
    return Location;
  }

  struct ExecutionScope {
    Impl &Self;
    ExecutionScope(Impl &Self, const TokenizedBuffer *Tokens,
                   TokenIndex Invocation)
        : Self(Self) {
      ExecutionScopeState State;
      State.Tokens = Tokens;
      State.Invocation = Self.normalizeExecutionLocation(Invocation);
      Self.ExecutionScopes.push_back(State);
    }
    ~ExecutionScope() { Self.ExecutionScopes.pop_back(); }
  };

  struct CompileTimeRuntime : meta::Runtime {
    Impl &Self;
    bool AllowBuilder;
    CompileTimeRuntime(Impl &Self, bool AllowBuilder)
        : Self(Self), AllowBuilder(AllowBuilder) {}
    Expected<meta::Value> findConstant(StringRef Name) override {
      return Self.findMetaConstantValue(Name);
    }
    Expected<meta::Value> call(StringRef Callee,
                               ArrayRef<meta::Value> Arguments,
                               TokenIndex Location) override {
      return Self.callCompileTime(Callee, Arguments, Location, AllowBuilder);
    }
    Expected<meta::Value> resolveType(StringRef Spelling,
                                      TokenIndex Location) override {
      return Self.resolveTypeValue(Spelling, Location);
    }
    StringRef dataLayout() const override { return Self.Options.DataLayout; }
    Expected<meta::Value> evaluatePredicate(StringRef Expression,
                                            TokenIndex Location) override {
      (void)Location;
      return meta::Value::integer(
          APInt(1, Self.ConfigData.evaluate(Expression) ? 1 : 0));
    }
    bool allowsBuilderCalls() const override { return AllowBuilder; }
  };
  StringSet<> ActiveMetaCalls;

  StringMap<semir::TypeId> TypeBindings;
  StringMap<semir::ConstantId> ConstBindings;
  StringMap<semir::FunctionId> InstantiationCache;
  unsigned InstantiationDepth = 0;
  TokenIndex ActiveInstantiationLocation;
  std::string ActiveInstantiationArguments;
  SmallVector<std::pair<SourceLocation, std::string>, 0> InstantiationStack;
  TokenIndex DiagnosticToken;
  /// Message stored by the last failed procedural-macro builder operation and
  /// read back through `@pllvm.last_error`.
  std::string ProcLastError;

  Impl(SourceManager &SourceManager, ParsedFile &Parsed,
       DiagnosticEngine &Diagnostics, SemaOptions SemaConfig);

  semir::TypeId makeSimpleType(semir::TypeKind Kind) {
    semir::Type Type;
    Type.Kind = Kind;
    return Module.Types.add(Type);
  }

  SourceLocation location(TokenIndex Index) const {
    return this->syntax().Tokens.getLocation(Index);
  }
  SourceRange range(NodeId Node) const {
    return this->syntax().Tree.getSourceRange(this->syntax().Tokens, Node);
  }
  StringRef spelling(TokenIndex Index) const {
    return this->syntax().Tokens.getSpelling(Index);
  }

  void error(DiagnosticID Id, TokenIndex Index,
             ArrayRef<std::string> Args = {}) {
    Diagnostics.report(Id, location(Index), Args);
  }
  void error(DiagnosticID Id, NodeId Node, ArrayRef<std::string> Args = {}) {
    Diagnostics.report(
        Id, this->syntax().Tree.getLocation(this->syntax().Tokens, Node), Args);
  }

  bool expect(TokenCursor &Cursor, TokenKind Kind, StringRef What) {
    if (Cursor.consume(Kind))
      return true;
    Diagnostics.report(DiagnosticID::err_expected_token,
                       this->syntax().Tokens.getLocation(Cursor.getIndex()),
                       {What.str(), Cursor.spelling().str()});
    return false;
  }

  void run();
  void prepareTypes();
  enum class AttributePosition { Return, Parameter, Function };
  bool validateAttributePlacement(ArrayRef<semir::AttributeId> Attributes,
                                  AttributePosition Position,
                                  TokenIndex Location);
  void validateSourceAttributes();
  void prepareFunctionNames();
  void prepareGlobalNames();
  void prepareAttributeGroups();
  void collectCDeclarations();
  void validateCApi();
  llvm::Type *getCDataLLVMType(semir::TypeId Type, LLVMContext &Context,
                               DenseMap<uint32_t, llvm::Type *> &Cache,
                               DenseSet<uint32_t> &Active, std::string &Error);
  llvm::Error validateCGlobalType(semir::TypeId Type, NodeId Node);
  void prepareGlobals();
  void prepareBuiltinGlobals();
  void prepareFunctions();
  void preinstantiateTemplates();
  void resolveDeferredFunctions();
  void prepareTemplates();
  void parseTemplateDefinition(NodeId Node);
  void prepareProcMacros();
  void prepareMetaFunctions();
  void importMetaDefinitions();
  void importInlineDefinitions();
  void parseMetaFunction(NodeId Node);
  Expected<meta::Value> evaluateMetaFunctionValue(StringRef Name,
                                                  ArrayRef<meta::Value> Args,
                                                  TokenIndex Location);
  void parseProcMacroDefinition(NodeId Node);
  bool parseProcMacroArguments(StringRef Name, TokenCursor &Invocation,
                               TokenIndex Location,
                               SmallVectorImpl<meta::Value> &Arguments);
  void executeProcMacroWithArguments(StringRef Name,
                                     ArrayRef<meta::Value> Arguments,
                                     semir::BlockId CurrentBlock,
                                     size_t InsertIndex, TokenIndex Location);
  void executeProcMacro(StringRef Name, TokenCursor &Invocation,
                        semir::BlockId CurrentBlock, TokenIndex Location);
  struct ProcMacroContext;

  ProcValue evalProcArg(TokenCursor &Cursor);
  ProcValue evalProcCallValues(StringRef Name, ArrayRef<ProcValue> Args,
                               TokenIndex Location);
  std::optional<ProcValue> evalProcDebugCall(ProcMacroContext &Context,
                                             StringRef Callee);
  std::optional<ProcValue> evalProcAliasCall(ProcMacroContext &Context,
                                             StringRef Callee);
  std::optional<ProcValue>
  evalProcTypeConstructorCall(ProcMacroContext &Context, StringRef Callee);
  std::optional<ProcValue> evalProcPropertyCall(ProcMacroContext &Context,
                                                StringRef Callee);
  std::optional<ProcValue> evalProcConstantCall(ProcMacroContext &Context,
                                                StringRef Callee);
  std::optional<ProcValue> evalProcBlockCall(ProcMacroContext &Context,
                                             StringRef Callee);
  std::optional<ProcValue> evalProcInstructionCall(ProcMacroContext &Context,
                                                   StringRef Callee);
  std::optional<ProcValue> evalProcModuleQueryCall(ProcMacroContext &Context,
                                                   StringRef Callee);
  std::optional<ProcValue> evalProcTypeDefinitionCall(ProcMacroContext &Context,
                                                      StringRef Callee);
  std::optional<ProcValue> evalProcMetadataCall(ProcMacroContext &Context,
                                                StringRef Callee);
  std::optional<ProcValue>
  evalProcGenericInstructionCall(ProcMacroContext &Context, StringRef Callee);
  /// Records a failed builder operation for `@pllvm.last_error` and reports
  /// the failure.
  void reportBuilderError(TokenIndex Location, ArrayRef<std::string> Args);
  ProcValue emitProcInstruction(uint32_t InsertionPointId, semir::Opcode Kind,
                                semir::TypeId Type,
                                ArrayRef<semir::ValueId> Operands,
                                TokenIndex Location, uint16_t Flags = 0,
                                uint32_t Alignment = 0, uint16_t Predicate = 0,
                                uint32_t Extra0 = 0, uint32_t Extra1 = 0,
                                uint32_t Extra2 = 0, uint8_t Tail = 0,
                                uint16_t CallingConv = 0, uint16_t FastMath = 0,
                                StringRef Name = {});
  ProcValue toHandle(semir::TypeId Type);
  meta::Value toMetaValue(const ProcValue &Value) const;
  ProcValue fromMetaValue(const meta::Value &Value) const;
  meta::Value procSpanValue(meta::ValueKind Kind, uint64_t Handle,
                            TokenIndex Begin, TokenIndex End);
  Expected<meta::Value> findMetaConstantValue(StringRef Name);
  Expected<meta::Value> resolveTypeValue(StringRef Spelling,
                                         TokenIndex Location);
  Expected<meta::Value> callCompileTime(StringRef Callee,
                                        ArrayRef<meta::Value> Args,
                                        TokenIndex Location, bool AllowBuilder);

  semir::FunctionId instantiateTemplate(const TemplateDef &Definition,
                                        ArrayRef<semir::TypeId> TypeArgs,
                                        ArrayRef<semir::ConstantId> ValueArgs,
                                        TokenIndex UseLocation);
  void parseTemplateBody(const TemplateDef &Definition,
                         semir::FunctionId FunctionId,
                         ArrayRef<std::string> ParamNames);
  std::string typeMangling(semir::TypeId Type) const;
  std::string templateMangling(const TemplateDef &Definition,
                               ArrayRef<semir::TypeId> TypeArgs,
                               ArrayRef<semir::ConstantId> ValueArgs);

  void parseTypeBody(NodeId Node);
  void ensureTypeBody(StringRef Name);
  void parseGlobal(NodeId Node);
  void parseFunctionBody(FunctionInfo &Info);
  void parseFunctionHeader(NodeId Node, FunctionInfo &Info);
  void parseInstruction(NodeId Node, const FunctionInfo &Info,
                        semir::BlockId Block);

  semir::TypeId parseType(TokenCursor &Cursor, unsigned Depth = 0);
  void refreshTypeIndex();
  semir::TypeId lookupNamedType(StringRef Name, TokenIndex Location) override;
  semir::TypeId lookupTypeBinding(StringRef Name) override;
  bool lookupMetaInteger(StringRef Name, uint64_t &Value) override;
  semir::TypeId evaluateMetaTypeCall(StringRef Name, TokenIndex NameLocation,
                                     TokenIndex Open,
                                     TokenIndex Close) override;
  void reportTypeError(DiagnosticID Id, TokenIndex Location,
                       ArrayRef<std::string> Args) override;
  semir::ConstantId parseConstant(semir::TypeId Type, TokenCursor &Cursor,
                                  unsigned Depth = 0);
  semir::ConstantId parseTemplateReference(semir::TypeId Expected,
                                           TokenCursor &Cursor, unsigned Depth);
  semir::ConstantId lowerConstant(NodeId Node, semir::TypeId Type,
                                  unsigned Depth);
  semir::TypeId parseNodeType(NodeId Node, unsigned Depth = 0);
  std::pair<semir::TypeId, semir::ConstantId>
  parseTypedConstant(TokenCursor &Cursor, unsigned Depth = 0);
  semir::ValueId parseValue(semir::TypeId Type, TokenCursor &Cursor,
                            unsigned Depth = 0);
  semir::MetadataId parseMetadataOperand(TokenCursor &Cursor,
                                         unsigned Depth = 0);
  bool parseMetadataAttachment(
      TokenCursor &Cursor,
      SmallVectorImpl<semir::MetadataAttachment> &Attachments);
  semir::ValueId makeConstantValue(semir::TypeId Type,
                                   semir::ConstantId Constant) override;
  semir::ValueId makeBlockValue(semir::BlockId Block);
  semir::ValueId lookupValue(StringRef Name, TokenIndex Index,
                             semir::TypeId Expected) override;
  void resolveDeferredLocal(semir::FunctionId Function, StringRef Name,
                            semir::ValueId Definition);
  void reportUnresolvedDeferredLocals();
  std::string typeSpelling(semir::TypeId Type) const;
  semir::ValueId lookupGlobal(StringRef Name, TokenIndex Index,
                              semir::TypeId Expected);
  void parseAttributes(TokenCursor &Cursor,
                       SmallVectorImpl<semir::AttributeId> &Attrs,
                       bool StopAtBrace);
  semir::AttributeId parseSingleAttribute(TokenCursor &Cursor);
  void parseLinkageAndVisibility(TokenCursor &Cursor, semir::Linkage &Linkage,
                                 semir::Visibility &Visibility,
                                 semir::DLLStorageClass &DllStorage,
                                 bool &DsoLocal);
  bool parseFastMath(TokenCursor &Cursor, uint16_t &Flags);
  bool parseFastMathFlags(TokenCursor &Cursor, uint16_t &Flags);
  void prepareFastMathDefault();
  std::string parseString(TokenCursor &Cursor);
  std::string sourceText(const TokenizedBuffer &Tokens, TokenIndex Begin,
                         TokenIndex End);
  std::string definitionSourceText(const ParsedFile &File, NodeId Node);
  std::string templateSourceText(const TemplateDef &Definition);
  bool isCompileTimeOnlyType(semir::TypeId Type) const;
  bool isCompileTimeOnlyType(semir::TypeId Type,
                             SmallDenseSet<uint32_t, 8> &Visited) const;
  /// A position in LLVM's type system. LLVM accepts different types in
  /// different positions; FunctionType and the aggregate type constructors
  /// reject the rest.
  enum class TypePosition {
    Value,
    Return,
    Parameter,
    ArrayElement,
    StructField,
    VectorElement,
  };
  bool isValidTypePosition(semir::TypeId Type, TypePosition Position,
                           SmallDenseSet<uint32_t, 8> &Active) const;
  bool isValidTypePosition(semir::TypeId Type, TypePosition Position) const;
  bool validateTypePosition(semir::TypeId Type, TypePosition Position,
                            TokenIndex Location);
  bool typeContainsX86AMX(semir::TypeId Type) const;
  bool typeReferences(semir::TypeId Type, semir::TypeId Target,
                      SmallDenseSet<uint32_t, 8> &Visited) const;
  Expected<meta::Value> evaluateInlineMetaBlock(TokenIndex Open,
                                                TokenIndex Close,
                                                semir::TypeId ResultType);
  semir::ConstantId materializeMetaConstant(semir::TypeId Type,
                                            const meta::Value &Value,
                                            TokenIndex Location);
  void validateRuntimeType(semir::TypeId Type, TokenIndex Location);
  semir::ConstantId parseIntegerConstant(semir::TypeId Type,
                                         StringRef Spelling);
  semir::ConstantId parseFloatConstant(semir::TypeId Type, StringRef Spelling);
  semir::Opcode parseOpcode(StringRef Spelling) const;
  void prepareConstants();
  void prepareMetadata();
  void importDeclarations();
  void importCHeaders();
  void createCExportWrappers();
  semir::TypeId importType(const semir::Module &Source, semir::TypeId Type,
                           DenseMap<uint32_t, semir::TypeId> &Cache);
  semir::AttributeId
  importAttribute(const semir::Module &Source, semir::AttributeId Id,
                  DenseMap<uint32_t, semir::TypeId> &TypeCache);
  semir::ConstantId
  importConstant(const semir::Module &Source, semir::ConstantId Constant,
                 DenseMap<uint32_t, semir::ConstantId> &Cache,
                 DenseMap<uint32_t, semir::TypeId> &TypeCache);
  const ConstValue *findLocalConst(StringRef Name) const;
  void storeConstant(StringRef Name, ConstValue Value, TokenIndex Location);
  void evaluateFunctionConstants(const FunctionInfo &Info);
  void parseConst(NodeId Node);
  bool ensureConstParsed(StringRef Name);
  void parseStaticAssert(NodeId Node);
  void reportStaticAssertFailure(NodeId Node, StringRef Message);
  bool parseMetaArgument(TokenCursor &Cursor, meta::Value &Value,
                         bool AllowBuilder = false);
  bool parseMetaArguments(TokenCursor &Cursor,
                          SmallVectorImpl<meta::Value> &Arguments,
                          bool AllowBuilder = false);
  unsigned getPointerWidth() const;
  uint64_t getTypeSize(semir::TypeId Type) const;
  uint64_t getTypeAlign(semir::TypeId Type) const;
  bool evaluateMetaPredicate(StringRef Function, TokenCursor &Cursor,
                             bool &Condition);
  APInt parseMetaIntExpr(TokenCursor &Cursor, unsigned Width,
                         unsigned MinPrecedence = 0, unsigned Depth = 0);
  std::optional<semir::ConstantId> getConstValue(StringRef Name);
  bool sameType(semir::TypeId Lhs, semir::TypeId Rhs) const;
  bool importTemplateDependencyType(StringRef Name);
  bool importTemplateDependencyConstant(StringRef Name);
  bool importTemplateDependencyFunction(StringRef Name);
  bool importTemplateDependencyTemplate(StringRef Name);
  std::string dependencyTemplateKey(StringRef Name);
  bool isTerminatorNode(NodeId Node) const {
    return this->syntax().Tree.getNodeKind(Node) == NodeKind::Terminator;
  }
  void reportUnknownType(TokenIndex Index, StringRef Name) {
    error(DiagnosticID::err_unknown_type, Index, {Name.str()});
  }
  bool isAttributeKeyword(StringRef Spelling) const;
  bool isEnabled(NodeId Item) const;
  bool isInstructionEnabled(NodeId Item) const;
  bool hasAttribute(NodeId Item, StringRef Name) const;
  std::string getAttributeString(NodeId Item, StringRef Name) const;
  SmallVector<std::string, 0> getAttributeStrings(NodeId Item,
                                                  StringRef Name) const;
  void parseTargetAttribute(NodeId Item, semir::Function &Function);
  void applyLLVMTargetAttributes(semir::Function &Function);
  void validateTargetSettings(NodeId Item, const semir::Function &Function);
  void validateTargetAttributeTargets(ArrayRef<semir::AttributeId> Attributes,
                                      TokenIndex Location);
  bool validateInlineAsm(semir::TypeId FunctionType, StringRef Constraints,
                         TokenIndex Location) override;
  bool validateInlineAsmTarget(StringRef Constraints, TokenIndex Location);
  void validateIntrinsicSignature(semir::TypeId FunctionType, StringRef Name,
                                  TokenIndex Location);
  void validateIntrinsicTarget(StringRef Name, StringRef TargetCpu,
                               StringRef TargetFeatures,
                               TokenIndex Location) override;
  std::string getEffectiveTriple() const;
  StringRef getFunctionTargetFeatures(const FunctionInfo &Info) const;
  StringRef getFunctionTargetCPU(const FunctionInfo &Info) const;
  bool evaluateAttributeRange(TokenIndex Begin, TokenIndex End) const;
  bool isTypeKeyword(StringRef Spelling) const;
  void applyDefaultAttributes(semir::Function &Function, bool CImport = false);
};

} // namespace pllvm

#endif // PLLVM_SEMA_SEMAINTERNAL_H
