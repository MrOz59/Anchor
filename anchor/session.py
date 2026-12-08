"""Authenticated companion seats over TLS. The only gameplay messages are hold and release."""
import asyncio
import hashlib
import hmac
import secrets
import ssl
import subprocess
import tempfile
from contextlib import suppress
from pathlib import Path

from .build import ACTIONS, channels

PROTOCOL = "DAI1"


def make_tls():
    # Session keys live for one run. Guests pin the certificate before presenting their invite.
    with tempfile.TemporaryDirectory(prefix="anchor-") as directory:
        cert = Path(directory) / "cert.pem"
        key = Path(directory) / "key.pem"
        subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                        "-nodes", "-days", "2", "-subj", "/CN=anchor", "-keyout", str(key),
                        "-out", str(cert)], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.minimum_version = ssl.TLSVersion.TLSv1_2
        ctx.load_cert_chain(cert, key)
        fingerprint = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert.read_text())).hexdigest()
        return ctx, fingerprint


async def send_line(writer, line):
    writer.write((line + "\n").encode("utf-8"))
    await writer.drain()


async def read_line(reader, timeout=None):
    data = await asyncio.wait_for(reader.readline(), timeout)
    if not data:
        raise EOFError
    if not data.endswith(b"\n") or len(data) > 256:
        raise ValueError("mensagem inválida")
    return data[:-1].decode("utf-8")


async def close_writer(writer):
    writer.close()
    with suppress(ConnectionError, ssl.SSLError, asyncio.TimeoutError):
        await asyncio.wait_for(writer.wait_closed(), 2)


class Session:
    def __init__(self, members, output, log=lambda line: print(line, flush=True)):
        self.output = output
        self.log = log
        self.routes = {(member, action): channel for member, action, channel in channels(members)}
        self.tokens = {m: secrets.token_urlsafe(24) for m in members}
        self.busy = set()
        self.tasks = set()

    async def serve(self, host, port):
        context, self.fingerprint = make_tls()
        return await asyncio.start_server(self.handle, host, port, ssl=context, ssl_handshake_timeout=5, limit=256)

    def invite(self, member):
        return f"{self.fingerprint}.{self.tokens[member]}"

    async def handle(self, reader, writer):
        task = asyncio.current_task()
        self.tasks.add(task)
        member = None
        held = False
        try:
            hello = await read_line(reader, 5)
            proto, _, token = hello.partition(" ")
            seat = next((m for m, expected in self.tokens.items() if hmac.compare_digest(token.encode(), expected.encode())), None)
            if proto != PROTOCOL or seat is None:
                await send_line(writer, "error convite inválido")
                return
            if seat in self.busy:
                await send_line(writer, "error companheiro ocupado")
                return
            member = seat
            self.busy.add(member)
            await send_line(writer, "joined " + member)
            self.log(f"{member} entrou")
            while True:
                action = await read_line(reader, 120)
                if action == "quit":
                    break
                if action == "ping":
                    await send_line(writer, "pong")
                    continue
                if action not in ACTIONS:
                    await send_line(writer, "error ordem inválida")
                    continue
                try:
                    status = await self.output.pulse(self.routes[member, action])
                    held = action == "hold"
                    self.log(f"{member} {action} {status}")
                    await send_line(writer, status + " " + member + " " + action)
                except ValueError as exc:
                    await send_line(writer, "error " + str(exc))
        except (EOFError, ConnectionError, ValueError, ssl.SSLError, asyncio.TimeoutError):
            pass
        finally:
            try:
                if member is not None:
                    if held:
                        try:
                            await self.output.pulse(self.routes[member, "release"])
                        except (ValueError, OSError) as exc:
                            self.log(f"{member}: liberação não entregue ({exc}). Use a ordem de mover livremente no jogo.")
                    self.log(f"{member} saiu")
            finally:
                if member is not None:
                    self.busy.discard(member)
                self.tasks.discard(task)
                await close_writer(writer)

    async def shutdown(self):
        tasks = list(self.tasks)
        for task in tasks:
            task.cancel()
        await asyncio.gather(*tasks, return_exceptions=True)


async def connect(host, port, invite):
    fingerprint, sep, token = invite.strip().partition(".")
    if not sep or len(fingerprint) != 64 or not token.isascii() or len(token) != 32:
        raise ValueError("Convite inválido")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    context.minimum_version = ssl.TLSVersion.TLSv1_2
    context.check_hostname = False
    context.verify_mode = ssl.CERT_NONE  # authenticated below with the invite's SHA-256 fingerprint
    reader, writer = await asyncio.wait_for(asyncio.open_connection(host, port, ssl=context, limit=256), 8)
    try:
        cert = writer.get_extra_info("ssl_object").getpeercert(binary_form=True)
        if not hmac.compare_digest(hashlib.sha256(cert).hexdigest(), fingerprint):
            raise ValueError("O certificado não corresponde ao convite")
        await send_line(writer, PROTOCOL + " " + token)
        greeting = await read_line(reader, 5)
        if not greeting.startswith("joined "):
            raise ValueError(greeting)
        return reader, writer, greeting.split(" ", 1)[1]
    except BaseException:
        await close_writer(writer)
        raise
