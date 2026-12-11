# The embedded driver builds with exactly this Go release (GOTOOLCHAIN=local),
# which must be at least the `go` version in the driver's go/go.mod. Go 1.27
# requires macOS 13+. Older Go versions in DuckDB's extension build images
# cannot bootstrap this module themselves. Downloads stay in the build
# directory and are verified against go.dev hashes.
set(REDIS_GO_VERSION 1.27.5)
file(STRINGS "${REDIS_ADBC_DRIVER_DIR}/go.mod" REDIS_GO_MOD_DIRECTIVE REGEX "^go [0-9]")
string(REGEX REPLACE "^go ([0-9.]+).*" "\\1" REDIS_GO_REQUIRED "${REDIS_GO_MOD_DIRECTIVE}")
if(NOT REDIS_GO_REQUIRED MATCHES "^[0-9]+(\\.[0-9]+)*$")
  message(FATAL_ERROR "Cannot read the go directive of ${REDIS_ADBC_DRIVER_DIR}/go.mod")
endif()
if(REDIS_GO_REQUIRED VERSION_GREATER REDIS_GO_VERSION)
  message(FATAL_ERROR
    "The driver's go.mod requires Go ${REDIS_GO_REQUIRED}, but "
    "duckdb-extension/go-toolchain.cmake pins Go ${REDIS_GO_VERSION}. Pin that "
    "Go release and its go.dev SHA-256 hashes there.")
endif()

include(FetchContent)
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin")
  set(REDIS_GO_OS darwin)
elseif(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
  set(REDIS_GO_OS linux)
else()
  message(FATAL_ERROR "Unsupported Go build host: ${CMAKE_HOST_SYSTEM_NAME}")
endif()
if(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
  set(REDIS_GO_HOST_ARCH arm64)
elseif(CMAKE_HOST_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$")
  set(REDIS_GO_HOST_ARCH amd64)
else()
  message(FATAL_ERROR "Unsupported Go build host: ${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
set(REDIS_GO_HASH_darwin_amd64 830cfc7aa9cac957f03908131bee2a0e0e5d5b22f1596e2b5dcdd8740e1ee597)
set(REDIS_GO_HASH_darwin_arm64 fc3e42ad253316ca380b8c79650e5949a2070035240bcba14020400eef19d2b0)
set(REDIS_GO_HASH_linux_amd64 174b28eaedab04ef98bf14ee72d24122d14f66fcde618c76028b61d9f88fff91)
set(REDIS_GO_HASH_linux_arm64 6646f0fca41f88090aef3ebbfc2b93a80b33c329f16f8a140302809eea0ebbdb)
FetchContent_Declare(redis_go
  URL "https://go.dev/dl/go${REDIS_GO_VERSION}.${REDIS_GO_OS}-${REDIS_GO_HOST_ARCH}.tar.gz"
  URL_HASH "SHA256=${REDIS_GO_HASH_${REDIS_GO_OS}_${REDIS_GO_HOST_ARCH}}")
FetchContent_MakeAvailable(redis_go)
set(REDIS_GO_EXECUTABLE "${redis_go_SOURCE_DIR}/bin/go")

# macOS CI can cross-compile an Intel binary on an Apple Silicon host.
set(REDIS_GO_TARGET_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
if(APPLE AND OSX_BUILD_ARCH)
  set(REDIS_GO_TARGET_ARCH "${OSX_BUILD_ARCH}")
elseif(APPLE AND CMAKE_OSX_ARCHITECTURES)
  set(REDIS_GO_TARGET_ARCH "${CMAKE_OSX_ARCHITECTURES}")
endif()
if(REDIS_GO_TARGET_ARCH MATCHES "^(arm64|aarch64)$")
  set(REDIS_GO_ARCH arm64)
elseif(REDIS_GO_TARGET_ARCH MATCHES "^(x86_64|AMD64)$")
  set(REDIS_GO_ARCH amd64)
else()
  message(FATAL_ERROR "Unsupported Go target: ${REDIS_GO_TARGET_ARCH}")
endif()
