"""Tests for the libFuzzer upstream-failure classifier."""

from __future__ import annotations

import sys

from tools import run_fuzz

SCRIPT = "import sys\nprint('''{output}''')\nsys.exit(70)\n"


def command(output: str) -> list[str]:
    return [sys.executable, "-c", SCRIPT.format(output=output)]


def test_stack_symbols_stop_before_the_source_path() -> None:
    output = """\
    #0 0x555555a3324d in pllvm::Sema::Impl::run() /pllvm/lib/Sema/Sema.cpp:437:32
    #1 0x7ffff3904bb1 in llvm::ValueHandleBase::AddToUseList() (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x4fa3bb1)
    #2 0x555555906019 in fuzzer::Fuzzer::ExecuteCallback(unsigned char const*, unsigned long) (/pllvm/build/fuzz/bin/FuzzSema+0x3b2019)
"""

    assert run_fuzz.stack_symbols(output) == [
        "pllvm::Sema::Impl::run()",
        "llvm::ValueHandleBase::AddToUseList()",
        "fuzzer::Fuzzer::ExecuteCallback(unsigned char const*, unsigned long)",
    ]


def test_upstream_fault_is_ignored() -> None:
    output = """\
==1==ERROR: AddressSanitizer: SEGV on unknown address 0x00000000028f
    #0 0x7ffff3904bb1 in llvm::ValueHandleBase::AddToUseList() (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x4fa3bb1)
    #1 0x7ffff4324331 in llvm::BitcodeModule::getModuleImpl(llvm::LLVMContext&, bool, bool, bool, llvm::ParserCallbacks) (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x59c3331)
    #2 0x5555558aefb9 in fuzzer::Fuzzer::ExecuteCallback(unsigned char const*, unsigned long) (/pllvm/build/fuzz/bin/FuzzCodeGen+0x35afb9)
SUMMARY: AddressSanitizer: SEGV (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x4fa3bb1) in llvm::ValueHandleBase::AddToUseList()
"""

    assert run_fuzz.run(command(output), "FuzzCodeGen") == 0


def test_project_fault_is_fatal_even_when_llvm_follows() -> None:
    output = """\
==1==ERROR: AddressSanitizer: SEGV on unknown address 0x0000000001f1
    #0 0x555555a3324d in pllvm::Sema::Impl::run() /pllvm/lib/Sema/Sema.cpp:437:32
    #1 0x7ffff3904bb1 in llvm::ValueHandleBase::AddToUseList() (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x4fa3bb1)
"""

    assert run_fuzz.run(command(output), "FuzzSema") == 70


def test_timeout_inside_upstream_code_is_ignored() -> None:
    output = """\
==1== ERROR: libFuzzer: timeout after 3 seconds
    #0 0x5555556840e5 in __sanitizer_print_stack_trace (/pllvm/build/fuzz/bin/FuzzCImport+0x1300e5)
    #1 0x5555555bdf8c in fuzzer::PrintStackTrace() (/pllvm/build/fuzz/bin/FuzzCImport+0x69f8c)
    #2 0x5555555a3b87 in fuzzer::Fuzzer::AlarmCallback() (/pllvm/build/fuzz/bin/FuzzCImport+0x4fb87)
    #3 0x7ffff79cbcaf  (/usr/lib/x86_64-linux-gnu/libc.so.6+0x45caf)
    #4 0x7ffff4347549 in clang::Parser::TryAnnotateTypeOrScopeTokenAfterScopeSpec() (/usr/lib/llvm-24/lib/libclang-cpp.so.24.0+0x59e6549)
    #5 0x5555556bf1a4 in LLVMFuzzerTestOneInput /pllvm/fuzz/FuzzCImport.cpp:45:12
SUMMARY: libFuzzer: timeout
"""

    assert run_fuzz.run(command(output), "FuzzCImport") == 0


def test_timeout_in_project_code_is_fatal() -> None:
    output = """\
==1== ERROR: libFuzzer: timeout after 3 seconds
    #0 0x5555556840e5 in __sanitizer_print_stack_trace (/pllvm/build/fuzz/bin/FuzzSema+0x1300e5)
    #1 0x5555555bdf8c in fuzzer::PrintStackTrace() (/pllvm/build/fuzz/bin/FuzzSema+0x69f8c)
    #2 0x5555555a3b87 in fuzzer::Fuzzer::AlarmCallback() (/pllvm/build/fuzz/bin/FuzzSema+0x4fb87)
    #3 0x5555556bf1a4 in pllvm::Sema::Impl::run() /pllvm/lib/Sema/Sema.cpp:437:32
    #4 0x5555556bf1a4 in LLVMFuzzerTestOneInput /pllvm/fuzz/FuzzSema.cpp:34:12
SUMMARY: libFuzzer: timeout
"""

    assert run_fuzz.run(command(output), "FuzzSema") == 70


def test_timeout_in_the_fuzz_entry_point_is_fatal() -> None:
    output = """\
==1== ERROR: libFuzzer: timeout after 3 seconds
    #0 0x5555556840e5 in __sanitizer_print_stack_trace (/pllvm/build/fuzz/bin/FuzzSema+0x1300e5)
    #1 0x5555555bdf8c in fuzzer::PrintStackTrace() (/pllvm/build/fuzz/bin/FuzzSema+0x69f8c)
    #2 0x5555555a3b87 in fuzzer::Fuzzer::AlarmCallback() (/pllvm/build/fuzz/bin/FuzzSema+0x4fb87)
    #3 0x5555556bf1a4 in LLVMFuzzerTestOneInput /pllvm/fuzz/FuzzSema.cpp:34:12
    #4 0x5555555a5469 in fuzzer::Fuzzer::ExecuteCallback(unsigned char const*, unsigned long) (/pllvm/build/fuzz/bin/FuzzSema+0x51469)
SUMMARY: libFuzzer: timeout
"""

    assert run_fuzz.run(command(output), "FuzzSema") == 70


def test_leak_through_the_allocator_is_ignored() -> None:
    output = """\
Direct leak of 24 byte(s) in 1 object(s) allocated from:
    #0 0x5555556f7b62 in operator new(unsigned long) (/pllvm/build/fuzz/bin/FuzzCodeGen+0x1f7b62)
    #1 0x7ffff4347549 in llvm::BitcodeReaderValueList::assignValue(llvm::Value*, unsigned int) (/usr/lib/llvm-24/lib/libLLVM.so.24.0+0x59e6549)
    #2 0x5555558aefb9 in LLVMFuzzerTestOneInput /pllvm/fuzz/FuzzCodeGen.cpp:24:17
SUMMARY: LeakSanitizer: 24 byte(s) leaked in 1 allocation(s).
"""

    assert run_fuzz.run(command(output), "FuzzCodeGen") == 0


def test_failure_without_a_stack_is_fatal() -> None:
    assert run_fuzz.run(command("fatal: no stack here"), "FuzzSema") == 70


def test_negative_exit_status_is_reported_like_a_shell() -> None:
    assert (
        run_fuzz.run(
            [
                sys.executable,
                "-c",
                "import os, signal; os.kill(os.getpid(), signal.SIGSEGV)",
            ],
            "FuzzSema",
        )
        == 139
    )
