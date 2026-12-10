// Checks on what comes from the other DLL, kept free of the game and of Windows so that
// native/tests/ can run them on any machine.

#pragma once

#include <stdint.h>

namespace anchor {

// A piece of a transfer as the other DLL sends it: `total` bytes in all, this piece from `offset` (a
// multiple of `chunk`) with `length` bytes, of which the datagram holds `available`. True only for a
// piece the sender makes (every piece but the last is a whole chunk) that the datagram holds whole.
// Counted in 64 bits, so that no value in a datagram can wrap a check.
inline bool piece_fits(uint32_t total, uint32_t offset, uint32_t length, int available, uint32_t chunk, uint32_t max) {
    if (available < 0 || total > max || offset % chunk) return false;
    if (total == 0) return offset == 0 && length == 0;
    if (offset >= total) return false;
    uint64_t rest = (uint64_t)total - offset;
    return length == (rest < chunk ? rest : chunk) && (uint64_t)length <= (uint64_t)available;
}

}  // namespace anchor
