// Copyright (c) 2026 ADBC Drivers Contributors
// SPDX-License-Identifier: Apache-2.0
#include "redis_adbc_driver.hpp"

#ifndef REDIS_ADBC_EMBEDDED_DRIVER

// The driver's Go archive is linked into this binary.
extern "C" {
AdbcStatusCode AdbcDriverRedisInit(int version, void *driver, AdbcError *error);
AdbcStatusCode RedisDuckDBValidateReadQuery(const char *query, AdbcError *error);
}

namespace redis_adbc {

const DriverFunctions *LoadDriver(std::string &) {
  static const DriverFunctions functions = [] {
    DriverFunctions result;
    result.init = AdbcDriverRedisInit;
    result.validate_read_query = RedisDuckDBValidateReadQuery;
    return result;
  }();
  return &functions;
}

} // namespace redis_adbc

#else

// The Linux loadable extension can't link the Go driver. Go's runtime uses
// initial-exec TLS, which makes glibc place the whole TLS block of the shared
// object containing it in the small static TLS reserve left for dlopen (about
// 1.6 KiB on glibc 2.39). DuckDB's prebuilt libraries, which the community
// registry links, add jemalloc's 2.6 KiB block to the extension and overflow
// it (#26). So the driver is built as its own shared library, embedded in the
// extension (embedded_driver.c) and loaded from an anonymous in-memory file.
// Only its 16-byte TLS block then needs the reserve.

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef MFD_EXEC
#define MFD_EXEC 0x0010U
#endif

extern "C" {
extern const char redis_adbc_embedded_driver_start[];
extern const char redis_adbc_embedded_driver_end[];
}

namespace redis_adbc {
namespace {

std::string ErrnoMessage(const std::string &what) {
  return what + ": " + std::strerror(errno);
}

bool WriteDriver(int fd, std::string &error) {
  const char *data = redis_adbc_embedded_driver_start;
  size_t remaining = size_t(redis_adbc_embedded_driver_end - redis_adbc_embedded_driver_start);
  while (remaining > 0) {
    ssize_t written = write(fd, data, remaining);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      error = ErrnoMessage("write");
      return false;
    }
    data += written;
    remaining -= size_t(written);
  }
  return true;
}

void *Open(const std::string &path, std::string &error) {
  void *handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) {
    const char *message = dlerror();
    error = message ? message : "dlopen failed";
  }
  return handle;
}

// An anonymous in-memory file, opened through /proc.
void *OpenFromMemory(std::string &error) {
  int fd = int(syscall(SYS_memfd_create, "redis_adbc_driver", MFD_CLOEXEC | MFD_EXEC));
  if (fd < 0 && errno == EINVAL) {
    // Kernels before 6.3 don't know MFD_EXEC; their memfds are executable.
    fd = int(syscall(SYS_memfd_create, "redis_adbc_driver", MFD_CLOEXEC));
  }
  if (fd < 0) {
    error = ErrnoMessage("memfd_create");
    return nullptr;
  }
  void *handle = nullptr;
  if (WriteDriver(fd, error)) {
    handle = Open("/proc/self/fd/" + std::to_string(fd), error);
  }
  close(fd);
  return handle;
}

// A private temporary file, removed once loaded: for systems that forbid
// executable memfds (vm.memfd_noexec=2, some SELinux policies) or don't
// mount /proc. The directory must allow executables.
void *OpenFromTemporaryFile(std::string &error) {
  const char *directory = std::getenv("TMPDIR");
  if (!directory || !*directory) {
    directory = "/tmp";
  }
  std::string pattern = std::string(directory) + "/redis_adbc_driver.XXXXXX";
  std::vector<char> path(pattern.begin(), pattern.end());
  path.push_back('\0');
  int fd = mkostemp(path.data(), O_CLOEXEC);
  if (fd < 0) {
    error = ErrnoMessage(std::string("creating a file in ") + directory);
    return nullptr;
  }
  void *handle = nullptr;
  if (WriteDriver(fd, error)) {
    handle = Open(path.data(), error);
  }
  unlink(path.data());
  close(fd);
  return handle;
}

struct LoadedDriver {
  DriverFunctions functions;
  std::string error;
};

LoadedDriver Load() {
  LoadedDriver result;
  std::string memory_error;
  std::string file_error;
  void *handle = OpenFromMemory(memory_error);
  if (!handle) {
    handle = OpenFromTemporaryFile(file_error);
  }
  if (!handle) {
    result.error = "couldn't load the embedded Redis ADBC driver library from memory (" + memory_error +
                   ") or from a temporary file (" + file_error + ")";
    return result;
  }
  // The handle stays open: a Go runtime can't be unloaded.
  result.functions.init =
      reinterpret_cast<decltype(result.functions.init)>(dlsym(handle, "AdbcDriverRedisInit"));
  result.functions.validate_read_query =
      reinterpret_cast<decltype(result.functions.validate_read_query)>(dlsym(handle, "RedisDuckDBValidateReadQuery"));
  if (!result.functions.init || !result.functions.validate_read_query) {
    result.error = "the embedded Redis ADBC driver library lacks AdbcDriverRedisInit or RedisDuckDBValidateReadQuery";
  }
  return result;
}

} // namespace

const DriverFunctions *LoadDriver(std::string &error) {
  // Loaded once: a second copy would start a second Go runtime.
  static const LoadedDriver driver = Load();
  if (!driver.error.empty()) {
    error = driver.error;
    return nullptr;
  }
  return &driver.functions;
}

} // namespace redis_adbc

#endif
