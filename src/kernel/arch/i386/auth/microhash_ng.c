/* microhash_ng.c - hex-digest wrapper over the vendored microhash-ng
 * (vendor/microhash-ng).  The algorithm itself lives only there. */

#include <kernel/auth.h>
#include <microhash_ng.h>

void microhash_ng_hex16(const uint8_t *data, size_t len, char out[17])
{
    uint64_t h = microhash_ng(data, len);
    static const char hex[] = "0123456789abcdef";
    for (int i = 0; i < 16; i++)
        out[i] = hex[(h >> (60 - i * 4)) & 0xFu];
    out[16] = '\0';
}
