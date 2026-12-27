# Sysbuild runs before the app CMakeLists; BOARD_ROOT must be set here
# so out-of-tree boards under ../boards/ are visible.
list(APPEND BOARD_ROOT ${CMAKE_CURRENT_LIST_DIR}/..)

# zephyr_get can drop empty values before the application sees them.
include(${CMAKE_CURRENT_LIST_DIR}/../../../shared/profiles.cmake)
foreach(name OD_CAP_BLE_CLAIM_V2 zephyr_OD_CAP_BLE_CLAIM_V2)
  if(DEFINED ${name})
    od_check_ble_claim_option("${${name}}")
  endif()
endforeach()
