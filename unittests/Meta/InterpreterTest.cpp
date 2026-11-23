// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/Interpreter.h"

#include "pllvm/Parse/Lexer.h"
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/ADT/StringMap.h"
#include "llvm/Support/Error.h"
#include "gtest/gtest.h"

#include <memory>
#include <string>

using namespace pllvm;

namespace {

struct Host : meta::InterpreterHost {
  llvm::StringMap<MetaFunctionDefinition> Functions;
  llvm::StringMap<llvm::APInt> Constants;

  const MetaFunctionDefinition *
  findMetaFunction(llvm::StringRef name) const override {
    auto found = Functions.find(name);
    return found == Functions.end() ? nullptr : &found->second;
  }
  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef name) const override {
    auto found = Constants.find(name);
    if (found == Constants.end())
      return std::nullopt;
    return found->second;
  }
};

class InterpreterTest : public ::testing::Test {
protected:
  /// Finds the top-level meta function name and body braces in Source.
  MetaFunctionDefinition define(llvm::StringRef name) {
    File = SourceManagerRef.addBuffer(name, Source);
    TokenizedBuffer tokens =
        Lexer::tokenize(SourceManagerRef, File, Diagnostics);
    MetaFunctionDefinition definition;
    definition.Name = name.str();
    definition.Tokens = new TokenizedBuffer(std::move(tokens));
    Owned.push_back(definition.Tokens);
    const TokenizedBuffer &buffer = *definition.Tokens;
    std::string sigil = "@" + name.str();
    uint32_t nameIndex = 0;
    for (uint32_t i = 0; i < buffer.size(); ++i) {
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::GlobalName &&
          buffer.getSpelling(TokenIndex(i)) == sigil) {
        nameIndex = i;
        break;
      }
    }
    uint32_t paramsOpen = nameIndex;
    for (uint32_t i = nameIndex; i < buffer.size(); ++i) {
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LParen) {
        paramsOpen = i;
        break;
      }
    }
    unsigned paramsDepth = 0;
    uint32_t paramsClose = paramsOpen;
    for (uint32_t i = paramsOpen; i < buffer.size(); ++i) {
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LParen)
        ++paramsDepth;
      else if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::RParen) {
        if (--paramsDepth == 0) {
          paramsClose = i;
          break;
        }
      }
    }
    definition.ParamsBegin = TokenIndex(paramsOpen + 1);
    definition.ParamsEnd = TokenIndex(paramsClose - 1);
    uint32_t open = nameIndex;
    for (uint32_t i = nameIndex; i < buffer.size(); ++i) {
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LBrace) {
        open = i;
        break;
      }
    }
    unsigned depth = 0;
    uint32_t close = open;
    for (uint32_t i = open; i < buffer.size(); ++i) {
      if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::LBrace)
        ++depth;
      else if (buffer.getToken(TokenIndex(i)).Kind == TokenKind::RBrace) {
        if (--depth == 0) {
          close = i;
          break;
        }
      }
    }
    definition.BodyOpen = TokenIndex(open);
    definition.BodyClose = TokenIndex(close);
    return definition;
  }

  Host host;
  std::string Source;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
  FileID File;
  llvm::SmallVector<const TokenizedBuffer *, 0> Owned;

  void TearDown() override {
    for (const TokenizedBuffer *tokens : Owned)
      delete tokens;
  }
};

TEST_F(InterpreterTest, EvaluatesArithmeticComparisonsAndBranches) {
  Source = "meta define i64 @branch() {\n"
           "entry:\n"
           "  %a = udiv i64 100, 7\n"
           "  %b = icmp eq i64 %a, 14\n"
           "  br i1 %b, label %yes, label %no\n"
           "yes:\n"
           "  %c = mul i64 %a, 2\n"
           "  ret i64 %c\n"
           "no:\n"
           "  ret i64 0\n"
           "}\n";
  host.Functions["branch"] = define("branch");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("branch");
  ASSERT_TRUE(static_cast<bool>(value)) << llvm::toString(value.takeError());
  EXPECT_EQ(*value, 28u);
  EXPECT_FALSE(Diagnostics.hasErrors());
}

TEST_F(InterpreterTest, EvaluatesCallsAndPhiNodes) {
  Source = "meta define i64 @helper() {\n"
           "entry:\n"
           "  ret i64 40\n"
           "}\n"
           "meta define i64 @caller() {\n"
           "entry:\n"
           "  %v = call i64 @helper()\n"
           "  br label %next\n"
           "next:\n"
           "  %r = phi i64 [ %v, %entry ]\n"
           "  %sum = add i64 %r, 2\n"
           "  ret i64 %sum\n"
           "}\n";
  host.Functions["helper"] = define("helper");
  host.Functions["caller"] = define("caller");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("caller");
  ASSERT_TRUE(static_cast<bool>(value)) << llvm::toString(value.takeError());
  EXPECT_EQ(*value, 42u);
}

TEST_F(InterpreterTest, EvaluatesArbitraryPrecisionArithmetic) {
  Source = "meta define i128 @wide() {\n"
           "entry:\n"
           "  %a = mul i128 12345678901234567890, 1000000000000000000\n"
           "  %b = add i128 %a, 7\n"
           "  ret i128 %b\n"
           "}\n";
  host.Functions["wide"] = define("wide");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("wide");
  ASSERT_TRUE(static_cast<bool>(value)) << llvm::toString(value.takeError());
  llvm::APInt expected(128, "12345678901234567890000000000000000007", 10);
  EXPECT_EQ(*value, expected);
}

TEST_F(InterpreterTest, ReportsRecursiveMetaFunctions) {
  Source = "meta define i64 @loop() {\n"
           "entry:\n"
           "  %v = call i64 @loop()\n"
           "  ret i64 %v\n"
           "}\n";
  host.Functions["loop"] = define("loop");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("loop");
  ASSERT_FALSE(static_cast<bool>(value));
  EXPECT_TRUE(
      llvm::StringRef(llvm::toString(value.takeError())).contains("recursive"));
}

TEST_F(InterpreterTest, EvaluatesFloatingPointOperations) {
  Source = "meta define i64 @float_math() {\n"
           "entry:\n"
           "  %a = fadd double 1.5, 2.0\n"
           "  %b = fmul double %a, 2.0\n"
           "  %c = fcmp oeq double %b, 7.0\n"
           "  %r = select i1 %c, i64 1, i64 0\n"
           "  ret i64 %r\n"
           "}\n";
  host.Functions["float_math"] = define("float_math");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("float_math");
  if (!value) {
    ADD_FAILURE() << llvm::toString(value.takeError());
    return;
  }
  EXPECT_EQ(*value, 1u);
}

TEST_F(InterpreterTest, EvaluatesAggregateValues) {
  Source = "meta define i64 @aggregate() {\n"
           "entry:\n"
           "  %a = insertvalue { i64, i64 } zeroinitializer, i64 40, 0\n"
           "  %b = insertvalue { i64, i64 } %a, i64 2, 1\n"
           "  %x = extractvalue { i64, i64 } %b, 0\n"
           "  %y = extractvalue { i64, i64 } %b, 1\n"
           "  %r = add i64 %x, %y\n"
           "  ret i64 %r\n"
           "}\n";
  host.Functions["aggregate"] = define("aggregate");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("aggregate");
  ASSERT_TRUE(static_cast<bool>(value)) << llvm::toString(value.takeError());
  EXPECT_EQ(*value, 42u);
}

TEST_F(InterpreterTest, EvaluatesMemoryOperations) {
  Source = "meta define i64 @memory() {\n"
           "entry:\n"
           "  %p = alloca i64\n"
           "  store i64 42, ptr %p\n"
           "  %v = load i64, ptr %p\n"
           "  ret i64 %v\n"
           "}\n";
  host.Functions["memory"] = define("memory");
  meta::Interpreter interpreter(host, Diagnostics);
  auto value = interpreter.evaluate("memory");
  ASSERT_TRUE(static_cast<bool>(value)) << llvm::toString(value.takeError());
  EXPECT_EQ(*value, 42u);
}
} // namespace

TEST_F(InterpreterTest, EvaluatesMultipleArgumentsAndVectorOperations) {
  Source = "meta define i64 @vector_math(i64 %a, i64 %b) {\n"
           "entry:\n"
           "  %v = insertelement <2 x i64> zeroinitializer, i64 %a, i32 0\n"
           "  %w = insertelement <2 x i64> %v, i64 %b, i32 1\n"
           "  %x = extractelement <2 x i64> %w, i32 0\n"
           "  %y = extractelement <2 x i64> %w, i32 1\n"
           "  %s = add i64 %x, %y\n"
           "  %m = shufflevector <2 x i64> <i64 1, i64 2>, <2 x i64> <i64 3, "
           "i64 4>, <2 x i32> <i32 3, i32 0>\n"
           "  %e = extractelement <2 x i64> %m, i32 0\n"
           "  %r = add i64 %s, %e\n"
           "  ret i64 %r\n"
           "}\n";
  host.Functions["vector_math"] = define("vector_math");
  meta::Interpreter interpreter(host, Diagnostics);
  llvm::APInt arguments[] = {llvm::APInt(64, 40), llvm::APInt(64, 2)};
  auto first = interpreter.evaluate("vector_math", arguments);
  ASSERT_TRUE(static_cast<bool>(first)) << llvm::toString(first.takeError());
  EXPECT_EQ(first->getZExtValue(), 46u);
  auto second = interpreter.evaluate("vector_math", arguments);
  ASSERT_TRUE(static_cast<bool>(second)) << llvm::toString(second.takeError());
  EXPECT_EQ(second->getZExtValue(), 46u);
}

TEST_F(InterpreterTest, EvaluatesCastsFreezeAndSwitch) {
  Source = "meta define i64 @mixed(i64 %x) {\n"
           "entry:\n"
           "  %a = fptosi double 3.9 to i64\n"
           "  %b = sitofp i64 %a to double\n"
           "  %c = fptoui double %b to i64\n"
           "  %f = freeze i64 7\n"
           "  switch i64 %x, label %fallback [ i64 1, label %one ]\n"
           "one:\n"
           "  %r1 = add i64 %a, %c\n"
           "  %r2 = add i64 %r1, %f\n"
           "  ret i64 %r2\n"
           "fallback:\n"
           "  ret i64 0\n"
           "}\n";
  host.Functions["mixed"] = define("mixed");
  meta::Interpreter interpreter(host, Diagnostics);
  llvm::APInt arguments[] = {llvm::APInt(64, 1)};
  auto result = interpreter.evaluate("mixed", arguments);
  ASSERT_TRUE(static_cast<bool>(result)) << llvm::toString(result.takeError());
  EXPECT_EQ(result->getZExtValue(), 13u);
}

TEST_F(InterpreterTest, ReportsSourceLocationsForFailures) {
  Source = "meta define i64 @bad() {\n"
           "entry:\n"
           "  %a = udiv i64 1, 0\n"
           "  ret i64 %a\n"
           "}\n";
  host.Functions["bad"] = define("bad");
  meta::Interpreter interpreter(host, Diagnostics);
  auto result = interpreter.evaluate("bad");
  ASSERT_FALSE(static_cast<bool>(result));
  std::string message = llvm::toString(result.takeError());
  EXPECT_NE(message.find("line 3:"), std::string::npos) << message;
}
