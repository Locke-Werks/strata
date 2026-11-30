# Registers the sparse package for the current user. Run by the installer as
# the real user, because package registration is per-user.
add_executable(strata_register WIN32 StrataRegister.cpp)
set_target_properties(strata_register PROPERTIES OUTPUT_NAME StrataRegister)
# No console window flashing up behind the installer, but wmain for argv.
target_link_options(strata_register PRIVATE /ENTRY:wmainCRTStartup)
target_link_libraries(strata_register PRIVATE windowsapp shlwapi)
