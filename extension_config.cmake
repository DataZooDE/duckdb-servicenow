# Force C++17 for the whole build (DuckDB caches C++11; see duckdb-sharepoint
# for the GCC weak/strong symbol and MSVC fmt breakages this avoids).
set(CMAKE_CXX_STANDARD 17 CACHE STRING "C++ standard to enforce" FORCE)
set(CMAKE_CXX_STANDARD_REQUIRED ON CACHE BOOL "" FORCE)

find_package(Git QUIET)
execute_process(
    COMMAND ${GIT_EXECUTABLE} describe --tags --always --match v*.*.*
    WORKING_DIRECTORY ${CMAKE_CURRENT_LIST_DIR}
    OUTPUT_VARIABLE SERVICENOW_GIT_DESCRIBE
    OUTPUT_STRIP_TRAILING_WHITESPACE
    ERROR_QUIET)
message(STATUS "servicenow extension version: ${SERVICENOW_GIT_DESCRIBE}")

duckdb_extension_load(servicenow
    SOURCE_DIR ${CMAKE_CURRENT_LIST_DIR}
    EXTENSION_VERSION "${SERVICENOW_GIT_DESCRIBE}"
)
# json: the mock SQL tests read the mock's request log with read_json.
duckdb_extension_load(json)
# icu: session time zones (linked by default on 2.0 only).
duckdb_extension_load(icu)
# parquet: the stories export ServiceNow tables.
duckdb_extension_load(parquet)
