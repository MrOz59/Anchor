// The sealing of the players' datagrams (see secure.cpp), kept free of the game and of Windows so that
// native/tests/ can check it against anchor/seal.py.
//
// A sealed datagram: version (1 byte) | sender id (u64) | counter (u64) | ciphertext | tag (16 bytes).
// The cipher is ChaCha20-Poly1305 (RFC 8439) with the sender's own key, the nonce is 4 zero bytes and
// the counter, and the first 17 bytes are the associated data. A sender's key is BLAKE2b-256 of
// "anchor sender v1" and its id, keyed with the master key that every player's game derives from the
// same passphrase with Argon2id. Each game draws its sender id at random when it starts, so no two
// senders share a key and a (key, nonce) pair is never used twice.

#pragma once

#include <stddef.h>
#include <stdint.h>

namespace anchor {

const uint8_t kSealVersion = 1;
const int kSealHeader = 17;
const int kSealTag = 16;
const int kSealOverhead = kSealHeader + kSealTag;
const uint32_t kKeyWorkBlocks = 16384;  // Argon2id memory, in KiB (16 MiB), and 3 passes

// The master key from the passphrase. `work` holds kKeyWorkBlocks KiB.
void derive_master_key(const char* passphrase, uint8_t master[32], void* work);

// A sender id from whatever a game can gather at start (random bytes, clocks, ids): BLAKE2b of it,
// so that one weak source does not make two games draw the same id (they would share a key).
uint64_t sender_id_from(const void* seed, size_t size);

// One sender's key.
void sender_key(const uint8_t master[32], uint64_t sender, uint8_t key[32]);

// Seals `size` bytes as datagram `counter` of `sender`. Returns the datagram's size, or -1 when it
// does not fit in `capacity`.
int seal(const uint8_t key[32], uint64_t sender, uint64_t counter, const void* plain, int size, uint8_t* out, int capacity);

// The sender and counter of a sealed datagram (not checked yet). False when it is not one.
bool sealed_header(const uint8_t* in, int size, uint64_t* sender, uint64_t* counter);

// Opens a datagram with its sender's key. Returns the plain size, or -1 when the datagram does not
// open (another key, changed bytes) or does not fit in `capacity`.
int open_sealed(const uint8_t key[32], const uint8_t* in, int size, uint8_t* out, int capacity);

// What a receiver saw from one sender: its highest counter, and which of the kReplayWindow counters up
// to it came (a ring of bits, by counter). A datagram that comes again is refused, and so is one older
// than the window. The window is wide because a sender's datagrams come in bursts (the pieces of the
// DLLs' transfers) and a network's jitter lets later ones overtake them: with 64, a third of the
// game's packets were refused as old under 30 ms of jitter.
const uint64_t kReplayWindow = 2048;
struct ReplayWindow {
    uint64_t highest;
    uint64_t bits[kReplayWindow / 64];
};
enum ReplayVerdict { kFresh, kSeen, kTooOld };
ReplayVerdict replay_check(const ReplayWindow& window, uint64_t counter);
void replay_mark(ReplayWindow& window, uint64_t counter);

}  // namespace anchor
