// SPDX-License-Identifier: Apache-2.0
// Command-line options for llubi-ext. The parser is generated with
// llvm-tblgen -gen-opt-parser-defs.
include "llvm/Option/OptParser.td"

def help : Flag<["--", "-"], "help">,
           HelpText<"Display this help">;
def help_hidden : Flag<["--", "-"], "help-hidden">,
                  HelpText<"Display all options, including hidden ones">;
def version : Flag<["--", "-"], "version">,
              HelpText<"Display the LLVM version">;

def entry_function : SeparateOrEq<["--", "-"], "entry-function">,
                     MetaVarName<"<function>">,
                     HelpText<"Specify the entry function (default = 'main') "
                              "of the executable">;
def fake_argv0 : SeparateOrEq<["--", "-"], "fake-argv0">,
                 MetaVarName<"<executable>">,
                 HelpText<"Override the 'argv[0]' value passed into the "
                          "executing program">;
def verbose : FlagOrEq<["--", "-"], "verbose">,
              HelpText<"Print results for each instruction executed">;
def max_mem : SeparateOrEq<["--", "-"], "max-mem">,
              MetaVarName<"<N>">,
              HelpText<"Max amount of memory (in bytes) that can be allocated "
                       "by the program, including stack, heap, and global "
                       "variables">;
def max_steps : SeparateOrEq<["--", "-"], "max-steps">,
                MetaVarName<"<N>">,
                HelpText<"Max number of instructions executed. Set to 0 to "
                         "disable the limit">;
def max_stack_depth : SeparateOrEq<["--", "-"], "max-stack-depth">,
                      MetaVarName<"<N>">,
                      HelpText<"Max stack depth (default = 256). Set to 0 to "
                               "disable the limit">;
def vscale : SeparateOrEq<["--", "-"], "vscale">,
             MetaVarName<"<N>">,
             HelpText<"The value of llvm.vscale (default = 4)">;
def seed : SeparateOrEq<["--", "-"], "seed">,
           MetaVarName<"<N>">,
           HelpText<"Random seed for non-deterministic behavior (default = 0)">;
def deterministic : FlagOrEq<["--", "-"], "deterministic">,
                    HelpText<"Disable interpreter-introduced non-determinism">;
def fuse_fmuladd : FlagOrEq<["--", "-"], "fuse-fmuladd">,
                   HelpText<"Fuse llvm.fmuladd.* intrinsic">;
def no_fuse_fmuladd : Flag<["--", "-"], "no-fuse-fmuladd">,
                      Flags<[HelpHidden]>,
                      HelpText<"Do not fuse llvm.fmuladd.* intrinsic">;
def disable_verify : FlagOrEq<["--", "-"], "disable-verify">,
                     HelpText<"Do not run the IR verifier">;
def undef_behavior : SeparateOrEq<["--", "-"], "undef-behavior">,
                     MetaVarName<"<behavior>">,
                     Values<"nondet,zero">,
                     HelpText<"Choose undef value behavior: nondet (each load "
                              "of an uninitialized byte yields a freshly random "
                              "value) or zero (all uses yield zero)">;
def nan_behavior : SeparateOrEq<["--", "-"], "nan-behavior">,
                   MetaVarName<"<behavior>">,
                   Values<"nondet,preferred,quieting,unchanged,target-specific">,
                   HelpText<"Choose NaN propagation behavior: nondet, "
                            "preferred, quieting, unchanged, or target-specific">;
