find_package(Catch2 3 CONFIG REQUIRED)

# Every module keeps its tests in tests/<module>/; the glob collects them all
# into one runner so nobody edits this file to add a test.
file(GLOB_RECURSE STRATA_TEST_SOURCES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp)
add_executable(strata_tests ${STRATA_TEST_SOURCES})
target_link_libraries(strata_tests PRIVATE strata_engine Catch2::Catch2WithMain)
target_include_directories(strata_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${PROJECT_SOURCE_DIR}/parsers)
target_compile_definitions(strata_tests PRIVATE STRATA_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures")

include(Catch)
catch_discover_tests(strata_tests)
