# Bench build with debug logging on GPIO43/44.
include(${CMAKE_CURRENT_LIST_DIR}/s3-n32r8-extuart.cmake)
list(APPEND OD_BOARD_DEFINES OD_LOG_LEVEL=OD_LOG_DEBUG)
