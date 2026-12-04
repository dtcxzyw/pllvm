// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Parse/Conditional.h"

#include "pllvm/Meta/Engine.h"
#include "pllvm/Parse/Parser.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringSwitch.h"

#include <algorithm>

namespace pllvm {

namespace {

/// Meta definitions must name their function and open their body close to the
/// defining keyword. Bounding the search keeps malformed files from turning
/// every definition into a scan to the end of the file.
constexpr uint32_t MaxMetaHeaderTokens = 4096;

struct ConfigFunction {
  std::string Name;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  uint32_t DefinitionIndex = 0;
  bool ReturnsBool = true;
};

class Pruner;

class ConfigRuntime : public meta::Runtime {
public:
  ConfigRuntime(Pruner &Pruner, uint32_t UseIndex, unsigned Depth)
      : P(&Pruner), UseIndex(UseIndex), Depth(Depth) {}

  llvm::Expected<meta::Value> findConstant(llvm::StringRef Name) override;
  llvm::Expected<meta::Value> call(llvm::StringRef Callee,
                                   llvm::ArrayRef<meta::Value> Arguments,
                                   TokenIndex Location) override;
  llvm::Expected<meta::Value> evaluatePredicate(llvm::StringRef Expression,
                                                TokenIndex Location) override;
  bool allowsBuilderCalls() const override { return false; }

private:
  Pruner *P;
  uint32_t UseIndex = 0;
  unsigned Depth = 0;
};

class Pruner {
public:
  Pruner(const TokenizedBuffer &Tokens, const Config &Config,
         DiagnosticEngine &Diagnostics)
      : Tokens(Tokens), ConfigRef(Config), Diagnostics(Diagnostics) {}

  TokenizedBuffer run() {
    collectConfigFunctions();
    diagnoseMetaIfInMetaBodies();
    llvm::SmallVector<Token, 0> Output;
    Output.reserve(Tokens.size());
    filter(0, static_cast<uint32_t>(Tokens.size() - 1), Output);
    Output.push_back(Token{
        TokenKind::Eof,
        static_cast<uint32_t>(
            Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size()),
        0});
    return TokenizedBuffer(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        Tokens.getFileID(), std::move(Output));
  }

private:
  friend class ConfigRuntime;

  void diagnoseMetaIfInMetaBodies() const {
    auto BodyOpenFor = [&](uint32_t Start) -> uint32_t {
      bool QuoteBody = keyword(Start, "quote");
      uint32_t Limit = headerLimit(Start);
      uint32_t Index = Start + 1;
      if (QuoteBody) {
        while (Index < Limit && !at(Index, TokenKind::LBrace))
          ++Index;
        return Index < Limit ? Index : UINT32_MAX;
      }
      // Skip the name and any parenthesized parameter list. Braces inside
      // parameter types are nested in parentheses.
      while (Index < Limit && !at(Index, TokenKind::LParen) &&
             !at(Index, TokenKind::LBrace))
        ++Index;
      if (at(Index, TokenKind::LParen)) {
        Index = findMatchingBefore(Index, TokenKind::LParen, TokenKind::RParen,
                                   Limit);
        if (Index >= Limit)
          return UINT32_MAX;
        ++Index;
      }
      while (Index < Limit && !at(Index, TokenKind::LBrace))
        ++Index;
      return Index < Limit ? Index : UINT32_MAX;
    };

    // Mark the opening brace of every meta body, then walk the braces once to
    // track whether the current token is inside one.
    llvm::DenseSet<uint32_t> BodyOpenings;
    for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
      bool Definition =
          (keyword(I, "meta") && keyword(I + 1, "define")) ||
          (keyword(I, "proc_macro") && keyword(I + 1, "define")) ||
          keyword(I, "macro");
      if (!Definition && !keyword(I, "quote"))
        continue;
      uint32_t Open = BodyOpenFor(I);
      if (Open != UINT32_MAX)
        BodyOpenings.insert(Open);
    }

    llvm::SmallVector<bool, 0> BodyStack;
    unsigned MetaBodyDepth = 0;
    llvm::DenseSet<uint32_t> Reported;
    for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
      if (at(I, TokenKind::LBrace)) {
        bool MetaBody = BodyOpenings.contains(I);
        BodyStack.push_back(MetaBody);
        MetaBodyDepth += MetaBody;
        continue;
      }
      if (at(I, TokenKind::RBrace)) {
        if (!BodyStack.empty()) {
          if (BodyStack.pop_back_val())
            --MetaBodyDepth;
        }
        continue;
      }
      if (MetaBodyDepth == 0 || !keyword(I, "meta") || !keyword(I + 1, "if") ||
          !Reported.insert(I).second)
        continue;
      Diagnostics.report(
          DiagnosticID::err_unsupported_construct,
          Tokens.getLocation(TokenIndex(I)),
          {"meta if is not allowed inside meta code; use LLVM branches"});
    }
  }

  bool at(uint32_t Index, TokenKind Kind) const {
    return Index < Tokens.size() &&
           Tokens.getToken(TokenIndex(Index)).Kind == Kind;
  }
  bool keyword(uint32_t Index, llvm::StringRef Text) const {
    return at(Index, TokenKind::Identifier) &&
           Tokens.getSpelling(TokenIndex(Index)) == Text;
  }
  uint32_t findMatching(uint32_t Open, TokenKind OpenKind,
                        TokenKind CloseKind) const {
    unsigned Depth = 0;
    for (uint32_t I = Open; I < Tokens.size(); ++I) {
      if (at(I, OpenKind))
        ++Depth;
      else if (at(I, CloseKind)) {
        if (--Depth == 0)
          return I;
      }
    }
    return static_cast<uint32_t>(Tokens.size() - 1);
  }

  /// Finds a matching closing token at or before `Limit`. Returns `Limit` when
  /// the construct does not close inside the budget.
  uint32_t findMatchingBefore(uint32_t Open, TokenKind OpenKind,
                              TokenKind CloseKind, uint32_t Limit) const {
    unsigned Depth = 0;
    for (uint32_t I = Open; I < Limit && I < Tokens.size(); ++I) {
      if (at(I, OpenKind))
        ++Depth;
      else if (at(I, CloseKind)) {
        if (--Depth == 0)
          return I;
      }
    }
    return Limit;
  }

  uint32_t headerLimit(uint32_t Start) const {
    return static_cast<uint32_t>(
        std::min<size_t>(Tokens.size(), Start + MaxMetaHeaderTokens));
  }

  std::string conditionText(uint32_t Begin, uint32_t End) const {
    llvm::SmallVector<llvm::StringRef, 0> Spellings;
    Spellings.reserve(End - Begin);
    for (uint32_t I = Begin; I < End; ++I)
      Spellings.push_back(Tokens.getSpelling(TokenIndex(I)));
    return llvm::join(Spellings, " ");
  }

  static bool isTypeSpelling(llvm::StringRef Spelling) {
    if (llvm::StringSwitch<bool>(Spelling)
            .Cases({"str", "ptr", "void", "float", "double", "half", "bfloat",
                    "fp128", "x86_fp80", "ppc_fp128", "type", "symbol", "value",
                    "code", "list"},
                   true)
            .Default(false))
      return true;
    if (!Spelling.starts_with("i") || Spelling.size() < 2)
      return false;
    return llvm::all_of(Spelling.drop_front(),
                        [](char C) { return llvm::isDigit(C); });
  }

  static std::string unquote(llvm::StringRef Text) {
    if (Text.size() >= 2 && Text.front() == '"' && Text.back() == '"')
      Text = Text.slice(1, Text.size() - 1);
    std::string Result;
    for (size_t I = 0; I != Text.size(); ++I) {
      if (Text[I] != '\\' || I + 1 == Text.size()) {
        Result.push_back(Text[I]);
        continue;
      }
      char Escaped = Text[++I];
      switch (Escaped) {
      case 'n':
        Result.push_back('\n');
        break;
      case 't':
        Result.push_back('\t');
        break;
      case 'r':
        Result.push_back('\r');
        break;
      case '0':
        Result.push_back('\0');
        break;
      default:
        Result.push_back(Escaped);
        break;
      }
    }
    return Result;
  }

  static llvm::Error reportedError() {
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "pllvm-config-reported");
  }

  /// Keeps a malformed predicate in a diagnostic readable when the source is
  /// long or deeply nested.
  static std::string diagnosticText(llvm::StringRef Text) {
    constexpr size_t MaxLength = 80;
    if (Text.size() <= MaxLength)
      return Text.str();
    std::string Result = Text.take_front(MaxLength).str();
    Result += "...";
    return Result;
  }

  llvm::Expected<meta::Value> evaluateValue(uint32_t Begin, uint32_t End,
                                            uint32_t UseIndex);
  llvm::Expected<meta::Value>
  callConfigFunction(llvm::StringRef Callee,
                     llvm::ArrayRef<meta::Value> Arguments, TokenIndex Location,
                     uint32_t UseIndex, unsigned Depth);
  llvm::Expected<meta::Value>
  evaluateBuiltin(llvm::StringRef Name, llvm::ArrayRef<meta::Value> Arguments,
                  SourceLocation Location);
  bool configFunctionImpure(const ConfigFunction &Definition) const;

  /// Evaluates a `meta if` condition with the same grammar as `#[cfg]`:
  /// `!`, `&&`, `||`, parentheses, configuration atoms, and calls to pure
  /// configuration functions.
  bool evaluate(uint32_t Begin, uint32_t End, uint32_t UseIndex) {
    ConditionBegin = Begin;
    ConditionEnd = End;
    uint32_t Position = Begin;
    bool Ok = true;
    bool Result = evaluateOr(Position, End, UseIndex, Ok);
    if (Ok && Position != End) {
      Diagnostics.report(
          DiagnosticID::err_cfg_predicate,
          Tokens.getLocation(TokenIndex(Position)),
          {currentCondition(), "unexpected token after predicate"});
      Ok = false;
    }
    return Ok ? Result : false;
  }

  std::string currentCondition() const {
    return diagnosticText(conditionText(ConditionBegin, ConditionEnd));
  }

  bool evaluateOr(uint32_t &Position, uint32_t Limit, uint32_t UseIndex,
                  bool &Ok) {
    bool Result = evaluateAnd(Position, Limit, UseIndex, Ok);
    while (Ok && Position < Limit && at(Position, TokenKind::PipePipe)) {
      ++Position;
      bool Next = evaluateAnd(Position, Limit, UseIndex, Ok);
      Result = Result || Next;
    }
    return Result;
  }

  bool evaluateAnd(uint32_t &Position, uint32_t Limit, uint32_t UseIndex,
                   bool &Ok) {
    bool Result = evaluateUnary(Position, Limit, UseIndex, Ok);
    while (Ok && Position < Limit && at(Position, TokenKind::AmpAmp)) {
      ++Position;
      bool Next = evaluateUnary(Position, Limit, UseIndex, Ok);
      Result = Result && Next;
    }
    return Result;
  }

  bool evaluateUnary(uint32_t &Position, uint32_t Limit, uint32_t UseIndex,
                     bool &Ok) {
    if (Position < Limit && at(Position, TokenKind::Exclaim)) {
      ++Position;
      return !evaluateUnary(Position, Limit, UseIndex, Ok);
    }
    if (Position < Limit && at(Position, TokenKind::LParen)) {
      ++Position;
      bool Result = evaluateOr(Position, Limit, UseIndex, Ok);
      if (!Ok)
        return false;
      if (Position >= Limit || !at(Position, TokenKind::RParen)) {
        Diagnostics.report(
            DiagnosticID::err_cfg_predicate,
            Tokens.getLocation(TokenIndex(Position - 1)),
            {diagnosticText(conditionText(Position, Limit)), "expected ')'"});
        Ok = false;
        return false;
      }
      ++Position;
      return Result;
    }
    return evaluatePrimary(Position, Limit, UseIndex, Ok);
  }

  bool evaluatePrimary(uint32_t &Position, uint32_t Limit, uint32_t UseIndex,
                       bool &Ok) {
    if (Position < Limit && at(Position, TokenKind::GlobalName)) {
      uint32_t Name = Position;
      uint32_t CallEnd = Name + 1;
      if (CallEnd < Limit && at(CallEnd, TokenKind::LParen)) {
        uint32_t Close =
            findMatching(CallEnd, TokenKind::LParen, TokenKind::RParen);
        if (Close >= Limit) {
          Diagnostics.report(DiagnosticID::err_cfg_predicate,
                             Tokens.getLocation(TokenIndex(CallEnd)),
                             {currentCondition(), "expected ')'"});
          Ok = false;
          return false;
        }
        CallEnd = Close + 1;
      }
      unsigned ErrorsBefore = Diagnostics.getErrorCount();
      auto Value = evaluateValue(Name, CallEnd, UseIndex);
      if (!Value) {
        std::string Message = llvm::toString(Value.takeError());
        // The runtime reports predicate and argument errors at their source
        // locations; do not follow them with an engine-level message.
        if (Message.find("pllvm-config-reported") == std::string::npos &&
            Diagnostics.getErrorCount() == ErrorsBefore)
          Diagnostics.report(DiagnosticID::err_meta_diagnostic,
                             Tokens.getLocation(TokenIndex(Name)), {Message});
        Ok = false;
        return false;
      }
      if (Value->Kind != meta::ValueKind::Integer) {
        Diagnostics.report(DiagnosticID::err_meta_diagnostic,
                           Tokens.getLocation(TokenIndex(Name)),
                           {"config condition must evaluate to an integer"});
        Ok = false;
        return false;
      }
      Position = CallEnd;
      return Value->Integer.getBoolValue();
    }

    // Everything up to the next top-level `&&`, `||`, `)` or the end of the
    // condition is one configuration atom such as `target_os == "linux"`.
    uint32_t Start = Position;
    unsigned Depth = 0;
    while (Position < Limit) {
      if (Depth == 0 && (at(Position, TokenKind::AmpAmp) ||
                         at(Position, TokenKind::PipePipe) ||
                         at(Position, TokenKind::RParen)))
        break;
      if (at(Position, TokenKind::LParen))
        ++Depth;
      else if (at(Position, TokenKind::RParen) && Depth != 0)
        --Depth;
      ++Position;
    }
    if (Position == Start) {
      Diagnostics.report(DiagnosticID::err_cfg_predicate,
                         Tokens.getLocation(TokenIndex(Position)),
                         {currentCondition(), "expected a predicate value"});
      Ok = false;
      return false;
    }
    std::string Text = conditionText(Start, Position);
    llvm::Expected<bool> Evaluated = ConfigRef.evaluateChecked(Text);
    if (!Evaluated) {
      Diagnostics.report(
          DiagnosticID::err_cfg_predicate,
          Tokens.getLocation(TokenIndex(Start)),
          {diagnosticText(Text), llvm::toString(Evaluated.takeError())});
      Ok = false;
      return false;
    }
    return *Evaluated;
  }

  uint32_t endOfLine(uint32_t Start, uint32_t End) const {
    uint32_t Line = Tokens.getLine(TokenIndex(Start));
    uint32_t I = Start;
    while (I < End && Tokens.getLine(TokenIndex(I)) == Line)
      ++I;
    return I;
  }

  /// Returns whether the attribute group `#[...]` that starts at Hash and ends
  /// at Close contains a `cfg` predicate.
  bool hasCfgAttribute(uint32_t Hash, uint32_t Close) const {
    for (uint32_t J = Hash + 1; J < Close; ++J)
      if (keyword(J, "cfg"))
        return true;
    return false;
  }

  bool cfgAttribute(uint32_t Hash, uint32_t Close, bool &HasCfg,
                    bool Report = true) const {
    for (uint32_t J = Hash + 1; J < Close; ++J) {
      if (!keyword(J, "cfg"))
        continue;
      HasCfg = true;
      uint32_t Open = J + 1;
      if (Open >= Close || !at(Open, TokenKind::LParen)) {
        if (Report)
          Diagnostics.report(DiagnosticID::err_cfg_predicate,
                             Tokens.getLocation(TokenIndex(J)),
                             {"cfg", "expected '(' after 'cfg'"});
        return false;
      }
      unsigned Depth = 1;
      bool Closed = false;
      llvm::SmallVector<llvm::StringRef, 8> PredicateTokens;
      for (uint32_t K = Open + 1; K < Close; ++K) {
        const Token &Token = Tokens.getToken(TokenIndex(K));
        if (Token.Kind == TokenKind::LParen)
          ++Depth;
        else if (Token.Kind == TokenKind::RParen) {
          if (--Depth == 0) {
            Closed = true;
            break;
          }
        }
        PredicateTokens.push_back(Tokens.getSpelling(TokenIndex(K)));
      }
      std::string Predicate = llvm::join(PredicateTokens, " ");
      if (!Closed) {
        if (Report)
          Diagnostics.report(DiagnosticID::err_cfg_predicate,
                             Tokens.getLocation(TokenIndex(Open)),
                             {diagnosticText(Predicate), "expected ')'"});
        return false;
      }
      if (!Report) {
        // Collection only needs the decision; the conditional pass reports
        // malformed predicates at their source location later.
        if (!ConfigRef.evaluate(Predicate))
          return false;
        continue;
      }
      llvm::Expected<bool> Evaluated = ConfigRef.evaluateChecked(Predicate);
      if (!Evaluated) {
        Diagnostics.report(
            DiagnosticID::err_cfg_predicate,
            Tokens.getLocation(TokenIndex(Open)),
            {diagnosticText(Predicate), llvm::toString(Evaluated.takeError())});
        return false;
      }
      if (!*Evaluated)
        return false;
    }
    return true;
  }

  uint32_t skipConstruct(uint32_t Start, uint32_t End) const {
    if (Start >= End)
      return Start;
    if (keyword(Start, "import") || keyword(Start, "importC") ||
        keyword(Start, "declare") || keyword(Start, "global") ||
        keyword(Start, "constant") || keyword(Start, "alias") ||
        keyword(Start, "ifunc"))
      return endOfLine(Start, End);
    uint32_t Line = Tokens.getLine(TokenIndex(Start));
    unsigned Parens = 0;
    unsigned Brackets = 0;
    for (uint32_t I = Start; I < End; ++I) {
      TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
      if (I != Start && Parens == 0 && Brackets == 0 &&
          Tokens.getLine(TokenIndex(I)) > Line)
        return I;
      if (Kind == TokenKind::LParen)
        ++Parens;
      else if (Kind == TokenKind::RParen) {
        if (Parens != 0)
          --Parens;
      } else if (Kind == TokenKind::LBracket)
        ++Brackets;
      else if (Kind == TokenKind::RBracket) {
        if (Brackets != 0)
          --Brackets;
      } else if (Kind == TokenKind::LBrace && Parens == 0 && Brackets == 0) {
        uint32_t Close = findMatching(I, TokenKind::LBrace, TokenKind::RBrace);
        // A disabled `meta if` owns its else branch too.
        uint32_t Next = Close + 1;
        if (keyword(Start, "meta") && keyword(Start + 1, "if") && Next < End &&
            keyword(Next, "else") && Next + 1 < End &&
            at(Next + 1, TokenKind::LBrace)) {
          uint32_t ElseClose =
              findMatching(Next + 1, TokenKind::LBrace, TokenKind::RBrace);
          return ElseClose + 1;
        }
        return Close + 1;
      }
    }
    return End;
  }

  void validateBranch(uint32_t Begin, uint32_t End, bool FunctionBody) {
    if (Begin >= End)
      return;
    llvm::SmallVector<Token, 0> SyntheticTokens;
    auto AddSynthetic = [&](llvm::StringRef Text, TokenKind Kind,
                            llvm::DenseMap<uint32_t, std::string> &Spellings,
                            uint32_t Offset, uint32_t Line) {
      uint32_t Index = static_cast<uint32_t>(SyntheticTokens.size());
      SyntheticTokens.push_back(
          Token{Kind, Offset, static_cast<uint32_t>(Text.size())});
      Spellings[Index] = Text.str();
      (void)Line;
    };
    llvm::DenseMap<uint32_t, std::string> Spellings;
    llvm::DenseMap<uint32_t, uint32_t> Lines;
    uint32_t Offset = Tokens.getToken(TokenIndex(Begin)).Offset;
    uint32_t Line = Tokens.getLine(TokenIndex(Begin));
    if (FunctionBody) {
      AddSynthetic("define", TokenKind::Identifier, Spellings, Offset, Line);
      AddSynthetic("void", TokenKind::Identifier, Spellings, Offset, Line);
      AddSynthetic("@__pllvm_validate_condition", TokenKind::GlobalName,
                   Spellings, Offset, Line);
      AddSynthetic("(", TokenKind::LParen, Spellings, Offset, Line);
      AddSynthetic(")", TokenKind::RParen, Spellings, Offset, Line);
      AddSynthetic("{", TokenKind::LBrace, Spellings, Offset, Line);
      AddSynthetic("entry", TokenKind::Identifier, Spellings, Offset, Line);
      AddSynthetic(":", TokenKind::Colon, Spellings, Offset, Line);
    }
    uint32_t Base = static_cast<uint32_t>(SyntheticTokens.size());
    for (uint32_t I = Begin; I < End; ++I) {
      SyntheticTokens.push_back(Tokens.getToken(TokenIndex(I)));
      Lines[Base + I - Begin] = Tokens.getLine(TokenIndex(I));
    }
    if (FunctionBody) {
      AddSynthetic("}", TokenKind::RBrace, Spellings, Offset, Line);
    }
    uint32_t Eof = static_cast<uint32_t>(
        Tokens.getSourceManager().getBuffer(Tokens.getFileID()).size());
    SyntheticTokens.push_back(Token{TokenKind::Eof, Eof, 0});
    TokenizedBuffer Buffer(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        Tokens.getFileID(), std::move(SyntheticTokens), std::move(Spellings),
        std::move(Lines));
    (void)Parser::parseTokens(
        const_cast<SourceManager &>(Tokens.getSourceManager()),
        std::move(Buffer), Diagnostics);
  }

  void filter(uint32_t Begin, uint32_t End,
              llvm::SmallVectorImpl<Token> &Output) {
    uint32_t I = Begin;
    while (I < End) {
      if (at(I, TokenKind::Hash) && at(I + 1, TokenKind::LBracket)) {
        uint32_t RunStart = I;
        uint32_t Next = I;
        bool Enabled = true;
        bool HasCfg = false;
        while (Next + 1 < End && at(Next, TokenKind::Hash) &&
               at(Next + 1, TokenKind::LBracket)) {
          uint32_t Close =
              findMatching(Next + 1, TokenKind::LBracket, TokenKind::RBracket);
          if (!cfgAttribute(Next, Close, HasCfg))
            Enabled = false;
          Next = Close + 1;
        }
        if (HasCfg) {
          if (Next < End && at(Next, TokenKind::LBrace)) {
            uint32_t GroupClose =
                findMatching(Next, TokenKind::LBrace, TokenKind::RBrace);
            if (Enabled)
              filter(Next + 1, GroupClose, Output);
            else
              validateBranch(Next + 1, GroupClose, FunctionBody);
            I = GroupClose + 1;
            continue;
          }
          if (!Enabled) {
            uint32_t ConstructEnd = skipConstruct(Next, End);
            validateBranch(Next, ConstructEnd, FunctionBody);
            I = ConstructEnd;
            continue;
          }
          // The conditional pass is authoritative for `#[cfg]`: keep the
          // other attributes of the run but drop the evaluated predicates so
          // later phases do not evaluate the same source expression again
          // with a lower-fidelity token reconstruction.
          uint32_t Run = RunStart;
          while (Run < Next) {
            uint32_t Close =
                findMatching(Run + 1, TokenKind::LBracket, TokenKind::RBracket);
            if (!hasCfgAttribute(Run, Close))
              for (uint32_t K = Run; K <= Close; ++K)
                Output.push_back(Tokens.getToken(TokenIndex(K)));
            Run = Close + 1;
          }
          I = Next;
          continue;
        }
      }
      if (keyword(I, "meta") && keyword(I + 1, "if")) {
        uint32_t ConditionBegin = I + 2;
        uint32_t Open = ConditionBegin;
        while (Open < End && !at(Open, TokenKind::LBrace))
          ++Open;
        if (Open >= End) {
          Diagnostics.report(DiagnosticID::err_expected_token,
                             Tokens.getLocation(TokenIndex(I)),
                             {"{", "end of file"});
          return;
        }
        uint32_t Close =
            findMatching(Open, TokenKind::LBrace, TokenKind::RBrace);
        bool TakeThen = evaluate(ConditionBegin, Open, I);
        uint32_t ElseStart = Close + 1;
        bool HasElse = keyword(ElseStart, "else");
        uint32_t ElseClose = ElseStart;
        if (HasElse) {
          while (ElseClose < End && !at(ElseClose, TokenKind::LBrace))
            ++ElseClose;
          if (ElseClose < End)
            ElseClose =
                findMatching(ElseClose, TokenKind::LBrace, TokenKind::RBrace);
        }
        if (TakeThen) {
          if (HasElse)
            validateBranch(ElseStart + 2, ElseClose, FunctionBody);
          filter(Open + 1, Close, Output);
        } else {
          validateBranch(Open + 1, Close, FunctionBody);
          if (HasElse)
            filter(ElseStart + 2, ElseClose, Output);
        }
        I = HasElse ? ElseClose + 1 : Close + 1;
        continue;
      }
      if (keyword(I, "define"))
        PendingFunction = true;
      if (at(I, TokenKind::LBrace)) {
        ++BraceDepth;
        if (PendingFunction) {
          FunctionBody = true;
          FunctionDepth = BraceDepth;
          PendingFunction = false;
        }
      } else if (at(I, TokenKind::RBrace)) {
        if (FunctionBody && BraceDepth == FunctionDepth)
          FunctionBody = false;
        if (BraceDepth != 0)
          --BraceDepth;
      }
      Output.push_back(Tokens.getToken(TokenIndex(I)));
      ++I;
    }
  }

  /// Returns the first token of the attribute run that immediately precedes
  /// `Index`, or `Index` itself when the item has no attributes. The scan
  /// walks whole `#[...]` groups so their contents are never treated as items.
  uint32_t attributeRunStart(uint32_t Index) const {
    uint32_t Start = Index;
    uint32_t I = Index;
    while (I > 0 && at(I - 1, TokenKind::RBracket)) {
      uint32_t Close = I - 1;
      uint32_t Open = Close;
      unsigned Depth = 0;
      while (Open > 0) {
        --Open;
        if (at(Open, TokenKind::RBracket))
          ++Depth;
        else if (at(Open, TokenKind::LBracket)) {
          if (Depth == 0)
            break;
          --Depth;
        }
      }
      if (!at(Open, TokenKind::LBracket) || Open == 0 ||
          !at(Open - 1, TokenKind::Hash))
        break;
      Start = Open - 1;
      I = Start;
    }
    return Start;
  }

  /// Evaluates the `cfg` predicates of the attribute run [Begin, End) without
  /// emitting diagnostics. Every predicate must hold for the item to exist.
  bool attributeRunEnabled(uint32_t Begin, uint32_t End) const {
    for (uint32_t K = Begin; K < End;) {
      if (!at(K, TokenKind::Hash) || !at(K + 1, TokenKind::LBracket))
        return true;
      uint32_t Close =
          findMatching(K + 1, TokenKind::LBracket, TokenKind::RBracket);
      bool HasCfg = false;
      if (!cfgAttribute(K, Close, HasCfg, /*Report=*/false))
        return false;
      K = Close + 1;
    }
    return true;
  }

  void collectConfigFunctions() {
    unsigned BraceDepth = 0;
    for (uint32_t I = 0; I + 2 < Tokens.size(); ++I) {
      if (at(I, TokenKind::LBrace)) {
        ++BraceDepth;
        continue;
      }
      if (at(I, TokenKind::RBrace)) {
        if (BraceDepth)
          --BraceDepth;
        continue;
      }
      if (BraceDepth != 0 || !keyword(I, "meta") || !keyword(I + 1, "define"))
        continue;
      // A guarded definition exists only when its cfg predicates hold. The
      // scan above is textual, so the condition is evaluated here; the
      // conditional pass itself may not run before collection.
      uint32_t GuardStart = attributeRunStart(I);
      if (GuardStart < I && !attributeRunEnabled(GuardStart, I))
        continue;
      uint32_t Limit = headerLimit(I);
      uint32_t NameIndex = I + 2;
      bool ReturnsBool = false;
      while (NameIndex < Limit && !at(NameIndex, TokenKind::GlobalName)) {
        if (at(NameIndex, TokenKind::LBrace))
          break;
        if (keyword(NameIndex, "i1"))
          ReturnsBool = true;
        ++NameIndex;
      }
      if (NameIndex >= Limit || !at(NameIndex, TokenKind::GlobalName))
        continue;
      std::string Name = Tokens.getSpelling(TokenIndex(NameIndex)).str();
      Name = Name.substr(1);
      uint32_t OpenParen = NameIndex;
      while (OpenParen < Limit && !at(OpenParen, TokenKind::LParen)) {
        if (at(OpenParen, TokenKind::LBrace))
          break;
        ++OpenParen;
      }
      if (OpenParen >= Limit || !at(OpenParen, TokenKind::LParen))
        continue;
      uint32_t CloseParen = findMatchingBefore(OpenParen, TokenKind::LParen,
                                               TokenKind::RParen, Limit);
      if (CloseParen >= Limit)
        continue;
      uint32_t OpenBrace = CloseParen + 1;
      uint32_t BraceLimit = headerLimit(CloseParen);
      while (OpenBrace < BraceLimit && !at(OpenBrace, TokenKind::LBrace)) {
        if (at(OpenBrace, TokenKind::Semicolon))
          break;
        ++OpenBrace;
      }
      if (OpenBrace >= BraceLimit || !at(OpenBrace, TokenKind::LBrace))
        continue;
      uint32_t CloseBrace =
          findMatching(OpenBrace, TokenKind::LBrace, TokenKind::RBrace);
      ConfigFunction Function;
      Function.Name = Name;
      Function.ParamsBegin = TokenIndex(OpenParen + 1);
      Function.ParamsEnd = TokenIndex(CloseParen - 1);
      Function.BodyOpen = TokenIndex(OpenBrace);
      Function.BodyClose = TokenIndex(CloseBrace);
      Function.DefinitionIndex = I;
      Function.ReturnsBool = ReturnsBool;
      ConfigFunctions[Name] = std::move(Function);
    }
  }

  const TokenizedBuffer &Tokens;
  const Config &ConfigRef;
  DiagnosticEngine &Diagnostics;
  llvm::StringMap<ConfigFunction> ConfigFunctions;
  bool FunctionBody = false;
  bool PendingFunction = false;
  unsigned BraceDepth = 0;
  unsigned FunctionDepth = 0;
  /// Token range of the `meta if` condition being evaluated, for diagnostics.
  uint32_t ConditionBegin = 0;
  uint32_t ConditionEnd = 0;
};

} // namespace

llvm::Expected<meta::Value> Pruner::evaluateValue(uint32_t Begin, uint32_t End,
                                                  uint32_t UseIndex) {
  while (Begin < End && at(Begin, TokenKind::Identifier) &&
         isTypeSpelling(Tokens.getSpelling(TokenIndex(Begin))))
    ++Begin;
  if (Begin >= End)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "expected a configuration value");
  if (at(Begin, TokenKind::GlobalName)) {
    std::string Callee = Tokens.getSpelling(TokenIndex(Begin)).str();
    uint32_t Index = Begin + 1;
    llvm::SmallVector<meta::Value, 4> Arguments;
    if (Index < End && at(Index, TokenKind::LParen)) {
      ++Index;
      while (Index < End && !at(Index, TokenKind::RParen)) {
        uint32_t ArgumentBegin = Index;
        unsigned Depth = 0;
        while (Index < End) {
          if (at(Index, TokenKind::LParen)) {
            ++Depth;
            ++Index;
          } else if (at(Index, TokenKind::RParen)) {
            if (Depth == 0)
              break;
            --Depth;
            ++Index;
          } else if (Depth == 0 && at(Index, TokenKind::Comma)) {
            break;
          } else {
            ++Index;
          }
        }
        auto Argument = evaluateValue(ArgumentBegin, Index, UseIndex);
        if (!Argument)
          return Argument;
        Arguments.push_back(std::move(*Argument));
        if (Index < End && at(Index, TokenKind::Comma))
          ++Index;
      }
    }
    return callConfigFunction(Callee, Arguments, TokenIndex(Begin), UseIndex,
                              0);
  }
  bool Negative = false;
  if (at(Begin, TokenKind::Minus) || at(Begin, TokenKind::Plus)) {
    Negative = at(Begin, TokenKind::Minus);
    ++Begin;
  }
  if (Begin < End && at(Begin, TokenKind::Integer)) {
    uint64_t Value = 0;
    if (Tokens.getSpelling(TokenIndex(Begin)).getAsInteger(10, Value))
      return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                     "invalid integer in config condition");
    llvm::APInt Integer(64, Value);
    if (Negative)
      Integer = -Integer;
    return meta::Value::integer(Integer);
  }
  if (Begin < End &&
      (at(Begin, TokenKind::String) || at(Begin, TokenKind::CString)))
    return meta::Value::text(meta::ValueKind::String,
                             unquote(Tokens.getSpelling(TokenIndex(Begin))));
  if (keyword(Begin, "true"))
    return meta::Value::integer(llvm::APInt(1, 1));
  if (keyword(Begin, "false"))
    return meta::Value::integer(llvm::APInt(1, 0));
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unsupported configuration value");
}

llvm::Expected<meta::Value> Pruner::callConfigFunction(
    llvm::StringRef Callee, llvm::ArrayRef<meta::Value> Arguments,
    TokenIndex Location, uint32_t UseIndex, unsigned Depth) {
  if (Depth > 64)
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "recursive config function");
  SourceLocation SourceLocation = Tokens.getLocation(Location);
  std::string Name = Callee.str();
  if (llvm::StringRef(Name).starts_with("@"))
    Name.erase(0, 1);
  if (llvm::StringRef(Name).starts_with("pllvm.")) {
    if (llvm::StringSwitch<bool>(Name)
            .Cases({"pllvm.cfg", "pllvm.cfg_value", "pllvm.llvm_version",
                    "pllvm.llvm_version_full", "pllvm.llvm_version_at_least",
                    "pllvm.target_triple", "pllvm.target_arch",
                    "pllvm.target_os", "pllvm.target_env",
                    "pllvm.target_pointer_width", "pllvm.target_cpu",
                    "pllvm.target_feature", "pllvm.feature",
                    "pllvm.target_arch_is", "pllvm.target_os_is",
                    "pllvm.target_env_is", "pllvm.str_eq"},
                   true)
            .Default(false))
      return evaluateBuiltin(Name, Arguments, SourceLocation);
    Diagnostics.report(DiagnosticID::err_config_function_impure, SourceLocation,
                       {Name});
    return reportedError();
  }
  auto It = ConfigFunctions.find(Name);
  if (It == ConfigFunctions.end()) {
    Diagnostics.report(DiagnosticID::err_unknown_symbol, SourceLocation,
                       {Name});
    return reportedError();
  }
  const ConfigFunction &Definition = It->second;
  if (!Definition.ReturnsBool) {
    Diagnostics.report(DiagnosticID::err_meta_diagnostic, SourceLocation,
                       {"config function '@" + Name + "' must return i1"});
    return reportedError();
  }
  if (Definition.DefinitionIndex >= UseIndex) {
    Diagnostics.report(DiagnosticID::err_config_function_order, SourceLocation,
                       {Name});
    return reportedError();
  }
  if (configFunctionImpure(Definition)) {
    Diagnostics.report(DiagnosticID::err_config_function_impure, SourceLocation,
                       {Name});
    return reportedError();
  }
  meta::FunctionDefinition Function;
  Function.Name = Definition.Name;
  Function.Tokens = &Tokens;
  Function.ParamsBegin = Definition.ParamsBegin;
  Function.ParamsEnd = Definition.ParamsEnd;
  Function.BodyOpen = Definition.BodyOpen;
  Function.BodyClose = Definition.BodyClose;
  Function.ReturnKind = meta::ValueKind::Integer;
  Function.ReturnBits = 1;
  ConfigRuntime Runtime(*this, UseIndex, Depth + 1);
  meta::Engine Engine(Runtime, Diagnostics);
  return Engine.execute(Function, Arguments);
}

llvm::Expected<meta::Value>
Pruner::evaluateBuiltin(llvm::StringRef Name,
                        llvm::ArrayRef<meta::Value> Arguments,
                        SourceLocation Location) {
  auto StringArgument = [&](size_t Index) -> std::optional<std::string> {
    if (Index >= Arguments.size() ||
        (Arguments[Index].Kind != meta::ValueKind::String &&
         Arguments[Index].Kind != meta::ValueKind::Symbol))
      return std::nullopt;
    return unquote(Arguments[Index].Text);
  };
  auto IntegerArgument = [&](size_t Index) -> std::optional<uint64_t> {
    if (Index >= Arguments.size() ||
        Arguments[Index].Kind != meta::ValueKind::Integer)
      return std::nullopt;
    return Arguments[Index].Integer.getZExtValue();
  };
  auto Invalid = [&](llvm::StringRef Expected) {
    Diagnostics.report(
        DiagnosticID::err_meta_diagnostic, Location,
        {"invalid arguments to '@" + Name.str() + "': " + Expected.str()});
    return reportedError();
  };
  auto BoolValue = [](bool Value) {
    return meta::Value::integer(llvm::APInt(1, Value ? 1 : 0));
  };
  if (Name == "pllvm.cfg") {
    auto Value = StringArgument(0);
    if (!Value)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.has(*Value));
  }
  if (Name == "pllvm.cfg_value") {
    auto Value = StringArgument(0);
    if (!Value)
      return Invalid("expected a string");
    auto Configured = ConfigRef.get(*Value);
    return meta::Value::text(meta::ValueKind::String,
                             Configured ? Configured->str() : std::string());
  }
  if (Name == "pllvm.llvm_version")
    return meta::Value::integer(llvm::APInt(64, ConfigRef.getLLVMVersion()));
  if (Name == "pllvm.llvm_version_full")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getLLVMVersionFull().str());
  if (Name == "pllvm.llvm_version_at_least") {
    auto Version = IntegerArgument(0);
    if (!Version)
      return Invalid("expected an integer");
    return BoolValue(ConfigRef.getLLVMVersion() >= *Version);
  }
  if (Name == "pllvm.target_triple")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getTargetTriple().str());
  if (Name == "pllvm.target_arch")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getArch().str());
  if (Name == "pllvm.target_os")
    return meta::Value::text(meta::ValueKind::String, ConfigRef.getOS().str());
  if (Name == "pllvm.target_env")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getEnvironment().str());
  if (Name == "pllvm.target_pointer_width")
    return meta::Value::integer(llvm::APInt(64, ConfigRef.getPointerWidth()));
  if (Name == "pllvm.target_cpu")
    return meta::Value::text(meta::ValueKind::String,
                             ConfigRef.getTargetCPU().str());
  if (Name == "pllvm.target_feature") {
    auto Feature = StringArgument(0);
    if (!Feature)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.hasTargetFeature(*Feature));
  }
  if (Name == "pllvm.feature") {
    auto Feature = StringArgument(0);
    if (!Feature)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.evaluate("feature(" + *Feature + ")"));
  }
  if (Name == "pllvm.target_arch_is") {
    auto Value = StringArgument(0);
    if (!Value)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.getArch() == *Value);
  }
  if (Name == "pllvm.target_os_is") {
    auto Value = StringArgument(0);
    if (!Value)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.getOS() == *Value);
  }
  if (Name == "pllvm.target_env_is") {
    auto Value = StringArgument(0);
    if (!Value)
      return Invalid("expected a string");
    return BoolValue(ConfigRef.getEnvironment() == *Value);
  }
  if (Name == "pllvm.str_eq") {
    auto Lhs = StringArgument(0);
    auto Rhs = StringArgument(1);
    if (!Lhs || !Rhs)
      return Invalid("expected two strings");
    return BoolValue(*Lhs == *Rhs);
  }
  return Invalid("unknown predicate");
}

bool Pruner::configFunctionImpure(const ConfigFunction &Definition) const {
  for (uint32_t I = Definition.BodyOpen.getRawEncoding() + 1;
       I < Definition.BodyClose.getRawEncoding(); ++I) {
    if (keyword(I, "alloca") || keyword(I, "load") || keyword(I, "store") ||
        keyword(I, "quote") || keyword(I, "macro") ||
        keyword(I, "proc_macro") || keyword(I, "template") ||
        keyword(I, "invoke"))
      return true;
  }
  return false;
}

llvm::Expected<meta::Value> ConfigRuntime::findConstant(llvm::StringRef Name) {
  return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                 "unknown compile-time constant '$" +
                                     Name.str() + "'");
}

llvm::Expected<meta::Value>
ConfigRuntime::call(llvm::StringRef Callee,
                    llvm::ArrayRef<meta::Value> Arguments,
                    TokenIndex Location) {
  return P->callConfigFunction(Callee, Arguments, Location, UseIndex, Depth);
}

llvm::Expected<meta::Value>
ConfigRuntime::evaluatePredicate(llvm::StringRef Expression,
                                 TokenIndex Location) {
  llvm::Expected<bool> Evaluated = P->ConfigRef.evaluateChecked(Expression);
  if (!Evaluated) {
    SourceLocation DiagnosticLocation =
        Location.isValid() ? P->Tokens.getLocation(Location) : SourceLocation();
    P->Diagnostics.report(DiagnosticID::err_cfg_predicate, DiagnosticLocation,
                          {Pruner::diagnosticText(Expression),
                           llvm::toString(Evaluated.takeError())});
    return Pruner::reportedError();
  }
  return meta::Value::integer(llvm::APInt(1, *Evaluated ? 1 : 0));
}

TokenizedBuffer pruneConditionalTokens(TokenizedBuffer Tokens,
                                       const Config &Config,
                                       DiagnosticEngine &Diagnostics) {
  // The pruner rewrites `meta if` and `#[cfg]` guarded items; leave the
  // buffer in place when neither is present.
  bool HasConditional = false;
  for (uint32_t I = 0; I + 1 < Tokens.size(); ++I) {
    TokenKind Kind = Tokens.getToken(TokenIndex(I)).Kind;
    if (Kind == TokenKind::Hash &&
        Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::LBracket) {
      HasConditional = true;
      break;
    }
    if (Kind != TokenKind::Identifier ||
        Tokens.getSpelling(TokenIndex(I)) != "meta")
      continue;
    if (Tokens.getToken(TokenIndex(I + 1)).Kind == TokenKind::Identifier &&
        Tokens.getSpelling(TokenIndex(I + 1)) == "if") {
      HasConditional = true;
      break;
    }
  }
  if (!HasConditional)
    return Tokens;
  Pruner Pruner(Tokens, Config, Diagnostics);
  return Pruner.run();
}

} // namespace pllvm
