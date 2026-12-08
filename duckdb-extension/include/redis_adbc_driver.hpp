// Copyright (c) 2026 ADBC Drivers Contributors
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "adbc.h"

#include <string>

namespace redis_adbc {

// The two driver functions the extension calls. Everything else goes through
// the AdbcDriver table that init fills in.
struct DriverFunctions {
  AdbcStatusCode (*init)(int version, void *driver, AdbcError *error) = nullptr;
  AdbcStatusCode (*validate_read_query)(const char *query, AdbcError *error) = nullptr;
};

// Returns the embedded driver's functions, loading the driver on the first
// call. Returns nullptr and sets error if it can't be loaded; later calls
// return the same result. Thread-safe.
const DriverFunctions *LoadDriver(std::string &error);

} // namespace redis_adbc
