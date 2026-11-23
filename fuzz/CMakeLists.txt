if(NOT PLLVM_ENABLE_FUZZERS)
  return()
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
