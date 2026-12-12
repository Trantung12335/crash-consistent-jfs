#ifndef CRC32_H
#define CRC32_H
#include <stddef.h>
#include <stdint.h>

/* CRC-32 (IEEE 802.3, reflected, poly 0xEDB88320). crc32("123456789") == 0xCBF43926 */
uint32_t crc32(const void *p, size_t n);
/* Incremental form: start with c = 0, feed chunks, result equals crc32 of the whole. */
uint32_t crc32_update(uint32_t c, const void *p, size_t n);

#endif
