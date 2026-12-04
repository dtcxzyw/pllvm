// LLVM IR highlighting for mdBook's bundled highlight.js.
(function () {
  if (typeof hljs === "undefined") {
    return;
  }

  hljs.registerLanguage("llvm", function (hljs) {
    const TYPE = {
      className: "type",
      begin: /\bi\d+\b/,
    };
    const VARIABLE = {
      className: "variable",
      variants: [
        { begin: /%[-a-zA-Z$._][\w$.-]*/ },
        { begin: /%\d+/ },
        { begin: /#\d+/ },
      ],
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
    const NUMBER = {
      className: "number",
      variants: [
        { begin: /[su]?0[xX][KMLHR]?[a-fA-F0-9]+/ },
        { begin: /[-+]?\d+(?:[.]\d+)?(?:[eE][-+]?\d+(?:[.]\d+)?)?/ },
      ],
      relevance: 0,
    };
    const KEYWORDS =
      "define declare global constant private internal external linkonce " +
      "linkonce_odr weak weak_odr common available_externally appending " +
      "dllimport dllexport thread_local unnamed_addr local_unnamed_addr " +
      "hidden protected default extern_weak target triple datalayout " +
      "source_filename add fadd sub fsub mul fmul udiv sdiv fdiv urem srem " +
      "frem shl lshr ashr and or xor icmp fcmp phi call invoke callbr ret br " +
      "switch indirectbr unwind unreachable landingpad resume catchswitch " +
      "catchpad cleanuppad cleanupret catchret alloca load store getelementptr " +
      "inbounds inrange extractelement insertelement shufflevector extractvalue " +
      "insertvalue trunc zext sext fptrunc fpext uitofp sitofp fptoui fptosi " +
      "inttoptr ptrtoint bitcast addrspacecast freeze select va_arg atomicrmw " +
      "cmpxchg fence volatile atomic syncscope align alignstack addrspace " +
      "section alias asm sideeffect gc personality nuw nsw nneg nusw exact " +
      "nnan ninf nsz arcp fast contract afn reassoc";
    const LITERALS = "true false null undef poison zeroinitializer none";
    const TYPES =
      "void half bfloat float double fp128 x86_fp80 ppc_fp128 x86_amx " +
      "x86_mmx ptr label token metadata opaque";

    return {
      name: "LLVM IR",
      aliases: ["llvm-ir"],
      keywords: {
        keyword: KEYWORDS,
        literal: LITERALS,
        type: TYPES,
      },
      contains: [
        TYPE,
        hljs.COMMENT(/;/, /$/),
        {
          className: "string",
          begin: /"/,
          end: /"/,
          contains: [{ className: "string", begin: /\\\d\d/ }],
        },
        SYMBOL,
        VARIABLE,
        NUMBER,
        { className: "punctuation", begin: /,/ },
        { className: "operator", begin: /=/, relevance: 0 },
      ],
    };
  });

  document.querySelectorAll("pre code.language-llvm").forEach(function (block) {
    block.innerHTML = hljs.highlight("llvm", block.textContent).value;
    block.classList.add("hljs");
  });
})();
