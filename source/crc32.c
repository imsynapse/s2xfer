// CRC-32 (IEEE 802.3, same as zlib.crc32 / Python's zlib.crc32).
// Uses the ARMv8 CRC32 instructions on the Switch 2, slice-by-8 elsewhere.
#include "crc32.h"

#if defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#include <string.h>

uint32_t s2_crc32(uint32_t crc, const void *data, size_t len) {
    const uint8_t *p = data;
    crc = ~crc;
    while (len && ((uintptr_t)p & 7)) { crc = __crc32b(crc, *p++); len--; }
    while (len >= 32) {
        uint64_t a, b, c, d;
        memcpy(&a, p, 8); memcpy(&b, p + 8, 8); memcpy(&c, p + 16, 8); memcpy(&d, p + 24, 8);
        crc = __crc32d(crc, a); crc = __crc32d(crc, b);
        crc = __crc32d(crc, c); crc = __crc32d(crc, d);
        p += 32; len -= 32;
    }
    while (len >= 8) { uint64_t a; memcpy(&a, p, 8); crc = __crc32d(crc, a); p += 8; len -= 8; }
    while (len--) crc = __crc32b(crc, *p++);
    return ~crc;
}

#else

static uint32_t T[8][256];
static int T_ready;

static void init_tables(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        T[0][i] = c;
    }
    for (int i = 0; i < 256; i++)
        for (int s = 1; s < 8; s++)
            T[s][i] = (T[s - 1][i] >> 8) ^ T[0][T[s - 1][i] & 0xFF];
    T_ready = 1;
}

uint32_t s2_crc32(uint32_t crc, const void *data, size_t len) {
    if (!T_ready) init_tables();
    const uint8_t *p = data;
    crc = ~crc;
    while (len >= 8) {
        uint32_t lo = (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        uint32_t hi = (uint32_t)p[4] | (uint32_t)p[5] << 8 | (uint32_t)p[6] << 16 | (uint32_t)p[7] << 24;
        lo ^= crc;
        crc = T[7][lo & 0xFF] ^ T[6][(lo >> 8) & 0xFF] ^ T[5][(lo >> 16) & 0xFF] ^ T[4][lo >> 24] ^
              T[3][hi & 0xFF] ^ T[2][(hi >> 8) & 0xFF] ^ T[1][(hi >> 16) & 0xFF] ^ T[0][hi >> 24];
        p += 8; len -= 8;
    }
    while (len--) crc = T[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

#endif
