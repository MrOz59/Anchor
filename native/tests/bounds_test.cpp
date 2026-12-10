// Tests of mods/anchor/bounds.h, built and run on the development machine: make -C native test
#include "../mods/anchor/bounds.h"

#include <stdio.h>
#include <stdlib.h>

using anchor::piece_fits;

static int failures = 0;

static void expect(bool got, bool want, const char* what) {
    if (got != want) {
        printf("FAIL: %s (got %d)\n", what, got);
        failures++;
    }
}

int main() {
    const uint32_t chunk = 1200, max = 1 << 20;

    // What a sender makes: 2500 bytes in three pieces.
    expect(piece_fits(2500, 0, 1200, 1200, chunk, max), true, "first piece");
    expect(piece_fits(2500, 1200, 1200, 1300, chunk, max), true, "middle piece");
    expect(piece_fits(2500, 2400, 100, 100, chunk, max), true, "last piece");
    expect(piece_fits(0, 0, 0, 0, chunk, max), true, "nothing to send");

    // Pieces no sender makes.
    expect(piece_fits(2500, 1200, 1100, 1300, chunk, max), false, "a middle piece cut short");
    expect(piece_fits(2500, 2400, 99, 100, chunk, max), false, "a last piece cut short");
    expect(piece_fits(2500, 2400, 100, 99, chunk, max), false, "more bytes than the datagram holds");
    expect(piece_fits(2500, 2500, 0, 0, chunk, max), false, "a piece at the end");
    expect(piece_fits(2500, 100, 1200, 1200, chunk, max), false, "an offset off the chunks");
    expect(piece_fits(max + 1, 0, 1200, 1200, chunk, max), false, "too big a total");
    expect(piece_fits(0, 0, 1, 1, chunk, max), false, "bytes of an empty transfer");
    expect(piece_fits(2500, 0, 1200, -1, chunk, max), false, "a negative room");

    // The values that wrapped the old 32-bit checks (12 + length, offset + length).
    expect(piece_fits(2400, 1200, 0xFFFFFFF8u, 4, chunk, max), false, "length near 2^32");
    expect(piece_fits(2400, 1200, 0x80000000u, 1200, chunk, max), false, "length of 2^31");
    expect(piece_fits(0xFFFFFFFFu, 0xFFFFFB50u, 1200, 1200, chunk, 0xFFFFFFFFu), false, "a total near 2^32, last offset");

    // Whatever the values, an accepted piece lies inside the transfer and inside the datagram.
    uint64_t state = 0x9E3779B97F4A7C15ull;
    auto next = [&]() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    };
    auto pick = [&](uint32_t limit) -> uint32_t {
        switch (next() % 4) {
            case 0: return (uint32_t)next();                     // anything
            case 1: return 0xFFFFFFFFu - (uint32_t)(next() % 64);  // near 2^32
            case 2: return (uint32_t)(next() % (limit + 1));       // in range
            default: return (uint32_t)(next() % 4) * chunk;        // on the chunks
        }
    };
    long accepted = 0;
    for (int i = 0; i < 20000000; i++) {
        uint32_t total = pick(max), offset = pick(max), length = pick(chunk);
        int available = (int)(next() % 3000) - 100;
        if (!piece_fits(total, offset, length, available, chunk, max)) continue;
        accepted++;
        if ((uint64_t)offset + length > total || (int64_t)length > available || total > max || offset / chunk >= (max + chunk - 1) / chunk + 1) {
            printf("FAIL: accepted total %u offset %u length %u available %d\n", total, offset, length, available);
            return 1;
        }
    }
    printf("%s: %ld random pieces accepted, all inside their transfer\n", failures ? "FAILED" : "ok", accepted);
    return failures ? 1 : 0;
}
