# READ_IDENT selects the release image for host updates. The N32R8 external-UART
# debug selector has the partition layout of the reTerminal release, not of the unsuffixed one.
if(OD_BOARD STREQUAL "s3-n32r8-extuart-debug")
    set(OD_IDENT_BOARD "s3-n32r8-reterminal")
else()
    string(REGEX REPLACE "-debug$" "" OD_IDENT_BOARD "${OD_BOARD}")
endif()
