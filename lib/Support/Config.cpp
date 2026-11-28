// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Config.h"

#include "pllvm/Support/Version.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"

namespace pllvm {

Config::Config() {
  LLVMVersion = LLVM_VERSION_MAJOR;
  LLVMVersionFull = llvmVersionFull();
}

void Config::setTarget(llvm::StringRef Triple) {
  TargetTriple = Triple.str();
  llvm::Triple Parsed(Triple);
  Arch = Parsed.getArchName().str();
  OS = Parsed.getOSName().str();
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

bool Config::evaluate(llvm::StringRef Expression) const {
  struct Parser {
    const Config &Self;
    llvm::StringRef Text;
    size_t Position = 0;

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
    std::optional<std::string> parseString() {
      skip();
      if (Position >= Text.size())
        return std::nullopt;
      if (Text[Position] == '"') {
        ++Position;
        size_t Start = Position;
        while (Position < Text.size() && Text[Position] != '"')
          ++Position;
        std::string Value = Text.slice(Start, Position).str();
        if (Position < Text.size())
          ++Position;
        return Value;
      }
      size_t Start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.' || Text[Position] == '-'))
        ++Position;
      if (Start == Position)
        return std::nullopt;
      return Text.slice(Start, Position).str();
    }
    std::optional<std::string> parseIdentifier() {
      skip();
      size_t Start = Position;
      while (Position < Text.size() &&
             (llvm::isAlnum(Text[Position]) || Text[Position] == '_' ||
              Text[Position] == '.'))
        ++Position;
      if (Start == Position)
        return std::nullopt;
      return Text.slice(Start, Position).str();
    }
    std::optional<llvm::SmallVector<std::string, 2>> parseCallArgs() {
      llvm::SmallVector<std::string, 2> Args;
      if (consume(")"))
        return Args;
      while (true) {
        auto Value = parseString();
        if (!Value)
          return std::nullopt;
        Args.push_back(std::move(*Value));
        if (consume(")"))
          break;
        if (!consume(","))
          return std::nullopt;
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
      if (consume("!"))
        return !evaluateUnary();
      if (consume("(")) {
        bool Value = evaluateOr();
        (void)consume(")");
        return Value;
      }
      return evaluateComparison();
    }
    bool evaluateComparison() {
      auto Left = parseValue();
      if (!Left)
        return false;
      for (llvm::StringRef Op : {"==", "!=", "<=", ">=", "<", ">", "="}) {
        if (!consume(Op))
          continue;
        auto Right = parseValue();
        if (!Right)
          return false;
        if (*Left == "target_feature" || *Left == "feature") {
          bool Enabled = Self.hasFeature(*Right);
          return Op == "==" || Op == "=" ? Enabled : !Enabled;
        }
        if (Op == "==" || Op == "=")
          return *Left == *Right;
        if (Op == "!=")
          return *Left != *Right;
        unsigned Lhs = 0;
        unsigned Rhs = 0;
        if (llvm::StringRef(*Left).getAsInteger(10, Lhs) ||
            llvm::StringRef(*Right).getAsInteger(10, Rhs))
          return false;
        if (Op == "<")
          return Lhs < Rhs;
        if (Op == "<=")
          return Lhs <= Rhs;
        if (Op == ">")
          return Lhs > Rhs;
        return Lhs >= Rhs;
      }
      return *Left == "true" || *Left == "1";
    }
    std::optional<std::string> parseValue() {
      skip();
      if (Position >= Text.size())
        return std::nullopt;
      if (Text[Position] == '"')
        return parseString();
      if (Text[Position] == '@')
        ++Position;
      std::string Name = parseIdentifier().value_or("");
      if (Name.empty())
        return std::nullopt;
      if (llvm::StringRef(Name).starts_with("pllvm."))
        Name.erase(0, 6);
      if (consume("(")) {
        auto Args = parseCallArgs();
        if (!Args)
          return std::nullopt;
        llvm::StringRef First =
            Args->empty() ? llvm::StringRef() : llvm::StringRef(Args->front());
        if (Name == "cfg" || Name == "has")
          return Self.has(First) ? "true" : "false";
        if (Name == "cfg_value") {
          auto Value = Self.get(First);
          return Value ? Value->str() : std::string();
        }
        if (Name == "llvm_version")
          return std::to_string(Self.getLLVMVersion());
        if (Name == "llvm_version_full")
          return Self.getLLVMVersionFull().str();
        if (Name == "llvm_version_at_least") {
          unsigned Version = 0;
          if (First.getAsInteger(10, Version) ||
              Self.getLLVMVersion() < Version)
            return "false";
          return "true";
        }
        if (Name == "target_triple")
          return Self.getTargetTriple().str();
        if (Name == "target_arch")
          return Self.getArch().str();
        if (Name == "target_os")
          return Self.getOS().str();
        if (Name == "target_env")
          return Self.getEnvironment().str();
        if (Name == "target_pointer_width")
          return std::to_string(Self.getPointerWidth());
        if (Name == "target_cpu")
          return Self.getTargetCPU().str();
        if (Name == "target_feature" || Name == "feature")
          return Self.hasFeature(First) ? "true" : "false";
        if (Name == "str_eq" && Args->size() == 2)
          return (*Args)[0] == (*Args)[1] ? "true" : "false";
        return std::nullopt;
      }
      bool Numeric = !Name.empty() && llvm::all_of(Name, [](char C) {
        return llvm::isDigit(C);
      });
      if (Numeric)
        return Name;
      if (Name == "true")
        return "true";
      if (Name == "false")
        return "false";
      if (Name == "llvm_version")
        return std::to_string(Self.getLLVMVersion());
      if (Name == "llvm_version_full")
        return Self.getLLVMVersionFull().str();
      if (Name == "target_triple")
        return Self.getTargetTriple().str();
      if (Name == "target_arch")
        return Self.getArch().str();
      if (Name == "target_os")
        return Self.getOS().str();
      if (Name == "target_env")
        return Self.getEnvironment().str();
      if (Name == "target_pointer_width")
        return std::to_string(Self.getPointerWidth());
      if (Name == "target_cpu")
        return Self.getTargetCPU().str();
      if (Name == "target_feature" || Name == "feature")
        return Name;
      return Self.has(Name) ? "true" : "false";
    }
  };
  Parser Parser{*this, Expression};
  return Parser.evaluateOr();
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
