# Checks a Linux ELF binary's thread-local storage (TLS) for glibc's dlopen.
#
#   cmake -DBINARY=<file> -DTLS_LIMIT=<bytes> -P check_static_tls.cmake
#     Fails if the TLS block is larger than TLS_LIMIT bytes.
#   cmake -DBINARY=<file> -DREADELF=<readelf> -P check_static_tls.cmake
#     Fails if the binary uses initial-exec TLS.
#
# A library with initial-exec TLS relocations needs its whole TLS block in
# glibc's static TLS area. After startup glibc keeps only a small reserve
# there, about 1.6 KiB by default and shared by every library loaded with
# dlopen, so a larger block fails to load with "cannot allocate memory in
# static TLS block" (#26). The Go runtime always uses initial-exec TLS, so the
# Linux loadable extension loads the driver as a separate library with a
# 16-byte TLS block, and must not use initial-exec TLS itself: DuckDB's
# prebuilt libraries bring jemalloc's 2.6 KiB block into it.
cmake_minimum_required(VERSION 3.15)

if(NOT DEFINED BINARY OR (NOT DEFINED TLS_LIMIT AND NOT DEFINED READELF))
  message(FATAL_ERROR "check_static_tls.cmake: pass -DBINARY=... and -DTLS_LIMIT=... or -DREADELF=...")
endif()
get_filename_component(name "${BINARY}" NAME)

if(DEFINED READELF)
  # Dynamic relocations that resolve an initial-exec TLS offset, and the flag
  # that x86-64 linkers set for them.
  execute_process(
    COMMAND "${READELF}" -W --dynamic --relocs "${BINARY}"
    RESULT_VARIABLE status
    OUTPUT_VARIABLE output
    ERROR_VARIABLE errors)
  if(NOT status EQUAL 0)
    message(FATAL_ERROR "${READELF} failed on ${name}: ${errors}")
  endif()
  string(REGEX MATCHALL "R_X86_64_TPOFF(32|64)|R_AARCH64_TLS_TPREL(64)?" relocations "${output}")
  list(LENGTH relocations count)
  if(count GREATER 0 OR output MATCHES "\\(FLAGS\\)[^\n]*STATIC_TLS")
    message(FATAL_ERROR
      "${name} uses initial-exec TLS (initial-exec relocations: ${count}), so glibc must fit its "
      "whole TLS block in the static TLS reserve. The Go driver is the known cause: "
      "on Linux the loadable extension must load it as a separate library "
      "(REDIS_ADBC_EMBEDDED_DRIVER) instead of linking its archive.")
  endif()
  message(STATUS "${name}: no initial-exec TLS")
  return()
endif()

# Sets OUT to the unsigned little-endian integer of SIZE bytes at byte OFFSET
# of HEX, a hexadecimal dump with two digits per byte.
function(read_le hex offset size out)
  set(digits "")
  math(EXPR last "${size} - 1")
  foreach(index RANGE ${last})
    math(EXPR position "(${offset} + ${index}) * 2")
    string(SUBSTRING "${hex}" ${position} 2 byte)
    string(PREPEND digits "${byte}")
  endforeach()
  math(EXPR value "0x${digits}")
  set(${out} ${value} PARENT_SCOPE)
endfunction()

# ELF64 header: e_ident, then e_phoff at 0x20, e_phentsize at 0x36 and e_phnum
# at 0x38. Linux builds target amd64 and arm64 only, so expect 64-bit
# little-endian ELF.
file(READ "${BINARY}" header LIMIT 64 HEX)
string(LENGTH "${header}" header_length)
if(header_length LESS 128)
  message(FATAL_ERROR "${BINARY} is too short to be an ELF file")
endif()
string(SUBSTRING "${header}" 0 12 ident)
if(NOT ident STREQUAL "7f454c460201")
  message(FATAL_ERROR "${BINARY} is not a 64-bit little-endian ELF file")
endif()
read_le("${header}" 32 8 phoff)
read_le("${header}" 54 2 phentsize)
read_le("${header}" 56 2 phnum)

# Program headers: p_type at 0x00, p_memsz at 0x28. PT_TLS is 7.
set(tls 0)
if(phnum GREATER 0)
  math(EXPR table_size "${phentsize} * ${phnum}")
  file(READ "${BINARY}" table OFFSET ${phoff} LIMIT ${table_size} HEX)
  math(EXPR last "${phnum} - 1")
  foreach(index RANGE ${last})
    math(EXPR entry "${index} * ${phentsize}")
    read_le("${table}" ${entry} 4 type)
    if(type EQUAL 7)
      math(EXPR memsz "${entry} + 40")
      read_le("${table}" ${memsz} 8 tls)
    endif()
  endforeach()
endif()

if(tls GREATER TLS_LIMIT)
  message(FATAL_ERROR
    "${name} has a ${tls}-byte TLS block; at most ${TLS_LIMIT} bytes keep it "
    "loadable by glibc next to other libraries' initial-exec TLS.")
endif()
message(STATUS "${name}: ${tls}-byte TLS block (limit ${TLS_LIMIT})")
