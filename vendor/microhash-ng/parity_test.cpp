// Host check: microhash_ng.h (C) must match microhash_ng.hpp (upstream).
//   g++ -Wall -Wextra -o /tmp/mhng parity_test.cpp && /tmp/mhng
#include "microhash_ng.h"
#include "microhash_ng.hpp"
#include <cstdio>

int main() {
    std::vector<uint8_t> buf;
    uint32_t x = 1;
    for (size_t len = 0; len <= 2048; len++) {
        if (microhash_ng(buf.data(), len) != MicroHashNG::hashPipe::ComputeHash(buf)) {
            printf("MISMATCH at length %zu\n", len);
            return 1;
        }
        x = x * 1664525u + 1013904223u;
        buf.push_back((uint8_t)(x >> 24));
    }
    if (microhash_ng((const uint8_t *)"abc", 3) != 0x1351FEBF7FEDB189ull) {
        printf("golden vector failed\n");
        return 1;
    }
    printf("parity OK (lengths 0-2048)\n");
    return 0;
}
