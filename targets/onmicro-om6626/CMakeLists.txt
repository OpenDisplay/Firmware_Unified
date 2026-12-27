# OnMicro OM6626 BLE e-paper tags, first board the Kodak SlideTag (OM6626B). Built by
# ./build.sh, which sets OM6626_SDK_DIR.
#
# The OnMicro SDK is referenced by path and never vendored: OM6626_SDK_DIR is the sdk/ directory
# of FreeInk (github.com/zxcirr/freeink) at 8c6818d8d9adec6ff20ff3d51acd1e0ab660fa21, a trimmed
# copy of OnMicro's OM6626 SDK (BSD-3-Clause) with the GCC linker scripts and the ROM BLE
# library rom_lib_ble_1peripheral.a. The BLE stack itself runs from the chip's ROM.
cmake_minimum_required(VERSION 3.16)

set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/cmake/arm-none-eabi.cmake" CACHE FILEPATH "")
project(opendisplay_om6626 C ASM)

if(NOT DEFINED OM6626_SDK_DIR)
  set(OM6626_SDK_DIR "$ENV{OM6626_SDK_DIR}")
endif()
set(SDK "${OM6626_SDK_DIR}")
set(ROMLIB "${SDK}/hal/device/om6626/rom_lib/current/GCC")
if(NOT EXISTS "${ROMLIB}/rom_lib_ble_1peripheral.a")
  message(FATAL_ERROR "OM6626_SDK_DIR must point at FreeInk's sdk/ (holding ${ROMLIB}/rom_lib_ble_1peripheral.a)")
endif()

set(OD_SHARED_DIR "${CMAKE_CURRENT_LIST_DIR}/../../shared")
include("${OD_SHARED_DIR}/sources.cmake")
find_package(Python3 REQUIRED COMPONENTS Interpreter)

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
  set(OD_BUILD_ID "om6626-dev")
endif()

# Raw SPI (CMD_SPI_RAW) and its GPIO sub-op, for characterising a panel over the air. On an
# unclaimed tag they drive pins without authentication, so they belong to a bring-up build.
option(OD_OM66_BRINGUP "raw SPI and the GPIO sub-op (CMD_SPI_RAW)" OFF)
if(OD_OM66_BRINGUP)
  set(OD_OM66_SPI_RAW 1)
else()
  set(OD_OM66_SPI_RAW 0)
endif()

# ---- the shared profile for this target ----
# Kept here, not in shared/profiles.cmake, while the target is provisional (move it there as
# OD_PROFILE_OM6626 when the target is accepted, so one file defines every profile). 79.6 KB of
# SRAM is the app's, so the fleet's 4096-byte config cap applies (CLAUDE.md decision 12).
set(OD_PROFILE_OM6626
    OD_CONFIG_MAX_SIZE=4096u
    OD_CAP_PIPE=1
    OD_PIPE_MAX_W=6u
    OD_TXQ_SLOTS=8u
    OD_RXQ_SLOTS=8u
    OD_CAP_PARTIAL=0
    OD_CAP_RXQ=0
    OD_CAP_DUAL_CS=0
    OD_CAP_LOG=1
    OD_CAP_NFC=0
    # The image store in the external SPI NOR the config's flash record names, the 0xB2 action
    # table and the local slideshow, as on BG22: FLASH_* slot commands, no store registry.
    OD_CAP_IMGSTORE=1
    OD_CAP_ACTION=1
    OD_CAP_SLIDESHOW=1
    OD_STORE_SD_EXCLUDED=1
    OD_IMGSTORE_GROUPS_EXCLUDED=1
    OD_CAP_DRIVE_WRITE=0
    OD_CAP_SPI_RAW=${OD_OM66_SPI_RAW}
    OD_CAP_SPI_RAW_GPIO=${OD_OM66_SPI_RAW}
    OD_CAP_READ_IDENT=1
    OD_CONFIG_WITH_TOUCH=0
    OD_CONFIG_WITH_BUZZER=1
    OD_CONFIG_WITH_WIFI=0
    OD_CONFIG_WITH_NFC=0
    OD_CONFIG_WITH_FINDMY=0
    OD_CONFIG_WITH_DATA_EXTENDED=0
    OD_EPD_WITH_WINDOW=0
    OD_EPD_WITH_BUSY_LATCH=1
    OD_EPD_LUT_CACHE=0)

# ---- SDK: the sources FreeInk's firmware/gcc/Makefile compiles, minus its application ----
set(SDK_SOURCES
    common/om_libc_retarget.c common/om_printf.c common/om_fifo.c common/om_list.c
    common/om_utils.c common/om_log.c
    components/ble/common/ob_mem_heap.c
    components/evt/evt.c components/evt/evt_timer.c
    components/crypto/sha256.c components/crypto/micro_ecc/uECC.c
    components/pm/pm.c components/mbr/mbr.c components/trace/trc_io.c
    components/shell/shell.c components/shell/shell_cmd.c components/shell/shell_port.c
    hal/driver/common/drv_isr.c hal/driver/common/drv_usart.c hal/driver/common/drv_usart_ex.c
    hal/driver/common/drv_wdt.c hal/driver/common/drv_pmu_timer.c hal/driver/common/drv_cortex.c
    hal/driver/common/drv_24g.c hal/driver/common/drv_aes_hw.c hal/driver/common/drv_gpio.c
    hal/driver/common/drv_efuse.c hal/driver/common/drv_sf_base.c hal/driver/common/drv_sf_sys.c
    hal/driver/common/drv_sf.c hal/driver/common/drv_dma.c hal/driver/common/drv_spi.c
    hal/driver/common/drv_i2c.c hal/driver/common/drv_rtc.c hal/driver/common/drv_radio.c
    hal/driver/common/drv_tim.c hal/driver/common/drv_lp_tim.c hal/driver/common/drv_rng.c
    hal/driver/om6626/drv_pinmux.c hal/driver/om6626/drv_pmu.c hal/driver/om6626/drv_rcc.c
    hal/driver/om6626/drv_calib.c hal/driver/om6626/drv_calib_repair.c hal/driver/om6626/drv_adc.c
    hal/device/om6626/GCC/system_asm.S hal/device/om6626/GCC/startup.S
    hal/device/om6626/system.c)
list(TRANSFORM SDK_SOURCES PREPEND "${SDK}/")

set(SDK_DEFS CONFIG_OM6626A=1 CONFIG_LIB_PRESET_BLE_1PERIPHERAL CONFIG_AUTOCONF_PRESET _start=main)
set(SDK_INCLUDES
    "${SDK}/bsp/include" "${SDK}/common" "${SDK}/components/shell" "${SDK}/components/eeprom"
    "${SDK}/components/ble/include" "${SDK}/components/ble/controller/include"
    "${SDK}/components/ble/host/include" "${SDK}/components/ble/mesh/include"
    "${SDK}/components/nvds" "${SDK}/components/evt" "${SDK}/components/crypto"
    "${SDK}/components/crypto/micro_ecc" "${SDK}/components/pm" "${SDK}/components/mbr"
    "${SDK}/components/trace" "${SDK}/hal/CMSIS/Core/Include" "${SDK}/hal/driver/include"
    "${SDK}/hal/device/include" "${SDK}/include")
# The SDK's own rules_prj.mk flags at its default optimisation level 4.
set(OM66_CPU -mthumb -mcpu=cortex-m4)
set(OM66_CFLAGS ${OM66_CPU} -std=gnu99 -fno-delete-null-pointer-checks -Os
    -ffunction-sections -fdata-sections -ggdb3)

add_library(om66_sdk OBJECT ${SDK_SOURCES})
target_compile_definitions(om66_sdk PRIVATE ${SDK_DEFS})
target_include_directories(om66_sdk PRIVATE ${SDK_INCLUDES})
target_compile_options(om66_sdk PRIVATE ${OM66_CFLAGS} -w)

# ---- OpenDisplay: shared tiers + this target ----
set(OD_OM66_SHARED_SOURCES
    ${OD_SHARED_SOURCES_PURE}
    ${OD_SHARED_SOURCES_HAL_NVS}
    ${OD_SHARED_SOURCES_HAL_RADIO}
    ${OD_SHARED_SOURCES_HAL_CRYPTO}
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
    ${OD_SHARED_SOURCES_APP_BUZZER}
    ${OD_SHARED_SOURCES_APP_IMGSTORE}
    ${OD_SHARED_SOURCES_HAL_SPI_NOR}
    ${OD_SHARED_SOURCES_APP_FLASH_RAW}
    ${OD_SHARED_SOURCES_APP_FLASH_RECORD}
    ${OD_SHARED_SOURCES_APP_ACTION}
    ${OD_SHARED_SOURCES_HAL_LOG})

set(OD_OM66_TARGET_SOURCES
    src/main.c
    src/od_om66_hal.c
    src/od_om66_flash.c
    src/od_om66_store.c
    src/od_om66_ble.c
    src/od_om66_crypto.c
    src/od_om66_crypto_hw.c
    src/od_om66_cmd.c
    src/od_om66_seams.c
    src/od_om66_display.c
    src/od_om66_button.c
    src/od_om66_buzzer.c
    src/od_om66_led.c
    src/od_om66_sleep.c
    src/od_om66_spi.c
    src/od_om66_imgstore.c
    "${CMAKE_CURRENT_LIST_DIR}/../../third_party/qrcode/qrcode.c")

set(OD_OM66_OTA_PUBLIC_KEY "" CACHE FILEPATH "Uncompressed P-256 publisher point")
set(OD_OM66_OTA_REVISION "1" CACHE STRING "Monotonic release counter")
option(OD_OM66_OTA "Enable in-application FE59 updates" ON)
option(OD_OM66_LIGHT_SLEEP "Light sleep between advertising events" ON)
set(OTA_ENABLED OFF)
if(OD_OM66_OTA AND NOT OD_OM66_BRINGUP)
    set(OTA_ENABLED ON)
endif()
if(NOT "${OD_OM66_OTA_PUBLIC_KEY}" STREQUAL "")
    if(NOT OTA_ENABLED OR NOT EXISTS "${OD_OM66_OTA_PUBLIC_KEY}")
        message(FATAL_ERROR "Publisher key requires an existing file and enabled OTA")
    endif()
    set(OTA_SIGNED ON)
    set(OTA_IDENTITY "${OD_OM66_OTA_PUBLIC_KEY}")
else()
    set(OTA_SIGNED OFF)
    set(OTA_IDENTITY "-")
endif()

# CMD_READ_IDENT's fw_target byte. 0x07 is PROVISIONAL: the OD_IDENT_TARGET_* list is the
# protocol's (shared/protocol is a byte copy of opendisplay-protocol), and a value for this
# family is proposed there, not added here.
if(OTA_ENABLED)
    set(OTA_BUILD_SUFFIX "-ota${OD_OM66_OTA_REVISION}")
    if(NOT OTA_SIGNED)
        set(OTA_BUILD_SUFFIX "-open${OTA_BUILD_SUFFIX}")
    endif()
endif()
set(OD_DEFS ${OD_PROFILE_OM6626}
    OD_IDENT_TARGET=0x07u
    OD_CM_HOLD_BUTTONS=1
    OD_FW_MAJOR=${OD_FW_MAJOR} OD_FW_MINOR=${OD_FW_MINOR} OD_FW_PATCH=${OD_FW_PATCH}
    OD_BUILD_ID="${OD_BUILD_ID}${OTA_BUILD_SUFFIX}")
od_select_log_profile("info" OD_DEFS)

add_library(od_shared OBJECT ${OD_OM66_SHARED_SOURCES})
target_compile_definitions(od_shared PRIVATE ${OD_DEFS})
target_include_directories(od_shared PRIVATE ${OD_SHARED_INCLUDE_DIRS})
target_compile_options(od_shared PRIVATE ${OM66_CFLAGS} -Wall -Wno-unused-function)

if(OTA_ENABLED)
    if(NOT OD_OM66_OTA_REVISION MATCHES "^[1-9][0-9]*$")
        message(FATAL_ERROR "OTA requires a positive revision")
    endif()

    set(OTA_TOOL "${CMAKE_CURRENT_LIST_DIR}/tools/om_ota.py")
    set(OTA_HEADER "${CMAKE_CURRENT_BINARY_DIR}/od_ota_identity.h")
    add_custom_command(OUTPUT "${OTA_HEADER}"
        COMMAND ${Python3_EXECUTABLE} -I "${OTA_TOOL}" header "${OTA_IDENTITY}"
            ${OD_OM66_OTA_REVISION} "${OTA_HEADER}"
        DEPENDS "${OTA_TOOL}" "${OD_OM66_OTA_PUBLIC_KEY}" "${CMAKE_CURRENT_BINARY_DIR}/CMakeCache.txt"
        VERBATIM)
    list(APPEND OD_OM66_TARGET_SOURCES "${OTA_HEADER}" src/ota/platform.c src/ota/service.c
         src/ota/update.c src/ota/dfu.c)
endif()

add_library(od_om66 OBJECT ${OD_OM66_TARGET_SOURCES})
target_compile_definitions(od_om66 PRIVATE ${OD_DEFS} ${SDK_DEFS})
target_include_directories(od_om66 PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/src" ${OD_SHARED_INCLUDE_DIRS} ${SDK_INCLUDES})
target_compile_options(od_om66 PRIVATE ${OM66_CFLAGS} -Wall)
# The boot screen's build ID, refreshed every build (od_boot_app_build_id()).
include("${OD_SHARED_DIR}/git_sha.cmake")
od_build_id_source(od_om66)
if(DEFINED OD_OM66_CONN_IDLE)
    target_compile_definitions(od_om66 PRIVATE OD_OM66_CONN_IDLE=${OD_OM66_CONN_IDLE})
endif()
if(NOT OD_OM66_LIGHT_SLEEP)
    target_compile_definitions(od_om66 PRIVATE OD_OM66_LIGHT_SLEEP=0)
endif()
if(OTA_ENABLED)
    target_compile_definitions(od_om66 PRIVATE OD_OM66_OTA=1)
    if(OTA_SIGNED)
        target_compile_definitions(od_om66 PRIVATE OD_OM66_OTA_SIGNED=1)
    endif()
    target_compile_options(od_om66 PRIVATE -mno-unaligned-access)
    target_include_directories(od_om66 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

# ---- linker script: the SDK's, with one correction ----
# The ROM BLE library ships code that must run from SRAM in sections named .ram_code.PM,
# .ram_code.24G, .ram_code.BLE, .ram_code.BLE.ADV and .ram_code.BLE.CON, but the script collects
# only *(.ram_code): the rest fell through as orphans into flash, so the radio's own
# timing-critical code ran from XIP and could not run while the flash was busy writing. The
# copy collects .ram_code.* too
# (.ram_non_init already reserves SIZEOF(.ram_code) at the bottom of SRAM). The SDK tree is
# not edited.
file(READ "${ROMLIB}/linker_flash.ld" OM66_LD)
string(REPLACE "*(.ram_code)" "*(.ram_code .ram_code.*)" OM66_LD_FIXED "${OM66_LD}")
if(OM66_LD_FIXED STREQUAL OM66_LD)
  message(FATAL_ERROR "${ROMLIB}/linker_flash.ld has no *(.ram_code) line to correct")
endif()
set(OM66_LDSCRIPT "${CMAKE_BINARY_DIR}/linker_flash.ld")
if(OTA_ENABLED)
    string(REPLACE "__STACK_SIZE = 0x800;" "__STACK_SIZE = 0x2000;" OM66_LD_FIXED "${OM66_LD_FIXED}")
endif()
file(WRITE "${OM66_LDSCRIPT}" "${OM66_LD_FIXED}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ROMLIB}/linker_flash.ld")

# ---- link as the SDK's rules_prj.mk does: the script INCLUDEs rom_symbol.ld (found through
# -L), which binds the drivers and the BLE stack to their ROM addresses ----
add_executable(opendisplay_om6626.elf
    $<TARGET_OBJECTS:od_om66> $<TARGET_OBJECTS:od_shared> $<TARGET_OBJECTS:om66_sdk>)
target_link_options(opendisplay_om6626.elf PRIVATE
    ${OM66_CPU} -nostartfiles -static -Wl,--gc-sections -L${ROMLIB} -T${OM66_LDSCRIPT}
    -Wl,-Map=${CMAKE_BINARY_DIR}/opendisplay_om6626.map,--cref -Wl,--print-memory-usage -N
    --specs=nano.specs)
target_link_libraries(opendisplay_om6626.elf PRIVATE c nosys m "${ROMLIB}/rom_lib_ble_1peripheral.a")

add_custom_command(TARGET opendisplay_om6626.elf POST_BUILD
    COMMAND ${CMAKE_OBJCOPY} -O binary opendisplay_om6626.elf opendisplay_om6626.bin
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}" VERBATIM)
if(OTA_ENABLED)
    add_custom_command(TARGET opendisplay_om6626.elf POST_BUILD
        COMMAND ${Python3_EXECUTABLE} -I "${OTA_TOOL}" stamp "${OTA_IDENTITY}"
            ${OD_OM66_OTA_REVISION} opendisplay_om6626.bin
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}" VERBATIM)
endif()
add_custom_command(TARGET opendisplay_om6626.elf POST_BUILD
    COMMAND ${Python3_EXECUTABLE} -I "${CMAKE_CURRENT_LIST_DIR}/tools/om_image.py"
            check opendisplay_om6626.bin
    COMMAND ${CMAKE_SIZE} opendisplay_om6626.elf
    WORKING_DIRECTORY "${CMAKE_BINARY_DIR}"
    VERBATIM)
