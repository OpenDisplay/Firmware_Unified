# Seeed reTerminal E1001 to E1004 and Sticky -- ESP32-S3R8 (8 MB OPI PSRAM) + 32 MB QSPI flash.
# From platformio.ini env:esp32-s3-N32R8-extuart.
#
# Two differences from s3-n32r8, both deliberate and both from the source env:
#
#   * NO OPENDISPLAY_FASTEPD. These panels are SPI panels driven from the config's drive packets,
#     or sit behind an IT8951, which has its own driver -- env:esp32-s3-N32R8-extuart does not list the FastEPD lib_dep either.
#   * Console on the onboard CH343P USB-UART (GPIO43/44), not native USB-CDC.
set(OD_IDF_TARGET esp32s3)
set(OD_PARTITION_CSV partitions/default_32MB_stores.csv)
set(OD_SDKCONFIG_FRAGMENTS
    sdkconfig.defaults.esp32s3
    boards/s3-n32r8.sdkconfig
    boards/_extuart.sdkconfig
    boards/_lightsleep.sdkconfig)

set(OD_BOARD_DEFINES
    OPENDISPLAY_ENABLE_WIFI
    BOARD_HAS_PSRAM
    OPENDISPLAY_LOG_UART
    OPENDISPLAY_LOG_UART_RX=44
    OPENDISPLAY_LOG_UART_TX=43
    OD_ESP32_MIN_FLASH_BYTES=0x2000000u
    OD_ESP32_LOW_BATTERY=1
)
