// Finding the game's addresses by signature, in any build: the part that needs neither Windows nor
// the game, so that it is tested on the development machine (native/tests/scan_test.cpp).
// Shared by every mod (see game.h).
//
// Every address the mod uses is known in the reference build. tools/re/signatures.py writes, for
// each, one or more signatures (the mod's signatures.inc) taken from a memory image of that build:
//   at        address = match + a: the pattern holds the address itself.
//   relative  address = match + b + int32 at (match + a): an instruction in the pattern refers to the
//             address (a: its rel32 or disp32 field, b: the end of that instruction).
//   offset    address = resolved(base) + a: for data no code refers to directly.
//   pointer   address = the 64-bit value at resolved(base) + a: for a function only a method table
//             holds (a destructor whose bytes many others share).
//   holder    address = L - a, where L is the one 8-byte-aligned place in the image that holds the
//             value resolved(base): for a method table no code refers to, through one of its
//             functions that no other table holds.
// Rows of the same reference are alternatives. Every "at" or "relative" row whose pattern occurs
// exactly once gives a candidate; they must all agree. Only when none does are the other rows used, in
// order.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace shared {

enum SignatureKind : uint8_t { kAt = 0, kRelative = 1, kOffset = 2, kPointer = 3, kHolder = 4 };

struct Signature {
    uint64_t reference;   // the address in the reference build
    uint8_t kind;
    int32_t a, b;
    uint64_t base;        // kOffset, kPointer, kHolder: the reference this one comes from
    const char* pattern;  // "48 8B 05 ?? ?? ?? ??": hex bytes, ?? for any byte; "" for the other kinds
    int32_t anchor;       // 1 + where the pattern's rarest 4 literal bytes start (the scan looks for those
                          // first); 0 = the start of its longest literal run
};

// Bytes of the image that may be scanned: `bytes` holds what is at `start` (in the game itself,
// bytes == (const uint8_t*)start).
struct Region {
    uint64_t start;
    const uint8_t* bytes;
    size_t size;
};

enum ResolveStatus : uint8_t {
    kResolved = 0,
    kNoMatch,      // no pattern occurs exactly once, and no other row resolves
    kDisagree,     // two patterns that occur once give different addresses
    kBadPattern,   // the table itself is malformed
};

struct Resolution {
    uint64_t reference;
    uint64_t address;  // valid when status == kResolved
    ResolveStatus status;
};

// Resolves every distinct reference of `signatures` (sorted by reference) over `regions`.
// `out` must hold one entry per distinct reference; returns how many it wrote, sorted by reference,
// or -1 when memory runs out.
int resolve_signatures(const Signature* signatures, size_t count, const Region* regions, size_t region_count,
                       Resolution* out);

// The resolution of `reference` in `table` (n entries, sorted), or nullptr.
const Resolution* find_resolution(const Resolution* table, int n, uint64_t reference);

}  // namespace shared
