# Fails if a Linux extension binary's TLS block is larger than LIMIT bytes.
#
#   cmake -DEXTENSION=<file> -DLIMIT=<bytes> -P check_static_tls.cmake
#
# The embedded Go runtime uses initial-exec TLS, so when DuckDB loads the
# extension, glibc must place the extension's whole TLS block in its static TLS
# area. After startup glibc keeps only a small reserve there, about 1.6 KiB by
# default and shared by every library loaded with dlopen, so a larger block
# fails to load with "cannot allocate memory in static TLS block" (#26).
# jemalloc's TLS block of about 2.6 KiB, linked in from a DuckDB library built
# with jemalloc, did this. The extension's own TLS is under 100 bytes, and the
# limit leaves room for other libraries in the same process.
cmake_minimum_required(VERSION 3.15)

foreach(variable EXTENSION LIMIT)
  if(NOT DEFINED ${variable})
    message(FATAL_ERROR "check_static_tls.cmake: pass -D${variable}=...")
  endif()
endforeach()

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
file(READ "${EXTENSION}" header LIMIT 64 HEX)
string(LENGTH "${header}" header_length)
if(header_length LESS 128)
  message(FATAL_ERROR "${EXTENSION} is too short to be an ELF file")
endif()
string(SUBSTRING "${header}" 0 12 ident)
if(NOT ident STREQUAL "7f454c460201")
  message(FATAL_ERROR "${EXTENSION} is not a 64-bit little-endian ELF file")
endif()
read_le("${header}" 32 8 phoff)
read_le("${header}" 54 2 phentsize)
read_le("${header}" 56 2 phnum)

# Program headers: p_type at 0x00, p_memsz at 0x28. PT_TLS is 7.
set(tls 0)
if(phnum GREATER 0)
  math(EXPR table_size "${phentsize} * ${phnum}")
  file(READ "${EXTENSION}" table OFFSET ${phoff} LIMIT ${table_size} HEX)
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

get_filename_component(name "${EXTENSION}" NAME)
if(tls GREATER LIMIT)
  message(FATAL_ERROR
    "${name} has a ${tls}-byte TLS block; at most ${LIMIT} bytes keep it "
    "loadable by glibc next to the embedded Go runtime's initial-exec TLS. "
    "A DuckDB library built with jemalloc is the known cause: build DuckDB "
    "from source with ENABLE_JEMALLOC=OFF, as the top-level Makefile does on "
    "Linux.")
endif()
message(STATUS "${name}: ${tls}-byte TLS block (limit ${LIMIT})")
