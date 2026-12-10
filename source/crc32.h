#pragma once
#include <stdint.h>
#include <stddef.h>
// Incremental: start with crc = 0, feed chunks, result matches zlib.crc32.
uint32_t s2_crc32(uint32_t crc, const void *data, size_t len);
