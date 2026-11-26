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

struct TestHost : meta::InterpreterHost {
  llvm::StringMap<MetaFunctionDefinition> Functions;
  llvm::StringMap<llvm::APInt> Constants;

  const MetaFunctionDefinition *
  findMetaFunction(llvm::StringRef Name) const override {
    auto Found = Functions.find(Name);
    return Found == Functions.end() ? nullptr : &Found->second;
  }
  std::optional<llvm::APInt>
  findMetaConstant(llvm::StringRef Name) const override {
    auto Found = Constants.find(Name);
    if (Found == Constants.end())
      return std::nullopt;
    return Found->second;
  }
  llvm::StringRef dataLayout() const override {
    return "e-p:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128";
  }
};

class InterpreterTest : public ::testing::Test {
protected:
  /// Finds the top-level meta function name and body braces in Source.
  MetaFunctionDefinition define(llvm::StringRef Name) {
    File = SourceManagerRef.addBuffer(Name, Source);
    TokenizedBuffer Tokens =
        Lexer::tokenize(SourceManagerRef, File, Diagnostics);
    MetaFunctionDefinition Definition;
    Definition.Name = Name.str();
    Definition.Tokens = new TokenizedBuffer(std::move(Tokens));
    Owned.push_back(Definition.Tokens);
    const TokenizedBuffer &Buffer = *Definition.Tokens;
    std::string Sigil = "@" + Name.str();
    uint32_t NameIndex = 0;
    for (uint32_t I = 0; I < Buffer.size(); ++I) {
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::GlobalName &&
          Buffer.getSpelling(TokenIndex(I)) == Sigil) {
        NameIndex = I;
        break;
      }
    }
    uint32_t ParamsOpen = NameIndex;
    for (uint32_t I = NameIndex; I < Buffer.size(); ++I) {
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LParen) {
        ParamsOpen = I;
        break;
      }
    }
    unsigned ParamsDepth = 0;
    uint32_t ParamsClose = ParamsOpen;
    for (uint32_t I = ParamsOpen; I < Buffer.size(); ++I) {
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LParen)
        ++ParamsDepth;
      else if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::RParen) {
        if (--ParamsDepth == 0) {
          ParamsClose = I;
          break;
        }
      }
    }
    Definition.ParamsBegin = TokenIndex(ParamsOpen + 1);
    Definition.ParamsEnd = TokenIndex(ParamsClose - 1);
    uint32_t Open = NameIndex;
    for (uint32_t I = NameIndex; I < Buffer.size(); ++I) {
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LBrace) {
        Open = I;
        break;
      }
    }
    unsigned Depth = 0;
    uint32_t Close = Open;
    for (uint32_t I = Open; I < Buffer.size(); ++I) {
      if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::LBrace)
        ++Depth;
      else if (Buffer.getToken(TokenIndex(I)).Kind == TokenKind::RBrace) {
        if (--Depth == 0) {
          Close = I;
          break;
        }
      }
    }
    Definition.BodyOpen = TokenIndex(Open);
    Definition.BodyClose = TokenIndex(Close);
    return Definition;
  }

  TestHost Host;
  std::string Source;
  SourceManager SourceManagerRef;
  DiagnosticEngine Diagnostics{SourceManagerRef};
  FileID File;
  llvm::SmallVector<const TokenizedBuffer *, 0> Owned;

  void TearDown() override {
    for (const TokenizedBuffer *Tokens : Owned)
      delete Tokens;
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
  Host.Functions["branch"] = define("branch");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("branch");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 28u);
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
  Host.Functions["helper"] = define("helper");
  Host.Functions["caller"] = define("caller");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("caller");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 42u);
}

TEST_F(InterpreterTest, EvaluatesArbitraryPrecisionArithmetic) {
  Source = "meta define i128 @wide() {\n"
           "entry:\n"
           "  %a = mul i128 12345678901234567890, 1000000000000000000\n"
           "  %b = add i128 %a, 7\n"
           "  ret i128 %b\n"
           "}\n";
  Host.Functions["wide"] = define("wide");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("wide");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  llvm::APInt Expected(128, "12345678901234567890000000000000000007", 10);
  EXPECT_EQ(*Value, Expected);
}

TEST_F(InterpreterTest, EvaluatesSignedAndHexadecimalLiterals) {
  Source = "meta define i64 @literals() {\n"
           "entry:\n"
           "  %a = add i64 -5, 0\n"
           "  %b = add i64 %a, u0x2a\n"
           "  %c = add i64 %b, s0xffffffffffffffea\n"
           "  ret i64 %c\n"
           "}\n";
  Host.Functions["literals"] = define("literals");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("literals");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, llvm::APInt(64, 15));
}

TEST_F(InterpreterTest, RejectsInvalidCastWidths) {
  Source = "meta define i64 @bad() {\n"
           "entry:\n"
           "  %v = trunc i64 1 to i128\n"
           "  ret i64 1\n"
           "}\n";
  Host.Functions["bad"] = define("bad");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("bad");
  ASSERT_FALSE(static_cast<bool>(Value));
  EXPECT_TRUE(llvm::StringRef(llvm::toString(Value.takeError()))
                  .contains("trunc destination type"));
}

TEST_F(InterpreterTest, EvaluatesCastsAcrossFormats) {
  Source = "meta define i64 @casts() {\n"
           "entry:\n"
           "  %f = fptrunc double 16777217.0 to float\n"
           "  %d = fpext float %f to double\n"
           "  %ok1 = fcmp oeq double %d, 16777216.0\n"
           "  %b = bitcast double 1.0 to i64\n"
           "  %ok2 = icmp eq i64 %b, 4607182418800017408\n"
           "  %u = uitofp i64 -1 to double\n"
           "  %ok3 = fcmp oeq double %u, 18446744073709551616.0\n"
           "  %q = fptoui double 4294967295.0 to i32\n"
           "  %ok4 = icmp eq i32 %q, -1\n"
           "  %x1 = and i1 %ok1, %ok2\n"
           "  %x2 = and i1 %ok3, %ok4\n"
           "  %all = and i1 %x1, %x2\n"
           "  %r = zext i1 %all to i64\n"
           "  ret i64 %r\n"
           "}\n";
  Host.Functions["casts"] = define("casts");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("casts");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 1u);
}

TEST_F(InterpreterTest, EvaluatesHexadecimalFloatLiterals) {
  Source = "meta define i64 @hex() {\n"
           "entry:\n"
           "  %d = fadd double f0x3ff0000000000000, 0.0\n"
           "  %ok1 = fcmp oeq double %d, 1.0\n"
           "  %f = fadd float f0x3f800000, 0.0\n"
           "  %ok2 = fcmp oeq float %f, 1.0\n"
           "  %h = fadd half f0x3c00, 0.0\n"
           "  %ok3 = fcmp oeq half %h, 1.0\n"
           "  %b = fadd bfloat f0x3f80, 0.0\n"
           "  %ok4 = fcmp oeq bfloat %b, 1.0\n"
           "  %n = fadd double -f0x3ff0000000000000, 0.0\n"
           "  %ok5 = fcmp oeq double %n, -1.0\n"
           "  %x = fadd double 0x1.fp3, 0.0\n"
           "  %ok6 = fcmp oeq double %x, 15.5\n"
           "  %a1 = and i1 %ok1, %ok2\n"
           "  %a2 = and i1 %ok3, %ok4\n"
           "  %a3 = and i1 %ok5, %ok6\n"
           "  %a12 = and i1 %a1, %a2\n"
           "  %all = and i1 %a12, %a3\n"
           "  %r = zext i1 %all to i64\n"
           "  ret i64 %r\n"
           "}\n";
  Host.Functions["hex"] = define("hex");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("hex");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 1u);
}

TEST_F(InterpreterTest, ComputesLayoutAwareGetelementptrOffsets) {
  Source = "meta define i64 @array_alias() {\n"
           "entry:\n"
           "  %slot = alloca [4 x i64]\n"
           "  %p = getelementptr [4 x i64], ptr %slot, i64 0, i64 1\n"
           "  %q = getelementptr i8, ptr %slot, i64 8\n"
           "  store i64 42, ptr %q\n"
           "  %v = load i64, ptr %p\n"
           "  ret i64 %v\n"
           "}\n"
           "meta define i64 @struct_alias() {\n"
           "entry:\n"
           "  %slot = alloca { i8, i64 }\n"
           "  %p = getelementptr { i8, i64 }, ptr %slot, i64 0, i64 1\n"
           "  %q = getelementptr i8, ptr %slot, i64 8\n"
           "  store i64 42, ptr %q\n"
           "  %v = load i64, ptr %p\n"
           "  ret i64 %v\n"
           "}\n"
           "meta define i64 @packed_alias() {\n"
           "entry:\n"
           "  %slot = alloca <{ i8, i64 }>\n"
           "  %p = getelementptr <{ i8, i64 }>, ptr %slot, i64 0, i64 1\n"
           "  %q = getelementptr i8, ptr %slot, i64 1\n"
           "  store i64 42, ptr %q\n"
           "  %v = load i64, ptr %p\n"
           "  ret i64 %v\n"
           "}\n";
  Host.Functions["array_alias"] = define("array_alias");
  Host.Functions["struct_alias"] = define("struct_alias");
  Host.Functions["packed_alias"] = define("packed_alias");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Array = Interpreter.evaluate("array_alias");
  ASSERT_TRUE(static_cast<bool>(Array)) << llvm::toString(Array.takeError());
  EXPECT_EQ(*Array, 42u);
  auto Struct = Interpreter.evaluate("struct_alias");
  ASSERT_TRUE(static_cast<bool>(Struct)) << llvm::toString(Struct.takeError());
  EXPECT_EQ(*Struct, 42u);
  auto Packed = Interpreter.evaluate("packed_alias");
  ASSERT_TRUE(static_cast<bool>(Packed)) << llvm::toString(Packed.takeError());
  EXPECT_EQ(*Packed, 42u);
}

TEST_F(InterpreterTest, ReportsRecursiveMetaFunctions) {
  Source = "meta define i64 @loop() {\n"
           "entry:\n"
           "  %v = call i64 @loop()\n"
           "  ret i64 %v\n"
           "}\n";
  Host.Functions["loop"] = define("loop");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("loop");
  ASSERT_FALSE(static_cast<bool>(Value));
  EXPECT_TRUE(
      llvm::StringRef(llvm::toString(Value.takeError())).contains("recursive"));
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
  Host.Functions["float_math"] = define("float_math");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("float_math");
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 1u);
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
  Host.Functions["aggregate"] = define("aggregate");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("aggregate");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 42u);
}

TEST_F(InterpreterTest, EvaluatesMemoryOperations) {
  Source = "meta define i64 @memory() {\n"
           "entry:\n"
           "  %p = alloca i64\n"
           "  store i64 42, ptr %p\n"
           "  %v = load i64, ptr %p\n"
           "  ret i64 %v\n"
           "}\n";
  Host.Functions["memory"] = define("memory");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Value = Interpreter.evaluate("memory");
  ASSERT_TRUE(static_cast<bool>(Value)) << llvm::toString(Value.takeError());
  EXPECT_EQ(*Value, 42u);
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
  Host.Functions["vector_math"] = define("vector_math");
  meta::Interpreter Interpreter(Host, Diagnostics);
  llvm::APInt Arguments[] = {llvm::APInt(64, 40), llvm::APInt(64, 2)};
  auto First = Interpreter.evaluate("vector_math", Arguments);
  ASSERT_TRUE(static_cast<bool>(First)) << llvm::toString(First.takeError());
  EXPECT_EQ(First->getZExtValue(), 46u);
  auto Second = Interpreter.evaluate("vector_math", Arguments);
  ASSERT_TRUE(static_cast<bool>(Second)) << llvm::toString(Second.takeError());
  EXPECT_EQ(Second->getZExtValue(), 46u);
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
  Host.Functions["mixed"] = define("mixed");
  meta::Interpreter Interpreter(Host, Diagnostics);
  llvm::APInt Arguments[] = {llvm::APInt(64, 1)};
  auto Result = Interpreter.evaluate("mixed", Arguments);
  ASSERT_TRUE(static_cast<bool>(Result)) << llvm::toString(Result.takeError());
  EXPECT_EQ(Result->getZExtValue(), 13u);
}

TEST_F(InterpreterTest, ReportsSourceLocationsForFailures) {
  Source = "meta define i64 @bad() {\n"
           "entry:\n"
           "  %a = udiv i64 1, 0\n"
           "  ret i64 %a\n"
           "}\n";
  Host.Functions["bad"] = define("bad");
  meta::Interpreter Interpreter(Host, Diagnostics);
  auto Result = Interpreter.evaluate("bad");
  ASSERT_FALSE(static_cast<bool>(Result));
  std::string Message = llvm::toString(Result.takeError());
  EXPECT_NE(Message.find("line 3:"), std::string::npos) << Message;
}
