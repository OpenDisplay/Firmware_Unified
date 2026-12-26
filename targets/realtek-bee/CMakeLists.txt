# Realtek Bee BLE SoCs: the RTL8752H (Bee3Plus, Cortex-M0+, 512 KB XIP flash) on Solum e-paper
# tags. Built by ./build.sh, which sets REALTEK_SDK_DIR and the Arm GNU toolchain.
#
# The Realtek RTL8752H SDK is referenced by path and never vendored: REALTEK_SDK_DIR is the SDK
# root (the directory holding inc/, lib/ and src/). Its sample application next to it supplies
# config/mem_config.h, config/otp_config.h and gcc/app.ld, which the build copies. The board, flash
# map and application headers the SDK includes by name (board.h, flash_map.h, app_flags.h) are this
# target's own, in config/.
#
# The image is the application bank only: it links at BANK0_APP_ADDR (0x836000) against the
# ROM, the closed system image at 0x801000 and the upper stack at 0x812000, and the raw objcopy
# binary is what is written to flash.
cmake_minimum_required(VERSION 3.16)

set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/cmake/arm-none-eabi.cmake" CACHE FILEPATH "")
project(opendisplay_rtk C ASM)

if(NOT DEFINED REALTEK_SDK_DIR)
  set(REALTEK_SDK_DIR "$ENV{REALTEK_SDK_DIR}")
endif()
if(NOT EXISTS "${REALTEK_SDK_DIR}/lib/librtl8752h_sdk.a")
  message(FATAL_ERROR "REALTEK_SDK_DIR must point at the RTL8752H SDK root (holding lib/librtl8752h_sdk.a)")
endif()
set(SDK "${REALTEK_SDK_DIR}")
get_filename_component(SDK_APP "${SDK}/.." REALPATH)
foreach(_f config/mem_config.h config/otp_config.h gcc/app.ld)
  if(NOT EXISTS "${SDK_APP}/${_f}")
    message(FATAL_ERROR "${SDK_APP}/${_f} not found: REALTEK_SDK_DIR must sit in its sample application (README.md)")
  endif()
endforeach()
# Copied, not included in place: mem_config.h includes "flash_map.h", which must be config/'s.
set(SDK_CONFIG "${CMAKE_BINARY_DIR}/sdk_config")
configure_file("${SDK_APP}/config/mem_config.h" "${SDK_CONFIG}/mem_config.h" COPYONLY)
configure_file("${SDK_APP}/config/otp_config.h" "${SDK_CONFIG}/otp_config.h" COPYONLY)

set(OD_SHARED_DIR "${CMAKE_CURRENT_LIST_DIR}/../../shared")
include("${OD_SHARED_DIR}/sources.cmake")

# ---- firmware version: one string, tools/release/version.sh decides it ----
if(NOT DEFINED OD_FW_VERSION OR "${OD_FW_VERSION}" STREQUAL "")
  file(STRINGS "${OD_SHARED_DIR}/core/od_fw_version.h" _ver REGEX "OD_FW_VERSION_DEFAULT")
  string(REGEX MATCH "\"([0-9]+\\.[0-9]+\\.[0-9]+)\"" _m "${_ver}")
  set(OD_FW_VERSION "${CMAKE_MATCH_1}")
endif()
if(NOT OD_FW_VERSION MATCHES "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$")
  message(FATAL_ERROR "OD_FW_VERSION '${OD_FW_VERSION}' is not X.Y.Z")
endif()
set(OD_FW_MAJOR ${CMAKE_MATCH_1})
set(OD_FW_MINOR ${CMAKE_MATCH_2})
set(OD_FW_PATCH ${CMAKE_MATCH_3})
if(NOT DEFINED OD_BUILD_ID)
  set(OD_BUILD_ID "rtk-dev")
endif()

# Bring-up aids, on while the target is provisional. UART_DOWNLOAD: the line "ODDL\n" on the
# debug UART restarts the chip into the ROM's UART download mode, so it can be flashed without
# the DL pin; anyone with the UART can do that, which a release would not allow. BLE_TRACE: one
# UART line per frame in and out.
option(OD_RTK_UART_DOWNLOAD "restart into UART download mode on ODDL over the debug UART" ON)
option(OD_RTK_BLE_TRACE "log every OpenDisplay frame on the debug UART" ON)
# Deep low-power sleep between radio events while the tag is idle (src/od_rtk_power.c).
option(OD_RTK_DLPS "DLPS while idle" ON)

# ---- the shared profile for this target ----
# Kept here, not in shared/profiles.cmake, while the target is provisional. The application
# globals are 16 KB (mem_config.h APP_GLOBAL_SIZE) next to a 52 KB heap the BLE stack and
# the OS share, so the rings are smaller than telink's: PIPE window 2 keeps the reorder ring at
# 3 x 241 B.
set(OD_PROFILE_REALTEK
    OD_CONFIG_MAX_SIZE=4096u
    OD_CAP_PIPE=1
    OD_PIPE_MAX_W=2u
    OD_TXQ_SLOTS=4u
    OD_RXQ_SLOTS=4u
    OD_CAP_PARTIAL=0
    OD_CAP_RXQ=0
    OD_CAP_DUAL_CS=0
    OD_CAP_LOG=0
    OD_CAP_NFC=0
    OD_STORE_SD_EXCLUDED=1
    OD_CAP_IMGSTORE=0
    OD_CAP_ACTION=0
    OD_CAP_DRIVE_WRITE=0
    OD_CAP_SPI_RAW=0
    OD_CAP_SPI_RAW_GPIO=0
    OD_CAP_READ_IDENT=1
    OD_CONFIG_WITH_TOUCH=0
    OD_CONFIG_WITH_BUZZER=0
    OD_CONFIG_WITH_WIFI=0
    OD_CONFIG_WITH_NFC=0
    OD_CONFIG_WITH_FINDMY=0
    OD_CONFIG_WITH_DATA_EXTENDED=0
    OD_EPD_WITH_ASYNC=1
    OD_EPD_WITH_PIN_CHECK=OD_CAP_BLE_CLAIM_V2
    OD_CLAIM_TARGET_PANEL=1
    # Rail 20 ms, lines 30 ms, reset 22 + 10 + 15 ms (src/od_rtk_display.c asserts the sum).
    OD_CLAIM_SETTLE_MS=97u
    OD_EPD_WITH_WINDOW=0
    OD_EPD_LUT_CACHE=0
    # The scale-2 and -3 boot logos are chosen only under 30 % of a 500+ px logical width; this
    # glass is 224 x 480, so only scale 1 can ever be drawn.
    OD_BOOT_LOGO_SIZES=1)

# CMD_READ_IDENT fw_target. 0x08 is PROVISIONAL (0x07 is onmicro-om6626's): opendisplay-protocol
# allocates the OD_IDENT_TARGET_* list, so it is defined here, not in the synced header.
set(OD_IDENT_TARGET_REALTEK 0x08)

# ---- Realtek SDK: the sources an RTL8752H peripheral application compiles ----
set(SDK_SOURCES
    "${SDK}/src/mcu/rtl876x/system_rtl876x.c"
    "${SDK}/src/mcu/rtl876x/overlay_mgr.c"
    "${SDK}/src/mcu/peripheral/rtl876x_io_dlps.c"
    "${SDK}/src/mcu/peripheral/rtl876x_nvic.c"
    "${SDK}/src/mcu/peripheral/rtl876x_pinmux.c"
    "${SDK}/src/mcu/peripheral/rtl876x_gpio.c"
    "${SDK}/src/mcu/peripheral/rtl876x_rcc.c"
    "${SDK}/src/mcu/peripheral/rtl876x_uart.c"
    "${SDK}/src/mcu/peripheral/rtl876x_adc.c"
    "${SDK}/src/mcu/rtl876x/arm/startup_rtl876x_gcc.s")
set_source_files_properties("${SDK}/src/mcu/rtl876x/arm/startup_rtl876x_gcc.s"
    PROPERTIES COMPILE_OPTIONS "-x;assembler-with-cpp")

set(SDK_INCLUDES
    "${CMAKE_CURRENT_LIST_DIR}/config" "${SDK_CONFIG}"
    "${SDK}/inc/bluetooth" "${SDK}/inc/app" "${SDK}/inc/bluetooth/gap"
    "${SDK}/inc/bluetooth/gap/gap_lib" "${SDK}/inc/bluetooth/profile"
    "${SDK}/inc/bluetooth/profile/server" "${SDK}/inc/os" "${SDK}/inc/peripheral"
    "${SDK}/inc/platform")
set(SDK_DEFS SUPPORT_ALONE_UPPERSTACK_IMG)
set(SDK_FORCE_INCLUDE -include "${CMAKE_CURRENT_LIST_DIR}/config/app_flags.h")
set(RTK_CPU -mcpu=cortex-m0plus -mthumb -mfloat-abi=soft)
set(RTK_CFLAGS ${RTK_CPU} -specs=nano.specs -ffunction-sections -fdata-sections)
set(SDK_LIBS
    "${SDK}/lib/libROM.a" "${SDK}/lib/adc.a" "${SDK}/lib/libgap_utils.a"
    "${SDK}/lib/liblowerstack.a" "${SDK}/lib/librtl8752h_sdk.a")

add_library(rtk_sdk OBJECT ${SDK_SOURCES})
target_compile_definitions(rtk_sdk PRIVATE ${SDK_DEFS})
target_include_directories(rtk_sdk PRIVATE ${SDK_INCLUDES})
# -O1 -std=c99 are the flags the SDK's own sample projects build these files with.
target_compile_options(rtk_sdk PRIVATE ${RTK_CFLAGS} -O1 -std=c99 ${SDK_FORCE_INCLUDE} -w)

# ---- OpenDisplay: shared tiers + this target ----
# R13 BLE claiming, as on telink: P-256 from p256-m (src/od_rtk_spake2.c), so the shared soft
# curve is left out. Recovery for installed owners stays enabled even when enrollment is off.
set(OD_CAP_BLE_CLAIM_V2 ON CACHE BOOL "Enable R13 BLE claiming")
list(REMOVE_ITEM OD_BLE_CLAIM_RUNTIME_SOURCES ${OD_CLAIM_SOFT_CURVE_SOURCES})
if(NOT OD_CAP_BLE_CLAIM_V2)
  list(REMOVE_ITEM OD_BLE_CLAIM_RUNTIME_SOURCES ${OD_CLAIM_CRYPTO_SOURCES})
  # SHA-256 and HMAC stay: the random generator and the updater use them.
  list(APPEND OD_BLE_CLAIM_RUNTIME_SOURCES ${OD_BEARSSL_HASH_SOURCES})
endif()
set(OD_RTK_SHARED_SOURCES
    ${OD_BLE_CLAIM_RUNTIME_SOURCES}
    ${OD_SHARED_SOURCES_PURE}
    ${OD_SHARED_SOURCES_HAL_NVS}
    ${OD_SHARED_SOURCES_HAL_CRYPTO}
    ${OD_SHARED_SOURCES_HAL_RADIO}
    ${OD_SHARED_SOURCES_APP_SESSION}
    ${OD_SHARED_SOURCES_APP_INFLATE}
    ${OD_SHARED_SOURCES_APP_XFER}
    ${OD_SHARED_SOURCES_APP_NFC}
    ${OD_SHARED_SOURCES_APP_IDENT}
    ${OD_SHARED_SOURCES_APP_EPD}
    ${OD_SHARED_SOURCES_APP_DRIVE}
    ${OD_SHARED_SOURCES_APP_BOOT}
    ${OD_SHARED_SOURCES_APP_DISPLAY}
    ${OD_SHARED_SOURCES_APP_SPI_RAW}
    ${OD_SHARED_SOURCES_APP_LED}
    ${OD_SHARED_SOURCES_HAL_LOG})

set(OD_RTK_TARGET_SOURCES
    src/main.c
    src/od_rtk_log.c
    src/od_rtk_ble.c
    src/od_rtk_cmd.c
    src/od_rtk_seams.c
    src/od_rtk_display.c
    src/od_rtk_hal.c
    src/od_rtk_store.c
    src/od_rtk_flash.c
    src/od_rtk_ota.c
    src/od_rtk_install.c
    src/od_rtk_led.c
    src/od_rtk_power.c
    src/od_rtk_board.c
    src/od_rtk_crypto.c
    src/od_rtk_crypto_hw.c
    src/od_rtk_p256.c
    src/od_rtk_spake2.c
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c")

set(OD_DEFS ${OD_PROFILE_REALTEK}
    OD_IDENT_TARGET=${OD_IDENT_TARGET_REALTEK}
    OD_CM_HOLD_BUTTONS=0
    OD_FW_MAJOR=${OD_FW_MAJOR} OD_FW_MINOR=${OD_FW_MINOR} OD_FW_PATCH=${OD_FW_PATCH}
    OD_BUILD_ID="${OD_BUILD_ID}")
set(OD_CFLAGS ${RTK_CFLAGS} -Os -std=gnu11)

add_library(od_shared OBJECT ${OD_RTK_SHARED_SOURCES})
od_ble_claim_profile(od_shared)
target_include_directories(od_shared PRIVATE "${OD_BEARSSL_DIR}/inc" "${OD_BEARSSL_DIR}/src")
target_compile_definitions(od_shared PRIVATE ${OD_DEFS})
target_include_directories(od_shared PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_shared PRIVATE ${OD_CFLAGS} -Wall -Wno-unused-function)
if(OD_CAP_BLE_CLAIM_V2)
  target_sources(od_shared PRIVATE ${OD_CLAIM_PANEL_SOURCES})
endif()

add_library(od_rtk OBJECT ${OD_RTK_TARGET_SOURCES})
od_ble_claim_profile(od_rtk)
target_compile_definitions(od_rtk PRIVATE ${OD_DEFS} ${SDK_DEFS}
    OD_RTK_UART_DOWNLOAD=$<BOOL:${OD_RTK_UART_DOWNLOAD}>
    OD_RTK_BLE_TRACE=$<BOOL:${OD_RTK_BLE_TRACE}>
    OD_RTK_DLPS=$<BOOL:${OD_RTK_DLPS}>)
target_include_directories(od_rtk PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src" ${OD_SHARED_INCLUDE_DIRS}
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/p256-m" "${OD_BEARSSL_DIR}/inc")
# SYSTEM: the SDK's inline helpers do not build clean under -Wall.
target_include_directories(od_rtk SYSTEM PRIVATE ${SDK_INCLUDES})
target_compile_options(od_rtk PRIVATE ${OD_CFLAGS} ${SDK_FORCE_INCLUDE} -Wall)
# The boot screen's build ID, refreshed every build (od_boot_app_build_id()).
include("${OD_SHARED_DIR}/git_sha.cmake")
od_build_id_source(od_rtk)

# ---- link: the SDK's sample linker script, corrected and preprocessed ----
# Corrections in the build directory's copy (the SDK is never edited):
#  - CMake names the startup object startup_rtl876x_gcc.s.obj, not .o; its RESET section must sit
#    right after the 1 KB image header;
#  - *(.ARM.exidx) also collects the per-function .ARM.exidx.* sections;
#  - RETAINED, a NOLOAD section past BSS: the startup code leaves it alone, so od_rtk_hal.c's record
#    survives a software reset;
#  - the two config headers come from the include path.
file(READ "${SDK_APP}/gcc/app.ld" RTK_LD_TEXT)
string(REPLACE "\r" "" RTK_LD_TEXT "${RTK_LD_TEXT}")
function(rtk_ld_replace from to)
  string(FIND "${RTK_LD_TEXT}" "${from}" _at)
  if(_at EQUAL -1)
    message(FATAL_ERROR "${SDK_APP}/gcc/app.ld has no '${from}' to correct")
  endif()
  string(REPLACE "${from}" "${to}" _out "${RTK_LD_TEXT}")
  set(RTK_LD_TEXT "${_out}" PARENT_SCOPE)
endfunction()
rtk_ld_replace("*startup_rtl876x_gcc.o(RESET)" "*startup_rtl876x_gcc*(RESET)")
rtk_ld_replace("*(.ARM.exidx)" "*(.ARM.exidx*)")
rtk_ld_replace("    __ram_ro_load_ad__ = LOADADDR(RAM_DATA_ON);" "    RETAINED (NOLOAD):
    {
        . = ALIGN(4);
        KEEP(*(.od_retained))
        . = ALIGN(4);
    } > APP_DATA_ON

    __ram_ro_load_ad__ = LOADADDR(RAM_DATA_ON);")
rtk_ld_replace("#include \"../config/" "#include \"")
set(RTK_LD_TEMPLATE "${CMAKE_BINARY_DIR}/app.ld")
file(WRITE "${RTK_LD_TEMPLATE}" "${RTK_LD_TEXT}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${SDK_APP}/gcc/app.ld")
set(RTK_LD "${CMAKE_BINARY_DIR}/app.ld.gen")
add_custom_command(OUTPUT "${RTK_LD}"
    COMMAND ${CMAKE_C_COMPILER} -E -P -x c -I "${CMAKE_CURRENT_LIST_DIR}/config" -I "${SDK_CONFIG}"
            "${RTK_LD_TEMPLATE}" -o "${RTK_LD}"
    DEPENDS "${RTK_LD_TEMPLATE}" "${SDK_CONFIG}/mem_config.h"
            "${CMAKE_CURRENT_LIST_DIR}/config/flash_map.h"
    VERBATIM)
add_custom_target(rtk_ld DEPENDS "${RTK_LD}")

add_executable(opendisplay_rtk.elf
    $<TARGET_OBJECTS:od_rtk> $<TARGET_OBJECTS:od_shared> $<TARGET_OBJECTS:rtk_sdk>)
add_dependencies(opendisplay_rtk.elf rtk_ld)
set_target_properties(opendisplay_rtk.elf PROPERTIES LINKER_LANGUAGE C LINK_DEPENDS "${RTK_LD}")
target_link_options(opendisplay_rtk.elf PRIVATE ${RTK_CPU} -specs=nano.specs -T "${RTK_LD}"
    -Wl,--gc-sections -Wl,--no-warn-rwx-segments -Wl,-Map=${CMAKE_BINARY_DIR}/opendisplay_rtk.map)
target_link_libraries(opendisplay_rtk.elf PRIVATE
    -Wl,--start-group ${SDK_LIBS} -lc -lm -lnosys -Wl,--end-group)

# App.trace holds the log format strings, which live at 0x08800000 and never reach the tag.
add_custom_command(TARGET opendisplay_rtk.elf POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary -S --remove-section=App.trace
            opendisplay_rtk.elf opendisplay_rtk.bin
    COMMAND ${CMAKE_SIZE} opendisplay_rtk.elf
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    VERBATIM)
