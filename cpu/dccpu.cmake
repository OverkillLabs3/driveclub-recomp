# libdccpu.so: guest_cpu.h on FEXCore, linked statically against FEX's libraries.
set(DCCPU_DIR "${CMAKE_CURRENT_LIST_DIR}")
add_library(dccpu SHARED "${DCCPU_DIR}/guest_cpu_fex.cpp" "${DCCPU_DIR}/host_call_arm64.S")
target_include_directories(dccpu PRIVATE "${DCCPU_DIR}/../src" "${CMAKE_SOURCE_DIR}/Source" "${CMAKE_BINARY_DIR}/generated")
target_link_libraries(dccpu PRIVATE FEXCore Common JemallocLibs fmt::fmt)
target_compile_options(dccpu PRIVATE ${FEX_TUNE_COMPILE_FLAGS})
set_target_properties(dccpu PROPERTIES
  LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}"
  C_VISIBILITY_PRESET hidden
  CXX_VISIBILITY_PRESET hidden
  VISIBILITY_INLINES_HIDDEN TRUE)
