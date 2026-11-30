# Explorer context-menu handler (IExplorerCommand), registered through a
# sparse MSIX package so it appears in the Windows 11 top-level menu.
add_library(strata_shell SHARED StrataShell.cpp StrataShell.def)
set_target_properties(strata_shell PROPERTIES OUTPUT_NAME StrataShell)
target_link_libraries(strata_shell PRIVATE shlwapi runtimeobject)
# C4324 comes from padding inside the SDK's own wrl/module.h.
target_compile_options(strata_shell PRIVATE /wd4324)

add_subdirectory(register)

find_program(STRATA_POWERSHELL NAMES pwsh powershell)
if(STRATA_POWERSHELL)
  # Not part of ALL: makeappx is only needed when packaging a release. The
  # publisher defaults inside the script; STRATA_MSIX_PUBLISHER overrides it.
  add_custom_target(strata_sparse_msix
    COMMAND ${STRATA_POWERSHELL} -NoProfile -ExecutionPolicy Bypass
      -File ${CMAKE_CURRENT_SOURCE_DIR}/package/build-sparse.ps1
      -Version ${PROJECT_VERSION}.0
      -OutDir ${CMAKE_RUNTIME_OUTPUT_DIRECTORY}
    VERBATIM)
endif()
