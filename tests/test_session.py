"""Invites, seats and order routing over the real TLS socket, with the game replaced by a recorder."""
import asyncio
import unittest

from anchor.session import Session, close_writer, connect, read_line, send_line


class Recorder:
    def __init__(self):
        self.pulses = []
        self.error = None

    async def pulse(self, channel):
        if self.error:
            raise ValueError(self.error)
        self.pulses.append(channel)
        return "sent"


class SessionTest(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.game = Recorder()
        self.log = []
        self.session = Session(["cassandra", "varric"], self.game, log=self.log.append)
        self.server = await self.session.serve("127.0.0.1", 0)
        self.port = self.server.sockets[0].getsockname()[1]
        self.writers = []

    async def asyncTearDown(self):
        for writer in self.writers:
            await close_writer(writer)
        self.server.close()
        await self.session.shutdown()
        await self.server.wait_closed()

    async def join(self, invite):
        reader, writer, member = await connect("127.0.0.1", self.port, invite)
        self.writers.append(writer)
        return reader, writer, member

    async def order(self, reader, writer, text):
        await send_line(writer, text)
        return await read_line(reader, 5)

    async def until(self, condition):
        for _ in range(200):
            if condition():
                return
            await asyncio.sleep(0.01)
        self.fail("condition not reached")

    async def test_orders_reach_only_the_invited_companion(self):
        reader, writer, member = await self.join(self.session.invite("cassandra"))
        self.assertEqual(member, "cassandra")
        self.assertEqual(await self.order(reader, writer, "hold"), "sent cassandra hold")
        self.assertEqual(await self.order(reader, writer, "release"), "sent cassandra release")
        other, other_writer, member = await self.join(self.session.invite("varric"))
        self.assertEqual(member, "varric")
        self.assertEqual(await self.order(other, other_writer, "hold"), "sent varric hold")
        self.assertEqual(self.game.pulses, [1, 2, 3])
        self.assertEqual(await self.order(reader, writer, "ping"), "pong")
        self.assertEqual(await self.order(reader, writer, "attack"), "error ordem inválida")
        self.assertEqual(self.game.pulses, [1, 2, 3])

    async def test_invite_is_bound_to_token_and_certificate(self):
        fingerprint, token = self.session.invite("cassandra").split(".")
        with self.assertRaisesRegex(ValueError, "convite inválido"):
            await connect("127.0.0.1", self.port, fingerprint + "." + "A" * 32)
        with self.assertRaisesRegex(ValueError, "certificado"):
            await connect("127.0.0.1", self.port, "0" * 64 + "." + token)
        with self.assertRaisesRegex(ValueError, "Convite inválido"):
            await connect("127.0.0.1", self.port, token)
        self.assertEqual(self.game.pulses, [])

    async def test_a_seat_takes_one_guest_at_a_time(self):
        invite = self.session.invite("varric")
        _, writer, _ = await self.join(invite)
        with self.assertRaisesRegex(ValueError, "ocupado"):
            await connect("127.0.0.1", self.port, invite)
        await send_line(writer, "quit")
        await self.until(lambda: "varric saiu" in self.log)
        await self.join(invite)

    async def test_dropped_guest_releases_a_held_companion(self):
        reader, writer, _ = await self.join(self.session.invite("varric"))
        self.assertEqual(await self.order(reader, writer, "hold"), "sent varric hold")
        await close_writer(writer)
        await self.until(lambda: self.game.pulses == [3, 4])
        await self.until(lambda: "varric saiu" in self.log)

    async def test_game_refusal_is_reported_and_keeps_the_seat(self):
        reader, writer, _ = await self.join(self.session.invite("cassandra"))
        self.game.error = "jogo sem foco"
        self.assertEqual(await self.order(reader, writer, "hold"), "error jogo sem foco")
        self.game.error = None
        self.assertEqual(await self.order(reader, writer, "hold"), "sent cassandra hold")


if __name__ == "__main__":
    unittest.main()
