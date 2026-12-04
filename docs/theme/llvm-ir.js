// LLVM IR and pllvm syntax highlighting for mdBook's bundled highlight.js.
(function () {
  if (typeof hljs === "undefined") {
    return;
  }

  hljs.registerLanguage("llvm", function (hljs) {
    const TYPE = {
      className: "type",
      begin: /\b(?:i\d+|b\d+)\b/,
    };
    const TEMPLATE_PARAMETER = {
      className: "type",
      begin: /\b[A-Z]\b/,
    };
    const SYMBOL = {
      className: "title",
      variants: [
        { begin: /@[-a-zA-Z$._][\w$.-]*/ },
        { begin: /@\d+/ },
        { begin: /![-a-zA-Z$._][\w$.-]*/ },
        { begin: /!\d+/ },
      ],
    };
    const MACRO_CALL = {
      className: "title",
      begin: /@[-a-zA-Z$._][\w$.-]*!+/,
    };
    const VARIABLE = {
      className: "variable",
      variants: [
        { begin: /%[-a-zA-Z$._][\w$.-]*/ },
        { begin: /%\d+/ },
        { begin: /#\d+/ },
      ],
    };
    const META_VALUE = {
      className: "variable",
      variants: [
        { begin: /\$[-a-zA-Z$._][\w$.-]*/ },
        { begin: /\$\d+/ },
      ],
    };
    const FIELD = {
      className: "attr",
      begin: /\.[a-zA-Z_][\w$.-]*/,
    };
    const NUMBER = {
      className: "number",
      variants: [
        { begin: /[su]?0[xX][KMLHR]?[a-fA-F0-9]+/ },
        { begin: /f0[xX][a-fA-F0-9]+/ },
        { begin: /[-+]?\d+(?:[.]\d+)?(?:[eE][-+]?\d+(?:[.]\d+)?)?/ },
      ],
      relevance: 0,
    };
    const STRING = {
      className: "string",
      begin: /c?"/,
      end: /"/,
      contains: [{ className: "string", begin: /\\[0-9a-fA-F]{2}/ }],
    };
    const MODULE_PATH = {
      className: "title",
      begin: /\b[a-zA-Z_][\w-]*(?:\.[a-zA-Z_][\w-]*)+/,
      relevance: 0,
    };
    const ATTRIBUTE = {
      className: "meta",
      begin: /#\[/,
      end: /\]/,
      contains: [
        {
          className: "keyword",
          begin:
            /\b(?:cfg|target|c_export|c_import|c_include|c_struct|c_union|c_enum|c_typedef|may_unwind|maybe_undef|no_default_attributes|fastmath|strictfp)\b/,
        },
        {
          className: "string",
          begin: /"/,
          end: /"/,
          contains: [{ className: "string", begin: /\\[0-9a-fA-F]{2}/ }],
        },
        SYMBOL,
        META_VALUE,
        NUMBER,
        { className: "punctuation", begin: /[(),=]/ },
      ],
    };

    const KEYWORDS =
      "define declare global constant private internal external linkonce " +
      "linkonce_odr weak weak_odr common available_externally appending " +
      "dllimport dllexport thread_local unnamed_addr local_unnamed_addr " +
      "hidden protected default extern_weak dso_local dso_preemptable " +
      "externally_initialized target triple datalayout source_filename " +
      "add fadd sub fsub mul fmul udiv sdiv fdiv urem srem frem shl lshr " +
      "ashr and or xor icmp fcmp phi call invoke callbr ret br switch " +
      "indirectbr unwind unreachable landingpad resume catchswitch catchpad " +
      "cleanuppad cleanupret catchret alloca load store getelementptr " +
      "inbounds inrange extractelement insertelement shufflevector " +
      "extractvalue insertvalue trunc zext sext fptrunc fpext uitofp sitofp " +
      "fptoui fptosi inttoptr ptrtoint bitcast addrspacecast freeze select " +
      "va_arg atomicrmw cmpxchg fence volatile atomic syncscope align " +
      "alignstack addrspace section alias ifunc asm sideeffect gc " +
      "personality nuw nsw nneg nusw exact nnan ninf nsz arcp fast contract " +
      "afn reassoc musttail tail notail swifterror swiftself inalloca " +
      "preallocated byval byref sret elementtype allocalign allocptr " +
      "allockind allocsize nofree norecurse nosync nounwind willreturn " +
      "memory readonly readnone writeonly argmemonly inaccessiblememonly " +
      "nocallback noundef nonnull dereferenceable range captures " +
      "initializes dead_on_return dead_on_unwind immarg nofpclass " +
      "denormal_fpenv uwtable vscale_range speculatable convergent " +
      "noduplicate strictfp " +
      // pllvm syntax
      "import importC as pub template macro proc_macro meta quote " +
      "static_assert const sizeof alignof offsetof if else type " +
      "fastmath_default";
    const LITERALS = "true false null undef poison zeroinitializer none";
    const TYPES =
      "void half bfloat float double fp128 x86_fp80 ppc_fp128 x86_amx " +
      "x86_mmx ptr label token metadata opaque str list symbol code " +
      "module function global block value attribute integer sized";

    return {
      name: "LLVM IR",
      aliases: ["llvm-ir", "pllvm"],
      keywords: {
        keyword: KEYWORDS,
        literal: LITERALS,
        type: TYPES,
      },
      contains: [
        hljs.COMMENT(/;/, /$/),
        ATTRIBUTE,
        STRING,
        MACRO_CALL,
        SYMBOL,
        VARIABLE,
        META_VALUE,
        MODULE_PATH,
        TEMPLATE_PARAMETER,
        TYPE,
        NUMBER,
        FIELD,
        { className: "punctuation", begin: /,/ },
        { className: "operator", begin: /::|->|==|!=|<=|>=|=/, relevance: 0 },
      ],
    };
  });

  document.querySelectorAll("pre code.language-llvm").forEach(function (block) {
    block.innerHTML = hljs.highlight("llvm", block.textContent).value;
    block.classList.add("hljs");
  });
})();
