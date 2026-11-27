if(NOT PLLVM_ENABLE_FUZZERS)
  return()
endif()

# libFuzzer is a compiler-rt feature of Clang. The system default compiler is
# often GCC, which rejects -fsanitize=fuzzer, so fail at configure time with an
# actionable message instead of a confusing compiler error. The fuzz preset
# pins clang++.
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
  message(FATAL_ERROR
    "PLLVM_ENABLE_FUZZERS requires Clang; configure with the fuzz preset or pass "
    "-DCMAKE_CXX_COMPILER=clang++ -DCMAKE_C_COMPILER=clang")
endif()

set(FUZZ_SOURCES
  FuzzBuilder.cpp
  FuzzLexer.cpp
  FuzzParser.cpp
  FuzzSema.cpp
  FuzzMacros.cpp
  FuzzTemplates.cpp
  FuzzCImport.cpp
  FuzzCodeGen.cpp)

foreach(source ${FUZZ_SOURCES})
  get_filename_component(name ${source} NAME_WE)
  add_executable(${name} ${source})
  if(name STREQUAL "FuzzSema" OR name STREQUAL "FuzzMacros" OR
     name STREQUAL "FuzzTemplates")
    target_link_libraries(${name} PRIVATE pllvmSema)
  elseif(name STREQUAL "FuzzCImport" OR name STREQUAL "FuzzCodeGen")
    target_link_libraries(${name} PRIVATE pllvmCodeGen)
  elseif(name STREQUAL "FuzzBuilder")
    target_link_libraries(${name} PRIVATE pllvmIR)
  else()
    target_link_libraries(${name} PRIVATE pllvmParse pllvmSyntax pllvmSupport)
  endif()
  target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address)
  target_link_options(${name} PRIVATE -fsanitize=fuzzer,address)
endforeach()
