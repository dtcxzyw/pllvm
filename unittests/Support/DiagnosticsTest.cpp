// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Support/SourceManager.h"

#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"

using namespace llvm;

using namespace pllvm;

TEST(Diagnostics, FormatsArgumentsAndNotes) {
  SourceManager Source;
  FileID File = Source.addBuffer("test.pll", "define void @f() {}\n");
  DiagnosticEngine Diagnostics(Source);

  auto Builder =
      Diagnostics.report(DiagnosticID::err_expected_token,
                         Source.getLocation(File, 0), {"type", "identifier"});
  Builder.addNote(Source.getLocation(File, 7), "declared here");
  Builder.addFixIt(Source.getRange(File, 0, 6), "declare");

  ASSERT_EQ(Diagnostics.getDiagnostics().size(), 1u);
  const Diagnostic &Diagnostic = Diagnostics.getDiagnostics()[0];
  EXPECT_EQ(Diagnostic.Level, Severity::Error);
  EXPECT_EQ(Diagnostic.Message, "expected 'type', found 'identifier'");
  ASSERT_EQ(Diagnostic.Notes.size(), 1u);
  EXPECT_EQ(Diagnostic.Notes[0].Message, "declared here");
  ASSERT_EQ(Diagnostic.FixIts.size(), 1u);
  EXPECT_EQ(Diagnostic.FixIts[0].Replacement, "declare");
  EXPECT_TRUE(Diagnostics.hasErrors());

  std::string Text;
  raw_string_ostream Stream(Text);
  Diagnostics.print(Stream);
  EXPECT_NE(Text.find("test.pll:1:1: error: expected 'type'"),
            std::string::npos);
  EXPECT_NE(Text.find("note: declared here"), std::string::npos);
  EXPECT_NE(Text.find("fix-it:test.pll:1:1: \"declare\""), std::string::npos);
}

TEST(Diagnostics, StableIDsAndSeverities) {
  EXPECT_EQ(getDiagnosticName(DiagnosticID::err_expected_token),
            "err_expected_token");
  EXPECT_EQ(getDiagnosticSeverity(DiagnosticID::warn_unused),
            Severity::Warning);
  EXPECT_EQ(getDiagnosticSeverity(DiagnosticID::note_declared_here),
            Severity::Note);
  EXPECT_FALSE(getDiagnosticMessage(DiagnosticID::err_expected_token).empty());
}

TEST(Diagnostics, ErrorLimitAndDeterministicOrdering) {
  SourceManager Source;
  FileID File = Source.addBuffer("test.pll", "abcdef\n");
  DiagnosticEngine Diagnostics(Source);
  Diagnostics.setErrorLimit(2);

  Diagnostics.report(DiagnosticID::err_invalid_character,
                     Source.getLocation(File, 5), {"f"});
  Diagnostics.report(DiagnosticID::err_unterminated_string,
                     Source.getLocation(File, 0));
  Diagnostics.report(DiagnosticID::err_invalid_character,
                     Source.getLocation(File, 3), {"d"});
  EXPECT_EQ(Diagnostics.getErrorCount(), 2u);
  EXPECT_EQ(Diagnostics.getSuppressedCount(), 1u);

  Diagnostics.print(errs());
  const auto &Diags = Diagnostics.getDiagnostics();
  ASSERT_GE(Diags.size(), 2u);
  EXPECT_LE(Diags[0].Location.getOffset(), Diags[1].Location.getOffset());
}

TEST(Diagnostics, ClearResetsState) {
  SourceManager Source;
  FileID File = Source.addBuffer("test.pll", "x");
  DiagnosticEngine Diagnostics(Source);
  Diagnostics.report(DiagnosticID::err_invalid_character,
                     Source.getLocation(File, 0), {"x"});
  ASSERT_TRUE(Diagnostics.hasErrors());
  Diagnostics.clear();
  EXPECT_FALSE(Diagnostics.hasErrors());
  EXPECT_TRUE(Diagnostics.getDiagnostics().empty());
}

#include "pllvm/Support/Demangle.h"

TEST(Demangle, TemplateSymbols) {
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_i32_"), "module::id<i32>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_p0_"), "module::id<ptr>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_p1_"),
            "module::id<ptr addrspace(1)>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_a4_i8_"),
            "module::id<[4 x i8]>");
  EXPECT_EQ(
      pllvm::demangle("_pllvm_v3_6module_2id_T_s6_module_4_Pair_S2_i32_i32__"),
      "module::id<module::Pair {i32, i32}>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_tS2_i32_i8__"),
            "module::id<{i32, i8}>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_T_tP2_i32_i8__"),
            "module::id<{i32, i8} packed>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_C64_42_"), "module::id<42>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_C64_n42_"),
            "module::id<-42>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_F64_3ff8000000000000_"),
            "module::id<0x3ff8000000000000>");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_6module_2id_S3_616263_"),
            "module::id<\"abc\">");
  EXPECT_EQ(pllvm::demangle("plain_name"), "plain_name");
  EXPECT_EQ(pllvm::demangle("_pllvm_v3_bad"), "_pllvm_v3_bad");
}
