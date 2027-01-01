// SPDX-License-Identifier: Apache-2.0
// pllvm command-line options. The parser is generated with
// llvm-tblgen -gen-opt-parser-defs; see docs/contributing/options.md.
include "llvm/Option/OptParser.td"

def help : Flag<["-", "--"], "help">, HelpText<"Display this help">;
def help_hidden : Flag<["--"], "help-hidden">,
                  HelpText<"Display all options, including hidden ones">;
def version : Flag<["--"], "version">, HelpText<"Display the compiler version">;
def color : JoinedOrSeparate<["--"], "color">,
            MetaVarName<"<mode>">,
            HelpText<"Control colored diagnostics: auto, always, or never">;
def error_format : JoinedOrSeparate<["--"], "error-format">,
                   MetaVarName<"<format>">,
                   HelpText<"Diagnostic output format: human or json">;
def Wextra : Flag<["-"], "Wextra">,
             HelpText<"Enable extra warnings">;
def Wno_extra : Flag<["-"], "Wno-extra">,
                HelpText<"Disable extra warnings">;

def compile : Flag<["--"], "compile">, HelpText<"Compile source files">;
def demangle : Flag<["--"], "demangle">, HelpText<"Demangle a pllvm symbol">;
def iface : Separate<["--"], "iface">,
            MetaVarName<"<command>">,
            HelpText<"Inspect module interfaces (dump)">;
def pgo : Separate<["--"], "pgo">,
          MetaVarName<"<command>">,
          HelpText<"PGO commands: merge, show">;

def o : JoinedOrSeparate<["-", "--"], "o">,
        MetaVarName<"<file>">,
        HelpText<"Write output to <file>">;
def target : JoinedOrSeparate<["--", "-"], "target">,
             MetaVarName<"<triple>">,
             HelpText<"Build target triple">;
def target_cpu : Separate<["--"], "target-cpu">,
                 MetaVarName<"<cpu>">,
                 HelpText<"Target CPU for the module">;
def target_features : Separate<["--"], "target-features">,
                      MetaVarName<"<features>">,
                      HelpText<"Comma-separated target feature deltas">;
def tune_cpu : Separate<["--"], "tune-cpu">,
               MetaVarName<"<cpu>">,
               HelpText<"Target CPU used for tuning">;
def cfg : Separate<["--"], "cfg">,
          MetaVarName<"<name[=value]>">,
          HelpText<"Set a configuration predicate">;
def module_path : Separate<["--"], "module-path">,
                  MetaVarName<"<path>">,
                  HelpText<"Compile the source as this module path">;
def dialect : Separate<["--"], "dialect">,
              MetaVarName<"<major>">,
              HelpText<"Require the linked LLVM dialect major version">;
def sanitize : Separate<["--"], "sanitize">,
               MetaVarName<"<kind>">,
               HelpText<"Enable a sanitizer when compiling and linking">;
def freestanding : Flag<["--"], "freestanding">,
                   HelpText<"Link without the hosted C runtime">;
def package : Separate<["--"], "package">,
              MetaVarName<"<name=dir>">,
              HelpText<"Map a package name to an interface or source root">;
def module_root : Separate<["--"], "module-root">,
                  MetaVarName<"<name=dir>">,
                  HelpText<"Derive hierarchical module names below a source "
                           "or interface root">;
def I : JoinedOrSeparate<["-"], "I">,
        MetaVarName<"<dir>">,
        HelpText<"Add a module and header search path">;
def isystem : JoinedOrSeparate<["-"], "isystem">,
              MetaVarName<"<dir>">,
              HelpText<"Add a system header search path">;
def D : JoinedOrSeparate<["-"], "D">,
        MetaVarName<"<name[=value]>">,
        HelpText<"Define a C preprocessor macro for importC">;
def std : JoinedOrSeparate<["-", "--"], "std">,
          MetaVarName<"<standard>">,
          HelpText<"C standard used by importC">;
def l : JoinedOrSeparate<["-"], "l">,
        MetaVarName<"<library>">,
        HelpText<"Link against a library">;
def L : JoinedOrSeparate<["-"], "L">,
        MetaVarName<"<dir>">,
        HelpText<"Add a library search path">;
def link_object : Separate<["--"], "link-object">,
                  MetaVarName<"<file>">,
                  HelpText<"Include an object file when linking">;
def link_arg : Separate<["--"], "link-arg">,
               MetaVarName<"<arg>">,
               HelpText<"Pass an argument to the linker driver">;
def shared : Flag<["--"], "shared">,
             HelpText<"Link a shared library instead of an executable">;
def static_lib : Flag<["--"], "static-lib">,
                 HelpText<"Write a static library archive instead of linking">;
def subsystem : Separate<["--"], "subsystem">,
                MetaVarName<"<name>">,
                HelpText<"Windows subsystem for executables: console or "
                         "windows">;
def deployment_target : Separate<["--"], "deployment-target">,
                        MetaVarName<"<version>">,
                        HelpText<"Minimum macOS deployment target">;
def rpath : Separate<["--"], "rpath">,
            MetaVarName<"<path>">,
            HelpText<"Add an rpath to the linked binary">;

def emit_llvm : Flag<["--"], "emit-llvm">,
                HelpText<"Emit LLVM bitcode instead of an object">;
def emit_llvm_text : Flag<["--"], "emit-llvm-text">,
                     HelpText<"Emit LLVM IR text instead of an object">;
def emit_ir_on_error : Separate<["--"], "emit-ir-on-error">,
                       MetaVarName<"<file>">,
                       HelpText<"Write the unverified module to this file "
                                "when verification fails">;
def keep_ir : Flag<["--"], "keep-ir">,
              HelpText<"Write the unverified module next to the output when "
                       "verification fails">;
def dump_parse_tree : Flag<["--"], "dump-parse-tree">,
                      HelpText<"Dump the postorder parse tree and exit">;
def dump_semir : Flag<["--"], "dump-semir">, HelpText<"Dump SemIR and exit">;
def emit_asm : Flag<["--"], "emit-asm">,
               HelpText<"Emit target assembly instead of an object">;
def emit_obj : Flag<["--"], "emit-obj">,
               HelpText<"Emit a native object file (default)">;
def check : Flag<["--"], "check">,
            HelpText<"Check sources without generating code">;
def ubi : Flag<["--"], "ubi">, Flags<[HelpHidden]>,
          HelpText<"Link LLVM IR modules and execute them with the UB-aware interpreter">;
def ubi_max_mem : Separate<["--"], "ubi-max-mem">, Flags<[HelpHidden]>,
                  MetaVarName<"<bytes>">,
                  HelpText<"Memory limit for --ubi">;
def ubi_max_steps : Separate<["--"], "ubi-max-steps">, Flags<[HelpHidden]>,
                    MetaVarName<"<count>">,
                    HelpText<"Instruction limit for --ubi; 0 disables it">;
def ubi_max_stack_depth : Separate<["--"], "ubi-max-stack-depth">,
                          Flags<[HelpHidden]>, MetaVarName<"<depth>">,
                          HelpText<"Call-stack depth limit for --ubi; 0 disables it">;
def ubi_deterministic : Flag<["--"], "ubi-deterministic">, Flags<[HelpHidden]>,
                        HelpText<"Use a deterministic virtual clock for --ubi">;
def ubi_seed : Separate<["--"], "ubi-seed">, Flags<[HelpHidden]>,
               MetaVarName<"<seed>">,
               HelpText<"Seed for non-deterministic interpreter choices">;
def ubi_argv0 : Separate<["--"], "ubi-argv0">, Flags<[HelpHidden]>,
                MetaVarName<"<name>">,
                HelpText<"argv[0] for --ubi (default: first input path)">;
def ubi_entry : Separate<["--"], "ubi-entry">, Flags<[HelpHidden]>,
                MetaVarName<"<name>">,
                HelpText<"Entry function for --ubi (default: main)">;
def test : Flag<["--"], "test">,
           HelpText<"Build with configuration predicate `test` and emit the "
                    "test registry">;
def emit_header : Separate<["--"], "emit-header">,
                  MetaVarName<"<file>">,
                  HelpText<"Write generated C API headers">;
def no_emit_header : Flag<["--"], "no-emit-header">,
                     HelpText<"Do not emit C API headers next to objects">;
def emit_header_dir
    : Separate<["--"], "emit-header-dir">,
      MetaVarName<"<dir>">,
      HelpText<"Write generated C API headers into a directory">;
def emit_interface : Separate<["--"], "emit-interface">,
                     MetaVarName<"<file>">,
                     HelpText<"Write a versioned .plli module interface">;
def cache_dir : Separate<["--"], "cache-dir">,
                MetaVarName<"<dir>">,
                HelpText<"Use a directory for module interface/object caches">;
def S : Flag<["-"], "S">, HelpText<"Emit target assembly">;
def c : Flag<["-"], "c">, HelpText<"Emit an object file">;

def O : Joined<["-"], "O">,
        MetaVarName<"<level>">,
        HelpText<"Optimization level (0, 1, 2, 3, s, z)">;
def opt_level : Separate<["--"], "opt-level">,
                MetaVarName<"<level>">,
                HelpText<"Optimization level">;
def lto : Separate<["-", "--"], "lto">,
          MetaVarName<"<mode>">,
          HelpText<"Link-time optimization mode">;
def strip : Separate<["--"], "strip">,
            MetaVarName<"<mode>">,
            HelpText<"Strip debug information or symbols">;
def codegen_units : Separate<["--"], "codegen-units">,
                    MetaVarName<"<count>">,
                    HelpText<"Maximum number of codegen units">;

def g : Flag<["-"], "g">, HelpText<"Generate debug information">;
def gline_tables_only : Flag<["-"], "gline-tables-only">,
                        HelpText<"Generate line tables only">;
def gmlt : Flag<["-"], "gmlt">,
           HelpText<"Generate line tables only (clang-compatible alias)">;
def gdwarf_4 : Flag<["-"], "gdwarf-4">, HelpText<"Emit DWARF version 4">;
def gdwarf_5 : Flag<["-"], "gdwarf-5">, HelpText<"Emit DWARF version 5">;
def gsplit_dwarf : Flag<["-"], "gsplit-dwarf">,
                   HelpText<"Emit split DWARF debug information">;
def gpubnames : Flag<["-"], "gpubnames">,
                HelpText<"Emit a DWARF public names table">;
def gz : JoinedOrSeparate<["-"], "gz">,
         MetaVarName<"[zlib|zstd|none]">,
         HelpText<"Compress debug sections">;
def gcodeview : Flag<["-"], "gcodeview">,
                HelpText<"Emit CodeView debug information">;
def fdebug_compilation_dir : JoinedOrSeparate<["-"], "fdebug-compilation-dir">,
                             MetaVarName<"<dir>">,
                             HelpText<"Compilation directory in debug info">;
def ffile_prefix_map : Joined<["-"], "ffile-prefix-map=">,
                       MetaVarName<"<from=to>">,
                       HelpText<"Remap source file paths in debug info">;
def fdebug_prefix_map : Joined<["-"], "fdebug-prefix-map=">,
                        MetaVarName<"<from=to>">,
                        HelpText<"Remap source paths in debug info">;
def dwarf_version : Separate<["--"], "dwarf-version">,
                    MetaVarName<"<version>">,
                    HelpText<"DWARF version for debug info">;
def split_dwarf : Flag<["--"], "split-dwarf">,
                  HelpText<"Emit split DWARF debug info">;
def split_dwarf_kind : Separate<["--"], "split-dwarf-kind">,
                       MetaVarName<"<kind>">,
                       HelpText<"Split debug info kind: packed or unpacked">;
def path_remap
    : Separate<["--"], "path-remap">,
      MetaVarName<"<from=to>">,
      HelpText<"Remap source path prefixes in diagnostics and debug info">;

def default_nounwind : Flag<["--"], "default-nounwind">,
                       HelpText<"Add nounwind to eligible functions and calls">;
def default_noundef : Flag<["--"], "default-noundef">,
                      HelpText<"Add noundef to parameters and returns">;
def default_fast_math : JoinedOrSeparate<["--"], "default-fast-math">,
                        MetaVarName<"<flags>">,
                        HelpText<"Default fast-math flags">;
def template_depth : Separate<["--"], "template-depth">,
                     MetaVarName<"<count>">,
                     HelpText<"Maximum template instantiation depth">;

def c_include : Separate<["--"], "c-include">,
                MetaVarName<"<dir>">,
                HelpText<"Add a directory to the C header search path">;
def c_define : Separate<["--"], "c-define">,
               MetaVarName<"<name[=value]>">,
               HelpText<"Define a preprocessor macro for C header import">;

def pgo_generate : Flag<["--"], "pgo-generate">,
                   HelpText<"Instrument for profile-guided optimization">;
def pgo_use : JoinedOrSeparate<["--"], "pgo-use">,
              MetaVarName<"<profile>">,
              HelpText<"Use a profile for profile-guided optimization">;
def pgo_sample : JoinedOrSeparate<["--"], "pgo-sample">,
                 MetaVarName<"<profile>">,
                 HelpText<"Use a sample profile">;
def pgo_context_sensitive : Flag<["--"], "pgo-context-sensitive">,
                            HelpText<"Enable context-sensitive PGO">;
def pgo_kind : JoinedOrSeparate<["--"], "pgo-kind">,
               MetaVarName<"<kind>">,
               HelpText<"PGO kind: ir, cs, or sample">;
def pgo_sample_use : JoinedOrSeparate<["--"], "pgo-sample-use">,
                     MetaVarName<"<profile>">,
                     HelpText<"Use a sample profile (alias for --pgo-sample)">;
def pgo_cs
    : Flag<["--"], "pgo-cs">,
      HelpText<
          "Enable context-sensitive PGO (alias for --pgo-context-sensitive)">;

def R : Joined<["-"], "R">,
        MetaVarName<"<remark>">,
        HelpText<"Enable the specified remark">;
def Rpass : Joined<["-"], "Rpass=">,
            MetaVarName<"<value>">,
            HelpText<"Report transformations performed by optimization passes "
                     "whose name matches the given POSIX regular expression">;
def Rpass_missed : Joined<["-"], "Rpass-missed=">,
                   MetaVarName<"<value>">,
                   HelpText<"Report missed transformations by optimization "
                            "passes whose name matches the given POSIX regular "
                            "expression">;
def Rpass_analysis : Joined<["-"], "Rpass-analysis=">,
                     MetaVarName<"<value>">,
                     HelpText<"Report transformation analysis from "
                              "optimization passes whose name matches the "
                              "given POSIX regular expression">;
def fsave_optimization_record : Flag<["-"], "fsave-optimization-record">,
                                HelpText<"Generate a YAML optimization "
                                         "record file">;
def fsave_optimization_record_EQ : Joined<["-"], "fsave-optimization-record=">,
                                   MetaVarName<"<format>">,
                                   HelpText<"Generate an optimization record "
                                            "file in the given format">;
def foptimization_record_file : Joined<["-"], "foptimization-record-file=">,
                                MetaVarName<"<file>">,
                                HelpText<"Specify the output name of the file "
                                         "containing the optimization remarks. "
                                         "Implies -fsave-optimization-record">;
def foptimization_record_passes : Joined<["-"], "foptimization-record-passes=">,
                                  MetaVarName<"<regex>">,
                                  HelpText<"Only include passes which match a "
                                           "specified regular expression in "
                                           "the generated optimization "
                                           "record">;
def fdiagnostics_show_hotness : Flag<["-"], "fdiagnostics-show-hotness">,
                                HelpText<"Enable profile hotness information "
                                         "in diagnostic messages">;
def fno_diagnostics_show_hotness : Flag<["-"], "fno-diagnostics-show-hotness">,
                                  HelpText<"Disable profile hotness "
                                           "information in diagnostic "
                                           "messages">;
def fno_save_optimization_record : Flag<["-"], "fno-save-optimization-record">,
                                   HelpText<"Do not generate an optimization "
                                            "record file">;

def v : Flag<["-"], "v">, HelpText<"Print the commands being run">;
