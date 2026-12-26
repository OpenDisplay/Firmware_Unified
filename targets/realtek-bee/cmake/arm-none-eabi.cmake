# CMake toolchain for the Realtek Bee SoCs (Cortex-M0+) with the Arm GNU toolchain.
#
# The toolchain is not vendored. ARM_GNU_DIR points at the directory holding
# bin/arm-none-eabi-gcc; without it the compiler is taken from PATH.
set(CMAKE_SYSTEM_NAME      Generic)
set(CMAKE_SYSTEM_PROCESSOR arm)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)

if(NOT DEFINED ARM_GNU_DIR)
  set(ARM_GNU_DIR "$ENV{ARM_GNU_DIR}")
endif()
if(ARM_GNU_DIR)
  set(_arm_prefix "${ARM_GNU_DIR}/bin/arm-none-eabi-")
  if(NOT EXISTS "${_arm_prefix}gcc")
    message(FATAL_ERROR "arm-none-eabi-gcc not found under ARM_GNU_DIR=${ARM_GNU_DIR}")
  endif()
else()
  find_program(_arm_gcc arm-none-eabi-gcc)
  if(NOT _arm_gcc)
    message(FATAL_ERROR "arm-none-eabi-gcc not on PATH: set ARM_GNU_DIR to the toolchain root")
  endif()
  string(REGEX REPLACE "gcc$" "" _arm_prefix "${_arm_gcc}")
endif()

set(CMAKE_C_COMPILER   "${_arm_prefix}gcc")
set(CMAKE_ASM_COMPILER "${_arm_prefix}gcc")
set(CMAKE_AR           "${_arm_prefix}ar")
set(CMAKE_OBJCOPY      "${_arm_prefix}objcopy")
set(CMAKE_SIZE         "${_arm_prefix}size")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
