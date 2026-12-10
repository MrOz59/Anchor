// Tests of shared/scan.cpp, built and run on the development machine: make -C native test
//
// The synthetic cases check each kind of signature row. Given the reference build's memory image
// (build/dump/image.bin, see tools/re/img.py) as argument, it also resolves the real table
// (Anchor's signatures.inc) over it, where every address must come out as itself.
#include "../shared/scan.h"

#include <chrono>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

using namespace shared;

static int failures = 0;

static void expect(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static const Resolution* get(const std::vector<Resolution>& out, int n, uint64_t reference) {
    return find_resolution(out.data(), n, reference);
}

static void synthetic() {
    const uint64_t start = 0x140001000;
    std::vector<uint8_t> image(0x2000);
    uint32_t seed = 12345;
    for (uint8_t& b : image) {
        seed = seed * 1103515245 + 12345;
        b = (uint8_t)(seed >> 16);
    }
    auto put = [&](size_t at, const char* hex) {
        for (const char* p = hex; *p; p += (p[2] ? 3 : 2)) image[at++] = (uint8_t)strtoul(std::string(p, 2).c_str(), nullptr, 16);
    };
    // A function at +0x100, a RIP-relative load at +0x200 of the global
    // at +0x800 (disp = 0x800 - (0x200 + 7) = 0x5F9), the same bytes twice at +0x300 and +0x400, and a
    // pattern that straddles the two regions at +0xFFE.
    put(0x100, "48 89 5C 24 08 57 48 83 EC 20 8B FA 48 8B D9");
    put(0x200, "48 8B 05 F9 05 00 00 48 85 C0 74 10 8B 48 28");
    put(0x300, "40 53 48 83 EC 30 48 8B DA 33 C9");
    put(0x400, "40 53 48 83 EC 30 48 8B DA 33 C9");
    put(0x500, "4C 8D 0D 11 22 33 44 41 B8 07 00 00 00");
    put(0xFFC, "B9 77 66 55 44 33 22 11");
    put(0x808, "02 11 00 40 01 00 00 00");  // the global's second word points at +0x102
    put(0x1A08, "00 11 00 40 01 00 00 00"); // the only aligned word that holds the function at +0x100
    put(0x1B03, "00 11 00 40 01 00 00 00"); // the same value, not aligned: does not count

    std::vector<Signature> signatures = {
        {0x140001102, kAt, 2, 0, 0, "48 89 5C 24 ?? 57 48 83 EC 20", 0},          // at, inside the pattern
        {0x140001300, kAt, 0, 0, 0, "40 53 48 83 EC 30 48 8B DA", 0},             // occurs twice: no match
        {0x140001500, kAt, 0, 0, 0, "4C 8D 0D ?? ?? ?? ?? 41 B8 07 00 00 00", 0},  // two alternatives
        {0x140001500, kAt, 0, 0, 0, "48 89 5C 24 08 57 48 83", 0},                //   that disagree
        {0x140001800, kRelative, 3, 7, 0, "48 8B 05 ?? ?? ?? ?? 48 85 C0 74 10", 0},
        {0x140001800, kAt, 0, 0, 0, "11 22 33 44 55 66 77 88 99 AA BB CC", 0},  // occurs nowhere
        {0x140001810, kOffset, 0x10, 0, 0x140001800, "", 0},
        {0x140001820, kOffset, 0x10, 0, 0x140001810, "", 0},  // an offset from an offset
        {0x140001830, kPointer, 8, 0, 0x140001800, "", 0},    // the word at the global + 8
        {0x140001900, kAt, 0, 0, 0, "?? ?? 48 ?? 05", 0},     // no run of four literal bytes
        {0x140001A00, kAt, 0, 0, 0, "B9 77 66 55 44 33 22 11", 0},
        {0x140001B00, kAt, 9, 0, 0, "48 8B 05 ?? ?? ?? ??", 0},  // a outside the pattern
        {0x140001C00, kAt, 0, 0, 0, "48 8B 0", 0},               // malformed text
        {0x140001D00, kAt, 0, 0, 0, "48 89 5C 24 08 57 48 83 EC 20", 7},  // anchored at "48 83 EC 20"
        {0x140001E00, kAt, 0, 0, 0, "48 89 5C 24 ?? 57 48 83 EC 20", 3},  // an anchor over a wildcard
        {0x140001F00, kAt, 0, 0, 0, "48 89 5C 24 08 57 48 83 EC 20 8B FA", 0},  // the function at +0x100
        {0x140002A00, kHolder, 8, 0, 0x140001F00, "", 0},     // the table whose slot 1 holds it
        {0x140002A10, kHolder, 8, 0, 0x140002B00, "", 0},     // through a reference that does not resolve
        {0x140002B00, kAt, 0, 0, 0, "11 22 33 44 55 66 77 88 99 AA BB CC", 0},
    };
    Region regions[2] = {{start, image.data(), 0x1000}, {start + 0x1000, image.data() + 0x1000, 0x1000}};
    std::vector<Resolution> out(signatures.size());
    int n = resolve_signatures(signatures.data(), signatures.size(), regions, 2, out.data());
    expect(n == 17, "one resolution per distinct reference");
    const Resolution* r;
    r = get(out, n, 0x140001102);
    expect(r && r->status == kResolved && r->address == start + 0x102, "at, inside the pattern");
    r = get(out, n, 0x140001300);
    expect(r && r->status == kNoMatch, "a pattern found twice resolves nothing");
    r = get(out, n, 0x140001500);
    expect(r && r->status == kDisagree, "alternatives that disagree");
    r = get(out, n, 0x140001800);
    expect(r && r->status == kResolved && r->address == start + 0x800, "relative, with an alternative found nowhere");
    r = get(out, n, 0x140001810);
    expect(r && r->status == kResolved && r->address == start + 0x810, "offset");
    r = get(out, n, 0x140001820);
    expect(r && r->status == kResolved && r->address == start + 0x820, "offset from an offset");
    r = get(out, n, 0x140001830);
    expect(r && r->status == kResolved && r->address == start + 0x102, "pointer");
    r = get(out, n, 0x140001900);
    expect(r && r->status == kBadPattern, "a pattern without an anchor is refused");
    r = get(out, n, 0x140001A00);
    expect(r && r->status == kNoMatch, "a match across two regions does not count");
    r = get(out, n, 0x140001B00);
    expect(r && r->status == kBadPattern, "a outside the pattern is refused");
    r = get(out, n, 0x140001C00);
    expect(r && r->status == kBadPattern, "malformed pattern text is refused");
    r = get(out, n, 0x140002A00);
    expect(r && r->status == kResolved && r->address == start + 0x1A00, "holder");
    r = get(out, n, 0x140002A10);
    expect(r && r->status == kNoMatch, "holder of a reference that does not resolve");
    r = get(out, n, 0x140001D00);
    expect(r && r->status == kResolved && r->address == start + 0x100, "a given anchor");
    r = get(out, n, 0x140001E00);
    expect(r && r->status == kBadPattern, "an anchor over a wildcard is refused");
}

static const Signature kSignatures[] = {
#include "../mods/anchor/signatures.inc"
};

static void reference_image(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) {
        printf("skipped: no %s\n", path);
        return;
    }
    std::vector<uint8_t> image;
    uint8_t chunk[1 << 16];
    for (size_t got; (got = fread(chunk, 1, sizeof chunk, file)) > 0;) image.insert(image.end(), chunk, chunk + got);
    fclose(file);
    Region region = {0x140000000, image.data(), image.size()};
    size_t count = sizeof kSignatures / sizeof kSignatures[0];
    std::vector<Resolution> out(count);
    auto begin = std::chrono::steady_clock::now();
    int n = resolve_signatures(kSignatures, count, &region, 1, out.data());
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
    int wrong = 0;
    for (int i = 0; i < n; i++) {
        if (out[i].status == kResolved && out[i].address == out[i].reference) continue;
        if (wrong++ < 20)
            printf("FAIL: %llx -> status %d, %llx\n", (unsigned long long)out[i].reference, out[i].status,
                   (unsigned long long)out[i].address);
    }
    expect(wrong == 0, "every reference resolves to itself on the reference image");
    printf("reference image: %d addresses from %zu rows in %.0f ms, %d wrong\n", n, count, ms, wrong);
}

int main(int argc, char** argv) {
    synthetic();
    if (argc > 1) reference_image(argv[1]);
    if (failures) return 1;
    printf("scan: all passed\n");
    return 0;
}
