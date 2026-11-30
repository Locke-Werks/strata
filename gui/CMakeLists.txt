find_package(Qt6 REQUIRED COMPONENTS Widgets Concurrent)
qt_standard_project_setup()

file(GLOB STRATA_GUI_SOURCES CONFIGURE_DEPENDS *.cpp *.hpp)
set(STRATA_GUI_RC)
if(WIN32)
  set(STRATA_GUI_RC strata.rc)
endif()
qt_add_executable(strata_gui WIN32 ${STRATA_GUI_SOURCES} ${STRATA_GUI_RC})
set_target_properties(strata_gui PROPERTIES OUTPUT_NAME StrataGui)
target_link_libraries(strata_gui PRIVATE strata_engine Qt6::Widgets Qt6::Concurrent)
target_compile_definitions(strata_gui PRIVATE
  STRATA_VER_MAJOR=${PROJECT_VERSION_MAJOR}
  STRATA_VER_MINOR=${PROJECT_VERSION_MINOR}
  STRATA_VER_PATCH=${PROJECT_VERSION_PATCH})

# The PNG rides along because the .ico decoder is a plugin that a stripped
# deployment may lack; the window icon falls back to it.
qt_add_resources(strata_gui strata_assets
  PREFIX "/"
  BASE "${CMAKE_SOURCE_DIR}/assets"
  FILES "${CMAKE_SOURCE_DIR}/assets/strata.ico" "${CMAKE_SOURCE_DIR}/assets/strata.png")
