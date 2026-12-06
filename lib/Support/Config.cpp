// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "pllvm/Support/Version.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm {

namespace {

/// Predicate expressions are parsed recursively, so cap nesting to keep
/// malformed input from exhausting the stack.
constexpr unsigned MaxPredicateDepth = 256;

/// A predicate operand. Parsed operands are views into the expression or the
/// configuration, while formatted operands keep their bytes inline.
struct PredicateValue {
  PredicateValue() = default;

  static PredicateValue view(llvm::StringRef Text) {
    PredicateValue Value;
    Value.Text = Text;
    return Value;
  }

  static PredicateValue number(unsigned Number) {
    PredicateValue Value;
    llvm::raw_svector_ostream(Value.Storage) << Number;
    Value.Owned = true;
    return Value;
  }

  llvm::StringRef text() const {
    return Owned ? llvm::StringRef(Storage) : Text;
  }

private:
  llvm::SmallString<16> Storage;
  llvm::StringRef Text;
  bool Owned = false;
};

} // namespace

static std::string normalizeTargetArch(llvm::StringRef Name) {
  if (Name == "arm64" || Name == "arm64e")
    return "aarch64";
  if (Name == "i386" || Name == "i486" || Name == "i586" || Name == "i686")
    return "x86";
  if (Name == "ppc")
    return "powerpc";
  if (Name == "ppc64" || Name == "ppc64le")
    return "powerpc64";
  if (Name == "mipsel" || Name == "mipseb")
    return "mips";
  if (Name == "mips64el" || Name == "mips64eb")
    return "mips64";
  return Name.str();
}

static std::string normalizeTargetOS(llvm::StringRef Name) {
  if (Name == "darwin" || Name == "macosx")
    return "macos";
  if (Name == "win32")
    return "windows";
  if (Name == "unknown")
    return "none";
  return Name.str();
}

Config::Config() {
  LLVMVersion = LLVM_VERSION_MAJOR;
  LLVMVersionFull = llvmVersionFull();
}

void Config::setTarget(llvm::StringRef Triple) {
  TargetTriple = Triple.str();
  llvm::Triple Parsed(Triple);
  Arch = normalizeTargetArch(Parsed.getArchName());
  // The OS type name excludes the Darwin release number in the triple's OS
  // component, and normalizeTargetOS maps it to the Rust spelling.
  OS = normalizeTargetOS(llvm::Triple::getOSTypeName(Parsed.getOS()));
  Environment = Parsed.getEnvironmentName().str();
  PointerWidth = Parsed.getArchPointerBitWidth();
  if (PointerWidth == 0)
    PointerWidth = 32;
}

void Config::setTargetFeatures(llvm::StringRef FeatureList) {
  Features.clear();
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  FeatureList.split(Parts, ',');
  for (llvm::StringRef Part : Parts) {
    Part = Part.trim();
    if (!Part.empty())
      defineFeature(Part);
  }
}

void Config::addFeatureKey(llvm::StringRef Key) {
  auto *It = llvm::lower_bound(
      Features, Key, [](const std::string &Candidate, llvm::StringRef Value) {
        return llvm::StringRef(Candidate) < Value;
      });
  if (It == Features.end() || llvm::StringRef(*It) != Key)
    Features.insert(It, Key.str());
}

void Config::define(llvm::StringRef Name, llvm::StringRef Value) {
  Values[Name] = Value.str();
  // `feature` is the reserved configuration name that enables a package
  // feature. Callers that forward raw `--cfg` definitions still make
  // `feature = "..."` and `@pllvm.feature("...")` work.
  if (Name == "feature")
    defineFeature(Value);
}

bool Config::has(llvm::StringRef Name) const { return Values.contains(Name); }

std::optional<llvm::StringRef> Config::get(llvm::StringRef Name) const {
  auto It = Values.find(Name);
  if (It == Values.end())
    return std::nullopt;
  return llvm::StringRef(It->second);
}

bool Config::hasFeature(llvm::StringRef Feature) const {
  const auto *It = llvm::lower_bound(
      Features, Feature,
      [](const std::string &Candidate, llvm::StringRef Value) {
        return llvm::StringRef(Candidate) < Value;
      });
  return It != Features.end() && llvm::StringRef(*It) == Feature;
}

llvm::Expected<bool> Config::evaluateChecked(llvm::StringRef Expression) const {
  struct Parser {
    const Config &Self;
    llvm::StringRef Text;
    size_t Position = 0;
    std::string Error;
    unsigned Depth = 0;

    void fail(llvm::StringRef Reason) {
      if (Error.empty())
        Error = Reason.str();
    }
    void skip() {
      while (Position < Text.size() &&
             (Text[Position] == ' ' || Text[Position] == '\t' ||
              Text[Position] == '\n'))
        ++Position;
    }
    bool consume(llvm::StringRef Expected) {
      skip();
      if (Text.substr(Position).starts_with(Expected)) {
        Position += Expected.size();
        return true;
      }
      return false;
    }
    std::optional<llvm::StringRef> parseString() {
      skip();
      if (Position >= Text.size()) {
        fail("expected a predicate value");
        return std::nullopt;
      }
      if (Text[Position] == '"') {
        ++Position;
        size_t Start = Position;
        while (Position < Text.size() && Text[Position] != '"')
          ++Position;
        llvm::StringRef Value = Text.slice(Start, Position);
        if (Position < Text.size())
          ++Position;
        return Value;
      }
      size_t Start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.' || Text[Position] == '-'))
        ++Position;
      if (Start == Position) {
        fail("expected a predicate value");
        return std::nullopt;
      }
      return Text.slice(Start, Position);
    }
    std::optional<llvm::StringRef> parseIdentifier() {
      skip();
      size_t Start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.'))
        ++Position;
      if (Start == Position)
        return std::nullopt;
      return Text.slice(Start, Position);
    }
    std::optional<llvm::SmallVector<llvm::StringRef, 2>> parseCallArgs() {
      llvm::SmallVector<llvm::StringRef, 2> Args;
      if (consume(")"))
        return Args;
      while (true) {
        auto Value = parseString();
        if (!Value)
          return std::nullopt;
        Args.push_back(*Value);
        if (consume(")"))
          break;
        if (!consume(",")) {
          fail("expected ',' or ')' in predicate call");
          return std::nullopt;
        }
      }
      return Args;
    }
    bool evaluateOr() {
      bool Value = evaluateAnd();
      while (consume("||"))
        Value = evaluateAnd() || Value;
      return Value;
    }
    bool evaluateAnd() {
      bool Value = evaluateUnary();
      while (consume("&&"))
        Value = evaluateUnary() && Value;
      return Value;
    }
    bool evaluateUnary() {
      if (consume("!")) {
        if (Depth >= MaxPredicateDepth) {
          fail("predicate nesting is too deep");
          return false;
        }
        ++Depth;
        bool Value = !evaluateUnary();
        --Depth;
        return Value;
      }
      if (consume("(")) {
        if (Depth >= MaxPredicateDepth) {
          fail("predicate nesting is too deep");
          return false;
        }
        ++Depth;
        bool Value = evaluateOr();
        --Depth;
        if (!consume(")")) {
          fail("expected ')'");
          return false;
        }
        return Value;
      }
      return evaluateComparison();
    }
    bool evaluateComparison() {
      auto Left = parseValue();
      if (!Left)
        return false;
      llvm::StringRef LeftText = Left->text();
      for (llvm::StringRef Op : {"==", "!=", "<=", ">=", "<", ">", "="}) {
        if (!consume(Op))
          continue;
        auto Right = parseValue();
        if (!Right)
          return false;
        llvm::StringRef RightText = Right->text();
        if (LeftText == "target_feature" || LeftText == "feature") {
          bool Enabled = Self.hasFeature(RightText);
          return Op == "==" || Op == "=" ? Enabled : !Enabled;
        }
        if (Op == "==" || Op == "=")
          return LeftText == RightText;
        if (Op == "!=")
          return LeftText != RightText;
        unsigned Lhs = 0;
        unsigned Rhs = 0;
        if (LeftText.getAsInteger(10, Lhs) || RightText.getAsInteger(10, Rhs)) {
          fail("ordered comparison requires integer operands");
          return false;
        }
        if (Op == "<")
          return Lhs < Rhs;
        if (Op == "<=")
          return Lhs <= Rhs;
        if (Op == ">")
          return Lhs > Rhs;
        return Lhs >= Rhs;
      }
      return LeftText == "true" || LeftText == "1";
    }
    std::optional<PredicateValue> parseValue() {
      skip();
      if (Position >= Text.size()) {
        fail("expected a predicate value");
        return std::nullopt;
      }
      if (Text[Position] == '"') {
        auto Value = parseString();
        if (!Value)
          return std::nullopt;
        return PredicateValue::view(*Value);
      }
      if (Text[Position] == '@')
        ++Position;
      llvm::StringRef Name = parseIdentifier().value_or(llvm::StringRef());
      if (Name.empty()) {
        fail("expected a predicate value");
        return std::nullopt;
      }
      if (Name.starts_with("pllvm."))
        Name = Name.drop_front(6);
      if (consume("(")) {
        auto Args = parseCallArgs();
        if (!Args)
          return std::nullopt;
        llvm::StringRef First =
            Args->empty() ? llvm::StringRef() : Args->front();
        if (Name == "cfg" || Name == "has")
          return PredicateValue::view(Self.has(First) ? "true" : "false");
        if (Name == "cfg_value") {
          auto Value = Self.get(First);
          return PredicateValue::view(Value ? *Value : llvm::StringRef());
        }
        if (Name == "llvm_version")
          return PredicateValue::number(Self.getLLVMVersion());
        if (Name == "llvm_version_full")
          return PredicateValue::view(Self.getLLVMVersionFull());
        if (Name == "llvm_version_at_least") {
          unsigned Version = 0;
          if (First.getAsInteger(10, Version) ||
              Self.getLLVMVersion() < Version)
            return PredicateValue::view("false");
          return PredicateValue::view("true");
        }
        if (Name == "target_triple")
          return PredicateValue::view(Self.getTargetTriple());
        if (Name == "target_arch")
          return PredicateValue::view(Self.getArch());
        if (Name == "target_os")
          return PredicateValue::view(Self.getOS());
        if (Name == "target_env")
          return PredicateValue::view(Self.getEnvironment());
        if (Name == "target_pointer_width")
          return PredicateValue::number(Self.getPointerWidth());
        if (Name == "target_cpu")
          return PredicateValue::view(Self.getTargetCPU());
        if (Name == "target_feature" || Name == "feature")
          return PredicateValue::view(Self.hasFeature(First) ? "true"
                                                             : "false");
        if (Name == "str_eq") {
          if (Args->size() != 2) {
            fail("'str_eq' expects two arguments");
            return std::nullopt;
          }
          return PredicateValue::view((*Args)[0] == (*Args)[1] ? "true"
                                                               : "false");
        }
        std::string Reason = "unknown predicate '";
        Reason += Name.str();
        Reason += "'";
        fail(Reason);
        return std::nullopt;
      }
      bool Numeric = !Name.empty() && llvm::all_of(Name, [](char C) {
        return llvm::isDigit(C);
      });
      if (Numeric)
        return PredicateValue::view(Name);
      if (Name == "true")
        return PredicateValue::view("true");
      if (Name == "false")
        return PredicateValue::view("false");
      if (Name == "llvm_version")
        return PredicateValue::number(Self.getLLVMVersion());
      if (Name == "llvm_version_full")
        return PredicateValue::view(Self.getLLVMVersionFull());
      if (Name == "target_triple")
        return PredicateValue::view(Self.getTargetTriple());
      if (Name == "target_arch")
        return PredicateValue::view(Self.getArch());
      if (Name == "target_os")
        return PredicateValue::view(Self.getOS());
      if (Name == "target_env")
        return PredicateValue::view(Self.getEnvironment());
      if (Name == "target_pointer_width")
        return PredicateValue::number(Self.getPointerWidth());
      if (Name == "target_cpu")
        return PredicateValue::view(Self.getTargetCPU());
      if (Name == "target_feature" || Name == "feature")
        return PredicateValue::view(Name);
      return PredicateValue::view(Self.has(Name) ? "true" : "false");
    }
  };
  Parser Parser{*this, Expression, 0, {}, 0};
  bool Value = Parser.evaluateOr();
  if (Parser.Error.empty()) {
    Parser.skip();
    if (Parser.Position != Parser.Text.size())
      Parser.fail("unexpected token after predicate");
  }
  if (!Parser.Error.empty())
    return llvm::createStringError(llvm::inconvertibleErrorCode(), "%s",
                                   Parser.Error.c_str());
  return Value;
}

bool Config::evaluate(llvm::StringRef Expression) const {
  llvm::Expected<bool> Result = evaluateChecked(Expression);
  if (!Result) {
    llvm::consumeError(Result.takeError());
    return false;
  }
  return *Result;
}

bool Config::evaluateAtom(llvm::StringRef Expression) const {
  Expression = Expression.trim();
  if (Expression.starts_with("cfg")) {
    Expression = Expression.drop_front(3).trim();
    if (Expression.starts_with("(") && Expression.ends_with(")"))
      Expression = Expression.drop_front().drop_back().trim();
  }

  for (llvm::StringRef Op : {"==", "!=", "<=", ">=", "<", ">", "="}) {
    size_t Position = Expression.find(Op);
    if (Position == llvm::StringRef::npos)
      continue;
    llvm::StringRef Lhs = Expression.take_front(Position).trim();
    llvm::StringRef Rhs = Expression.drop_front(Position + Op.size()).trim();
    if (Rhs.size() >= 2 && Rhs.front() == '"' && Rhs.back() == '"')
      Rhs = Rhs.slice(1, Rhs.size() - 1);
    if (Lhs == "llvm_version" || Lhs == "llvm-version") {
      unsigned Version = 0;
      if (Rhs.getAsInteger(10, Version))
        return false;
      if (Op == "==")
        return LLVMVersion == Version;
      if (Op == "!=")
        return LLVMVersion != Version;
      if (Op == "<")
        return LLVMVersion < Version;
      if (Op == "<=")
        return LLVMVersion <= Version;
      if (Op == ">")
        return LLVMVersion > Version;
      return LLVMVersion >= Version;
    }
    llvm::StringRef Actual;
    if (Lhs == "target_arch")
      Actual = Arch;
    else if (Lhs == "target_os")
      Actual = OS;
    else if (Lhs == "target_env")
      Actual = Environment;
    else if (Lhs == "target_pointer_width")
      Actual = PointerWidth == 64 ? "64" : "32";
    else if (Lhs == "target_feature" || Lhs == "feature") {
      bool Enabled = hasFeature(Rhs);
      return Op == "==" || Op == "=" ? Enabled : !Enabled;
    } else {
      auto Value = get(Lhs);
      if (!Value)
        return false;
      Actual = *Value;
    }
    if (Op == "==" || Op == "=")
      return Actual == Rhs;
    if (Op == "!=")
      return Actual != Rhs;
    return false;
  }

  return has(Expression);
}

} // namespace pllvm
