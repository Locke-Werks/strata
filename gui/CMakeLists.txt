find_package(Qt6 REQUIRED COMPONENTS Widgets)
qt_standard_project_setup()

file(GLOB STRATA_GUI_SOURCES CONFIGURE_DEPENDS *.cpp *.hpp)
qt_add_executable(strata_gui WIN32 ${STRATA_GUI_SOURCES})
set_target_properties(strata_gui PROPERTIES OUTPUT_NAME StrataGui)
target_link_libraries(strata_gui PRIVATE strata_engine Qt6::Widgets)
