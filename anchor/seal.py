"""The sealing of the players' datagrams, as the in-game DLL does it (native/mods/anchor/seal.h).

A sealed datagram: version (1 byte) | sender id (u64) | counter (u64) | ciphertext | tag (16 bytes),
ChaCha20-Poly1305 with the sender's own key, the nonce 4 zero bytes and the counter, the first 17
bytes as associated data. The sender's key is BLAKE2b-256 of b"anchor sender v1" and its id, keyed
with the master key, which is Argon2id of the passphrase every player sets in ANCHOR_KEY.
"""
import hashlib
import struct

VERSION = 1
HEADER = 17
OVERHEAD = HEADER + 16
KEY_SALT = b"anchor/udp key 1"
SENDER_LABEL = b"anchor sender v1"


def master_key(passphrase):
    from cryptography.hazmat.primitives.kdf.argon2 import Argon2id
    return Argon2id(salt=KEY_SALT, length=32, iterations=3, lanes=1, memory_cost=16384).derive(passphrase.encode())


def sender_key(master, sender):
    return hashlib.blake2b(SENDER_LABEL + struct.pack("<Q", sender), key=master, digest_size=32).digest()


def _nonce(counter):
    return b"\0" * 4 + struct.pack("<Q", counter)


def seal(master, sender, counter, plain):
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
    header = struct.pack("<BQQ", VERSION, sender, counter)
    return header + ChaCha20Poly1305(sender_key(master, sender)).encrypt(_nonce(counter), plain, header)


def open_sealed(master, datagram):
    """(sender, counter, plain), or None when the datagram does not open with this master key."""
    from cryptography.exceptions import InvalidTag
    from cryptography.hazmat.primitives.ciphers.aead import ChaCha20Poly1305
    if len(datagram) < OVERHEAD or datagram[0] != VERSION:
        return None
    _, sender, counter = struct.unpack_from("<BQQ", datagram)
    try:
        plain = ChaCha20Poly1305(sender_key(master, sender)).decrypt(_nonce(counter), datagram[HEADER:], datagram[:HEADER])
    except InvalidTag:
        return None
    return sender, counter, plain
