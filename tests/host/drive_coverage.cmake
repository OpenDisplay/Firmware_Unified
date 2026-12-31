# Host coverage for the config-driven 3.0 stack: od_cfg_index, od_epd_cfg /
# od_epd (golden panel traces), od_cmd_drive / od_cmd_spi_raw, od_imgstore / od_flash_nor and
# od_action. Included from CMakeLists.txt; everything here links the same od_shared archives
# as the rest of the gate. drive_fixture.h (the fake medium, config builder and recording bus)
# is single-TU, so each suite is one test source plus the production files it covers.
#
# Suites named *_test carry KNOWN_BUG markers for defects found here (strict: an XPASS fails the
# suite so a fixed bug cannot leave its marker behind). The bug list is in each marker's id.

set(OD_SHARED_CORE ${CMAKE_CURRENT_LIST_DIR}/../../shared/core)

# Both config caps: 4096 (ESP32, Nordic, host default) and BG22's 3120.
foreach(variant IN ITEMS default silabs)
    if(variant STREQUAL "silabs")
        set(lib od_shared_silabs)
        set(sfx _bg22)
    else()
        set(lib od_shared)
        set(sfx "")
    endif()
    add_executable(od_cfg_index${sfx}_test cfg_index_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_cfg_index.c)
    target_link_libraries(od_cfg_index${sfx}_test ${lib})
    add_test(NAME cfg_index${sfx} COMMAND od_cfg_index${sfx}_test)
endforeach()
target_compile_definitions(od_cfg_index_test PRIVATE OD_CONFIG_STORE_LOCKING=1)

# od_epd_cfg + od_epd over the representative real panels (golden traces) and synthetic edges.
# Default profile only: tests/panels replays every panel through the OD_EPD_WITH_WINDOW=0 build
# (Telink).
add_executable(od_epd_cfg_test epd_cfg_test.c od_log_test_stub.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_epd_cfg_test od_shared)
target_compile_definitions(od_epd_cfg_test PRIVATE
    OD_GOLDEN_DIR="${CMAKE_CURRENT_LIST_DIR}/../vectors/epd_golden")
add_test(NAME epd_cfg COMMAND od_epd_cfg_test)

# Stored mode fingerprints and preflight, including both controller bindings.
add_executable(od_stored_mode_test stored_mode_test.c od_log_test_stub.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c
    ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_compile_definitions(od_stored_mode_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_PANEL_CANDIDATES=1 OD_CFG_INDEX_CONTROLLER=1
    OD_EPD_WITH_CANDIDATE_ESC=1 OD_EPD_WITH_PIN_CHECK=1)
target_link_libraries(od_stored_mode_test od_shared)
add_test(NAME stored_mode COMMAND od_stored_mode_test)

# Use the production BG22 profile for exact-slot matching, no inflater and plane restrictions.
add_executable(od_stored_mode_bg22_test stored_mode_bg22_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c
    ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_compile_definitions(od_stored_mode_bg22_test PRIVATE OD_EPD_WITH_PIN_CHECK=1)
target_link_libraries(od_stored_mode_bg22_test od_shared_silabs)
add_test(NAME stored_mode_bg22 COMMAND od_stored_mode_bg22_test)

# Every experimental refresh mode of panels/generated/refresh_modes.json through the executor,
# with the LUT cache (ESP32 / Nordic) and without it (BG22 / Telink).
foreach(cache IN ITEMS 2 0)
    add_executable(od_refresh_modes_c${cache}_test refresh_modes_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c
        ${OD_SHARED_CORE}/od_cfg_index.c)
    target_link_libraries(od_refresh_modes_c${cache}_test od_shared)
    target_compile_definitions(od_refresh_modes_c${cache}_test PRIVATE OD_EPD_LUT_CACHE=${cache})
    add_test(NAME refresh_modes_c${cache} COMMAND od_refresh_modes_c${cache}_test)
endforeach()

# od_action over a stored 0xB2 table: every trigger, temperature edges, validator vs runner,
# uptime wrap, and the shared CMD_ACTION_INFO / CMD_ACTION_FIRE handlers. Twice: with an image
# store (BG22), and without one (ESP32), where DISPLAY_SLOT entries load as inactive. No other
# suite links od_action.c.
foreach(img IN ITEMS 1 0)
    if(img)
        set(sfx "")
    else()
        set(sfx _no_imgstore)
    endif()
    add_executable(od_action${sfx}_test action_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_action.c ${OD_SHARED_CORE}/od_cmd_action.c
        ${OD_SHARED_CORE}/od_cfg_index.c)
    target_link_libraries(od_action${sfx}_test od_session_fake)
    target_compile_definitions(od_action${sfx}_test PRIVATE OD_CAP_IMGSTORE=${img} OD_CAP_ACTION=1 OD_CAP_SLIDESHOW=${img})
    if(img)
        target_include_directories(od_action${sfx}_test PRIVATE ${CMAKE_CURRENT_LIST_DIR}/../../targets/efr32bg22-slc)
    else()
        set(esp32_dir ${CMAKE_CURRENT_LIST_DIR}/../../targets/esp32-idf)
        target_sources(od_action${sfx}_test PRIVATE esp32_low_battery_test.cpp
            ${esp32_dir}/src/low_battery.cpp)
        target_include_directories(od_action${sfx}_test PRIVATE fake_esp32
            ${esp32_dir}/src ${esp32_dir}/hal)
        # OD_LIGHT_SLEEP makes usb_power.h declare its symbols instead of
        # defining inline stubs, so the suite's USB stubs are the ones the code
        # under test links against.
        target_compile_definitions(od_action${sfx}_test PRIVATE OD_ESP32_LOW_BATTERY=1
            CONFIG_IDF_TARGET_ESP32S3=1 CONFIG_PM_ENABLE=1 CONFIG_FREERTOS_USE_TICKLESS_IDLE=1)
    endif()
    add_test(NAME action${sfx} COMMAND od_action${sfx}_test)
endforeach()

# Timer transitions with the real bounded slideshow walk and simulated store decisions.
add_executable(od_action_group_selection_test action_test.c od_log_test_stub.c
    ${OD_SHARED_CORE}/od_action.c ${OD_SHARED_CORE}/od_cmd_action.c
    ${OD_SHARED_CORE}/od_cfg_index.c ${OD_SHARED_CORE}/od_slideshow.c)
target_link_libraries(od_action_group_selection_test od_session_fake)
target_include_directories(od_action_group_selection_test PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../../targets/efr32bg22-slc)
target_compile_definitions(od_action_group_selection_test PRIVATE
    OD_CAP_IMGSTORE=1 OD_CAP_ACTION=1 OD_CAP_SLIDESHOW=1 OD_CAP_GROUP_SELECTION=1)
add_test(NAME action_group_selection COMMAND od_action_group_selection_test)

# Exercise the actual firmware profile with the same include and compiler settings for
# successful and forbidden builds. A broken include path must not satisfy the rejection.
set(imgstore_groups_probe "${CMAKE_CURRENT_BINARY_DIR}/imgstore_groups_profile_probe.c")
file(WRITE "${imgstore_groups_probe}" [=[
#include "od_imgstore.h"

_Static_assert(OD_IMGSTORE_GROUPS == EXPECT_GROUPS, "unexpected group-store default");

int main(void) { return 0; }
]=])

function(od_check_imgstore_groups name expect)
    try_compile(compiled "${CMAKE_CURRENT_BINARY_DIR}/${name}" "${imgstore_groups_probe}"
        CMAKE_FLAGS "-DINCLUDE_DIRECTORIES:STRING=${OD_SHARED_INCLUDE_DIRS}"
        COMPILE_DEFINITIONS ${ARGN}
        OUTPUT_VARIABLE output)
    if(expect AND NOT compiled)
        message(FATAL_ERROR "${name} unexpectedly rejected the raw store:
${output}")
    elseif(NOT expect AND
           (compiled OR NOT output MATCHES "OD_IMGSTORE_GROUPS is excluded from this profile"))
        message(FATAL_ERROR "${name} did not reject the opt-in through the profile guard:
${output}")
    endif()
endfunction()

if(NOT "OD_IMGSTORE_GROUPS_EXCLUDED=1" IN_LIST OD_PROFILE_SILABS)
    message(FATAL_ERROR "OD_PROFILE_SILABS must explicitly exclude raw slot groups")
endif()
set(imgstore_silabs_definitions ${OD_PROFILE_SILABS})
list(TRANSFORM imgstore_silabs_definitions PREPEND "-D")
od_check_imgstore_groups(imgstore_groups_default TRUE -DEXPECT_GROUPS=0)
od_check_imgstore_groups(imgstore_groups_opt_in TRUE -DEXPECT_GROUPS=1 -DOD_IMGSTORE_GROUPS=1)
od_check_imgstore_groups(imgstore_groups_explicitly_allowed TRUE -DEXPECT_GROUPS=1
    -DOD_IMGSTORE_GROUPS=1 -DOD_IMGSTORE_GROUPS_EXCLUDED=0)
od_check_imgstore_groups(imgstore_groups_silabs_default TRUE -DEXPECT_GROUPS=0 ${imgstore_silabs_definitions})
od_check_imgstore_groups(imgstore_groups_silabs_excluded FALSE -DEXPECT_GROUPS=1
    -DOD_IMGSTORE_GROUPS=1 ${imgstore_silabs_definitions})
unset(imgstore_silabs_definitions)
unset(imgstore_groups_probe)

# od_imgstore + od_flash_nor over a simulated SPI NOR (the od_hal_spi seam), both header
# layouts: default, and the write-once layout the Nordic XIAO (Puya P25Q16H) build uses.
foreach(wo IN ITEMS 0 1)
    if(wo)
        set(sfx _write_once)
    else()
        set(sfx "")
    endif()
    foreach(groups IN ITEMS 0 1)
        set(store_fixture imgstore_nor${sfx})
        if(groups)
            string(APPEND store_fixture "_groups")
        endif()
        add_executable(od_${store_fixture}_test imgstore_nor_test.c od_log_test_stub.c
            ${OD_SHARED_CORE}/od_imgstore.c ${OD_SHARED_CORE}/od_flash_nor.c)
        target_link_libraries(od_${store_fixture}_test od_shared)
        target_compile_definitions(od_${store_fixture}_test PRIVATE
            OD_IMGSTORE_WRITE_ONCE_HEADER=${wo})
        if(groups)
            target_sources(od_${store_fixture}_test PRIVATE
                slot_hint_reboot_fixture.c ${OD_SHARED_CORE}/od_slideshow.c)
            target_compile_definitions(od_${store_fixture}_test PRIVATE
                OD_IMGSTORE_GROUPS=1 OD_CAP_SLOT_HINTS=1 OD_SLOT_HINT_PERSIST=1
                OD_CAP_IMGSTORE=1 OD_CAP_SLIDESHOW=1 OD_CAP_GROUP_SELECTION=1 OD_SLIDESHOW_STORAGE=)
        endif()
        add_test(NAME ${store_fixture} COMMAND od_${store_fixture}_test)
    endforeach()

    set(ctx_test od_imgstore_context${sfx}_test)
    add_executable(${ctx_test} imgstore_context_test.c od_log_test_stub.c nvs_empty_test_stub.c
        ${OD_SHARED_SOURCES_APP_IMGSTORE} ${OD_SHARED_SOURCES_HAL_SPI_NOR})
    target_link_libraries(${ctx_test} od_shared)
    target_compile_definitions(${ctx_test} PRIVATE OD_RAW_STORE_CONTEXTS=1
        OD_IMGSTORE_WRITE_ONCE_HEADER=${wo} OD_IMGSTORE_GROUPS=1 OD_CAP_SLOT_HINTS=1)
    add_test(NAME imgstore_context${sfx} COMMAND ${ctx_test})
endforeach()

# The volatile single-entry cache and the four-entry persistent FIFO use the same hint core.
foreach(profile IN ITEMS volatile persistent)
    add_executable(od_slot_hint_${profile}_test slot_hint_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_slot_hint.c)
    target_link_libraries(od_slot_hint_${profile}_test od_shared)
    target_compile_definitions(od_slot_hint_${profile}_test PRIVATE OD_CAP_SLOT_HINTS=1)
    if(profile STREQUAL "persistent")
        target_sources(od_slot_hint_${profile}_test PRIVATE ${OD_SHARED_CORE}/od_config_store.c)
        target_compile_definitions(od_slot_hint_${profile}_test PRIVATE OD_SLOT_HINT_PERSIST=1)
    else()
        target_compile_definitions(od_slot_hint_${profile}_test PRIVATE OD_SLOT_HINT_ENTRIES=1)
    endif()
    add_test(NAME slot_hint_${profile} COMMAND od_slot_hint_${profile}_test)

    set(ctx_test od_slot_hint_ctx_${profile}_test)
    add_executable(${ctx_test} slot_hint_ctx_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_slot_hint.c)
    target_link_libraries(${ctx_test} od_shared)
    target_compile_definitions(${ctx_test} PRIVATE OD_RAW_STORE_CONTEXTS=1 OD_CAP_SLOT_HINTS=1)
    if(profile STREQUAL "persistent")
        target_sources(${ctx_test} PRIVATE ${OD_SHARED_CORE}/od_config_store.c)
        target_compile_definitions(${ctx_test} PRIVATE OD_SLOT_HINT_PERSIST=1)
    else()
        target_compile_definitions(${ctx_test} PRIVATE OD_SLOT_HINT_ENTRIES=1)
    endif()
    add_test(NAME slot_hint_ctx_${profile} COMMAND ${ctx_test})
endforeach()
add_test(NAME slot_hint_bad_crc COMMAND od_slot_hint_persistent_test bad-crc)
add_test(NAME slot_hint_old_owner COMMAND od_slot_hint_persistent_test old-owner)

# Compile the guarded command and transfer sources with the same feature profile.
foreach(profile IN ITEMS enabled write_once disabled no_store)
    set(upload_test od_guarded_upload_${profile}_test)
    add_executable(${upload_test} imgstore_nor_test.c sec2_client_direct.c
        od_log_test_stub.c
        ${OD_SHARED_SOURCES_APP_FLASH_RAW}
        ${OD_SHARED_SOURCES_APP_DRIVE}
        ${OD_SHARED_SOURCES_APP_EPD}
        ${OD_SHARED_SOURCES_APP_IMGSTORE}
        ${OD_SHARED_SOURCES_HAL_SPI_NOR}
        ${OD_SHARED_SOURCES_APP_XFER}
        ${OD_SHARED_CORE}/od_sec2.c)
    target_link_libraries(${upload_test} od_session_fake)
    target_compile_definitions(${upload_test} PRIVATE OD_HOST_GUARDED_UPLOAD=1
        OD_CAP_DRIVE_WRITE=1 OD_XFER_DIRECT_AUTO_END=1)
    if(NOT profile STREQUAL "no_store")
        target_compile_definitions(${upload_test} PRIVATE OD_CAP_IMGSTORE=1)
    endif()
    if(profile STREQUAL "enabled" OR profile STREQUAL "write_once")
        target_compile_definitions(${upload_test} PRIVATE
            OD_IMGSTORE_GROUPS=1 OD_CAP_SLIDESHOW=1 OD_CAP_SLOT_HINTS=1)
    endif()
    if(profile STREQUAL "write_once")
        target_compile_definitions(${upload_test} PRIVATE OD_IMGSTORE_WRITE_ONCE_HEADER=1)
    endif()
    add_test(NAME guarded_upload_${profile} COMMAND ${upload_test})
endforeach()

# The shared CMD_DRIVE_WRITE_START (0x0085) and CMD_SPI_RAW (0x0084) handlers over real
# od_epd_cfg / od_epd / od_xfer. od_shared_silabs is the host archive built with
# OD_CAP_DRIVE_WRITE and OD_CAP_SPI_RAW; neither handler has BG22-specific code.
add_executable(od_drive_cmd_test drive_cmd_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_drive.c ${OD_SHARED_CORE}/od_drive_rect.c ${OD_SHARED_CORE}/od_cmd_spi_raw.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_drive_cmd_test od_shared_silabs)
# The GPIO sub-opcode is off on every archive profile; only this executable compiles the
# handler, so turning it on here tests the routing without changing BG22's ABI.
target_compile_definitions(od_drive_cmd_test PRIVATE OD_CAP_SPI_RAW_GPIO=1)
add_test(NAME drive_cmd COMMAND od_drive_cmd_test)

# The same handlers while a qualified STORE upload is bound (od_store_write_active() is faked).
# The store caps change shared struct layouts (od_tx_reservation_t), so the archive is compiled
# with them too.
add_library(od_shared_silabs_store_write STATIC ${OD_SHARED_SOURCES}
    ${CMAKE_CURRENT_LIST_DIR}/claim_app_weak.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_include_directories(od_shared_silabs_store_write PUBLIC ${OD_SHARED_INCLUDE_DIRS})
target_compile_definitions(od_shared_silabs_store_write PUBLIC ${OD_PROFILE_SILABS} OD_BOOT_LOGO_SIZES=2
    OD_CAP_STORE_WRITE=1 OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_INVENTORY=1 OD_STORE_REGISTRY=1
    OD_STORE_FACTORY_RESET=1)
add_executable(od_drive_cmd_store_write_test drive_cmd_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_drive.c ${OD_SHARED_CORE}/od_drive_rect.c ${OD_SHARED_CORE}/od_cmd_spi_raw.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_drive_cmd_store_write_test od_shared_silabs_store_write)
target_compile_definitions(od_drive_cmd_store_write_test PRIVATE OD_CAP_SPI_RAW_GPIO=1)
add_test(NAME drive_cmd_store_write COMMAND od_drive_cmd_store_write_test)

# The same handler with OD_DRIVE_NATIVE (ESP32): drive modes on a built-in controller, plus every
# case above with the native branch compiled in and the display not on one.
add_executable(od_drive_cmd_native_test drive_cmd_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_drive.c ${OD_SHARED_CORE}/od_drive_rect.c ${OD_SHARED_CORE}/od_cmd_spi_raw.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_drive_cmd_native_test od_shared_silabs)
target_compile_definitions(od_drive_cmd_native_test PRIVATE
    OD_CAP_SPI_RAW_GPIO=1 OD_DRIVE_NATIVE=1 OD_EPD_WITH_CANDIDATE_ESC=1)
# ESP32 also accepts inline LUTs. The executor and cache sources in this test are built locally.
target_compile_options(od_drive_cmd_native_test PRIVATE
    -UOD_EPD_LUT_CACHE -DOD_EPD_LUT_CACHE=2
    -UOD_CFG_DEFAULT_LUT_MATCH -DOD_CFG_DEFAULT_LUT_MATCH=OD_CFG_LUT_MATCH_SLOT_ID)
add_test(NAME drive_cmd_native COMMAND od_drive_cmd_native_test)

# Without the WINDOW/FILL escapes (Telink): RECT is refused UNSUPPORTED. This executable's own
# od_epd / od_epd_cfg / handler sources turn them off over the archive's profile.
add_executable(od_drive_cmd_nowindow_test drive_cmd_test.c od_log_test_stub.c imgstore_app_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_drive.c ${OD_SHARED_CORE}/od_drive_rect.c ${OD_SHARED_CORE}/od_cmd_spi_raw.c
    ${OD_SHARED_CORE}/od_epd_cfg.c ${OD_SHARED_CORE}/od_epd.c ${OD_SHARED_CORE}/od_epd_lut.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_drive_cmd_nowindow_test od_shared_silabs)
target_compile_definitions(od_drive_cmd_nowindow_test PRIVATE OD_CAP_SPI_RAW_GPIO=1)
target_compile_options(od_drive_cmd_nowindow_test PRIVATE -UOD_EPD_WITH_WINDOW -DOD_EPD_WITH_WINDOW=0)
add_test(NAME drive_cmd_nowindow COMMAND od_drive_cmd_nowindow_test)

# CMD_READ_IDENT on the default profile: the 3.0 tail, fw_target, NEEDS_MIGRATION from the mode-0
# rule, BUILTIN_DRIVER. od_shared is built without the cap, so the handler is compiled here with it.
add_executable(od_ident_test ident_test.c od_log_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_ident.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_ident_test od_shared)
target_compile_definitions(od_ident_test PRIVATE
    OD_CAP_READ_IDENT=1 OD_IDENT_NATIVE_PANELS=1 OD_IDENT_TARGET=OD_IDENT_TARGET_NRF52840
    OD_IDENT_BOARD="xiao_nrf52840")
add_test(NAME ident COMMAND od_ident_test)

# The same without a release board: board_len 0 closes the reply.
add_executable(od_ident_noboard_test ident_test.c od_log_test_stub.c
    ${OD_SHARED_CORE}/od_cmd_ident.c ${OD_SHARED_CORE}/od_cfg_index.c)
target_link_libraries(od_ident_noboard_test od_shared)
target_compile_definitions(od_ident_noboard_test PRIVATE
    OD_CAP_READ_IDENT=1 OD_IDENT_NATIVE_PANELS=1 OD_IDENT_TARGET=OD_IDENT_TARGET_NRF52840)
add_test(NAME ident_noboard COMMAND od_ident_noboard_test)
