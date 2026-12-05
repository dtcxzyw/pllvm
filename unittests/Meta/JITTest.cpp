// SPDX-License-Identifier: Apache-2.0
#include "pllvm/Meta/JIT.h"
#include "pllvm/IR/Builder.h"
#include "pllvm/IR/BuilderABI.h"
#include "pllvm/Meta/ValueABI.h"

#include "pllvm/Syntax/TokenKinds.h"

#include "llvm/IR/InstrTypes.h"

#include "gtest/gtest.h"

using namespace pllvm;

namespace {

struct JITContext {
  std::unique_ptr<meta::JIT> JIT;
  std::unique_ptr<builder::Builder> Builder;

  JITContext() {
    auto JitOrErr = meta::JIT::create();
    if (!JitOrErr)
      return;
    JIT = std::move(*JitOrErr);
    Builder = std::make_unique<builder::Builder>(JIT->getContext(), "jit-test");
    Builder->setCurrent();
  }
};

} // namespace

TEST(JIT, BuildsAndRunsAFunction) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  ASSERT_NE(State.Builder, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Params[] = {I64, I64};
  builder::Handle Type = Builder.functionType(I64, Params);
  builder::Handle Function = Builder.function(Type, "add");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Lhs = Builder.parameter(Block, I64, "lhs");
  builder::Handle Rhs = Builder.parameter(Block, I64, "rhs");
  builder::Handle Sum = Builder.add(Block, Lhs, Rhs);
  Builder.ret(Block, Sum);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result = State.JIT->callInt("add", {40, 2});
  if (!Result) {
    ADD_FAILURE() << llvm::toString(Result.takeError());
    return;
  }
  EXPECT_EQ(*Result, 42);
}

TEST(JIT, BuilderAbiSymbolsAreCallable) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Type =
      Builder.functionType(I64, llvm::ArrayRef<builder::Handle>());
  builder::Handle Declaration = Builder.function(Type, "pllvm.current_module");
  builder::Handle Function = Builder.function(Type, "has_module");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Value = Builder.call(Block, Declaration, {});
  Builder.ret(Block, Value);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result = State.JIT->callInt("has_module", {});
  if (!Result) {
    ADD_FAILURE() << llvm::toString(Result.takeError());
    return;
  }
  EXPECT_NE(*Result, 0);
}

TEST(JIT, VerifyModuleFailureReachesLastError) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);

  builder::Builder InvalidBuilder(State.JIT->getContext(), "invalid-module");
  builder::Handle I64 = InvalidBuilder.integerType(64);
  builder::Handle InvalidType =
      InvalidBuilder.functionType(I64, llvm::ArrayRef<builder::Handle>());
  builder::Handle InvalidFunction =
      InvalidBuilder.function(InvalidType, "invalid");
  ASSERT_NE(InvalidFunction, builder::InvalidHandle);
  // Leave the entry block unterminated so the module fails verification.
  ASSERT_NE(InvalidBuilder.block(InvalidFunction, "entry"),
            builder::InvalidHandle);

  builder::Builder &Builder = *State.Builder;
  builder::Handle BuilderI64 = Builder.integerType(64);
  builder::Handle Pointer = Builder.pointerType();
  builder::Handle VerifyType =
      Builder.functionType(BuilderI64, llvm::ArrayRef<builder::Handle>());
  builder::Handle Verify = Builder.function(VerifyType, "pllvm.verify_module");
  builder::Handle LastErrorType =
      Builder.functionType(BuilderI64, {Pointer, BuilderI64});
  builder::Handle LastError =
      Builder.function(LastErrorType, "pllvm.last_error");
  builder::Handle Function = Builder.function(VerifyType, "check");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Verified = Builder.call(Block, Verify, {});
  ASSERT_NE(Verified, builder::InvalidHandle) << Builder.lastError().str();
  builder::Handle Null = Builder.constantNull(Pointer);
  builder::Handle Zero = Builder.constantInteger(BuilderI64, 0);
  builder::Handle ErrorLength = Builder.call(Block, LastError, {Null, Zero});
  ASSERT_NE(ErrorLength, builder::InvalidHandle) << Builder.lastError().str();
  builder::Handle HasError =
      Builder.icmp(llvm::CmpInst::ICMP_NE, Block, ErrorLength, Zero);
  ASSERT_NE(HasError, builder::InvalidHandle) << Builder.lastError().str();
  builder::Handle One = Builder.constantInteger(BuilderI64, 1);
  builder::Handle ErrorFlag = Builder.select(Block, HasError, One, Zero);
  ASSERT_NE(ErrorFlag, builder::InvalidHandle) << Builder.lastError().str();
  builder::Handle Result = Builder.add(Block, Verified, ErrorFlag);
  ASSERT_NE(Result, builder::InvalidHandle) << Builder.lastError().str();
  Builder.ret(Block, Result);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  InvalidBuilder.setCurrent();
  auto Value = State.JIT->callInt("check", {});
  State.Builder->setCurrent();
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 1);

  char Message[512] = {};
  EXPECT_GT(pllvmBuilderLastError(&InvalidBuilder, Message, sizeof(Message)),
            0u);
  EXPECT_NE(std::string(Message).find("terminator"), std::string::npos)
      << Message;
}

TEST(JIT, ErrorIntrinsicAbortsAJITCall) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I8 = Builder.integerType(8);
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Pointer = Builder.pointerType();
  builder::Handle ArrayType = Builder.arrayType(I8, 4);
  builder::Handle Message = Builder.global(ArrayType, "message");
  ASSERT_NE(Message, builder::InvalidHandle);
  builder::Handle Initializer = Builder.constantString(ArrayType, "boom");
  ASSERT_TRUE(Builder.setGlobalInitializer(Message, Initializer));

  builder::Handle ErrorType = Builder.functionType(I64, {Pointer, I64});
  builder::Handle ErrorFunction = Builder.function(ErrorType, "pllvm_error", 0);
  builder::Handle FunctionType =
      Builder.functionType(I64, llvm::ArrayRef<builder::Handle>());
  builder::Handle Function = Builder.function(FunctionType, "fail");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Length = Builder.constantInteger(I64, 4);
  builder::Handle Call = Builder.call(Block, ErrorFunction, {Message, Length});
  Builder.ret(Block, Call);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result = State.JIT->callInt("fail", {});
  EXPECT_FALSE(static_cast<bool>(Result));
  if (!Result) {
    std::string Text = llvm::toString(Result.takeError());
    EXPECT_NE(Text.find("boom"), std::string::npos) << Text;
  }
}

TEST(JIT, ReportsLongErrorsWithoutTruncation) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I8 = Builder.integerType(8);
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Pointer = Builder.pointerType();
  std::string Message(600, 'x');
  builder::Handle ArrayType = Builder.arrayType(I8, Message.size() + 1);
  builder::Handle Text = Builder.global(ArrayType, "long_message");
  ASSERT_NE(Text, builder::InvalidHandle);
  builder::Handle Initializer = Builder.constantString(ArrayType, Message);
  ASSERT_TRUE(Builder.setGlobalInitializer(Text, Initializer));

  builder::Handle ErrorType = Builder.functionType(I64, {Pointer, I64});
  builder::Handle ErrorFunction = Builder.function(ErrorType, "pllvm_error", 0);
  builder::Handle FunctionType =
      Builder.functionType(I64, llvm::ArrayRef<builder::Handle>());
  builder::Handle Function = Builder.function(FunctionType, "fail_long");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Length = Builder.constantInteger(I64, Message.size());
  builder::Handle Call = Builder.call(Block, ErrorFunction, {Text, Length});
  Builder.ret(Block, Call);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result = State.JIT->callInt("fail_long", {});
  ASSERT_FALSE(static_cast<bool>(Result));
  std::string TextError = llvm::toString(Result.takeError());
  EXPECT_NE(TextError.find(Message), std::string::npos) << TextError;
}

TEST(JIT, ReportsMissingSymbols) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  auto Result = State.JIT->lookup("does_not_exist");
  EXPECT_FALSE(static_cast<bool>(Result));
  if (!Result)
    llvm::consumeError(Result.takeError());
}

TEST(JIT, DebugMetadataReflectionSymbolsAreCallable) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle First = Builder.metadataString("first");
  builder::Handle Second = Builder.metadataString("second");
  builder::Handle Node = Builder.metadataNode({First, Second});
  ASSERT_NE(Node, builder::InvalidHandle);

  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Type = Builder.functionType(I64, {I64});
  builder::Handle Declaration =
      Builder.function(Type, "pllvm.metadata_operand_count");
  builder::Handle Function = Builder.function(Type, "count_metadata");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Argument = Builder.parameter(Block, I64, "handle");
  builder::Handle Call = Builder.call(Block, Declaration, {Argument});
  Builder.ret(Block, Call);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result =
      State.JIT->callInt("count_metadata", {static_cast<int64_t>(Node)});
  if (!Result) {
    ADD_FAILURE() << llvm::toString(Result.takeError());
    return;
  }
  EXPECT_EQ(*Result, 2);
}

TEST(JIT, MetaBuilderAliasesAreCallable) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I32 = Builder.integerType(32);
  builder::Handle I64 = Builder.integerType(64);
  EXPECT_EQ(pllvmTypeKind(I32), 1u);
  builder::Handle Type = Builder.functionType(I64, {I64});
  builder::Handle Declaration = Builder.function(Type, "pllvm.meta.type_kind");
  builder::Handle Function = Builder.function(Type, "meta_kind");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Argument = Builder.parameter(Block, I64, "type");
  builder::Handle Call = Builder.call(Block, Declaration, {Argument});
  Builder.ret(Block, Call);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  auto Symbol = State.JIT->lookup("pllvm.meta.type_kind");
  EXPECT_TRUE(static_cast<bool>(Symbol));
  if (!Symbol)
    llvm::consumeError(Symbol.takeError());
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Result = State.JIT->callInt("meta_kind", {static_cast<int64_t>(I32)});
  if (!Result) {
    ADD_FAILURE() << llvm::toString(Result.takeError());
    return;
  }
  EXPECT_EQ(*Result, 1);
}

TEST(JIT, ExecutesSSAAndPhiNodes) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Type = Builder.functionType(I64, {I64});
  builder::Handle Function = Builder.function(Type, "ssa_phi");
  builder::Handle Entry = Builder.block(Function, "entry");
  builder::Handle Loop = Builder.block(Function, "loop");
  builder::Handle Done = Builder.block(Function, "done");
  builder::Handle Argument = Builder.parameter(Entry, I64, "x");
  builder::Handle Zero = Builder.constantInteger(I64, 0);
  builder::Handle Condition =
      Builder.icmp(llvm::CmpInst::ICMP_SGT, Entry, Argument, Zero);
  Builder.condBr(Entry, Condition, Loop, Done);
  builder::Handle One = Builder.constantInteger(I64, 1);
  builder::Handle Initial = Builder.constantInteger(I64, 0);
  builder::Handle Phi = Builder.phi(Loop, I64, {Argument, Zero}, {Entry, Loop});
  builder::Handle Sum = Builder.add(Loop, Phi, One);
  builder::Handle More =
      Builder.icmp(llvm::CmpInst::ICMP_SLT, Loop, Sum, Argument);
  Builder.condBr(Loop, More, Loop, Done);
  builder::Handle Result =
      Builder.phi(Done, I64, {Initial, Sum}, {Entry, Loop});
  Builder.ret(Done, Result);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Value = State.JIT->callInt("ssa_phi", {5});
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 6);
}

TEST(JIT, ExecutesAggregateInsertExtract) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I32 = Builder.integerType(32);
  builder::Handle Pair = Builder.structType({I32, I32}, false);
  builder::Handle Type = Builder.functionType(I32, {I32, I32});
  builder::Handle Function = Builder.function(Type, "aggregate");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle First = Builder.parameter(Block, I32, "a");
  builder::Handle Second = Builder.parameter(Block, I32, "b");
  builder::Handle Zero = Builder.constantZero(Pair);
  builder::Handle WithFirst = Builder.insertValue(Block, Zero, First, 0);
  builder::Handle WithBoth = Builder.insertValue(Block, WithFirst, Second, 1);
  builder::Handle LoadedFirst = Builder.extractValue(Block, WithBoth, 0);
  builder::Handle LoadedSecond = Builder.extractValue(Block, WithBoth, 1);
  builder::Handle Result = Builder.add(Block, LoadedFirst, LoadedSecond);
  Builder.ret(Block, Result);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Value = State.JIT->callInt("aggregate", {19, 23});
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 42);
}

TEST(JIT, CallsHelperFunctions) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Type = Builder.functionType(I64, {I64, I64});
  builder::Handle Helper = Builder.function(Type, "helper");
  builder::Handle HelperBlock = Builder.block(Helper, "entry");
  builder::Handle A = Builder.parameter(HelperBlock, I64, "a");
  builder::Handle B = Builder.parameter(HelperBlock, I64, "b");
  builder::Handle Sum = Builder.add(HelperBlock, A, B);
  Builder.ret(HelperBlock, Sum);
  builder::Handle Caller = Builder.function(Type, "caller");
  builder::Handle CallerBlock = Builder.block(Caller, "entry");
  builder::Handle X = Builder.parameter(CallerBlock, I64, "x");
  builder::Handle Y = Builder.parameter(CallerBlock, I64, "y");
  builder::Handle Call = Builder.call(CallerBlock, Helper, {X, Y});
  Builder.ret(CallerBlock, Call);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Value = State.JIT->callInt("caller", {20, 22});
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 42);
}

TEST(JIT, ExecutesRecursion) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle Type = Builder.functionType(I64, {I64});
  builder::Handle Function = Builder.function(Type, "factorial");
  builder::Handle Entry = Builder.block(Function, "entry");
  builder::Handle Recurse = Builder.block(Function, "recurse");
  builder::Handle Done = Builder.block(Function, "done");
  builder::Handle N = Builder.parameter(Entry, I64, "n");
  builder::Handle One = Builder.constantInteger(I64, 1);
  builder::Handle Base = Builder.icmp(llvm::CmpInst::ICMP_SLE, Entry, N, One);
  Builder.condBr(Entry, Base, Done, Recurse);
  Builder.ret(Done, One);
  builder::Handle Next = Builder.sub(Recurse, N, One);
  builder::Handle Call = Builder.call(Recurse, Function, {Next});
  builder::Handle Result = Builder.mul(Recurse, N, Call);
  Builder.ret(Recurse, Result);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Value = State.JIT->callInt("factorial", {5});
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 120);
}

TEST(JIT, ExecutesMetaValueAbi) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle BoxType = Builder.functionType(I64, {I64});
  builder::Handle NoArgType = Builder.functionType(I64, {});
  builder::Handle Box = Builder.function(BoxType, "pllvm.meta.value_integer");
  builder::Handle Query =
      Builder.function(BoxType, "pllvm.meta.value_integer_data");
  builder::Handle Function = Builder.function(NoArgType, "boxed");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle FortyTwo = Builder.constantInteger(I64, 42);
  builder::Handle Handle = Builder.call(Block, Box, {FortyTwo});
  builder::Handle Result = Builder.call(Block, Query, {Handle});
  Builder.ret(Block, Result);
  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto Value = State.JIT->callInt("boxed", {});
  if (!Value) {
    ADD_FAILURE() << llvm::toString(Value.takeError());
    return;
  }
  EXPECT_EQ(*Value, 42);
}

TEST(JIT, EraseFunctionThunkUsesTheCurrentBuilder) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle NoArgType =
      Builder.functionType(I64, llvm::ArrayRef<builder::Handle>());
  builder::Builder Target(State.JIT->getContext(), "jit-target");
  builder::Handle TargetI64 = Target.integerType(64);
  builder::Handle TargetType =
      Target.functionType(TargetI64, llvm::ArrayRef<builder::Handle>());
  builder::Handle Victim = Target.function(TargetType, "victim");
  ASSERT_TRUE(Target.isValidHandle(Victim));

  builder::Handle EraseType = Builder.functionType(I64, {I64});
  builder::Handle Erase = Builder.function(EraseType, "pllvm.erase_function");
  builder::Handle Function = Builder.function(NoArgType, "erase_victim");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle VictimHandle = Builder.constantInteger(I64, Victim);
  builder::Handle Erased = Builder.call(Block, Erase, {VictimHandle});
  Builder.ret(Block, Erased);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  Target.setCurrent();
  auto Result = State.JIT->callInt("erase_victim", {});
  Builder.setCurrent();
  if (!Result) {
    ADD_FAILURE() << llvm::toString(Result.takeError());
    return;
  }
  EXPECT_EQ(*Result, 1);
  EXPECT_FALSE(Target.isValidHandle(Victim));
}

TEST(JIT, ExecutesMetaStringAndQuoteAbi) {
  JITContext State;
  ASSERT_NE(State.JIT, nullptr);
  builder::Builder &Builder = *State.Builder;
  builder::Handle I8 = Builder.integerType(8);
  builder::Handle I64 = Builder.integerType(64);
  builder::Handle ArrayType = Builder.arrayType(I8, 4);
  builder::Handle Text = Builder.global(ArrayType, "text");
  ASSERT_NE(Text, builder::InvalidHandle);
  builder::Handle Initializer = Builder.constantString(ArrayType, "test");
  ASSERT_TRUE(Builder.setGlobalInitializer(Text, Initializer));

  builder::Handle StringType =
      Builder.functionType(I64, {Builder.pointerType(), I64});
  builder::Handle MakeString =
      Builder.function(StringType, "pllvm.meta.value_string");
  builder::Handle LengthType = Builder.functionType(I64, {I64});
  builder::Handle TextLength =
      Builder.function(LengthType, "pllvm.meta.value_text_length");
  builder::Handle Function = Builder.function(LengthType, "string_length");
  builder::Handle Block = Builder.block(Function, "entry");
  builder::Handle Four = Builder.constantInteger(I64, 4);
  builder::Handle Value = Builder.call(Block, MakeString, {Text, Four});
  builder::Handle Length = Builder.call(Block, TextLength, {Value});
  Builder.ret(Block, Length);

  builder::Handle QuoteBegin = Builder.function(
      Builder.functionType(I64, {I64}), "pllvm.meta.quote_begin");
  builder::Handle AppendType =
      Builder.functionType(I64, {I64, I64, Builder.pointerType(), I64, I64});
  builder::Handle QuoteAppend =
      Builder.function(AppendType, "pllvm.meta.quote_append");
  builder::Handle QuoteSize =
      Builder.function(LengthType, "pllvm.meta.quote_size");
  builder::Handle AppendFunction = Builder.function(LengthType, "append_quote");
  builder::Handle AppendBlock = Builder.block(AppendFunction, "entry");
  builder::Handle Zero = Builder.constantInteger(I64, 0);
  builder::Handle Quote = Builder.call(AppendBlock, QuoteBegin, {Zero});
  builder::Handle Kind = Builder.constantInteger(
      I64, static_cast<uint64_t>(TokenKind::Identifier));
  builder::Handle Three = Builder.constantInteger(I64, 3);
  Builder.call(AppendBlock, QuoteAppend, {Quote, Kind, Text, Three, Zero});
  builder::Handle Size = Builder.call(AppendBlock, QuoteSize, {Quote});
  Builder.ret(AppendBlock, Size);

  std::string Error;
  ASSERT_TRUE(Builder.verify(Error)) << Error;
  ASSERT_FALSE(State.JIT->addModule(Builder.takeModule()));
  auto StringLength = State.JIT->callInt("string_length", {});
  ASSERT_TRUE(static_cast<bool>(StringLength));
  EXPECT_EQ(*StringLength, 4);
  auto QuoteLength = State.JIT->callInt("append_quote", {});
  ASSERT_TRUE(static_cast<bool>(QuoteLength));
  EXPECT_EQ(*QuoteLength, 1);
}

TEST(JIT, MetaAbiRejectsInvalidKindsWithoutAsserting) {
  EXPECT_EQ(
      pllvmMetaValueHandle(static_cast<uint64_t>(meta::ValueKind::Integer), 1),
      0u);
  EXPECT_EQ(
      pllvmMetaValueHandle(static_cast<uint64_t>(meta::ValueKind::Null) + 1, 1),
      0u);

  uint64_t Wide =
      meta::boxValue(meta::Value::integer(llvm::APInt::getAllOnes(128)));
  EXPECT_EQ(pllvmMetaValueIntegerData(Wide), ~uint64_t(0));

  uint64_t Quote = pllvmMetaQuoteBegin(0);
  ASSERT_NE(Quote, 0u);
  EXPECT_EQ(pllvmMetaQuoteAppend(Quote, 255, "x", 1, 0), 0u);
}
