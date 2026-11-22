if(NOT PLLVM_ENABLE_FUZZERS)
  return()
endif()

set(FUZZ_SOURCES
  FuzzLexer.cpp
  FuzzParser.cpp)

foreach(source ${FUZZ_SOURCES})
  get_filename_component(name ${source} NAME_WE)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE pllvmParse pllvmSyntax pllvmSupport)
  target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address)
  target_link_options(${name} PRIVATE -fsanitize=fuzzer,address)
endforeach()
