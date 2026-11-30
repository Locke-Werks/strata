# Explorer context-menu handler (IExplorerCommand), registered through a
# sparse MSIX package so it appears in the Windows 11 top-level menu.
file(GLOB STRATA_SHELL_SOURCES CONFIGURE_DEPENDS *.cpp *.def)
if(STRATA_SHELL_SOURCES)
  add_library(strata_shell SHARED ${STRATA_SHELL_SOURCES})
  set_target_properties(strata_shell PROPERTIES OUTPUT_NAME StrataShell)
  target_link_libraries(strata_shell PRIVATE shlwapi runtimeobject)
endif()
