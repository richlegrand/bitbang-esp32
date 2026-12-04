# Who may do what: the permission bits, their names, and what each code's role
# grants (bitbang-docs device-access.md). Its own component, and portable C,
# because the settings host tests check rows against the same bits the device
# does, and bitbang_signaling has no linux build.
idf_component_register(
    SRCS "src/bitbang_access.c"
    INCLUDE_DIRS "include"
)
