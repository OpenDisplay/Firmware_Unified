# Last single-store production defaults before EN04 enablement and ESP32 partition discovery.
set(compat_pin e7c5f1a590129dd1a31baf2cebfe094b5ce3c962)
set(archive_dir ${CMAKE_CURRENT_BINARY_DIR}/compat-${compat_pin})
execute_process(COMMAND git cat-file -e ${compat_pin}^{commit}
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR} RESULT_VARIABLE missing_pin ERROR_QUIET)
if(missing_pin)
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
        target_sources(${test} PRIVATE compat/nordic.c ${nrf}/platform/nrf52840/od_board_nrf52840.c ${nrf}/od_cmd_flash.c
            ${nrf}/od_rail.c ${nrf}/od_carrier_pins.c ${nrf}/opendisplay_config_parser.c
            ${core}/od_flash_nor.c ${core}/od_store_raw.c)
        target_include_directories(${test} PRIVATE fake_zephyr ${nrf})
        target_compile_definitions(${test} PRIVATE CONFIG_OD_PLATFORM_NRF52840=1 OD_CARRIER_PINS=1 OD_IMGSTORE_WRITE_ONCE_HEADER=1)
        if(era STREQUAL "new")
            target_sources(${test} PRIVATE ${nrf}/od_store_nordic.c ${nrf}/od_carrier_nor.c)
            target_compile_definitions(${test} PRIVATE CONFIG_OD_CARRIER_NOR=1
                CONFIG_OD_NORDIC_STORE_REGISTRY=1 CONFIG_OD_NORDIC_STORE_QUALIFIED=1 OD_RAW_STORE_CONTEXTS=1)
        endif()
    else()
        target_sources(${test} PRIVATE compat/esp.cpp fake_esp32/fake_fatfs.cpp
            ${esp}/src/od_store_esp.cpp ${esp}/src/od_cardstore.cpp ${esp}/src/od_store_qualified_esp.cpp
            ${esp}/src/od_flash_nor_esp.cpp ${esp}/hal/od_flash_nor_esp_probe.cpp ${core}/od_odf.c)
        target_include_directories(${test} PRIVATE ../../targets/esp32-idf/tools/fake_flash_nor_esp
            fake_esp32 ${esp}/src ${esp}/hal)
        target_compile_definitions(${test} PRIVATE OD_STORE_REPORT_BACKEND=1 OD_SD_TRANSACTION_GUARD=1)
        # GPIO ownership needs the actual SD driver in place of the FatFs bench's mount fake.
        set(pins od_compat_pins_${era})
        add_executable(${pins} esp32_sd_test.cpp fake_esp32/fake_esp32.c od_log_test_stub.c
            ${esp}/src/od_sd_esp.cpp ${esp}/src/config_parser.cpp ${esp}/src/od_display_esp.cpp
            ${core}/od_config.c ${core}/od_config_log.c ${core}/od_config_tlv.c ${core}/od_flash_record.c)
        target_include_directories(${pins} PRIVATE fake_esp32 ${esp}/src ${esp}/hal
            ${core} ${root}/shared/hal ${root}/shared/protocol)
        target_compile_definitions(${pins} PRIVATE OD_SD_SELF_CHECK=1 OD_SD_TRANSACTION_GUARD=1
            OD_IDENT_TARGET=OD_IDENT_TARGET_FIRMWARE OD_COMPAT_PINS=1)
        target_compile_options(${pins} PRIVATE -ffunction-sections -fdata-sections)
        target_link_options(${pins} PRIVATE -Wl,--gc-sections -Wl,--wrap=spi_bus_free)
        if(era STREQUAL "new")
            target_compile_definitions(${pins} PRIVATE OD_ESP32_STORE_COEXISTENCE=1)
            target_sources(${test} PRIVATE ${esp}/src/od_partition_esp.cpp)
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
    if(board STREQUAL "esp")
        set(pin_tests $<TARGET_FILE:od_compat_pins_old> $<TARGET_FILE:od_compat_pins_new>)
    endif()
    add_test(NAME storage_downgrade_${board} COMMAND python3 ${CMAKE_CURRENT_SOURCE_DIR}/compat/boots.py
        ${board} $<TARGET_FILE:od_compat_${board}_old> $<TARGET_FILE:od_compat_${board}_new> ${pin_tests})
endforeach()
