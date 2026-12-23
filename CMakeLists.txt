cmake_minimum_required(VERSION 3.15...3.29)
if(POLICY CMP0135)
  cmake_policy(SET CMP0135 NEW)
endif()
project(redis_adbc LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(WIN32 OR EMSCRIPTEN)
  message(FATAL_ERROR "redis_adbc currently supports native Linux and macOS builds")
endif()
set(REDIS_ADBC_DRIVER_DIR "${CMAKE_CURRENT_SOURCE_DIR}/driver/go" CACHE PATH "Redis ADBC Go module")
if(NOT EXISTS "${REDIS_ADBC_DRIVER_DIR}/go.mod")
  message(FATAL_ERROR "Initialize the pinned driver submodule: git submodule update --init driver")
endif()
include(duckdb-extension/go-toolchain.cmake)
find_package(Threads REQUIRED)

# Use the embedded driver's release for ADBC metadata and Redis CLIENT SETINFO.
# A shallow submodule may have no tags. In that case the extension version
# identifies the driver only if the source matches the recorded submodule pin.
set(REDIS_GO_VERSION_FLAGS "")
if(GIT_EXECUTABLE)
  execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${REDIS_ADBC_DRIVER_DIR}"
                  describe --tags --exact-match --match "v[0-9]*" HEAD
                  OUTPUT_VARIABLE REDIS_DRIVER_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT REDIS_DRIVER_VERSION)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${REDIS_ADBC_DRIVER_DIR}" rev-parse --verify HEAD
                    OUTPUT_VARIABLE REDIS_DRIVER_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${CMAKE_CURRENT_SOURCE_DIR}" rev-parse --verify HEAD:driver
                    OUTPUT_VARIABLE REDIS_PINNED_REVISION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(REDIS_DRIVER_REVISION AND REDIS_DRIVER_REVISION STREQUAL REDIS_PINNED_REVISION)
      string(REGEX MATCH "^v[0-9]+\\.[0-9]+\\.[0-9]+" REDIS_DRIVER_VERSION
             "${DUCKDB_EXTENSION_REDIS_ADBC_EXT_VERSION}")
    endif()
  endif()
  if(REDIS_DRIVER_VERSION MATCHES "^v[0-9]+\\.[0-9]+\\.[0-9]+$")
    set(REDIS_GO_VERSION_FLAGS "-X github.com/adbc-drivers/driverbase-go/driverbase.infoDriverVersion=${REDIS_DRIVER_VERSION}")
  endif()
endif()

# The driver and Go runtime are embedded in the extension: no driver manager,
# manifest, separate driver library, or adbc_scanner installation is required
# at runtime. The static extension and macOS link the driver as a Go archive.
# The Linux loadable extension embeds it as a Go shared library instead and
# loads that at LOAD time (see duckdb-extension/redis_adbc_driver.cpp).
file(GLOB_RECURSE REDIS_GO_SOURCES CONFIGURE_DEPENDS
     "${REDIS_ADBC_DRIVER_DIR}/*.go"
     "${REDIS_ADBC_DRIVER_DIR}/pkg/*.c"
     "${REDIS_ADBC_DRIVER_DIR}/pkg/*.h"
     "${REDIS_ADBC_DRIVER_DIR}/internal/cuda/*.c"
     "${REDIS_ADBC_DRIVER_DIR}/internal/cuda/*.h")
set(REDIS_GO_ARCHIVE "${CMAKE_CURRENT_BINARY_DIR}/libredis_adbc_driver.a")
add_custom_command(
  OUTPUT "${REDIS_GO_ARCHIVE}"
  COMMAND "${CMAKE_COMMAND}" -E env CGO_ENABLED=1
          "GOARCH=${REDIS_GO_ARCH}" "GOTOOLCHAIN=local"
          "MACOSX_DEPLOYMENT_TARGET=15.0"
          "CC=${CMAKE_C_COMPILER}" "CXX=${CMAKE_CXX_COMPILER}"
          "${REDIS_GO_EXECUTABLE}" build -buildmode=c-archive -tags driverlib,duckdb
          -trimpath "-ldflags=${REDIS_GO_VERSION_FLAGS}" -o "${REDIS_GO_ARCHIVE}" ./pkg
  WORKING_DIRECTORY "${REDIS_ADBC_DRIVER_DIR}"
  DEPENDS ${REDIS_GO_SOURCES} "${REDIS_ADBC_DRIVER_DIR}/go.mod" "${REDIS_ADBC_DRIVER_DIR}/go.sum"
  COMMENT "Building the embedded Redis ADBC driver and Go runtime")
add_custom_target(redis_adbc_driver DEPENDS "${REDIS_GO_ARCHIVE}")

set(REDIS_TLS_CHECK "${CMAKE_CURRENT_SOURCE_DIR}/duckdb-extension/check_static_tls.cmake")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # The Go runtime's initial-exec TLS must fit glibc's static TLS reserve.
  set(REDIS_GO_SHARED "${CMAKE_CURRENT_BINARY_DIR}/libredis_adbc_driver_shared.so")
  add_custom_command(
    OUTPUT "${REDIS_GO_SHARED}"
    COMMAND "${CMAKE_COMMAND}" -E env CGO_ENABLED=1
            "GOARCH=${REDIS_GO_ARCH}" "GOTOOLCHAIN=local"
            "CC=${CMAKE_C_COMPILER}" "CXX=${CMAKE_CXX_COMPILER}"
            "${REDIS_GO_EXECUTABLE}" build -buildmode=c-shared -tags driverlib,duckdb
            -trimpath "-ldflags=-s -w ${REDIS_GO_VERSION_FLAGS}" -o "${REDIS_GO_SHARED}" ./pkg
    COMMAND "${CMAKE_COMMAND}" "-DBINARY=${REDIS_GO_SHARED}" -DTLS_LIMIT=512 -P "${REDIS_TLS_CHECK}"
    WORKING_DIRECTORY "${REDIS_ADBC_DRIVER_DIR}"
    DEPENDS ${REDIS_GO_SOURCES} "${REDIS_ADBC_DRIVER_DIR}/go.mod" "${REDIS_ADBC_DRIVER_DIR}/go.sum"
            "${REDIS_TLS_CHECK}"
    COMMENT "Building the embedded Redis ADBC driver library and Go runtime"
    VERBATIM)
  add_custom_target(redis_adbc_driver_shared DEPENDS "${REDIS_GO_SHARED}")
  set_source_files_properties(duckdb-extension/embedded_driver.c PROPERTIES
    OBJECT_DEPENDS "${REDIS_GO_SHARED}"
    COMPILE_DEFINITIONS "REDIS_ADBC_EMBEDDED_DRIVER_PATH=\"${REDIS_GO_SHARED}\"")
endif()

include_directories(duckdb-extension/include "${REDIS_ADBC_DRIVER_DIR}/pkg")
set(REDIS_EXTENSION_SOURCES duckdb-extension/redis_adbc_extension.cpp duckdb-extension/redis_adbc_driver.cpp)
build_static_extension(redis_adbc ${REDIS_EXTENSION_SOURCES})
build_loadable_extension(redis_adbc "" ${REDIS_EXTENSION_SOURCES})
foreach(target redis_adbc_extension redis_adbc_loadable_extension)
  if(COMMAND duckdb_extension_statically_link)
    target_compile_definitions(${target} PRIVATE REDIS_ADBC_DUCKDB_V2)
  endif()
  if(target STREQUAL "redis_adbc_loadable_extension" AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_dependencies(${target} redis_adbc_driver_shared)
    target_sources(${target} PRIVATE duckdb-extension/embedded_driver.c)
    target_compile_definitions(${target} PRIVATE REDIS_ADBC_EMBEDDED_DRIVER)
  else()
    add_dependencies(${target} redis_adbc_driver)
    target_link_libraries(${target} "${REDIS_GO_ARCHIVE}")
  endif()
  target_link_libraries(${target} Threads::Threads ${CMAKE_DL_LIBS})
  if(APPLE)
    target_compile_options(${target} PRIVATE -mmacosx-version-min=15.0)
    target_link_options(${target} PRIVATE -mmacosx-version-min=15.0)
    target_link_libraries(${target} "-framework CoreFoundation" "-framework Security" resolv)
  endif()
endforeach()
# The extension itself must not use initial-exec TLS, or glibc would need its
# whole TLS block, jemalloc's included, in the static reserve (see
# duckdb-extension/check_static_tls.cmake). Fail the build rather than ship a
# binary that can't be loaded.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  if(CMAKE_READELF)
    set(redis_readelf "${CMAKE_READELF}")
  else()
    find_program(REDIS_READELF NAMES readelf llvm-readelf)
    set(redis_readelf "${REDIS_READELF}")
  endif()
  if(redis_readelf)
    add_custom_command(
      TARGET redis_adbc_loadable_extension POST_BUILD
      COMMAND "${CMAKE_COMMAND}" "-DBINARY=$<TARGET_FILE:redis_adbc_loadable_extension>"
              "-DREADELF=${redis_readelf}" -P "${REDIS_TLS_CHECK}"
      VERBATIM)
  else()
    message(WARNING "readelf not found: not checking that redis_adbc avoids initial-exec TLS")
  endif()
endif()
