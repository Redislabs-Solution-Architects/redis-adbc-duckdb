# DuckDB's community-extension CI uses these standard targets. Go driver
# development continues to use make -C go.
PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))
EXT_NAME = redis_adbc
EXT_CONFIG = $(PROJ_DIR)extension_config.cmake
# redis_adbc is intentionally dynamically loaded by DuckDB. Ensure `require`
# installs it from the build's local repository instead of skipping the tests.
export DUCKDB_TEST_AUTOLOADING ?= available
# Ask DuckDB 2.0's runner to reject missing requirements. CI also checks the
# final pass/skip counts, covering skips reported only on the runner's stderr.
T ?= "test/*" --fail-require-skip
# On Linux, always link a DuckDB built from source (#26). The loadable
# extension links the DuckDB code it uses statically. DuckDB's prebuilt Linux
# libraries are built with jemalloc, which extension_config.cmake can't turn off
# there, and jemalloc's 2.6 KiB TLS block next to the embedded Go runtime's
# initial-exec TLS stops glibc from loading the extension ("cannot allocate
# memory in static TLS block"). The community registry's builds pass these
# variables when it can download those libraries. BUILD_EXTENSIONS_ONLY goes
# with them: it skips building DuckDB itself. Replace this with the distribution
# workflow's own switch once duckdb/extension-ci-tools#502 adds one.
ifeq ($(shell uname -s),Linux)
override DUCKDB_PREBUILT_LIBRARY :=
override DUCKDB_PREBUILT_EXTENSIONS :=
override BUILD_EXTENSIONS_ONLY :=
endif
include extension-ci-tools/makefiles/duckdb_extension.Makefile
