# Checklist #317 baseline. Production ESP32 has legacy SD selection, nRF52840
# has module flash only. Both qualified-store build options are off.
set(compat_pin de3bcb4f93be589114e3883dac734117cfffe0cd)
option(OD_REQUIRE_COMPAT "Require historical firmware for downgrade tests" OFF)
set(archive_dir ${CMAKE_CURRENT_BINARY_DIR}/compat-${compat_pin})
execute_process(COMMAND git cat-file -e ${compat_pin}^{commit}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} RESULT_VARIABLE missing_pin ERROR_QUIET)
if(missing_pin)
    if(OD_REQUIRE_COMPAT)
        message(FATAL_ERROR "Missing historical firmware ${compat_pin}")
    endif()
    message(WARNING "Storage downgrade tests unavailable without history at ${compat_pin}")
    add_test(NAME storage_downgrade COMMAND ${CMAKE_COMMAND} -E echo "missing history")
    set_tests_properties(storage_downgrade PROPERTIES SKIP_REGULAR_EXPRESSION "missing history")
    return()
endif()
if(NOT EXISTS ${archive_dir}/ready)
    file(MAKE_DIRECTORY ${archive_dir})
    execute_process(COMMAND git -C ${CMAKE_CURRENT_SOURCE_DIR}/../.. archive ${compat_pin}
        shared targets/esp32-idf/src targets/esp32-idf/hal targets/nordic-zephyr/src
        COMMAND tar -xf - WORKING_DIRECTORY ${archive_dir} RESULTS_VARIABLE extract)
    if(NOT "${extract}" STREQUAL "0;0")
        message(FATAL_ERROR "Could not extract storage history")
    endif()
    file(WRITE ${archive_dir}/ready "${compat_pin}")
endif()

add_custom_target(storage_compat)
function(storage_fixture board era root)
    set(test od_compat_${board}_${era})
    set(core ${root}/shared/core)
    set(esp ${root}/targets/esp32-idf)
    set(nrf ${root}/targets/nordic-zephyr/src)
    add_executable(${test} compat/records.c od_log_test_stub.c
        ${core}/od_config.c ${core}/od_cmd_flash.c ${core}/od_config_log.c ${core}/od_config_tlv.c ${core}/od_config_store.c
        ${core}/od_cfg_index.c ${core}/od_color.c ${core}/od_flash_record.c
        ${core}/od_imgstore.c ${core}/od_store_mark.c ${core}/od_sec2.c
        ${core}/od_sec2_rec.c ${core}/od_sec2_kdf.c)
    add_dependencies(storage_compat ${test})
    target_sources(${test} PRIVATE ${core}/od_cfg_policy.c ${core}/od_config_asm.c ${core}/od_txq.c)
    target_include_directories(${test} PRIVATE ${core} ${root}/shared/hal ${root}/shared/protocol)
    target_compile_options(${test} PRIVATE -ffunction-sections -fdata-sections -UNDEBUG)
    target_link_options(${test} PRIVATE -Wl,--gc-sections)
    target_link_libraries(${test} PRIVATE OpenSSL::Crypto)
    target_compile_definitions(${test} PRIVATE OD_CAP_IMGSTORE=1 OD_STORE_LEGACY_OWNER=1)
    if(era STREQUAL "old")
        target_compile_definitions(${test} PRIVATE HISTORICAL=1)
    else()
        target_compile_definitions(${test} PRIVATE HISTORICAL=0)
        target_sources(${test} PRIVATE ${core}/od_store_registry.c ${core}/od_store_adopt.c
            ${core}/od_store_display.c ${core}/od_slideshow.c ${core}/od_slideshow_sources.c)
        target_compile_definitions(${test} PRIVATE OD_STORE_REGISTRY=1 OD_CAP_STORE_INVENTORY=1
            OD_CAP_STORE_ADOPT=1 OD_CAP_STORE_DISPLAY=1 OD_CAP_STORE_INITIALIZE=1
            OD_IMGSTORE_DECODE=1 OD_CAP_SLIDESHOW=1 OD_STORE_SLIDESHOW=1 OD_STORE_ORDERED_NAV=1
            OD_STORE_SLIDESHOW_CAPACITY=2 OD_CAP_STORE_WRITE=1 OD_CAP_STORE_ERASE=1 OD_STORE_FACTORY_RESET=1)
    endif()
    if(board STREQUAL "nordic")
        # Compile the actual reload path without pulling the Zephyr BLE stack
        # into the host test. At #317 its NOR power helper is also in this file.
        set(ble ${nrf}/opendisplay_ble.c)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ble}")
        file(READ "${ble}" source)
        set(signature "void opendisplay_ble_reload_config_from_nvm(void)")
        string(FIND "${source}" "\n${signature}\n{" callback)
        set(start ${callback})
        if(era STREQUAL "old")
            string(FIND "${source}" "\nstatic void flash_powerdown_from_config(void)\n{" start)
        endif()
        if(start LESS 0 OR callback LESS start)
            message(FATAL_ERROR "Cannot locate config reload in ${ble}")
        endif()
        string(SUBSTRING "${source}" ${callback} -1 tail)
        string(FIND "${tail}" "\n}\n" end)
        if(end LESS 0)
            message(FATAL_ERROR "Incomplete config reload in ${ble}")
        endif()
        math(EXPR length "${callback} + ${end} + 3 - ${start}")
        string(SUBSTRING "${source}" ${start} ${length} reload)
        set(generated "${CMAKE_CURRENT_BINARY_DIR}/${test}-src")
        file(GENERATE OUTPUT "${generated}/reload.inc" CONTENT "${reload}")
        target_include_directories(${test} PRIVATE "${generated}")
        target_sources(${test} PRIVATE compat/nordic.c compat/settings.c
            ${nrf}/od_hal_nvs.c ${nrf}/od_hal_secret.c ${nrf}/opendisplay_config_storage.c
            ${nrf}/od_cmd_config.c ${nrf}/platform/nrf52840/od_board_nrf52840.c ${nrf}/od_cmd_flash.c
            ${nrf}/od_rail.c ${nrf}/od_carrier_pins.c ${nrf}/opendisplay_config_parser.c
            ${core}/od_flash_nor.c ${core}/od_store_raw.c)
        target_include_directories(${test} PRIVATE fake_zephyr fake_nordic_records ${nrf})
        target_compile_definitions(${test} PRIVATE OD_CONFIG_STORE_LOCKING=1 CONFIG_OD_PLATFORM_NRF52840=1 OD_CARRIER_PINS=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1)
        if(era STREQUAL "new")
            target_sources(${test} PRIVATE ${nrf}/od_hal_nvs_records.c ${nrf}/od_ab_record.c
                ${nrf}/od_store_nordic.c ${nrf}/od_carrier_nor.c)
            target_compile_definitions(${test} PRIVATE CONFIG_OD_CARRIER_NOR=1
                CONFIG_OD_NORDIC_STORE_REGISTRY=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1 OD_RAW_STORE_CONTEXTS=1)
        endif()
    else()
        target_sources(${test} PRIVATE compat/esp.cpp compat/nvs.c fake_esp32/fake_fatfs.cpp fake_esp32/fake_esp32.c
            ${esp}/hal/od_hal_nvs.c ${esp}/hal/od_hal_secret.c
            ${esp}/src/communication.cpp ${esp}/src/od_cmd_app.cpp ${esp}/src/config_parser.cpp
            ${esp}/src/od_store_esp.cpp ${esp}/src/od_cardstore.cpp ${esp}/src/od_store_qualified_esp.cpp
            ${esp}/src/od_flash_nor_esp.cpp ${esp}/hal/od_flash_nor_esp_probe.cpp ${core}/od_odf.c)
        target_include_directories(${test} PRIVATE "$<$<COMPILE_LANGUAGE:CXX>:${CMAKE_CURRENT_SOURCE_DIR}/../../targets/esp32-idf/tools/fake_flash_nor_esp>"
            fake_esp32 ${esp}/src ${esp}/hal)
        target_compile_definitions(${test} PRIVATE OD_XFER_SPLIT_HALVES=1 OD_COMPAT_SD=1 OD_STORE_REPORT_BACKEND=1 OD_SD_TRANSACTION_GUARD=1)
        # Exercise live pin ownership in the real driver. Only the mount and
        # transaction API used by the store belongs to the FatFs fake.
        add_library(${test}_socket OBJECT ${esp}/src/od_sd_esp.cpp)
        target_include_directories(${test}_socket PRIVATE fake_esp32 "$<TARGET_PROPERTY:${test},INCLUDE_DIRECTORIES>")
        target_compile_options(${test}_socket PRIVATE -ffunction-sections -fdata-sections)
        target_compile_definitions(${test}_socket PRIVATE "$<TARGET_PROPERTY:${test},COMPILE_DEFINITIONS>")
        foreach(fn mount guard_available guarded remount_volume check_continuity discard finish yield
                guard_quiesce volume io_failed mounted_present card_changes card_insertions panel_owns_bus
                panel_held lease_latch_current lease_latched card_present_now lease_latch_arm lease_latch_release
                card_identity begin_legacy_mark end_legacy_mark recheck_mark_read)
            target_compile_definitions(${test}_socket PRIVATE od_sd_esp_${fn}=socket_${fn})
        endforeach()
        # Keep displayConfigBusy and displayReloadStore, replacing only the
        # display queue/draw boundary with the byte-checking sinks.
        add_library(${test}_display OBJECT ${esp}/src/display_service.cpp)
        target_include_directories(${test}_display PRIVATE fake_esp32 "$<TARGET_PROPERTY:${test},INCLUDE_DIRECTORIES>")
        target_compile_options(${test}_display PRIVATE -ffunction-sections -fdata-sections)
        target_compile_definitions(${test}_display PRIVATE "$<TARGET_PROPERTY:${test},COMPILE_DEFINITIONS>"
            od_display_from_slot_arm=panel_arm od_store_display_app_check=panel_check
            od_store_display_app_prepare=panel_prepare od_store_display_app_draw_pass=panel_draw
            od_store_display_app_busy=panel_busy od_store_display_app_finish=panel_finish)
        target_sources(${test} PRIVATE $<TARGET_OBJECTS:${test}_socket> $<TARGET_OBJECTS:${test}_display>)
        target_compile_definitions(${test} PRIVATE OPENDISPLAY_HAS_WIFI=1 OD_IDENT_TARGET=OD_IDENT_TARGET_FIRMWARE)
        if(era STREQUAL "new")
            target_sources(${test} PRIVATE ${esp}/hal/od_hal_nvs_store.c ${esp}/src/od_partition_esp.cpp)
            target_compile_definitions(${test} PRIVATE OD_STORE_REGISTRY_SD=1 OD_ESP32_STORE_COEXISTENCE=1
                OD_STORE_RUNTIME_SETTINGS=1 OD_IMGSTORE_PRESERVE_UNKNOWN_LAYOUT=1 OD_STORE_INITIALIZE_GUARD=1)
        else()
            target_sources(${test} PRIVATE ${core}/od_slideshow.c)
            target_compile_definitions(${test} PRIVATE OD_CAP_SLIDESHOW=1)
        endif()
    endif()
endfunction()

foreach(board nordic esp)
    storage_fixture(${board} old ${archive_dir})
    storage_fixture(${board} new ${CMAKE_CURRENT_SOURCE_DIR}/../..)
    add_test(NAME storage_downgrade_${board} COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/compat/boots.py
        ${board} $<TARGET_FILE:od_compat_${board}_old> $<TARGET_FILE:od_compat_${board}_new>)
endforeach()
