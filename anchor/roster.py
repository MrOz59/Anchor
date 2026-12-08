"""Read the active party from a PC campaign checkpoint. Positions are measured in bits."""
from dataclasses import dataclass
import struct

# BWPartyMemberData.PartyMemberID in da3/configurations/party. Vivienne's internal name is Odette.
PARTY_IDS = {0: "inquisitor", 1: "cassandra", 2: "sera", 3: "dorian", 4: "blackwall",
             5: "cole", 6: "vivienne", 7: "solas", 8: "varric", 9: "ironbull"}


class Bits:
    def __init__(self, data, pos=0, end=None):
        self.data = data
        self.pos = pos
        self.end = len(data) * 8 if end is None else end

    def skip(self, n):
        if n < 0 or self.pos + n > self.end:
            raise ValueError("Campo fora do bloco de save")
        self.pos += n

    def read(self, n):
        start = self.pos
        self.skip(n)
        stop = (self.pos + 7) // 8
        chunk = int.from_bytes(self.data[start // 8:stop], "big")
        return (chunk >> (8 * stop - self.pos)) & ((1 << n) - 1)

    def string(self):
        return bytes(self.read(8) for _ in range(self.read(16))).decode("ascii")

    def block(self, width):
        size = self.read(width)
        start = self.pos
        self.skip(size)
        return Bits(self.data, start, self.pos)


@dataclass(frozen=True)
class Checkpoint:
    file: str
    level: str
    members: tuple


def read_save(path):
    if path.stat().st_size > 32 * 1024 * 1024:
        raise ValueError("Save fora do tamanho esperado")
    raw = path.read_bytes()
    if not raw.startswith(b"FBCHUNKS") or len(raw) < 22:
        raise ValueError("Formato de save PC desconhecido")
    version, header_len, payload_len = struct.unpack_from("<HII", raw, 8)
    if version != 1 or min(header_len, payload_len) < 4 or len(raw) != 18 + header_len + payload_len:
        raise ValueError("Container FBCHUNKS incompleto")
    data = memoryview(raw)[22 + header_len:]
    if bytes(data[:8]) != b"FB\0SAVE\n":
        raise ValueError("Bloco de campanha ausente")
    stream = Bits(data, 65)
    stream.skip(64)  # timestamp
    stream.string()  # internal save name
    stream.skip(4 * 16 + 32)  # format versions and changelist
    level = stream.string()
    stream.skip(32)
    for _ in range(stream.read(16)):
        stream.string()
    for _ in range(stream.read(16)):
        stream.skip(24)
        stream.string()
        stream.string()
    for _ in range(stream.read(12)):
        stream.block(24)
    stream.skip(128 + 20 + 16 + 16 + 1 + 26 + 26)
    stream.block(32)  # independent serialized world entities
    stream.block(6)
    stream.skip(26)
    agents = stream.block(32)
    agents.block(24)  # world state manager
    party = agents.block(24).block(24).block(24)
    for _ in range(party.read(16)):
        party.block(24)  # archetype availability
    for _ in range(2):  # desired and scripted party overrides
        party.skip(party.read(16) * 32)
    members = []
    for _ in range(party.read(16)):
        row = party.block(24)
        member = row.read(32)
        row.skip(8 + 32 + 1)  # fixed index, player, leader flag
        unspawned = row.read(1)
        if not unspawned and member in PARTY_IDS:
            members.append(PARTY_IDS[member])
    if len(members) != len(set(members)):
        raise ValueError("IDs de companheiros repetidos")
    return Checkpoint(path.name, level, tuple(members))


def latest_save(directory):
    saves = list(directory.glob("*.DAS"))
    if not saves:
        raise ValueError("Nenhum checkpoint .DAS encontrado")
    return read_save(max(saves, key=lambda p: p.stat().st_mtime_ns))
