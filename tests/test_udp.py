"""UDP behavior adapted from uvloop v0.23.0 tests/test_udp.py.

See LICENSE-uvloop. Socket coroutine and readiness regressions are
hvloop-specific additions checked against the stdlib selector loop.
"""

import asyncio
import socket
import sys
import tempfile
from pathlib import Path

import pytest

import hvloop


@pytest.fixture(params=["hvloop", "uvloop"])
def loop(request):
    backend = hvloop if request.param == "hvloop" else pytest.importorskip("uvloop")
    event_loop = backend.new_event_loop()
    try:
        yield event_loop
    finally:
        event_loop.close()


class Recorder(asyncio.DatagramProtocol):
    def __init__(self, loop, *, echo=False):
        self.echo = echo
        self.received = asyncio.Queue()
        self.closed = loop.create_future()
        self.transport = None
        self.errors = []

    def connection_made(self, transport):
        assert self.transport is None
        self.transport = transport

    def datagram_received(self, data, addr):
        assert not self.closed.done()
        self.received.put_nowait((data, addr))
        if self.echo:
            self.transport.sendto(b"resp:" + data, addr)

    def error_received(self, exc):
        self.errors.append(exc)

    def connection_lost(self, exc):
        self.closed.set_result(exc)


def require_ipv6():
    with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as sock:
        sock.bind(("::1", 0))


@pytest.mark.parametrize(
    ("family", "host"),
    [
        (socket.AF_INET, "127.0.0.1"),
        (socket.AF_INET, "localhost"),
        (socket.AF_INET6, "::1"),
    ],
)
def test_datagram_endpoint_echo(loop, family, host):
    if family == socket.AF_INET6:
        try:
            require_ipv6()
        except OSError:
            pytest.skip("IPv6 loopback unavailable")

    async def exchange():
        server, server_protocol = await loop.create_datagram_endpoint(
            lambda: Recorder(loop, echo=True), local_addr=(host, 0), family=family
        )
        try:
            peer = server.get_extra_info("sockname")
            client, client_protocol = await loop.create_datagram_endpoint(
                lambda: Recorder(loop),
                local_addr=(peer[0], 0),
                remote_addr=peer[:2],
                family=family,
            )
            try:
                assert server_protocol.transport is server
                assert client_protocol.transport is client
                assert client.get_extra_info("peername") == peer
                assert client.get_extra_info("sockname") is not None
                for addr in (None, peer):
                    client.sendto(b"xxx", addr)
                    assert (await server_protocol.received.get())[0] == b"xxx"
                    assert await client_protocol.received.get() == (b"resp:xxx", peer)
                with pytest.raises(ValueError, match="Invalid address"):
                    client.sendto(b"xxx", (peer[0], (peer[1] + 1) % 65536))
                if host == "localhost":
                    with pytest.raises(ValueError, match="Invalid address"):
                        client.sendto(b"xxx", (host, peer[1]))
                assert not server_protocol.errors and not client_protocol.errors
            finally:
                client.close()
                assert await client_protocol.closed is None
        finally:
            server.close()
            assert await server_protocol.closed is None

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_datagram_endpoint_from_socket(loop):
    async def exchange():
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            sock.bind(("127.0.0.1", 0))
            address = sock.getsockname()
            transport, protocol = await loop.create_datagram_endpoint(
                lambda: Recorder(loop), sock=sock
            )
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                peer.sendto(b"one", address)
                assert (await protocol.received.get())[0] == b"one"
            transport.close()
            transport.sendto(b"after close", address)
            assert await protocol.closed is None
            transport.sendto(b"after close", address)
            assert transport.is_closing()
            assert sock.fileno() == -1

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_datagram_endpoint_ipv6_family_only(loop):
    try:
        require_ipv6()
    except OSError:
        pytest.skip("IPv6 loopback unavailable")

    async def create():
        transport, protocol = await loop.create_datagram_endpoint(
            lambda: Recorder(loop), family=socket.AF_INET6
        )
        transport.close()
        await protocol.closed

    loop.run_until_complete(asyncio.wait_for(create(), 5))


@pytest.mark.skipif(sys.platform == "win32", reason="Unix datagram socketpair")
def test_unix_datagram_socketpair(loop):
    async def exchange():
        sock, peer = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
        with sock, peer:
            transport, protocol = await loop.create_datagram_endpoint(
                lambda: Recorder(loop), sock=sock
            )
            peer.send(b"hello")
            expected_address = None if sys.platform.startswith("linux") else ""
            assert await protocol.received.get() == (b"hello", expected_address)
            transport.sendto(b"reply")
            peer.setblocking(False)
            assert await loop.sock_recv(peer, 64) == b"reply"
            transport.close()
            assert await protocol.closed is None

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


@pytest.mark.skipif(sys.platform == "win32", reason="Unix datagram sockets")
def test_unix_datagram_sockets(loop):
    async def exchange():
        with (
            tempfile.TemporaryDirectory(prefix="hvudp-", dir="/tmp") as directory,
            socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as server_sock,
            socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client_sock,
        ):
            path = Path(directory)
            server_addr, client_addr = str(path / "s"), str(path / "c")
            server_sock.bind(server_addr)
            client_sock.bind(client_addr)
            server, receiver = await loop.create_datagram_endpoint(
                lambda: Recorder(loop), sock=server_sock
            )
            client, sender = await loop.create_datagram_endpoint(
                lambda: Recorder(loop), sock=client_sock
            )
            client.sendto(b"STOP", server_addr)
            assert await receiver.received.get() == (b"STOP", client_addr)
            client.close()
            server.close()
            await sender.closed
            await receiver.closed

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_datagram_socket_validation(loop):
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as sock:
        with pytest.raises(ValueError, match="UDP Socket"):
            loop.run_until_complete(
                loop.create_datagram_endpoint(asyncio.DatagramProtocol, sock=sock)
            )
    with pytest.raises(ValueError):
        loop.run_until_complete(
            loop.create_datagram_endpoint(
                asyncio.DatagramProtocol,
                local_addr=("127.0.0.1", 0),
                reuse_address=True,
            )
        )
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        with pytest.raises(ValueError):
            loop.run_until_complete(
                loop.create_datagram_endpoint(
                    asyncio.DatagramProtocol, sock=sock, local_addr=("127.0.0.1", 0)
                )
            )


def test_datagram_sendto_address_validation(loop):
    async def send():
        transport, protocol = await loop.create_datagram_endpoint(
            lambda: Recorder(loop), local_addr=("127.0.0.1", 0)
        )
        try:
            with pytest.raises(ValueError, match="DNS lookup"):
                transport.sendto(b"data", ("example.invalid", 80))
            with pytest.raises(ValueError, match="socket family mismatch"):
                transport.sendto(b"data", ("::1", 80))
            transport.sendto(b"data", ("<broadcast>", 80))
        finally:
            transport.close()
            await protocol.closed

    loop.run_until_complete(asyncio.wait_for(send(), 5))


@pytest.fixture(params=["hvloop", "asyncio"])
def socket_loop(request):
    if request.param == "asyncio" and sys.version_info < (3, 11):
        pytest.skip("stdlib socket datagram coroutines require Python 3.11+")
    factory = (
        hvloop.new_event_loop
        if request.param == "hvloop"
        else asyncio.SelectorEventLoop
    )
    event_loop = factory()
    try:
        yield event_loop
    finally:
        event_loop.close()


@pytest.mark.parametrize("into", [False, True])
def test_datagram_socket_coroutines(socket_loop, into):
    loop = socket_loop

    async def exchange():
        with (
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver,
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender,
        ):
            receiver.bind(("127.0.0.1", 0))
            receiver.setblocking(False)
            sender.bind(("127.0.0.1", 0))
            sender.setblocking(False)
            target = receiver.getsockname()
            buffer = bytearray(b"?" * 12)

            def receive():
                if into:
                    return loop.sock_recvfrom_into(receiver, buffer, 7)
                return loop.sock_recvfrom(receiver, 7)

            pending = loop.create_task(receive())
            await asyncio.sleep(0)
            if pending.done():
                await pending
                pytest.fail("receive completed before a datagram was sent")
            assert await loop.sock_sendto(sender, b"payload", target) == 7
            assert await pending == (7 if into else b"payload", sender.getsockname())
            if into:
                assert buffer == b"payload?????"
            assert await loop.sock_sendto(sender, b"", target) == 0
            assert await receive() == (0 if into else b"", sender.getsockname())

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_cancel_datagram_read_and_reuse_socket(socket_loop):
    loop = socket_loop

    async def exchange():
        with (
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver,
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sender,
        ):
            receiver.bind(("127.0.0.1", 0))
            receiver.setblocking(False)
            pending = loop.create_task(loop.sock_recvfrom(receiver, 64))
            await asyncio.sleep(0)
            pending.cancel()
            with pytest.raises(asyncio.CancelledError):
                await pending
            replacement = loop.create_task(loop.sock_recvfrom(receiver, 64))
            await asyncio.sleep(0)
            sender.sendto(b"replacement", receiver.getsockname())
            assert (await replacement)[0] == b"replacement"

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_datagram_reuse_address_false(loop):
    async def create():
        with pytest.warns(DeprecationWarning):
            transport, protocol = await loop.create_datagram_endpoint(
                lambda: Recorder(loop),
                local_addr=("127.0.0.1", 0),
                reuse_address=False,
            )
        transport.close()
        await protocol.closed

    loop.run_until_complete(asyncio.wait_for(create(), 5))


def test_datagram_broadcast_option(loop):
    async def create():
        transport, protocol = await loop.create_datagram_endpoint(
            lambda: Recorder(loop), local_addr=("127.0.0.1", 0), allow_broadcast=True
        )
        try:
            sock = transport.get_extra_info("socket")
            assert sock.getsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST)
        finally:
            transport.close()
            await protocol.closed

    loop.run_until_complete(asyncio.wait_for(create(), 5))


def test_sock_sendto_retries_when_blocked(socket_loop):
    loop = socket_loop

    class BlockOnce(socket.socket):
        calls = 0

        def sendto(self, data, *address):
            self.calls += 1
            if self.calls == 1:
                raise BlockingIOError
            return super().sendto(data, *address)

    async def exchange():
        with (
            socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver,
            BlockOnce(socket.AF_INET, socket.SOCK_DGRAM) as sender,
        ):
            receiver.bind(("127.0.0.1", 0))
            receiver.setblocking(False)
            sender.setblocking(False)
            assert (
                await loop.sock_sendto(
                    sender, memoryview(b"hello"), receiver.getsockname()
                )
                == 5
            )
            assert sender.calls == 2
            assert (await loop.sock_recvfrom(receiver, 64))[0] == b"hello"

    loop.run_until_complete(asyncio.wait_for(exchange(), 5))


def test_datagram_transport_flush_and_abort():
    class BlockOnce(socket.socket):
        blocked = True

        def sendto(self, data, *address):
            if self.blocked:
                raise BlockingIOError
            return super().sendto(data, *address)

    class FlowRecorder(Recorder):
        def __init__(self, loop):
            super().__init__(loop)
            self.watermarks = []

        def pause_writing(self):
            self.watermarks.append("pause")

        def resume_writing(self):
            self.watermarks.append("resume")

    async def exchange():
        loop = asyncio.get_running_loop()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as receiver:
            receiver.bind(("127.0.0.1", 0))
            receiver.setblocking(False)
            for abort in (False, True):
                with BlockOnce(socket.AF_INET, socket.SOCK_DGRAM) as sock:
                    transport, protocol = await loop.create_datagram_endpoint(
                        lambda: FlowRecorder(loop), sock=sock
                    )
                    transport.set_write_buffer_limits(high=4, low=1)
                    payload = bytearray(b"first")
                    transport.sendto(payload, receiver.getsockname())
                    payload[:] = b"xxxxx"
                    transport.sendto(b"second", receiver.getsockname())
                    assert transport.get_write_buffer_size() == 11
                    assert protocol.watermarks == ["pause"]
                    sock.blocked = False
                    if abort:
                        transport.abort()
                    else:
                        transport.close()
                        assert (await loop.sock_recvfrom(receiver, 64))[0] == b"first"
                        assert (await loop.sock_recvfrom(receiver, 64))[0] == b"second"
                        assert protocol.watermarks == ["pause", "resume"]
                    assert await protocol.closed is None
                    assert transport.get_write_buffer_size() == 0
                    if abort:
                        with pytest.raises(BlockingIOError):
                            receiver.recvfrom(64)

    hvloop.run(asyncio.wait_for(exchange(), 5))


def test_loop_close_releases_owned_datagram_socket():
    loop = hvloop.new_event_loop()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(("127.0.0.1", 0))
        try:
            transport, _ = loop.run_until_complete(
                loop.create_datagram_endpoint(asyncio.DatagramProtocol, sock=sock)
            )
            with pytest.raises(RuntimeError):
                loop.add_reader(sock, lambda: None)
            assert sock.fileno() >= 0
        finally:
            loop.close()
        assert sock.fileno() == -1
        assert transport.is_closing()
        transport.close()


def test_datagram_endpoint_binds_supplied_unbound_socket():
    async def exchange():
        loop = asyncio.get_running_loop()
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            transport, protocol = await loop.create_datagram_endpoint(
                lambda: Recorder(loop), sock=sock
            )
            try:
                _, port = transport.get_extra_info("sockname")
                assert port != 0
                with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                    peer.sendto(b"ready", ("127.0.0.1", port))
                    assert (await protocol.received.get())[0] == b"ready"
            finally:
                transport.close()
                await protocol.closed

    hvloop.run(asyncio.wait_for(exchange(), 5))


def test_datagram_endpoint_cancel_during_connection_made():
    async def create():
        loop = asyncio.get_running_loop()

        class CancellingRecorder(Recorder):
            def connection_made(self, transport):
                super().connection_made(transport)
                pending.cancel()

        protocol = CancellingRecorder(loop)
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
            pending = loop.create_task(
                loop.create_datagram_endpoint(lambda: protocol, sock=sock)
            )
            with pytest.raises(asyncio.CancelledError):
                await pending
            assert await protocol.closed is None
            assert sock.fileno() == -1

    hvloop.run(asyncio.wait_for(create(), 5))


def test_datagram_pause_in_connection_made_and_resume():
    class PausingRecorder(Recorder):
        def connection_made(self, transport):
            super().connection_made(transport)
            transport.pause_reading()

    async def exchange():
        loop = asyncio.get_running_loop()
        transport, protocol = await loop.create_datagram_endpoint(
            lambda: PausingRecorder(loop), local_addr=("127.0.0.1", 0)
        )
        try:
            assert not transport.is_reading()
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as peer:
                peer.bind(("127.0.0.1", 0))
                peer.setblocking(False)
                peer.sendto(b"", transport.get_extra_info("sockname"))
                await asyncio.sleep(0)
                assert protocol.received.empty()
                transport.resume_reading()
                assert await protocol.received.get() == (b"", peer.getsockname())
                transport.sendto(b"", peer.getsockname())
                assert await loop.sock_recvfrom(peer, 64) == (
                    b"",
                    transport.get_extra_info("sockname"),
                )
        finally:
            transport.close()
            await protocol.closed

    hvloop.run(asyncio.wait_for(exchange(), 5))
