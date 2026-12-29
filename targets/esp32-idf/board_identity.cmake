# READ_IDENT selects the release image for host updates: a debug build reports its release build.
string(REGEX REPLACE "-debug$" "" OD_IDENT_BOARD "${OD_BOARD}")
