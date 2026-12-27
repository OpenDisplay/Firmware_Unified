# CMake toolchain for the OM6626 (Cortex-M4, no FPU used): arm-none-eabi-gcc with newlib-nano.
#
# ARM_GCC_DIR is the directory holding bin/arm-none-eabi-gcc; without it the compiler is taken
# from PATH. The SDK's own Makefile builds with the same compiler family and the flags in
# targets/onmicro-om6626/CMakeLists.txt.
set(CMAKE_SYSTEM_NAME      Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

if(NOT DEFINED ARM_GCC_DIR)
  set(ARM_GCC_DIR "$ENV{ARM_GCC_DIR}")
endif()
if(ARM_GCC_DIR)
  set(_bin "${ARM_GCC_DIR}/bin/")
else()
  find_program(_gcc arm-none-eabi-gcc REQUIRED)
  get_filename_component(_bin "${_gcc}" DIRECTORY)
  set(_bin "${_bin}/")
endif()
if(NOT EXISTS "${_bin}arm-none-eabi-gcc")
  message(FATAL_ERROR "arm-none-eabi-gcc not found: put it on PATH or set ARM_GCC_DIR")
endif()

set(CMAKE_C_COMPILER   "${_bin}arm-none-eabi-gcc")
set(CMAKE_ASM_COMPILER "${_bin}arm-none-eabi-gcc")
set(CMAKE_AR           "${_bin}arm-none-eabi-ar")
set(CMAKE_OBJCOPY      "${_bin}arm-none-eabi-objcopy")
set(CMAKE_SIZE         "${_bin}arm-none-eabi-size")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
