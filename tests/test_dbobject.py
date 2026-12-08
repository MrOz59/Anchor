import struct
import unittest

from anchor import dbobject as db


class DbObjectTest(unittest.TestCase):
    def tree(self):
        entry = db.container(db.DICT, "", [
            db.string("name", "da3/Actors/Hero"), db.sha1("sha1", bytes(range(20))), db.int64("size", 1 << 40),
            db.int32("casPatchType", -2), db.boolean("delta", True), db.Node(db.BLOB, "idata", b"\0\1\2"),
            db.Node(db.GUID, "id", bytes(16)), db.Node(db.FLOAT, "f", struct.pack("<f", 1.5))], anonymous=True)
        return db.container(db.DICT, "", [db.container(db.LIST, "ebx", [entry, entry]), db.container(db.LIST, "res", [])],
                            anonymous=True)

    def test_round_trip_is_byte_exact(self):
        raw = self.tree().dump()
        node, end = db.load(b"junk" + raw + b"tail", 4)
        self.assertEqual(end, 4 + len(raw))
        self.assertEqual(node.dump(), raw)

    def test_values_and_lookup(self):
        entry = db.load(self.tree().dump())[0]["EBX"].value[1]
        self.assertEqual(entry["name"].py(), "da3/Actors/Hero")
        self.assertEqual(entry["size"].py(), 1 << 40)
        self.assertEqual(entry["casPatchType"].py(), -2)
        self.assertTrue(entry.flag("delta"))
        self.assertFalse(entry.flag("base"))
        self.assertIsNone(entry.get("missing"))
        with self.assertRaises(KeyError):
            entry["missing"]

    def test_long_containers_use_multi_byte_sizes(self):
        big = db.container(db.LIST, "names", [db.Node(db.STRING | db.ANONYMOUS, "", b"x" * 300 + b"\0") for _ in range(70)])
        raw = big.dump()
        self.assertEqual(db.read_varint(raw, 7), (70 * 304 + 1, 10))
        self.assertEqual(db.load(raw)[0].dump(), raw)
        for value in (0, 1, 127, 128, 16383, 16384, 1 << 31):
            self.assertEqual(db.read_varint(db.varint(value), 0), (value, len(db.varint(value))))

    def test_rejects_a_container_with_a_wrong_size(self):
        raw = bytearray(self.tree().dump())
        raw[1] += 1
        with self.assertRaises((ValueError, IndexError)):
            db.load(bytes(raw) + b"\0")


if __name__ == "__main__":
    unittest.main()
