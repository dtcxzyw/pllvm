// SPDX-License-Identifier: Apache-2.0
#include "MacrosInternal.h"

#include "pllvm/Parse/Lexer.h"

#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"

#include <atomic>
#include <memory>
#include <optional>

namespace pllvm::detail {

std::string valueKey(const Value &InputValue) {
  switch (InputValue.Kind) {
  case ValueKind::Integer: {
    llvm::SmallString<40> Text;
    InputValue.Integer.toString(Text, 10, true);
    return "i" + std::to_string(InputValue.Integer.getBitWidth()) + ":" +
           Text.str().str();
  }
  case ValueKind::Float: {
    llvm::SmallString<40> Text;
    InputValue.Float.bitcastToAPInt().toString(Text, 16, false);
    return "f" + Text.str().str();
  }
  case ValueKind::String:
  case ValueKind::Symbol:
  case ValueKind::Type:
    return "t" + InputValue.Text;
  case ValueKind::Code:
    return "code";
  case ValueKind::Aggregate:
  case ValueKind::List: {
    std::string Key = "a[";
    for (const Value &Element : InputValue.Elements)
      Key += valueKey(Element) + ",";
    return Key + "]";
  }
  default:
    return "h" + std::to_string(InputValue.Handle);
  }
}

std::string joinSpellings(const TokenizedBuffer &Tokens, uint32_t Begin,
                          uint32_t End) {
  llvm::SmallVector<llvm::StringRef, 0> Spellings;
  Spellings.reserve(End - Begin);
  for (uint32_t I = Begin; I < End; ++I)
    Spellings.push_back(Tokens.getSpelling(TokenIndex(I)));
  return llvm::join(Spellings, " ");
}

llvm::StringRef argumentSpelling(const Argument &Argument, size_t Index) {
  if (Index < Argument.Synthetic.size() &&
      Argument.Synthetic[Index].first == Index)
    return Argument.Synthetic[Index].second;
  for (const auto &Entry : Argument.Synthetic)
    if (Entry.first == Index)
      return Entry.second;
  return {};
}

/// Returns the space-joined spelling of an argument's tokens.
std::string joinArgumentSpellings(const Argument &Argument) {
  llvm::SmallVector<llvm::StringRef, 0> Spellings;
  Spellings.reserve(Argument.Tokens.size());
  for (size_t I = 0; I != Argument.Tokens.size(); ++I)
    Spellings.push_back(argumentSpelling(Argument, I));
  return llvm::join(Spellings, " ");
}

/// Returns a view of the synthetic spelling recorded for one output token, or
/// an empty view when there is none. DenseMap::lookup copies the stored string
/// for every query, including the many tokens without an entry.
llvm::StringRef
syntheticSpelling(const llvm::DenseMap<uint32_t, std::string> &Synthetics,
                  uint32_t Index) {
  auto It = Synthetics.find(Index);
  return It == Synthetics.end() ? llvm::StringRef()
                                : llvm::StringRef(It->second);
}

/// Counts the tokens a code fragment contributes without materializing it.
uint32_t fragmentTokenCount(const CodeFragment &Fragment) {
  uint32_t Count = 0;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces)
    Count += Piece.Splice ? fragmentTokenCount(*Piece.Splice) : 1;
  return Count;
}

namespace {

// Quote-local metadata definitions need a numeric name to stay anonymous.
// Start high so a generated name is unlikely to collide with a source-level
// metadata id; the IR printer renumbers all nodes afterwards.
std::atomic<uint64_t> NextQuoteMetadataId{1000000000};

} // namespace

bool Expander::parseInvocation(
    uint32_t Start, uint32_t &End, llvm::ArrayRef<meta::Parameter> Parameters,
    llvm::SmallVector<Argument, 0> &Arguments) const {
  uint32_t Open = Start + 1; // after @name
  if (!at(Open, TokenKind::Exclaim))
    return false;
  ++Open;
  if (!at(Open, TokenKind::LParen))
    return false;
  uint32_t Close = findMatching(Open, TokenKind::LParen, TokenKind::RParen);
  End = Close;
  uint32_t ArgumentStart = Open + 1;
  unsigned Depth = 0;
  for (uint32_t I = ArgumentStart; I <= Close; ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::LParen || Kind == TokenKind::LBracket ||
        Kind == TokenKind::Less || Kind == TokenKind::LBrace)
      ++Depth;
    else if (Kind == TokenKind::RParen || Kind == TokenKind::RBracket ||
             Kind == TokenKind::Greater || Kind == TokenKind::RBrace) {
      if (Depth != 0)
        --Depth;
    }
    bool IsEnd = I == Close || (Kind == TokenKind::Comma && Depth == 0);
    if (!IsEnd)
      continue;
    uint32_t ArgumentEnd = I;
    Argument Argument;
    uint32_t Begin = ArgumentStart;
    bool ExplicitKind = false;
    if (Begin + 1 < ArgumentEnd && at(Begin, TokenKind::Identifier)) {
      llvm::StringRef Kind = Tokens.getSpelling(TokenIndex(Begin));
      if (Kind == "type") {
        Argument.Kind = meta::Parameter::Kind::Type;
        ExplicitKind = true;
      } else if (Kind == "symbol") {
        Argument.Kind = meta::Parameter::Kind::Symbol;
        ExplicitKind = true;
      } else if (Kind == "value") {
        Argument.Kind = meta::Parameter::Kind::Value;
        ExplicitKind = true;
      } else if (Kind == "code") {
        Argument.Kind = meta::Parameter::Kind::Code;
        ExplicitKind = true;
      }
      if (ExplicitKind)
        ++Begin;
    }
    bool HadBraces = false;
    if (Argument.Kind == meta::Parameter::Kind::Code && Begin < ArgumentEnd &&
        at(Begin, TokenKind::LBrace) &&
        at(ArgumentEnd - 1, TokenKind::RBrace)) {
      uint32_t BraceClose =
          findMatching(Begin, TokenKind::LBrace, TokenKind::RBrace);
      if (BraceClose == ArgumentEnd - 1) {
        ++Begin;
        --ArgumentEnd;
        HadBraces = true;
      }
    }
    if (Begin == ArgumentEnd && Arguments.empty() && I == Close && !HadBraces)
      continue;
    if (ExplicitKind && Begin == ArgumentEnd) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(TokenIndex(ArgumentStart)),
                         {"empty macro argument"});
      continue;
    }
    bool Negative = false;
    uint32_t LiteralBegin = Begin;
    if (LiteralBegin < ArgumentEnd && at(LiteralBegin, TokenKind::Minus)) {
      Negative = true;
      ++LiteralBegin;
    }
    bool SingleLiteral = LiteralBegin + 1 == ArgumentEnd;
    if (!ExplicitKind && Arguments.size() < Parameters.size() &&
        SingleLiteral) {
      meta::Parameter::Kind Expected = Parameters[Arguments.size()].ParamKind;
      TokenKind LiteralKind = Tokens.getToken(TokenIndex(LiteralBegin)).Kind;
      bool Integer = LiteralKind == TokenKind::Integer;
      bool Floating =
          LiteralKind == TokenKind::Float || LiteralKind == TokenKind::Integer;
      bool String =
          LiteralKind == TokenKind::String || LiteralKind == TokenKind::CString;
      if (Expected == meta::Parameter::Kind::Integer && Integer)
        Argument.Kind = meta::Parameter::Kind::Integer;
      else if (Expected == meta::Parameter::Kind::Float && Floating)
        Argument.Kind = meta::Parameter::Kind::Float;
      else if (Expected == meta::Parameter::Kind::String && String)
        Argument.Kind = meta::Parameter::Kind::String;
      else if (Expected == meta::Parameter::Kind::Value &&
               (Integer || Floating || String))
        Argument.Kind = meta::Parameter::Kind::Value;
    }
    (void)Negative;
    for (uint32_t J = Begin; J < ArgumentEnd; ++J) {
      Argument.Tokens.push_back(Tokens.getToken(TokenIndex(J)));
      Argument.Lines.push_back(Tokens.getLine(TokenIndex(J)));
      Argument.Synthetic.push_back(
          {static_cast<uint32_t>(Argument.Tokens.size() - 1), spelling(J)});
    }
    Arguments.push_back(std::move(Argument));
    ArgumentStart = I + 1;
  }
  return true;
}

std::shared_ptr<const CodeFragment>
Expander::argumentFragment(const Argument &Argument) const {
  auto Fragment = std::make_shared<CodeFragment>();
  for (size_t I = 0; I != Argument.Tokens.size(); ++I) {
    CodeFragment::Piece Piece;
    Piece.Tok = Argument.Tokens[I];
    llvm::StringRef Spelling = argumentSpelling(Argument, I);
    if (!Spelling.empty())
      Piece.Spelling = Spelling.str();
    else
      Piece.Spelling =
          Tokens.getSourceManager()
              .getBuffer(Tokens.getFileID())
              .substr(Argument.Tokens[I].Offset, Argument.Tokens[I].Length)
              .str();
    Piece.Line = I < Argument.Lines.size() ? Argument.Lines[I] : 0;
    Fragment->Pieces.push_back(std::move(Piece));
  }
  return Fragment;
}

Argument Expander::fragmentArgument(const CodeFragment &Fragment) const {
  Argument Result;
  Result.Kind = meta::Parameter::Kind::Code;
  for (const CodeFragment::Piece &Piece : Fragment.Pieces) {
    if (!Piece.Splice) {
      uint32_t Index = static_cast<uint32_t>(Result.Tokens.size());
      Result.Tokens.push_back(Piece.Tok);
      Result.Lines.push_back(Piece.Line);
      Result.Synthetic.push_back({Index, Piece.Spelling});
      continue;
    }
    Argument Nested = fragmentArgument(*Piece.Splice);
    for (size_t I = 0; I != Nested.Tokens.size(); ++I) {
      uint32_t Index = static_cast<uint32_t>(Result.Tokens.size());
      Result.Tokens.push_back(Nested.Tokens[I]);
      Result.Lines.push_back(Nested.Lines[I]);
      std::string Spelling = Nested.Synthetic[I].second;
      Result.Synthetic.push_back({Index, std::move(Spelling)});
    }
  }
  return Result;
}

Value Expander::argumentValue(const Argument &Argument,
                              const meta::Parameter &Parameter,
                              TokenIndex Location) {
  auto SpellingAt = [&](size_t Index) -> llvm::StringRef {
    return argumentSpelling(Argument, Index);
  };
  if (Parameter.ParamKind == meta::Parameter::Kind::Integer) {
    bool Negative = false;
    size_t Begin = 0;
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Minus) {
      Negative = true;
      ++Begin;
    }
    if (Begin >= Argument.Tokens.size() ||
        Argument.Tokens[Begin].Kind != TokenKind::Integer) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects an integer"});
      return Value();
    }
    llvm::StringRef Digits = SpellingAt(Begin);
    unsigned Radix = 10;
    if (Digits.starts_with("0x") || Digits.starts_with("0X")) {
      Digits = Digits.drop_front(2);
      Radix = 16;
    }
    unsigned Bits = Parameter.Bits ? Parameter.Bits : 64;
    llvm::APInt IntValue(Bits, Digits, Radix);
    if (Negative)
      IntValue = -IntValue;
    return Value::integer(std::move(IntValue));
  }
  if (Parameter.ParamKind == meta::Parameter::Kind::Float) {
    bool Negative = false;
    size_t Begin = 0;
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Minus) {
      Negative = true;
      ++Begin;
    }
    if (Begin >= Argument.Tokens.size() ||
        (Argument.Tokens[Begin].Kind != TokenKind::Float &&
         Argument.Tokens[Begin].Kind != TokenKind::Integer)) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects a floating-point value"});
      return Value();
    }
    const llvm::fltSemantics *Semantics = &llvm::APFloat::IEEEdouble();
    if (Parameter.Bits == 16)
      Semantics = &llvm::APFloat::IEEEhalf();
    else if (Parameter.Bits == 32)
      Semantics = &llvm::APFloat::IEEEsingle();
    else if (Parameter.Bits == 80)
      Semantics = &llvm::APFloat::x87DoubleExtended();
    else if (Parameter.Bits == 128)
      Semantics = &llvm::APFloat::IEEEquad();
    llvm::APFloat FloatValue(*Semantics);
    auto Status = FloatValue.convertFromString(
        SpellingAt(Begin), llvm::APFloat::rmNearestTiesToEven);
    if (!Status) {
      llvm::consumeError(Status.takeError());
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"invalid floating-point macro argument"});
      return Value();
    }
    if (Negative)
      FloatValue.changeSign();
    return Value::floating(std::move(FloatValue));
  }
  if (Parameter.ParamKind == meta::Parameter::Kind::String) {
    if (Argument.Tokens.empty()) {
      Diagnostics.report(DiagnosticID::err_macro_invalid,
                         Tokens.getLocation(Location),
                         {"macro argument expects a string"});
      return Value();
    }
    llvm::StringRef StringValue = SpellingAt(0);
    if (StringValue.starts_with("c\""))
      StringValue = StringValue.drop_front(1);
    if (StringValue.size() >= 2 && StringValue.front() == '"' &&
        StringValue.back() == '"')
      StringValue = StringValue.drop_front().drop_back();
    Value StringResult = Value::text(ValueKind::String, StringValue.str());
    StringResult.Fragment = argumentFragment(Argument);
    return StringResult;
  }
  // Only the aggregate cases below need the space-joined argument text.
  std::string Text = joinArgumentSpellings(Argument);
  switch (Argument.Kind) {
  case meta::Parameter::Kind::Type: {
    Value TypeValue = Value::text(ValueKind::Type, Text);
    TypeValue.Fragment = argumentFragment(Argument);
    return TypeValue;
  }
  case meta::Parameter::Kind::Symbol: {
    Value SymbolValue = Value::text(ValueKind::Symbol, Text);
    SymbolValue.Fragment = argumentFragment(Argument);
    return SymbolValue;
  }
  case meta::Parameter::Kind::Value: {
    if (Argument.Tokens.empty())
      return Value::integer(llvm::APInt(64, 0));
    bool Negative = false;
    size_t Begin = 0;
    if (Argument.Tokens[0].Kind == TokenKind::Minus) {
      Negative = true;
      Begin = 1;
    }
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Integer) {
      llvm::APInt IntValue(64, Argument.Synthetic[Begin].second, 10);
      if (Negative)
        IntValue = -IntValue;
      return Value::integer(std::move(IntValue));
    }
    if (Begin < Argument.Tokens.size() &&
        Argument.Tokens[Begin].Kind == TokenKind::Float) {
      llvm::APFloat FloatValue(llvm::APFloat::IEEEdouble());
      auto Status = FloatValue.convertFromString(
          Argument.Synthetic[Begin].second, llvm::APFloat::rmNearestTiesToEven);
      if (!Status) {
        llvm::consumeError(Status.takeError());
        Diagnostics.report(DiagnosticID::err_macro_invalid,
                           Tokens.getLocation(Location),
                           {"invalid floating-point macro argument"});
        return Value();
      }
      if (Negative)
        FloatValue.changeSign();
      return Value::floating(std::move(FloatValue));
    }
    if (Begin < Argument.Tokens.size() &&
        (Argument.Tokens[Begin].Kind == TokenKind::String ||
         Argument.Tokens[Begin].Kind == TokenKind::CString)) {
      Value StringValue = Value::text(ValueKind::String, Text);
      StringValue.Fragment = argumentFragment(Argument);
      return StringValue;
    }
    Value DefaultValue = Value::text(ValueKind::Value, Text);
    DefaultValue.Fragment = argumentFragment(Argument);
    return DefaultValue;
  }
  case meta::Parameter::Kind::Code:
  case meta::Parameter::Kind::String:
  case meta::Parameter::Kind::Integer:
  case meta::Parameter::Kind::Float:
  case meta::Parameter::Kind::Handle:
  case meta::Parameter::Kind::List:
  case meta::Parameter::Kind::SSAContainer:
    break;
  }
  return Value::code(argumentFragment(Argument));
}

llvm::Expected<Value> Expander::resolveType(llvm::StringRef Spelling) {
  Value Result = Value::text(ValueKind::Type, Spelling.str());
  // A quote splice reproduces a type from its token structure. Scalar names
  // are already a single token, but a composite spelling such as
  // `{ i32, i64 }` must stay several tokens so the spliced template keeps a
  // valid type node instead of one identifier containing spaces.
  if (!Spelling.contains(' '))
    return Result;
  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  FileID File = SourceManagerRef.addBuffer("<meta-type>", Spelling);
  TokenizedBuffer Buffer = Lexer::tokenize(SourceManagerRef, File, Diagnostics);
  if (Buffer.size() < 2)
    return Result;
  auto Fragment = std::make_shared<CodeFragment>();
  for (uint32_t I = 0; I + 1 < Buffer.size(); ++I) {
    CodeFragment::Piece Piece;
    Piece.Tok = Buffer.getToken(TokenIndex(I));
    Piece.Spelling = Buffer.getSpelling(TokenIndex(I)).str();
    Piece.Line = 1;
    Fragment->Pieces.push_back(std::move(Piece));
  }
  Result.Fragment = std::move(Fragment);
  return Result;
}

llvm::Expected<Value> Expander::findConstant(llvm::StringRef Name) {
  auto Cached = ConstantCache.find(Name);
  if (Cached != ConstantCache.end())
    return Cached->second;
  for (uint32_t I = 0; I + 4 < Tokens.size(); ++I) {
    if (!keyword(I, "const") || !at(I + 1, TokenKind::MetaName) ||
        !at(I + 2, TokenKind::Equal))
      continue;
    if (Tokens.getSpelling(TokenIndex(I + 1)).drop_front() != Name)
      continue;
    uint32_t ValueIndex = I + 3;
    bool Negative = false;
    if (at(ValueIndex, TokenKind::Minus)) {
      Negative = true;
      ++ValueIndex;
    }
    // Skip a leading type spelling.
    if (at(ValueIndex, TokenKind::Identifier) &&
        (keyword(ValueIndex, "i8") || keyword(ValueIndex, "i16") ||
         keyword(ValueIndex, "i32") || keyword(ValueIndex, "i64") ||
         keyword(ValueIndex, "i128") || keyword(ValueIndex, "float") ||
         keyword(ValueIndex, "double") || keyword(ValueIndex, "half") ||
         keyword(ValueIndex, "bfloat") || keyword(ValueIndex, "str")))
      ++ValueIndex;
    if (ValueIndex >= Tokens.size())
      break;
    if (at(ValueIndex, TokenKind::Integer)) {
      llvm::APInt IntValue(64, Tokens.getSpelling(TokenIndex(ValueIndex)), 10);
      if (Negative)
        IntValue = -IntValue;
      Value Converted = Value::integer(std::move(IntValue));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::Float)) {
      llvm::APFloat FloatValue(llvm::APFloat::IEEEdouble());
      auto Status = FloatValue.convertFromString(
          Tokens.getSpelling(TokenIndex(ValueIndex)),
          llvm::APFloat::rmNearestTiesToEven);
      if (!Status) {
        llvm::consumeError(Status.takeError());
        break;
      }
      if (Negative)
        FloatValue.changeSign();
      Value Converted = Value::floating(std::move(FloatValue));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::String) ||
        at(ValueIndex, TokenKind::CString)) {
      Value Converted = Value::text(ValueKind::String, spelling(ValueIndex));
      ConstantCache[Name] = Converted;
      return Converted;
    }
    if (at(ValueIndex, TokenKind::GlobalName) &&
        ValueIndex + 1 < Tokens.size() &&
        at(ValueIndex + 1, TokenKind::LParen)) {
      uint32_t Close =
          findMatching(ValueIndex + 1, TokenKind::LParen, TokenKind::RParen);
      llvm::StringRef Callee = Tokens.getSpelling(TokenIndex(ValueIndex));
      llvm::SmallVector<Value, 2> Arguments;
      uint32_t ArgumentIndex = ValueIndex + 2;
      while (ArgumentIndex < Close) {
        uint32_t ArgumentEnd = ArgumentIndex;
        while (ArgumentEnd < Close && !at(ArgumentEnd, TokenKind::Comma))
          ++ArgumentEnd;
        std::string Text = joinSpellings(Tokens, ArgumentIndex, ArgumentEnd);
        if (!Text.empty()) {
          if (at(ArgumentIndex, TokenKind::Integer))
            Arguments.push_back(Value::integer(llvm::APInt(
                64, Tokens.getSpelling(TokenIndex(ArgumentIndex)), 10)));
          else
            Arguments.push_back(Value::text(ValueKind::Value, Text));
        }
        ArgumentIndex = ArgumentEnd + 1;
      }
      auto Result = callFunction(Callee, Arguments, TokenIndex(ValueIndex));
      if (!Result)
        return Result.takeError();
      ConstantCache[Name] = *Result;
      return *Result;
    }
    break;
  }
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unknown meta constant '$" + Name.str() + "'");
}

llvm::Expected<Value> Expander::callFunction(llvm::StringRef Callee,
                                             llvm::ArrayRef<Value> Arguments,
                                             TokenIndex Location) {
  (void)Location;
  std::string Name = Callee.str();
  if (llvm::StringRef(Name).starts_with("@"))
    Name.erase(0, 1);
  // Pure string/integer helpers cannot mutate the module, so hygienic macro
  // bodies may use them even though builder intrinsics stay unavailable.
  if (Name == "pllvm.str_eq" || Name == "pllvm.str_concat" ||
      Name == "pllvm.int_to_str") {
    auto IsText = [](const Value &Argument) {
      return Argument.Kind == ValueKind::String ||
             Argument.Kind == ValueKind::Symbol;
    };
    if (Name == "pllvm.str_eq") {
      bool Equal = Arguments.size() >= 2 &&
                   Arguments[0].Kind == ValueKind::String &&
                   Arguments[1].Kind == ValueKind::String &&
                   Arguments[0].Text == Arguments[1].Text;
      return Value::integer(llvm::APInt(1, Equal ? 1 : 0));
    }
    if (Name == "pllvm.str_concat") {
      if (Arguments.size() < 2 || !IsText(Arguments[0]) ||
          !IsText(Arguments[1]))
        return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                       "str_concat expects two strings");
      return Value::text(ValueKind::String,
                         Arguments[0].Text + Arguments[1].Text);
    }
    if (Arguments.empty() || Arguments[0].Kind != ValueKind::Integer)
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "int_to_str expects an integer");
    llvm::SmallString<32> Text;
    Arguments[0].Integer.toString(Text, 10, /*Signed=*/true);
    return Value::text(ValueKind::String, Text.str().str());
  }
  if (llvm::StringRef(Name).starts_with("pllvm."))
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "builder intrinsic '@" + Name +
            "' is not available during hygienic expansion");
  auto Definition = MetaFunctions.find(Name);
  if (Definition == MetaFunctions.end())
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "unknown meta function '@" + Name + "'");
  std::string Key = Name;
  for (const Value &Argument : Arguments)
    Key += ":" + valueKey(Argument);
  auto Cached = CallCache.find(Key);
  if (Cached != CallCache.end())
    return Cached->second;
  if (!ActiveCalls.insert(Key).second)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive meta function '" + Name + "'");
  meta::FunctionDefinition Function;
  Function.Name = Name;
  Function.Tokens = Definition->second.Buffer.get();
  Function.Parameters = Definition->second.Parameters;
  Function.BodyOpen = Definition->second.BodyOpen;
  Function.BodyClose = Definition->second.BodyClose;
  Function.ReturnKind = Definition->second.ReturnKind;
  Function.ReturnBits = Definition->second.ReturnBits;
  Function.QuoteTemplates = Definition->second.QuoteIds;
  auto Result = Engine.execute(Function, Arguments);
  ActiveCalls.erase(Key);
  if (!Result)
    return Result.takeError();
  CallCache[Key] = *Result;
  return *Result;
}

void Expander::appendSplice(const Argument &Argument,
                            llvm::StringRef ExpansionId, unsigned SpliceIndex,
                            TokenIndex Invocation,
                            llvm::SmallVectorImpl<Token> &Output,
                            llvm::DenseMap<uint32_t, std::string> &Synthetic,
                            llvm::DenseMap<uint32_t, uint32_t> &Lines,
                            uint32_t LineBase) {
  std::string Suffix = ExpansionId.str() + "_" + std::to_string(SpliceIndex);
  uint32_t ArgumentLineBase =
      Argument.Lines.empty() ? 0 : Argument.Lines.front();
  llvm::StringMap<std::string> Renames;
  auto SpellingOf = [&](size_t Index) -> llvm::StringRef {
    return argumentSpelling(Argument, Index);
  };
  llvm::StringSet<> DefinedLocals;
  llvm::StringSet<> DefinedLabels;
  bool InFunctionHeader = false;
  unsigned ParameterDepth = 0;
  for (size_t I = 0; I < Argument.Tokens.size(); ++I) {
    Token Token = Argument.Tokens[I];
    if (Token.Kind == TokenKind::LocalName && I + 1 < Argument.Tokens.size() &&
        Argument.Tokens[I + 1].Kind == TokenKind::Equal)
      DefinedLocals.insert(SpellingOf(I));
    if ((Token.Kind == TokenKind::Identifier ||
         Token.Kind == TokenKind::Integer) &&
        I + 1 < Argument.Tokens.size() &&
        Argument.Tokens[I + 1].Kind == TokenKind::Colon)
      DefinedLabels.insert(SpellingOf(I));
    if (Token.Kind == TokenKind::Identifier &&
        (SpellingOf(I) == "define" || SpellingOf(I) == "declare")) {
      InFunctionHeader = true;
      ParameterDepth = 0;
      continue;
    }
    if (!InFunctionHeader)
      continue;
    if (Token.Kind == TokenKind::LParen) {
      ++ParameterDepth;
    } else if (Token.Kind == TokenKind::RParen) {
      if (ParameterDepth != 0)
        --ParameterDepth;
    } else if (Token.Kind == TokenKind::LBrace) {
      InFunctionHeader = false;
    } else if (Token.Kind == TokenKind::LocalName && ParameterDepth != 0) {
      DefinedLocals.insert(SpellingOf(I));
    }
  }
  for (size_t I = 0; I < Argument.Tokens.size(); ++I) {
    Token Token = Argument.Tokens[I];
    if (Argument.Kind != meta::Parameter::Kind::Code) {
      Output.push_back(Token);
      Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase;
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = SpellingOf(I).str();
      continue;
    }
    bool IsLabel = (Token.Kind == TokenKind::Identifier ||
                    Token.Kind == TokenKind::Integer) &&
                   I + 1 < Argument.Tokens.size() &&
                   Argument.Tokens[I + 1].Kind == TokenKind::Colon;
    llvm::StringRef Original = SpellingOf(I);
    // A definition written inside the fragment owns its spelling even when the
    // invocation module also declares a named type with the same name. Only
    // references that stay outside the fragment are external type references.
    bool LocallyDefined = Token.Kind == TokenKind::LocalName &&
                          (DefinedLocals.contains(Original) ||
                           (Original.size() > 1 &&
                            DefinedLabels.contains(Original.drop_front())));
    bool IsNamedType = Token.Kind == TokenKind::LocalName &&
                       Original.size() > 1 && !LocallyDefined &&
                       NamedTypeNames.contains(Original.drop_front());
    bool RenameLocal = LocallyDefined && !IsNamedType;
    if (Token.Kind == TokenKind::LocalName && !RenameLocal && !IsNamedType &&
        !(Original.size() > 1 &&
          DefinedLabels.contains(Original.drop_front()))) {
      Diagnostics.report(
          DiagnosticID::err_macro_invalid, Tokens.getLocation(Invocation),
          {"macro code fragment captures local '" + Original.str() + "'"});
    }
    if (RenameLocal || IsLabel) {
      auto Inserted = Renames.try_emplace(Original);
      if (Inserted.second) {
        llvm::StringRef Base = Original;
        if (Token.Kind == TokenKind::LocalName && Base.starts_with("%"))
          Base = Base.drop_front();
        Inserted.first->second = "__pllvm_macro_" + Suffix + "_" + Base.str();
      }
      std::string Fresh = Inserted.first->second;
      if (Token.Kind == TokenKind::LocalName)
        Fresh = "%" + Fresh;
      uint32_t Line = LineBase + (I < Argument.Lines.size()
                                      ? Argument.Lines[I] - ArgumentLineBase
                                      : static_cast<uint32_t>(I));
      Output.push_back(Token);
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Fresh;
      Lines[static_cast<uint32_t>(Output.size() - 1)] = Line;
      continue;
    }
    Output.push_back(Token);
    uint32_t Line = LineBase + (I < Argument.Lines.size()
                                    ? Argument.Lines[I] - ArgumentLineBase
                                    : static_cast<uint32_t>(I));
    Lines[static_cast<uint32_t>(Output.size() - 1)] = Line;
    Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Original.str();
  }
}

void Expander::materializeLiteral(
    const CodeFragment &Fragment, llvm::StringRef ExpansionId,
    bool RenameLocals, TokenIndex Invocation, unsigned &SpliceCounter,
    llvm::StringMap<std::string> &Renames,
    llvm::StringMap<std::string> &LabelRenames,
    const llvm::DenseMap<uint32_t, std::string> &TypeRenames,
    llvm::SmallVectorImpl<Token> &Output,
    llvm::DenseMap<uint32_t, std::string> &Synthetic,
    llvm::DenseMap<uint32_t, uint32_t> &Lines, uint32_t LineBase) {
  // Metadata definitions are module-scoped, so a quote that defines a node
  // must get a fresh id on every expansion.
  llvm::StringMap<std::string> MetadataRenames;
  if (RenameLocals) {
    for (size_t I = 0; I + 1 < Fragment.Pieces.size(); ++I) {
      const CodeFragment::Piece &Piece = Fragment.Pieces[I];
      const CodeFragment::Piece &Next = Fragment.Pieces[I + 1];
      if (Piece.Splice || Next.Splice ||
          Piece.Tok.Kind != TokenKind::MetadataName ||
          Next.Tok.Kind != TokenKind::Equal)
        continue;
      llvm::StringRef Base = llvm::StringRef(Piece.Spelling).drop_front();
      // Named metadata is merged across expansions; only numbered nodes need
      // a fresh id.
      if (Base.empty() ||
          Base.find_first_not_of("0123456789") != llvm::StringRef::npos)
        continue;
      MetadataRenames.try_emplace(
          Piece.Spelling,
          ("!" + llvm::Twine(NextQuoteMetadataId.fetch_add(1))).str());
    }
  }
  for (size_t I = 0; I != Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice) {
      if (Piece.SpliceIsCode) {
        Argument Argument = fragmentArgument(*Piece.Splice);
        uint32_t SpliceBase =
            LineBase + Piece.Line + (SpliceCounter + 1) * 1000;
        appendSplice(Argument, ExpansionId, SpliceCounter++, Invocation, Output,
                     Synthetic, Lines, SpliceBase);
      } else {
        Argument Argument = fragmentArgument(*Piece.Splice);
        for (size_t TokenIndex = 0; TokenIndex != Argument.Tokens.size();
             ++TokenIndex) {
          Output.push_back(Argument.Tokens[TokenIndex]);
          uint32_t Position = static_cast<uint32_t>(Output.size() - 1);
          Lines[Position] = LineBase + Piece.Line;
          Synthetic[Position] = Argument.Synthetic[TokenIndex].second;
        }
      }
      continue;
    }
    Token Token = Piece.Tok;
    if (RenameLocals && Token.Kind == TokenKind::MetadataName) {
      auto Rename = MetadataRenames.find(Piece.Spelling);
      if (Rename != MetadataRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Rename->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals &&
        (Token.Kind == TokenKind::Integer || Token.Kind == TokenKind::String)) {
      auto Label = LabelRenames.find(Piece.Spelling);
      if (Label != LabelRenames.end()) {
        Token.Kind = TokenKind::Identifier;
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Label->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals && Token.Kind == TokenKind::LocalName) {
      auto Label = LabelRenames.find(Piece.Spelling);
      if (Label != LabelRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Label->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    if (RenameLocals && Token.Kind == TokenKind::LocalName) {
      auto TypeRename = TypeRenames.find(static_cast<uint32_t>(I));
      if (TypeRename != TypeRenames.end()) {
        Output.push_back(Token);
        Synthetic[static_cast<uint32_t>(Output.size() - 1)] =
            TypeRename->second;
        Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
        continue;
      }
    }
    bool IsLabel = Token.Kind == TokenKind::Identifier &&
                   I + 1 < Fragment.Pieces.size() &&
                   !Fragment.Pieces[I + 1].Splice &&
                   Fragment.Pieces[I + 1].Tok.Kind == TokenKind::Colon;
    bool IsNamedType =
        Token.Kind == TokenKind::LocalName && Piece.Spelling.size() > 1 &&
        NamedTypeNames.contains(llvm::StringRef(Piece.Spelling).drop_front());
    if (RenameLocals && (Token.Kind == TokenKind::LocalName || IsLabel) &&
        !IsNamedType) {
      llvm::StringRef Original = Piece.Spelling;
      auto Inserted = Renames.try_emplace(Original);
      if (Inserted.second) {
        llvm::StringRef Base = Original;
        if (Token.Kind == TokenKind::LocalName && Base.starts_with("%"))
          Base = Base.drop_front();
        Inserted.first->second =
            "__pllvm_macro_" + ExpansionId.str() + "_" + Base.str();
      }
      std::string Fresh = Inserted.first->second;
      if (Token.Kind == TokenKind::LocalName)
        Fresh = "%" + Fresh;
      Output.push_back(Token);
      Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Fresh;
      Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
      continue;
    }
    Output.push_back(Token);
    Synthetic[static_cast<uint32_t>(Output.size() - 1)] = Piece.Spelling;
    Lines[static_cast<uint32_t>(Output.size() - 1)] = LineBase + Piece.Line;
  }
}

void Expander::materialize(const CodeFragment &Fragment,
                           llvm::StringRef ExpansionId, TokenIndex Invocation,
                           llvm::SmallVectorImpl<Token> &Output,
                           llvm::DenseMap<uint32_t, std::string> &Synthetic,
                           llvm::DenseMap<uint32_t, uint32_t> &Lines,
                           uint32_t LineBase) {
  unsigned SpliceCounter = 0;
  llvm::StringMap<std::string> Renames;
  llvm::StringMap<std::string> LabelRenames;
  // Quote-template sections are the contiguous template ids that the parser
  // instantiates separately. A named type defined in two sections must get a
  // different fresh name in each, while references inside a section resolve to
  // that section's definition. References from a section without a definition
  // use the first definition of the spelling, which keeps the previous
  // cross-section behavior.
  llvm::SmallVector<uint32_t, 0> SectionOfPiece(Fragment.Pieces.size(), 0);
  for (size_t I = 1; I < Fragment.Pieces.size(); ++I)
    SectionOfPiece[I] =
        SectionOfPiece[I - 1] +
        (Fragment.Pieces[I].TemplateId != Fragment.Pieces[I - 1].TemplateId);
  llvm::DenseMap<uint32_t, llvm::StringMap<std::string>> SectionTypeDefs;
  llvm::StringMap<std::string> FirstTypeDef;
  llvm::StringSet<> UsedTypeNames;
  for (size_t I = 0; I + 2 < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice || Piece.Tok.Kind != TokenKind::LocalName ||
        Fragment.Pieces[I + 1].Tok.Kind != TokenKind::Equal ||
        Fragment.Pieces[I + 2].Spelling != "type")
      continue;
    llvm::StringRef Spelling = Piece.Spelling;
    llvm::StringRef Base = Spelling;
    if (Base.starts_with("%"))
      Base = Base.drop_front();
    std::string Fresh =
        ("%__pllvm_macro_" + ExpansionId + "_type_" + Base).str();
    unsigned Ordinal = 1;
    while (!UsedTypeNames.insert(Fresh).second)
      Fresh = ("%__pllvm_macro_" + ExpansionId + "_type_" + Base +
               llvm::Twine(Ordinal++))
                  .str();
    SectionTypeDefs[SectionOfPiece[I]][Spelling] = Fresh;
    FirstTypeDef.try_emplace(Spelling, Fresh);
  }
  llvm::DenseMap<uint32_t, std::string> TypeRenames;
  for (size_t I = 0; I < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice || Piece.Tok.Kind != TokenKind::LocalName)
      continue;
    const std::string *Fresh = nullptr;
    auto Section = SectionTypeDefs.find(SectionOfPiece[I]);
    if (Section != SectionTypeDefs.end()) {
      auto Definition = Section->second.find(Piece.Spelling);
      if (Definition != Section->second.end())
        Fresh = &Definition->second;
    }
    if (!Fresh) {
      auto Definition = FirstTypeDef.find(Piece.Spelling);
      if (Definition != FirstTypeDef.end())
        Fresh = &Definition->second;
    }
    if (Fresh)
      TypeRenames[static_cast<uint32_t>(I)] = *Fresh;
  }
  for (size_t I = 0; I + 1 < Fragment.Pieces.size(); ++I) {
    const CodeFragment::Piece &Piece = Fragment.Pieces[I];
    if (Piece.Splice)
      continue;
    if ((Piece.Tok.Kind == TokenKind::Integer ||
         Piece.Tok.Kind == TokenKind::String) &&
        Fragment.Pieces[I + 1].Tok.Kind == TokenKind::Colon) {
      std::string Fresh =
          "__pllvm_macro_" + ExpansionId.str() + "_label" + std::to_string(I);
      LabelRenames[Piece.Spelling] = Fresh;
      LabelRenames["%" + Piece.Spelling] = "%" + Fresh;
    }
  }
  materializeLiteral(Fragment, ExpansionId, true, Invocation, SpliceCounter,
                     Renames, LabelRenames, TypeRenames, Output, Synthetic,
                     Lines, LineBase);
}

bool Expander::codePieceContext(const CodeFragment::Piece &Piece,
                                bool Fallback) const {
  if (Piece.TemplateId == 0)
    return Fallback;
  auto Found = Templates.find(Piece.TemplateId);
  if (Found == Templates.end())
    return Fallback;
  const auto &Slots =
      Fallback ? Found->second->BodySlots : Found->second->ModuleSlots;
  if (Piece.TemplateSlot >= Slots.size())
    return Fallback;
  return Slots[Piece.TemplateSlot].FunctionBodyContext;
}

SyntaxBuilder::ParsedCodeArgument Expander::buildParsedCodeArgument(
    const CodeFragment &Argument, llvm::ArrayRef<Token> ArgumentTokens,
    const llvm::DenseMap<uint32_t, std::string> &Synthetics,
    const llvm::DenseMap<uint32_t, uint32_t> &Lines, bool InFunction) {
  SyntaxBuilder Builder;
  SyntaxFragment Fragment;
  for (uint32_t I = 0; I != ArgumentTokens.size(); ++I)
    Builder.append(Fragment, ArgumentTokens[I],
                   syntheticSpelling(Synthetics, I), Lines.lookup(I));

  llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> Slots;
  uint32_t Cursor = 0;
  for (const CodeFragment::Piece &Piece : Argument.Pieces) {
    uint32_t Count = 1;
    if (Piece.Splice)
      Count = fragmentTokenCount(*Piece.Splice);
    SyntaxBuilder::TemplateSlot Slot;
    Slot.Code = Piece.SpliceIsCode && Piece.Splice;
    Slot.FunctionBodyContext = codePieceContext(Piece, InFunction);
    Slot.RawBegin = Cursor;
    Slot.RawEnd = Cursor + Count;
    Slots.push_back(Slot);
    Cursor += Count;
  }
  if (Cursor != ArgumentTokens.size())
    return {};

  uint64_t TemplateId =
      Argument.Pieces.empty() ? 0 : Argument.Pieces.front().TemplateId;
  bool MixedTemplates = false;
  for (const CodeFragment::Piece &Piece : Argument.Pieces)
    if (Piece.TemplateId != TemplateId)
      MixedTemplates = true;
  SourceManager &SourceManagerRef =
      const_cast<SourceManager &>(Tokens.getSourceManager());
  SyntaxBuilder::FragmentContext Context =
      InFunction ? SyntaxBuilder::FragmentContext::FunctionBody
                 : SyntaxBuilder::FragmentContext::Module;

  if (MixedTemplates) {
    llvm::SmallVector<SyntaxFragment, 0> Sections;
    size_t PieceBegin = 0;
    while (PieceBegin != Argument.Pieces.size()) {
      size_t PieceEnd = PieceBegin + 1;
      while (PieceEnd != Argument.Pieces.size() &&
             Argument.Pieces[PieceEnd].TemplateId ==
                 Argument.Pieces[PieceBegin].TemplateId)
        ++PieceEnd;
      llvm::SmallVector<SyntaxBuilder::TemplateSlot, 0> SectionSlots;
      for (size_t I = PieceBegin; I != PieceEnd; ++I)
        SectionSlots.push_back(Slots[I]);
      llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> SectionArgs(
          SectionSlots.size());
      for (size_t SlotIndex = 0; SlotIndex != SectionSlots.size();
           ++SlotIndex) {
        const SyntaxBuilder::TemplateSlot &Slot = SectionSlots[SlotIndex];
        if (!Slot.Code || Slot.RawBegin == Slot.RawEnd)
          continue;
        const CodeFragment::Piece &Piece =
            Argument.Pieces[PieceBegin + SlotIndex];
        if (!Piece.Splice)
          continue;
        llvm::SmallVector<Token, 0> ArgumentTokens;
        llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
        llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
        for (uint32_t Raw = Slot.RawBegin; Raw != Slot.RawEnd; ++Raw) {
          uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
          ArgumentTokens.push_back(Fragment.Tokens[Raw]);
          ArgumentSynthetics[Index] = Synthetics.lookup(Raw);
          ArgumentLines[Index] = Lines.lookup(Raw);
        }
        SectionArgs[SlotIndex] = buildParsedCodeArgument(
            *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
            Slot.FunctionBodyContext);
      }
      uint32_t RawBegin = SectionSlots.front().RawBegin;
      uint32_t RawEnd = SectionSlots.back().RawEnd;
      if (RawBegin == RawEnd) {
        PieceBegin = PieceEnd;
        continue;
      }
      SyntaxFragment Section;
      uint32_t SectionTemplateId = Argument.Pieces[PieceBegin].TemplateId;
      if (SectionTemplateId == 0) {
        for (uint32_t Raw = RawBegin; Raw != RawEnd; ++Raw)
          Builder.append(Section, Fragment.Tokens[Raw],
                         syntheticSpelling(Synthetics, Raw), Lines.lookup(Raw));
        SyntaxBuilder::FragmentContext SectionContext =
            SectionSlots.front().FunctionBodyContext
                ? SyntaxBuilder::FragmentContext::FunctionBody
                : SyntaxBuilder::FragmentContext::Module;
        if (!Builder.buildParsedFragment(Section, SourceManagerRef,
                                         Tokens.getFileID(), Diagnostics,
                                         SectionContext))
          return {};
        for (uint32_t &Raw : Section.ParsedToRaw)
          if (Raw != TokenIndex::InvalidIndex)
            Raw += RawBegin;
      } else {
        auto Found = Templates.find(SectionTemplateId);
        bool Valid = Found != Templates.end() &&
                     (InFunction ? Found->second->BodyValid
                                 : Found->second->ModuleValid);
        if (Valid)
          Valid = Builder.buildTemplateFragment(
              Section, *Found->second, SectionSlots, SectionArgs,
              Fragment.Tokens, Synthetics, Lines, SourceManagerRef,
              Tokens.getFileID(), Diagnostics, Context);
        if (!Valid)
          return {};
      }
      Sections.push_back(std::move(Section));
      PieceBegin = PieceEnd;
    }
    std::shared_ptr<ParsedFile> Parsed;
    llvm::SmallVector<uint32_t, 0> ParsedToRaw;
    if (!SyntaxBuilder::concatenateParsedFragments(
            Sections, InFunction, SourceManagerRef, Tokens.getFileID(), Parsed,
            ParsedToRaw))
      return {};
    return {Parsed, ParsedToRaw};
  }

  llvm::SmallVector<SyntaxBuilder::ParsedCodeArgument, 0> Nested(Slots.size());
  for (size_t SlotIndex = 0; SlotIndex != Slots.size(); ++SlotIndex) {
    if (!Slots[SlotIndex].Code ||
        Slots[SlotIndex].RawBegin == Slots[SlotIndex].RawEnd)
      continue;
    const CodeFragment::Piece &Piece = Argument.Pieces[SlotIndex];
    if (!Piece.Splice)
      continue;
    llvm::SmallVector<Token, 0> ArgumentTokens;
    llvm::DenseMap<uint32_t, std::string> ArgumentSynthetics;
    llvm::DenseMap<uint32_t, uint32_t> ArgumentLines;
    for (uint32_t Raw = Slots[SlotIndex].RawBegin;
         Raw != Slots[SlotIndex].RawEnd; ++Raw) {
      uint32_t Index = static_cast<uint32_t>(ArgumentTokens.size());
      ArgumentTokens.push_back(Fragment.Tokens[Raw]);
      ArgumentSynthetics[Index] = Synthetics.lookup(Raw);
      ArgumentLines[Index] = Lines.lookup(Raw);
    }
    Nested[SlotIndex] = buildParsedCodeArgument(
        *Piece.Splice, ArgumentTokens, ArgumentSynthetics, ArgumentLines,
        Slots[SlotIndex].FunctionBodyContext);
  }

  if (TemplateId != 0) {
    auto Found = Templates.find(TemplateId);
    bool Valid =
        Found != Templates.end() &&
        (InFunction ? Found->second->BodyValid : Found->second->ModuleValid);
    if (!Valid || !Builder.buildTemplateFragment(
                      Fragment, *Found->second, Slots, Nested, Fragment.Tokens,
                      Synthetics, Lines, SourceManagerRef, Tokens.getFileID(),
                      Diagnostics, Context))
      return {};
  } else {
    if (!Builder.buildParsedFragment(Fragment, SourceManagerRef,
                                     Tokens.getFileID(), Diagnostics, Context))
      return {};
  }
  return {Fragment.Parsed, Fragment.ParsedToRaw};
}

} // namespace pllvm::detail
