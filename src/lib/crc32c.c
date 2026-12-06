#include "crc32c.h"

#define CRC32C_POLY 0x82F63B78U
#define CRC32_POLY  0xEDB88320U

uint32_t hbos_crc32c_raw(uint32_t crc, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    if (!p) return crc;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (CRC32C_POLY & mask);
        }
    }
    return crc;
}

uint32_t hbos_crc32c(const void *buf, size_t len) {
    return ~hbos_crc32c_raw(0xFFFFFFFFU, buf, len);
}

uint32_t hbos_crc32_ieee(const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t crc = 0xFFFFFFFFU;
    if (!p) return 0;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (CRC32_POLY & mask);
        }
    }
    return ~crc;
}
