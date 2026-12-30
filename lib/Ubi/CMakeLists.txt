# LLVMUBAwareInterpreter is a static archive, but its imported target in a
# shared-LLVM installation also lists the static component archives. Linking
# those next to libLLVM would create a second LLVM registry. The shared LLVM
# target already provides every symbol, so drop the redundant static interface
# in that configuration.
if(LLVM_LINK_LLVM_DYLIB AND TARGET LLVMUBAwareInterpreter)
  set_property(TARGET LLVMUBAwareInterpreter PROPERTY
    INTERFACE_LINK_LIBRARIES "")
endif()

add_executable(pllvm-libc-tblgen LibcTblGen.cpp)
target_link_libraries(pllvm-libc-tblgen PRIVATE
  LLVMTableGen
  LLVMSupport)

set(PLLVM_LIBC_PROTOS_INC "${CMAKE_CURRENT_BINARY_DIR}/LibcProtos.inc")
set(PLLVM_LIBC_PROTOS_TYPES_INC
  "${CMAKE_CURRENT_BINARY_DIR}/LibcProtos.types.inc")
add_custom_command(
  OUTPUT "${PLLVM_LIBC_PROTOS_INC}" "${PLLVM_LIBC_PROTOS_TYPES_INC}"
  COMMAND $<TARGET_FILE:pllvm-libc-tblgen>
          "${CMAKE_CURRENT_SOURCE_DIR}/LibcProtos.td"
          -o "${PLLVM_LIBC_PROTOS_INC}"
  DEPENDS pllvm-libc-tblgen "${CMAKE_CURRENT_SOURCE_DIR}/LibcProtos.td"
  COMMENT "Generating libc prototype table"
  VERBATIM)
add_custom_target(pllvmLibcProtosInc
  DEPENDS "${PLLVM_LIBC_PROTOS_INC}" "${PLLVM_LIBC_PROTOS_TYPES_INC}")

add_library(pllvmUbi STATIC
  Libc.cpp
  LibcCtype.cpp
  LibcDirent.cpp
  LibcErr.cpp
  LibcEvent.cpp
  LibcFile.cpp
  LibcGlob.cpp
  LibcGetopt.cpp
  LibcInet.cpp
  LibcIpc.cpp
  LibcLocale.cpp
  LibcMath.cpp
  LibcMemory.cpp
  LibcMisc.cpp
  LibcUser.cpp
  LibcPoll.cpp
  LibcWide.cpp
  LibcPosix.cpp
  LibcRegex.cpp
  LibcResource.cpp
  LibcScanf.cpp
  LibcSignal.cpp
  LibcSocket.cpp
  LibcStat.cpp
  LibcSystem.cpp
  LibcString.cpp
  LibcSyslog.cpp
  LibcTermios.cpp
  LibcThread.cpp
  LibcStdlib.cpp
  LibcStdioVa.cpp
  LibcTime.cpp
  LibcUB.cpp
  LibcUio.cpp
  LibcUnistd.cpp
  Runtime.cpp
  TargetABI.cpp
  Ubi.cpp
  VaList.cpp)
target_include_directories(pllvmUbi PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_include_directories(pllvmUbi PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_dependencies(pllvmUbi pllvmLibcProtosInc)
target_link_libraries(pllvmUbi PUBLIC
  LLVMUBAwareInterpreter
  LLVM
  PRIVATE clangBasic)
