file(GLOB STRATA_CLI_SOURCES CONFIGURE_DEPENDS *.cpp)
if(WIN32)
  list(APPEND STRATA_CLI_SOURCES strata.rc)
  set_source_files_properties(strata.rc PROPERTIES COMPILE_DEFINITIONS
    "STRATA_VER_MAJOR=${PROJECT_VERSION_MAJOR};STRATA_VER_MINOR=${PROJECT_VERSION_MINOR};STRATA_VER_PATCH=${PROJECT_VERSION_PATCH}")
endif()
add_executable(strata_cli ${STRATA_CLI_SOURCES})
set_target_properties(strata_cli PROPERTIES OUTPUT_NAME strata)
target_link_libraries(strata_cli PRIVATE strata_engine)
