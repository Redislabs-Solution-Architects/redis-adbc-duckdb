// Copyright (c) 2026 ADBC Drivers Contributors
// SPDX-License-Identifier: Apache-2.0

// Embeds the Redis ADBC driver's shared library in the Linux loadable
// extension, which loads it at LOAD time (see redis_adbc_driver.cpp).
// REDIS_ADBC_EMBEDDED_DRIVER_PATH is the library's path, as a string literal.
__asm__("  .section .rodata.redis_adbc_embedded_driver,\"a\"\n"
        "  .balign 64\n"
        "  .globl redis_adbc_embedded_driver_start\n"
        "  .hidden redis_adbc_embedded_driver_start\n"
        "redis_adbc_embedded_driver_start:\n"
        "  .incbin \"" REDIS_ADBC_EMBEDDED_DRIVER_PATH "\"\n"
        "  .globl redis_adbc_embedded_driver_end\n"
        "  .hidden redis_adbc_embedded_driver_end\n"
        "redis_adbc_embedded_driver_end:\n"
        "  .previous\n");
