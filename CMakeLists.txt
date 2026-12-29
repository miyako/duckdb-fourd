cmake_minimum_required(VERSION 3.5...3.29)

set(TARGET_NAME fourd)
set(EXTENSION_NAME ${TARGET_NAME}_extension)
set(LOADABLE_EXTENSION_NAME ${TARGET_NAME}_loadable_extension)

project(${TARGET_NAME} LANGUAGES C CXX)

find_package(OpenSSL REQUIRED)

# SQLlib_4D is compiled in from its sources, unmodified.
set(FOURD_CLIENT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party/SQLlib_4D/lib4d_sql)
set(FOURD_CLIENT_SOURCES
    ${FOURD_CLIENT_DIR}/base64.c
    ${FOURD_CLIENT_DIR}/communication.c
    ${FOURD_CLIENT_DIR}/fourd.c
    ${FOURD_CLIENT_DIR}/fourd_interne.c
    ${FOURD_CLIENT_DIR}/fourd_type.c
    ${FOURD_CLIENT_DIR}/sqlstate.c
    ${FOURD_CLIENT_DIR}/utils.c)

include_directories(src/include)

set(EXTENSION_SOURCES
    src/fourd_catalog.cpp
    src/fourd_connection.cpp
    src/fourd_extension.cpp
    src/fourd_filter.cpp
    src/fourd_query.cpp
    src/fourd_scan.cpp
    src/fourd_storage.cpp
    src/fourd_types.cpp
    ${FOURD_CLIENT_SOURCES})

build_static_extension(${TARGET_NAME} ${EXTENSION_SOURCES})
build_loadable_extension(${TARGET_NAME} " " ${EXTENSION_SOURCES})

foreach(target ${EXTENSION_NAME} ${LOADABLE_EXTENSION_NAME})
  target_include_directories(${target} PRIVATE ${FOURD_CLIENT_DIR})
  target_compile_definitions(${target} PRIVATE FOURD_WITH_TLS)
  if(MSVC)
    target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
  endif()
  target_link_libraries(${target} OpenSSL::SSL OpenSSL::Crypto)
  if(WIN32)
    target_link_libraries(${target} ws2_32 crypt32)
  endif()
endforeach()

install(
  TARGETS ${EXTENSION_NAME}
  EXPORT "${DUCKDB_EXPORT_SET}"
  LIBRARY DESTINATION "${INSTALL_LIB_DIR}"
  ARCHIVE DESTINATION "${INSTALL_LIB_DIR}")

# Unit tests of what needs no server: cmake -DFOURD_UNIT_TESTS=ON
option(FOURD_UNIT_TESTS "Build the unit tests of fourd-duckdb" OFF)
if(FOURD_UNIT_TESTS)
  add_executable(fourd_unit_tests test/unit/unit_tests.cpp)
  target_link_libraries(fourd_unit_tests ${EXTENSION_NAME} duckdb_static)
  set_target_properties(fourd_unit_tests PROPERTIES RUNTIME_OUTPUT_DIRECTORY
                                                    ${CMAKE_BINARY_DIR}/test)
endif()
