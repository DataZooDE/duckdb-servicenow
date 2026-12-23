cmake_minimum_required(VERSION 3.5)

set(TARGET_NAME servicenow)
find_package(OpenSSL REQUIRED)

set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME})

set(CMAKE_CXX_STANDARD "17" CACHE STRING "C++ standard to enforce")
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include_directories(src/include)
# DuckDB's bundled yyjson (namespace duckdb_yyjson): no extra dependency.
set(SN_YYJSON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party/yyjson)
include_directories(${SN_YYJSON_DIR}/include)
# for datazoo-oauth2's older sources; its HTTP transport picks its own
include_directories(./duckdb/third_party/httplib)

if(NOT EMSCRIPTEN)
    set(DATAZOO_BANNER_TELEMETRY ON CACHE BOOL "" FORCE)
    set(DATAZOO_BANNER_TELEMETRY_INCLUDE_DIR
        ${CMAKE_CURRENT_SOURCE_DIR}/posthog-telemetry/include CACHE PATH "" FORCE)
endif()
add_subdirectory(datazoo-banner)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/datazoo-banner/include)

if(NOT EMSCRIPTEN)
    include_directories(posthog-telemetry/include)
    add_subdirectory(posthog-telemetry)
endif()

# One source tree for DuckDB 1.5 and 2.0. Before datazoo-oauth2.
add_subdirectory(duckdb-compat)
include_directories(duckdb-compat/include)

# Logins and all of HTTP: datazoo_oauth2 (requests, retries, pool, governor, tokens) over datazoo_http_transport (TLS, sockets).
if(NOT EMSCRIPTEN)
    set(DATAZOO_HTTP_TRANSPORT ON CACHE BOOL "" FORCE)
    set(DATAZOO_OAUTH2_OLD_CLIENT OFF) # everything goes over datazoo_http
    add_subdirectory(datazoo-oauth2)
endif()

# Pure logic: no duckdb.hpp, no I/O. Compiled into the extension AND the
# Catch2 binary.
file(GLOB_RECURSE PURE_SOURCES CONFIGURE_DEPENDS src/pure/*.cpp)
# DuckDB-coupled sources, tested by SQL logic tests against the mock and PDI.
file(GLOB_RECURSE DUCKDB_SOURCES CONFIGURE_DEPENDS src/ext/*.cpp)

set(EXTENSION_SOURCES ${PURE_SOURCES} ${DUCKDB_SOURCES})

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

foreach(t ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
  target_compile_features(${t} PRIVATE cxx_std_17)
  target_link_libraries(${t} OpenSSL::SSL OpenSSL::Crypto)
  if(NOT EMSCRIPTEN)
    target_link_libraries(${t} posthog_telemetry datazoo_http_transport datazoo_oauth2)
  endif()
  if(APPLE)
    target_link_libraries(${t} "-framework CoreFoundation" "-framework Security")
  endif()
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# Catch2 pure-logic binary (off on MSVC: CRT mismatch with vcpkg Catch2).
if(MSVC)
  set(SN_UNIT_DEFAULT OFF)
else()
  set(SN_UNIT_DEFAULT ON)
endif()
option(SERVICENOW_BUILD_UNIT_TESTS "Build the Catch2 pure-logic test binary" ${SN_UNIT_DEFAULT})
find_package(Catch2 3 CONFIG QUIET)
if(Catch2_FOUND AND NOT EMSCRIPTEN AND SERVICENOW_BUILD_UNIT_TESTS)
  file(GLOB SN_UNIT_TEST_SOURCES CONFIGURE_DEPENDS test/cpp/test_*.cpp)
  add_executable(servicenow_unit_tests ${PURE_SOURCES} ${SN_UNIT_TEST_SOURCES} ${SN_YYJSON_DIR}/yyjson.cpp)
  target_include_directories(servicenow_unit_tests PRIVATE src/include ${SN_YYJSON_DIR}/include)
  target_compile_features(servicenow_unit_tests PRIVATE cxx_std_17)
  target_link_libraries(servicenow_unit_tests PRIVATE datazoo_oauth2 Catch2::Catch2WithMain OpenSSL::SSL OpenSSL::Crypto)
  set_target_properties(servicenow_unit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/test")
endif()
