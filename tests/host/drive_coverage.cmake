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
        target_compile_definitions(od_action${sfx}_test PRIVATE OD_ESP32_LOW_BATTERY=1)
    endif()
    add_test(NAME action${sfx} COMMAND od_action${sfx}_test)
endforeach()

# od_imgstore + od_flash_nor over a simulated SPI NOR (the od_hal_spi seam), both header
# layouts: default, and the write-once layout the Nordic XIAO (Puya P25Q16H) build uses.
foreach(wo IN ITEMS 0 1)
    if(wo)
        set(sfx _write_once)
    else()
        set(sfx "")
    endif()
    add_executable(od_imgstore_nor${sfx}_test imgstore_nor_test.c od_log_test_stub.c
        ${OD_SHARED_CORE}/od_imgstore.c ${OD_SHARED_CORE}/od_flash_nor.c)
    target_link_libraries(od_imgstore_nor${sfx}_test od_shared)
    target_compile_definitions(od_imgstore_nor${sfx}_test PRIVATE
        OD_IMGSTORE_WRITE_ONCE_HEADER=${wo})
    add_test(NAME imgstore_nor${sfx} COMMAND od_imgstore_nor${sfx}_test)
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
