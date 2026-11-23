// SPDX-License-Identifier: Apache-2.0
#ifndef PLLVM_META_ENGINE_H
#define PLLVM_META_ENGINE_H

#include "pllvm/Support/Diagnostics.h"
#include "pllvm/Syntax/TokenizedBuffer.h"

#include "llvm/ADT/APFloat.h"
#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace pllvm::meta {

/// Compile-time value categories shared by meta functions, hygienic macros,
/// and procedural macros.
enum class ValueKind : uint8_t {
  Void,
  Integer,
  Float,
  Aggregate,
  String,
  Symbol,
  Type,
  Code,
  Module,
  Function,
  Global,
  Block,
  Value,
  Attribute,
  Metadata,
  DebugMetadata,
  Alias,
  List,
  Null,
};

/// A token-level code fragment produced by `quote` and spliced by macros.
/// Pieces preserve splice boundaries so the expander can apply hygiene to
/// each spliced fragment before materializing tokens.
struct CodeFragment {
  struct Piece {
    Token Tok;
    std::string Spelling;
    uint32_t Line = 0;
    /// When non-null this piece is an entire spliced fragment.
    std::shared_ptr<const CodeFragment> Splice;
    /// True when the spliced fragment is a `code` value that needs hygiene.
    bool SpliceIsCode = false;
    /// True when this piece came from `$name`; non-code splices keep their
    /// rendered token but are marked so the builder can align template slots.
    bool IsSplice = false;
    ValueKind SpliceKind = ValueKind::Void;
    uint64_t TemplateId = 0;
    /// Index of the template slot that produced this piece.
    uint32_t TemplateSlot = ~0u;
  };

  uint64_t TemplateId = 0;
  std::vector<Piece> Pieces;
};

struct Value {
  ValueKind Kind = ValueKind::Void;
  llvm::APInt Integer{1, 0};
  llvm::APFloat Float{llvm::APFloat::IEEEdouble()};
  std::string Text;
  std::vector<Value> Elements;
  uint64_t Handle = 0;
  std::shared_ptr<const CodeFragment> Fragment;
  /// Width of an integer value; zero means "unspecified".
  unsigned Bits = 0;

  static Value integer(llvm::APInt value) {
    Value result;
    result.Kind = ValueKind::Integer;
    result.Bits = value.getBitWidth();
    result.Integer = std::move(value);
    return result;
  }
  static Value floating(llvm::APFloat value) {
    Value result;
    result.Kind = ValueKind::Float;
    result.Float = std::move(value);
    return result;
  }
  static Value aggregate(std::vector<Value> elements) {
    Value result;
    result.Kind = ValueKind::Aggregate;
    result.Elements = std::move(elements);
    return result;
  }
  static Value list(std::vector<Value> elements) {
    Value result;
    result.Kind = ValueKind::List;
    result.Elements = std::move(elements);
    return result;
  }
  static Value text(ValueKind kind, std::string text) {
    Value result;
    result.Kind = kind;
    result.Text = std::move(text);
    return result;
  }
  static Value handle(ValueKind kind, uint64_t handle) {
    Value result;
    result.Kind = kind;
    result.Handle = handle;
    return result;
  }
  static Value code(std::shared_ptr<const CodeFragment> fragment) {
    Value result;
    result.Kind = ValueKind::Code;
    result.Fragment = std::move(fragment);
    return result;
  }

  bool isInteger() const { return Kind == ValueKind::Integer; }
  bool isFloat() const { return Kind == ValueKind::Float; }
  bool isHandle() const {
    switch (Kind) {
    case ValueKind::Module:
    case ValueKind::Function:
    case ValueKind::Global:
    case ValueKind::Block:
    case ValueKind::Value:
    case ValueKind::Attribute:
    case ValueKind::Metadata:
    case ValueKind::DebugMetadata:
      return true;
    default:
      return false;
    }
  }
};

/// One compile-time parameter. Macro parameters are declared with
/// `$name: kind`; meta and procedural macros use `<type> $name`.
struct Parameter {
  enum class Kind : uint8_t {
    SSAContainer,
    Integer,
    Float,
    String,
    Symbol,
    Type,
    Code,
    Value,
    Handle,
    List,
  };

  std::string Name;
  Kind ParamKind = Kind::Integer;
  unsigned Bits = 64;
  ValueKind HandleKind = ValueKind::Value;
};

struct FunctionDefinition {
  std::string Name;
  const TokenizedBuffer *Tokens = nullptr;
  TokenIndex ParamsBegin;
  TokenIndex ParamsEnd;
  TokenIndex BodyOpen;
  TokenIndex BodyClose;
  /// Optional pre-parsed parameters. When empty the engine parses the
  /// parameter token range itself.
  llvm::SmallVector<Parameter, 0> Parameters;
  /// Declared return category. Void means an untyped/implicit return.
  ValueKind ReturnKind = ValueKind::Void;
  unsigned ReturnBits = 0;
  /// When true a bare `quote` statement accumulates the implicit result.
  bool AccumulateQuoteStatements = false;
  /// Quote body token index to pre-parsed template id.
  llvm::DenseMap<uint32_t, uint64_t> QuoteTemplates;
};

/// Host services for the engine. The engine owns parsing, control flow, and
/// scalar evaluation; the host owns name resolution and builder operations.
class Runtime {
public:
  virtual ~Runtime() = default;

  /// Resolves a `$name` constant that is not a parameter.
  virtual llvm::Expected<Value> findConstant(llvm::StringRef name) = 0;

  /// Resolves a type spelling used as a compile-time value. Macro expansion
  /// returns a textual type; procedural macros return a type handle.
  virtual llvm::Expected<Value> resolveType(llvm::StringRef spelling,
                                            TokenIndex location) {
    (void)spelling;
    (void)location;
    return llvm::createStringError(llvm::inconvertibleErrorCode(),
                                   "type values are not available here");
  }

  /// Calls `@callee`. Builder intrinsics and user meta functions both arrive
  /// here so a single dispatch point implements the documented ABI.
  virtual llvm::Expected<Value> call(llvm::StringRef callee,
                                     llvm::ArrayRef<Value> arguments,
                                     TokenIndex location) = 0;

  /// Evaluates a configuration predicate used as a value. Returns i1.
  virtual llvm::Expected<Value> evaluatePredicate(llvm::StringRef expression,
                                                  TokenIndex location) {
    (void)expression;
    (void)location;
    return llvm::createStringError(
        llvm::inconvertibleErrorCode(),
        "configuration predicates are not available in this context");
  }

  /// Returns true when builder intrinsics are available. Pure meta contexts
  /// reject them with a deterministic diagnostic.
  virtual bool allowsBuilderCalls() const { return false; }
};

/// Executes the IR subset used at compile time. The same engine evaluates pure
/// meta functions, hygienic macro bodies, and procedural macro bodies.
class Engine {
public:
  Engine(Runtime &runtime, DiagnosticEngine &diagnostics);
  ~Engine();

  Engine(const Engine &) = delete;
  Engine &operator=(const Engine &) = delete;

  /// Executes a definition with already-evaluated arguments. The number and
  /// kinds of arguments must match the parsed parameters.
  llvm::Expected<Value> execute(const FunctionDefinition &definition,
                                llvm::ArrayRef<Value> arguments);

private:
  struct Impl;
  std::unique_ptr<Impl> P;
};

/// Parses a compile-time parameter list. Exposed so hosts can type-check
/// invocation arguments before executing a body.
llvm::Expected<llvm::SmallVector<Parameter, 0>>
parseParameters(const TokenizedBuffer &tokens, TokenIndex begin, TokenIndex end,
                bool macroStyle);

/// Renders a value as source tokens for quote splicing. Type and symbol values
/// render their recorded spelling. Returns an empty vector for handles that
/// have no textual form.
llvm::Expected<llvm::SmallVector<Token, 0>>
renderValueTokens(const Value &value, DiagnosticEngine &diagnostics,
                  TokenIndex location);

} // namespace pllvm::meta

#endif // PLLVM_META_ENGINE_H
