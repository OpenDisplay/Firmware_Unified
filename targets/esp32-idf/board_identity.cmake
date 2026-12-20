# READ_IDENT selects the release image for host updates. The N32R8 external-UART
# debug selector builds for E1001, while the unsuffixed selector builds for Sticky.
if(OD_BOARD STREQUAL "s3-n32r8-extuart-debug")
    set(OD_IDENT_BOARD "s3-n32r8-e1001")
else()
    string(REGEX REPLACE "-debug$" "" OD_IDENT_BOARD "${OD_BOARD}")
endif()
