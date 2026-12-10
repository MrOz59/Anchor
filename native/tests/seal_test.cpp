// Tests of mods/anchor/seal.cpp, built and run on the development machine: make -C native test
// The vector at the end is also checked by tests/test_seal.py, against anchor/seal.py.
#include "../mods/anchor/seal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace anchor;

static int failures = 0;

static void expect(bool ok, const char* what) {
    if (!ok) {
        printf("FAIL: %s\n", what);
        failures++;
    }
}

static void hex(const char* name, const uint8_t* bytes, int size, char* out) {
    for (int i = 0; i < size; i++) sprintf(out + 2 * i, "%02x", bytes[i]);
    printf("%s %s\n", name, out);
}

int main() {
    void* work = malloc(kKeyWorkBlocks * 1024);
    uint8_t master[32], other[32], key[32], wrong[32];
    derive_master_key("correct horse battery staple", master, work);
    derive_master_key("correct horse battery stapl", other, work);
    free(work);
    expect(memcmp(master, other, 32) != 0, "another passphrase, another key");
    sender_key(master, 0x0123456789ABCDEFull, key);
    sender_key(other, 0x0123456789ABCDEFull, wrong);

    const char plain[] = "anchor";
    uint8_t sealed[64], opened[64];
    int size = seal(key, 0x0123456789ABCDEFull, 7, plain, 6, sealed, sizeof sealed);
    expect(size == 6 + kSealOverhead, "sealed size");
    expect(open_sealed(key, sealed, size, opened, sizeof opened) == 6 && memcmp(opened, plain, 6) == 0, "opens with its key");
    expect(open_sealed(wrong, sealed, size, opened, sizeof opened) == -1, "does not open with another key");
    for (int i = 0; i < size; i++) {
        sealed[i] ^= 0x01;
        if (open_sealed(key, sealed, size, opened, sizeof opened) != -1) printf("FAIL: opens with byte %d changed\n", i), failures++;
        sealed[i] ^= 0x01;
    }
    expect(open_sealed(key, sealed, size - 1, opened, sizeof opened) == -1, "does not open cut short");
    expect(open_sealed(key, sealed, kSealOverhead - 1, opened, sizeof opened) == -1, "too short to be sealed");
    expect(open_sealed(key, sealed, size, opened, 5) == -1, "does not open into too small a buffer");
    expect(seal(key, 1, 1, plain, 6, sealed, 6 + kSealOverhead - 1) == -1, "does not seal into too small a buffer");
    size = seal(key, 0x0123456789ABCDEFull, 7, plain, 6, sealed, sizeof sealed);

    ReplayWindow window = {};
    expect(replay_check(window, 0) == kSeen, "counter 0 is never used");
    expect(replay_check(window, 1) == kFresh, "the first counter");
    replay_mark(window, 1);
    expect(replay_check(window, 1) == kSeen, "the same counter again");
    replay_mark(window, 5);
    expect(replay_check(window, 3) == kFresh && replay_check(window, 5) == kSeen, "a late one, and the highest again");
    replay_mark(window, 3);
    expect(replay_check(window, 3) == kSeen && replay_check(window, 4) == kFresh, "the late one again, and one still missing");
    replay_mark(window, 3000);
    expect(replay_check(window, 3000 - kReplayWindow) == kTooOld && replay_check(window, 3000 - kReplayWindow + 1) == kFresh, "the window's edge");
    expect(replay_check(window, 2999) == kFresh, "the ring's bit of a counter skipped on the way up is clear");
    replay_mark(window, 2999);
    expect(replay_check(window, 2999) == kSeen && replay_check(window, 3000) == kSeen, "both marked");
    replay_mark(window, 1000000);
    expect(replay_check(window, 3000) == kTooOld && replay_check(window, 999999) == kFresh, "a jump forward forgets the old ones");
    // A long stream in a random order within the window: each counter passes once.
    ReplayWindow stream = {};
    // Each counter comes up to 1500 places late, as under jitter (sorted by its position plus a delay).
    static uint64_t order[4096], delay_key[4096];
    uint64_t state = 12345;
    for (int i = 0; i < 4096; i++) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        order[i] = i + 1;
        delay_key[i] = (uint64_t)i * 4096 + ((state >> 33) % 1500) * 4096 + i;
    }
    for (int i = 1; i < 4096; i++)  // insertion sort by key
        for (int j = i; j > 0 && delay_key[j - 1] > delay_key[j]; j--) {
            uint64_t k = delay_key[j], o = order[j];
            delay_key[j] = delay_key[j - 1], order[j] = order[j - 1];
            delay_key[j - 1] = k, order[j - 1] = o;
        }
    int passed = 0;
    for (int i = 0; i < 4096; i++)
        if (replay_check(stream, order[i]) == kFresh) {
            replay_mark(stream, order[i]);
            passed++;
        }
    for (int i = 0; i < 4096; i++)
        if (replay_check(stream, order[i]) == kFresh) passed = -1;
    expect(passed == 4096, "a jittered stream passes once each");

    // The vector that anchor/seal.py must give too (tests/test_seal.py): Argon2id (RFC 9106) and
    // ChaCha20-Poly1305 (RFC 8439) as OpenSSL does them.
    char text[256];
    hex("master", master, 32, text);
    expect(strcmp(text, "3aa58d88cbda17ea40a180e58c640ab378f1289c28f0dd2d3eaf70cfbda82d02") == 0, "the master key of the vector");
    hex("sealed", sealed, size, text);
    expect(strcmp(text, "01efcdab89674523010700000000000000185f5c34e506851247a31bf104aa41cd8341807205bf") == 0,
           "the sealed datagram of the vector");
    printf("%s\n", failures ? "FAILED" : "ok: seal");
    return failures ? 1 : 0;
}
