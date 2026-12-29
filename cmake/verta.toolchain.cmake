# The PocketBook Verta (PB635) and other Rockchip readers run a hard-float
# system: their only loader is /lib/ld-linux-armhf.so.3, and a build for the
# B288/B300 readers does not start there at all. Everything else is the SDK's
# own toolchain file, so this one includes it and changes the ABI.
set(verta_triplet "arm-linux-gnueabihf")
set(POCKETBOOK_CROSS_ROOT "/usr/${verta_triplet}" CACHE PATH "Debian crossbuild-essential-armhf install root")

include("${CMAKE_CURRENT_LIST_DIR}/../third_party/pocketbook-sdk-qt6/cmake/pocketbook.toolchain.cmake")

set(POCKETBOOK_TARGET "${verta_triplet}")
set(CMAKE_STRIP "/usr/bin/${verta_triplet}-strip")
set(CMAKE_C_COMPILER_TARGET "${verta_triplet}")
set(CMAKE_CXX_COMPILER_TARGET "${verta_triplet}")
set(POCKETBOOK_TARGET_INCLUDE_DIR "/usr/include/${verta_triplet}")
set(POCKETBOOK_TARGET_LIB_DIR "/usr/lib/${verta_triplet}")
set(POCKETBOOK_QT_INCLUDE_DIR "${POCKETBOOK_TARGET_INCLUDE_DIR}/qt6")

foreach(flags CMAKE_C_FLAGS CMAKE_CXX_FLAGS)
  string(REPLACE "-mfloat-abi=softfp" "-mfloat-abi=hard" ${flags} "${${flags}}")
  set(${flags} "${${flags}}" CACHE STRING "" FORCE)
endforeach()
