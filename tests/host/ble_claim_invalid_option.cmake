cmake_minimum_required(VERSION 3.16)
include("${CMAKE_CURRENT_LIST_DIR}/../../shared/profiles.cmake")
# Reject the typo before attempting to configure any target.
od_ble_claim_profile(unused)
