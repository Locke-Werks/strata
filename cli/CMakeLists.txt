file(GLOB STRATA_CLI_SOURCES CONFIGURE_DEPENDS *.cpp)
add_executable(strata_cli ${STRATA_CLI_SOURCES})
set_target_properties(strata_cli PROPERTIES OUTPUT_NAME strata)
target_link_libraries(strata_cli PRIVATE strata_engine)
