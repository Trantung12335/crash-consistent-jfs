#include "crc32.h"

static uint32_t table[256];
static int table_ready;

static void init_table(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    table_ready = 1;
}

uint32_t crc32_update(uint32_t c, const void *p, size_t n) {
    if (!table_ready) init_table();
    const uint8_t *b = p;
    c = ~c;
    while (n--) c = table[(c ^ *b++) & 0xFF] ^ (c >> 8);
    return ~c;
}

uint32_t crc32(const void *p, size_t n) { return crc32_update(0, p, n); }
