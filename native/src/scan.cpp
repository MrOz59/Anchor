// Finding the game's addresses by signature: see scan.h.

#include "scan.h"

#include <stdlib.h>
#include <string.h>

namespace anchor {

namespace {

const int kMaxPattern = 256;
const int kBucketBits = 16;

// A pattern ready to be looked for. Patterns are found through one of their runs of four literal
// bytes (the anchor): a single pass over the image looks each 4-byte word up in a hash table.
struct Compiled {
    const uint8_t* bytes;
    const uint8_t* mask;  // 1 = literal byte, 0 = any byte
    int length;
    uint32_t key;  // the anchor's bytes
    int anchor;    // where the anchor starts in the pattern
    int next;      // the next pattern in the same bucket, or -1
    int matches;   // 0, 1, or 2 for more than one
    uint64_t first;
    bool usable;
};

int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Parses "48 8B ?? C3" into bytes and mask. Returns the length, or -1 if the text is malformed.
int parse(const char* text, uint8_t* bytes, uint8_t* mask) {
    int length = 0;
    for (const char* at = text; *at;) {
        if (*at == ' ') {
            at++;
            continue;
        }
        if (length == kMaxPattern || !at[1]) return -1;
        if (at[0] == '?' && at[1] == '?') {
            bytes[length] = 0;
            mask[length] = 0;
        } else {
            int high = hex_digit(at[0]), low = hex_digit(at[1]);
            if (high < 0 || low < 0) return -1;
            bytes[length] = (uint8_t)(high << 4 | low);
            mask[length] = 1;
        }
        length++;
        at += 2;
        if (*at && *at != ' ') return -1;
    }
    return length;
}

// The start of the longest run of literal bytes, if it is at least 4 long.
int find_anchor(const uint8_t* mask, int length) {
    int best = -1, best_run = 3, run = 0;
    for (int i = 0; i <= length; i++) {
        if (i < length && mask[i]) {
            run++;
            continue;
        }
        if (run > best_run) {
            best_run = run;
            best = i - run;
        }
        run = 0;
    }
    return best;
}

uint32_t load32(const uint8_t* at) {
    uint32_t value;
    memcpy(&value, at, 4);
    return value;
}

uint32_t bucket(uint32_t key) {
    return (key * 2654435761u) >> (32 - kBucketBits);
}

bool same(const uint8_t* at, const Compiled& c) {
    for (int i = 0; i < c.length; i++)
        if (c.mask[i] && at[i] != c.bytes[i]) return false;
    return true;
}

void scan(const Region& region, Compiled* compiled, const int* heads) {
    if (region.size < 4) return;
    const uint8_t* bytes = region.bytes;
    for (size_t p = 0; p + 4 <= region.size; p++) {
        uint32_t key = load32(bytes + p);
        for (int i = heads[bucket(key)]; i >= 0; i = compiled[i].next) {
            Compiled& c = compiled[i];
            if (c.key != key || p < (size_t)c.anchor || p - c.anchor + c.length > region.size) continue;
            if (!same(bytes + p - c.anchor, c)) continue;
            if (c.matches == 0) c.first = region.start + (p - c.anchor);
            if (c.matches < 2) c.matches++;
        }
    }
}

bool read(const Region* regions, size_t count, uint64_t address, void* value, size_t size) {
    for (size_t i = 0; i < count; i++) {
        const Region& r = regions[i];
        if (address >= r.start && address - r.start + size <= r.size) {
            memcpy(value, r.bytes + (address - r.start), size);
            return true;
        }
    }
    return false;
}

// The one 8-byte-aligned place in the regions that holds `value`; false if none or several.
bool find_holder(const Region* regions, size_t count, uint64_t value, uint64_t* place) {
    int found = 0;
    for (size_t i = 0; i < count && found < 2; i++) {
        const Region& r = regions[i];
        size_t first = (size_t)((8 - r.start % 8) % 8);
        for (size_t at = first; at + 8 <= r.size; at += 8) {
            uint64_t word;
            memcpy(&word, r.bytes + at, 8);
            if (word != value) continue;
            if (++found > 1) break;
            *place = r.start + at;
        }
    }
    return found == 1;
}

}  // namespace

const Resolution* find_resolution(const Resolution* table, int n, uint64_t reference) {
    int low = 0, high = n - 1;
    while (low <= high) {
        int middle = (low + high) / 2;
        if (table[middle].reference == reference) return &table[middle];
        if (table[middle].reference < reference)
            low = middle + 1;
        else
            high = middle - 1;
    }
    return nullptr;
}

int resolve_signatures(const Signature* signatures, size_t count, const Region* regions, size_t region_count,
                       Resolution* out) {
    Compiled* compiled = (Compiled*)calloc(count ? count : 1, sizeof(Compiled));
    uint8_t* storage = (uint8_t*)malloc((count ? count : 1) * kMaxPattern * 2);
    int* heads = (int*)malloc(sizeof(int) << kBucketBits);
    if (!compiled || !storage || !heads) {
        free(compiled);
        free(storage);
        free(heads);
        return -1;
    }
    for (int i = 0; i < 1 << kBucketBits; i++) heads[i] = -1;
    for (size_t i = 0; i < count; i++) {
        Compiled& c = compiled[i];
        c.next = -1;
        if (signatures[i].kind != kAt && signatures[i].kind != kRelative) continue;
        uint8_t* bytes = storage + i * kMaxPattern * 2;
        uint8_t* mask = bytes + kMaxPattern;
        c.bytes = bytes;
        c.mask = mask;
        c.length = parse(signatures[i].pattern ? signatures[i].pattern : "", bytes, mask);
        const Signature& s = signatures[i];
        c.anchor = c.length > 0 ? find_anchor(mask, c.length) : -1;
        if (c.anchor >= 0 && s.anchor > 0) {
            int at = s.anchor - 1;
            bool literal = at + 4 <= c.length && mask[at] && mask[at + 1] && mask[at + 2] && mask[at + 3];
            c.anchor = literal ? at : -1;
        }
        bool fields = s.kind == kAt ? s.a >= 0 && s.a < c.length
                                    : s.a >= 0 && s.a + 4 <= s.b && s.b <= c.length;
        c.usable = c.anchor >= 0 && fields;
        if (!c.usable) continue;
        c.key = load32(bytes + c.anchor);
        uint32_t b = bucket(c.key);
        c.next = heads[b];
        heads[b] = (int)i;
    }
    for (size_t r = 0; r < region_count; r++) scan(regions[r], compiled, heads);

    // Patterns first, per reference.
    int n = 0;
    for (size_t i = 0; i < count;) {
        size_t end = i;
        while (end < count && signatures[end].reference == signatures[i].reference) end++;
        Resolution& res = out[n++];
        res.reference = signatures[i].reference;
        res.address = 0;
        res.status = kNoMatch;
        bool have = false, disagree = false, malformed = false;
        for (size_t j = i; j < end; j++) {
            const Signature& s = signatures[j];
            const Compiled& c = compiled[j];
            if (s.kind == kOffset || s.kind == kPointer || s.kind == kHolder) continue;
            if (s.kind != kAt && s.kind != kRelative) {
                malformed = true;
                continue;
            }
            if (!c.usable) {
                malformed = true;
                continue;
            }
            if (c.matches != 1) continue;
            uint64_t address;
            if (s.kind == kAt) {
                address = c.first + s.a;
            } else {
                int32_t displacement;
                if (!read(regions, region_count, c.first + s.a, &displacement, 4)) continue;
                address = c.first + s.b + (int64_t)displacement;
            }
            if (!have) {
                have = true;
                res.address = address;
            } else if (address != res.address) {
                disagree = true;
            }
        }
        if (disagree)
            res.status = kDisagree;
        else if (have)
            res.status = kResolved;
        else if (malformed)
            res.status = kBadPattern;
        i = end;
    }

    // Then the rows that build on other references, which may themselves come from such rows.
    for (bool changed = true; changed;) {
        changed = false;
        for (size_t i = 0; i < count; i++) {
            const Signature& s = signatures[i];
            if (s.kind != kOffset && s.kind != kPointer && s.kind != kHolder) continue;
            Resolution* res = (Resolution*)find_resolution(out, n, s.reference);
            if (!res || res->status != kNoMatch) continue;
            const Resolution* base = find_resolution(out, n, s.base);
            if (!base || base->status != kResolved) continue;
            uint64_t address = base->address + (int64_t)s.a;
            if (s.kind == kPointer && !read(regions, region_count, address, &address, 8)) continue;
            if (s.kind == kHolder) {
                uint64_t place;
                if (!find_holder(regions, region_count, base->address, &place)) continue;
                address = place - (int64_t)s.a;
            }
            res->address = address;
            res->status = kResolved;
            changed = true;
        }
    }
    free(compiled);
    free(storage);
    free(heads);
    return n;
}

}  // namespace anchor
