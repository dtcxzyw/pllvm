# LLVMUBAwareInterpreter is a static archive, but its imported target in a
# shared-LLVM installation also lists the static component archives. Linking
# those next to libLLVM would create a second LLVM registry. The shared LLVM
# target already provides every symbol, so drop the redundant static interface
# in that configuration.
if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVMUBAwareInterpreter)
  set_property(TARGET LLVMUBAwareInterpreter PROPERTY
    INTERFACE_LINK_LIBRARIES "")
endif()

add_library(pllvmUbi STATIC
  Libc.cpp
  Ubi.cpp)
target_include_directories(pllvmUbi PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(pllvmUbi PUBLIC
  LLVMUBAwareInterpreter
  LLVM)
