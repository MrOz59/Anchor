import unittest

from anchor import seal

# The vector native/tests/seal_test.cpp checks with the DLL's code (Monocypher).
PASSPHRASE = "correct horse battery staple"
MASTER = "3aa58d88cbda17ea40a180e58c640ab378f1289c28f0dd2d3eaf70cfbda82d02"
SEALED = "01efcdab89674523010700000000000000185f5c34e506851247a31bf104aa41cd8341807205bf"


class SealTest(unittest.TestCase):
    def test_same_bytes_as_the_dll(self):
        master = seal.master_key(PASSPHRASE)
        self.assertEqual(master.hex(), MASTER)
        self.assertEqual(seal.seal(master, 0x0123456789ABCDEF, 7, b"anchor").hex(), SEALED)

    def test_opens_what_the_dll_seals(self):
        master = bytes.fromhex(MASTER)
        self.assertEqual(seal.open_sealed(master, bytes.fromhex(SEALED)), (0x0123456789ABCDEF, 7, b"anchor"))

    def test_refuses_changes_and_other_keys(self):
        master = bytes.fromhex(MASTER)
        datagram = bytearray.fromhex(SEALED)
        for i in range(len(datagram)):
            datagram[i] ^= 1
            self.assertIsNone(seal.open_sealed(master, bytes(datagram)), i)
            datagram[i] ^= 1
        self.assertIsNone(seal.open_sealed(seal.master_key("another passphrase"), bytes(datagram)))
        self.assertIsNone(seal.open_sealed(master, bytes(datagram[:-1])))


if __name__ == "__main__":
    unittest.main()
