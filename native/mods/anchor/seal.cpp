// The sealing of the players' datagrams: see seal.h.

#include "seal.h"

#include <string.h>

#include "../../vendor/monocypher/monocypher.h"

namespace anchor {

static const uint8_t kKeySalt[16] = {'a', 'n', 'c', 'h', 'o', 'r', '/', 'u', 'd', 'p', ' ', 'k', 'e', 'y', ' ', '1'};
static const uint8_t kSenderLabel[16] = {'a', 'n', 'c', 'h', 'o', 'r', ' ', 's', 'e', 'n', 'd', 'e', 'r', ' ', 'v', '1'};

static void put_u64(uint8_t* at, uint64_t value) {
    for (int i = 0; i < 8; i++) at[i] = (uint8_t)(value >> (8 * i));
}

static uint64_t get_u64(const uint8_t* at) {
    uint64_t value = 0;
    for (int i = 0; i < 8; i++) value |= (uint64_t)at[i] << (8 * i);
    return value;
}

void derive_master_key(const char* passphrase, uint8_t master[32], void* work) {
    crypto_argon2_config config = {CRYPTO_ARGON2_ID, kKeyWorkBlocks, 3, 1};
    crypto_argon2_inputs inputs = {(const uint8_t*)passphrase, kKeySalt, (uint32_t)strlen(passphrase), sizeof kKeySalt};
    crypto_argon2(master, 32, work, config, inputs, crypto_argon2_no_extras);
}

void sender_key(const uint8_t master[32], uint64_t sender, uint8_t key[32]) {
    uint8_t message[sizeof kSenderLabel + 8];
    memcpy(message, kSenderLabel, sizeof kSenderLabel);
    put_u64(message + sizeof kSenderLabel, sender);
    crypto_blake2b_keyed(key, 32, master, 32, message, sizeof message);
}

uint64_t sender_id_from(const void* seed, size_t size) {
    uint8_t hash[8];
    crypto_blake2b(hash, sizeof hash, (const uint8_t*)seed, size);
    uint64_t id = get_u64(hash);
    return id ? id : 1;
}

static void nonce_of(uint64_t counter, uint8_t nonce[12]) {
    memset(nonce, 0, 4);
    put_u64(nonce + 4, counter);
}

int seal(const uint8_t key[32], uint64_t sender, uint64_t counter, const void* plain, int size, uint8_t* out, int capacity) {
    if (size < 0 || capacity < kSealOverhead || size > capacity - kSealOverhead) return -1;
    out[0] = kSealVersion;
    put_u64(out + 1, sender);
    put_u64(out + 9, counter);
    uint8_t nonce[12];
    nonce_of(counter, nonce);
    crypto_aead_ctx context;
    crypto_aead_init_ietf(&context, key, nonce);
    crypto_aead_write(&context, out + kSealHeader, out + kSealHeader + size, out, kSealHeader, (const uint8_t*)plain, size);
    crypto_wipe(&context, sizeof context);
    return size + kSealOverhead;
}

bool sealed_header(const uint8_t* in, int size, uint64_t* sender, uint64_t* counter) {
    if (size < kSealOverhead || in[0] != kSealVersion) return false;
    *sender = get_u64(in + 1);
    *counter = get_u64(in + 9);
    return true;
}

int open_sealed(const uint8_t key[32], const uint8_t* in, int size, uint8_t* out, int capacity) {
    uint64_t sender, counter;
    if (!sealed_header(in, size, &sender, &counter)) return -1;
    int length = size - kSealOverhead;
    if (length > capacity) return -1;
    uint8_t nonce[12];
    nonce_of(counter, nonce);
    crypto_aead_ctx context;
    crypto_aead_init_ietf(&context, key, nonce);
    int bad = crypto_aead_read(&context, out, in + kSealHeader + length, in, kSealHeader, in + kSealHeader, length);
    crypto_wipe(&context, sizeof context);
    return bad ? -1 : length;
}

static bool ring_bit(const ReplayWindow& window, uint64_t counter) {
    uint64_t at = counter % kReplayWindow;
    return (window.bits[at / 64] >> (at % 64)) & 1;
}

ReplayVerdict replay_check(const ReplayWindow& window, uint64_t counter) {
    if (counter == 0) return kSeen;  // never sent
    if (counter > window.highest) return kFresh;
    if (window.highest - counter >= kReplayWindow) return kTooOld;
    return ring_bit(window, counter) ? kSeen : kFresh;
}

void replay_mark(ReplayWindow& window, uint64_t counter) {
    if (counter > window.highest) {
        // The counters skipped on the way up are not seen yet: clear their bits.
        if (counter - window.highest >= kReplayWindow) {
            memset(window.bits, 0, sizeof window.bits);
        } else {
            for (uint64_t c = window.highest + 1; c < counter; c++) {
                uint64_t at = c % kReplayWindow;
                window.bits[at / 64] &= ~((uint64_t)1 << (at % 64));
            }
        }
        window.highest = counter;
    } else if (window.highest - counter >= kReplayWindow) {
        return;
    }
    uint64_t at = counter % kReplayWindow;
    window.bits[at / 64] |= (uint64_t)1 << (at % 64);
}

}  // namespace anchor
