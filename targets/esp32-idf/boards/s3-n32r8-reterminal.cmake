# reTerminal E1001, E1003, E1004 and Sticky. New installations require a physically verified 32 MiB module.
include(${CMAKE_CURRENT_LIST_DIR}/s3-n32r8-extuart.cmake)
list(APPEND OD_BOARD_DEFINES OPENDISPLAY_FASTEPD OD_ESP32_MIN_FLASH_BYTES=0x2000000u)
