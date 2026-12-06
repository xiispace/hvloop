"""Datagram endpoints using the loop's libhv readiness watchers."""

import asyncio
import errno
import socket
import warnings
from asyncio.transports import _FlowControlMixin
from asyncio.trsock import TransportSocket
from collections import deque
from typing import TYPE_CHECKING

_REUSE_ADDRESS_UNSET = object()
_INET_FAMILIES = (socket.AF_INET, socket.AF_INET6)


async def _resolve(loop, addr, family, proto, flags):
    if addr is None:
        return {}
    if not isinstance(addr, (tuple, list)) or len(addr) != 2:
        raise TypeError("datagram address must be a (host, port) pair")
    infos = await loop.getaddrinfo(
        *addr, family=family, type=socket.SOCK_DGRAM, proto=proto, flags=flags
    )
    if not infos:
        raise OSError("getaddrinfo() returned empty list")
    addresses = {}
    for af, _, protocol, _, address in infos:
        addresses.setdefault((af, protocol), []).append(address)
    return addresses


async def _open_socket(
    loop,
    local_addr,
    remote_addr,
    family,
    proto,
    flags,
    reuse_port,
    allow_broadcast,
    set_reuseport,
):
    local = await _resolve(loop, local_addr, family, proto, flags)
    remote = await _resolve(loop, remote_addr, family, proto, flags)
    families = local or remote
    if not families:
        if family not in _INET_FAMILIES:
            raise ValueError("unexpected address family")
        families = {(family, proto): None}

    first_error = None
    for key in families:
        if local and remote and key not in remote:
            continue
        af, protocol = key
        for bind_addr in local.get(key, (None,)):
            for peer in remote.get(key, (None,)):
                sock = None
                try:
                    sock = socket.socket(af, socket.SOCK_DGRAM, protocol)
                    sock.setblocking(False)
                    if reuse_port:
                        set_reuseport(sock)
                    if allow_broadcast:
                        sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                    if bind_addr is not None:
                        sock.bind(bind_addr)
                    elif peer is None:
                        sock.bind(("", 0))
                    if peer is not None:
                        await loop.sock_connect(sock, peer)
                except OSError as exc:
                    if sock is not None:
                        sock.close()
                    if first_error is None:
                        first_error = exc
                except BaseException:
                    if sock is not None:
                        sock.close()
                    raise
                else:
                    return sock

    if first_error is not None:
        raise first_error
    raise ValueError("local_addr and remote_addr have no common address family")


async def create_datagram_endpoint(
    loop,
    transports,
    set_reuseport,
    protocol_factory,
    local_addr,
    remote_addr,
    *,
    family,
    proto,
    flags,
    reuse_address,
    reuse_port,
    allow_broadcast,
    sock,
):
    supplied = sock is not None
    if supplied:
        if sock.type != socket.SOCK_DGRAM:
            raise ValueError(f"A UDP Socket was expected, got {sock!r}")
        if (
            local_addr is not None
            or remote_addr is not None
            or family
            or proto
            or flags
            or reuse_port
            or allow_broadcast
        ):
            raise ValueError("socket modifier arguments cannot be used with sock")
        loop._check_datagram_socket(sock.fileno(), check_watchers=True)

    if reuse_address is not _REUSE_ADDRESS_UNSET:
        if reuse_address:
            raise ValueError("reuse_address=True is not supported for UDP")
        warnings.warn("reuse_address is deprecated", DeprecationWarning, stacklevel=3)

    if not supplied:
        sock = await _open_socket(
            loop,
            local_addr,
            remote_addr,
            family,
            proto,
            flags,
            reuse_port,
            allow_broadcast,
            set_reuseport,
        )

    try:
        protocol = protocol_factory()
        sock.setblocking(False)
        # A user factory can synchronously register a watcher on a supplied fd.
        loop._check_datagram_socket(sock.fileno(), check_watchers=True)
        transport = _DatagramTransport(loop, sock, protocol, transports)
    except BaseException:
        if not supplied:
            sock.close()
        raise

    transports[sock.fileno()] = transport
    waiter = loop.create_future()
    loop.call_soon(protocol.connection_made, transport)
    loop.call_soon(transport._start_reading, waiter)
    try:
        await waiter
    except BaseException:
        transport.abort()
        raise
    return transport, protocol


class _DatagramTransport(_FlowControlMixin, asyncio.DatagramTransport):
    if TYPE_CHECKING:
        # The stdlib mixin implements these methods, whose stubs omit them.
        def _maybe_pause_protocol(self) -> None: ...
        def _maybe_resume_protocol(self) -> None: ...

    def __init__(
        self, loop, sock: socket.socket, protocol: asyncio.DatagramProtocol, transports
    ):
        super().__init__(loop=loop)
        self._sock: socket.socket | None = sock
        self._fd = sock.fileno()
        self._protocol: asyncio.DatagramProtocol | None = protocol
        self._transports = transports
        self._buffer = deque()
        self._buffer_size = 0
        self._reading = True
        self._closing = False
        self._close_handle = None
        self._extra["socket"] = TransportSocket(sock)
        try:
            sockname = sock.getsockname()
        except OSError as exc:
            # Winsock reports WSAEINVAL for an unbound Internet socket.
            if sock.family not in _INET_FAMILIES or (
                exc.errno != errno.EINVAL and getattr(exc, "winerror", None) != 10022
            ):
                raise
            sockname = None
        if sock.family in _INET_FAMILIES and (sockname is None or sockname[1] == 0):
            sock.bind(("", 0))
            sockname = sock.getsockname()
        self._extra["sockname"] = sockname
        try:
            peer = sock.getpeername()
        except OSError:
            peer = None
        self._extra["peername"] = peer

    def is_closing(self):
        return self._closing

    def get_protocol(self):
        return self._protocol

    def set_protocol(self, protocol):
        self._protocol = protocol

    def get_write_buffer_size(self):
        return self._buffer_size

    def _start_reading(self, waiter):
        if waiter.cancelled():
            return
        try:
            # connection_made may already have paused or closed the transport.
            if self._reading:
                self._loop._watch_datagram(self._fd, False, self._read_ready)
        except Exception as exc:
            waiter.set_exception(exc)
        else:
            waiter.set_result(None)

    def is_reading(self):
        return self._reading

    def pause_reading(self):
        if self._reading:
            self._loop._watch_datagram(self._fd, False, None)
            self._reading = False

    def resume_reading(self):
        if not self._reading and not self._closing:
            self._loop._watch_datagram(self._fd, False, self._read_ready)
            self._reading = True

    def _read_ready(self):
        assert self._sock is not None and self._protocol is not None
        try:
            data, address = self._sock.recvfrom(65536)
        except (BlockingIOError, InterruptedError):
            return
        except OSError as exc:
            self._protocol.error_received(exc)
        else:
            self._protocol.datagram_received(data, address)

    def _validate_address(self, addr):
        peer = self._extra["peername"]
        if peer is not None:
            if addr not in (None, peer):
                raise ValueError(f"Invalid address: must be None or {peer!r}")
            return
        if addr is None:
            raise ValueError("an address is required for an unconnected socket")
        assert self._sock is not None
        family = self._sock.family
        if family not in _INET_FAMILIES:
            return
        if not isinstance(addr, tuple) or not 2 <= len(addr) <= (
            2 if family == socket.AF_INET else 4
        ):
            raise TypeError("invalid datagram address")
        host = addr[0]
        if host == "<broadcast>" and family == socket.AF_INET:
            return
        if not isinstance(host, str):
            raise TypeError("host must be a string")
        ip = host.split("%", 1)[0]
        try:
            socket.inet_pton(family, ip)
        except OSError:
            other = socket.AF_INET6 if family == socket.AF_INET else socket.AF_INET
            try:
                socket.inet_pton(other, ip)
            except OSError:
                raise ValueError("address requires a DNS lookup") from None
            raise ValueError("socket family mismatch") from None

    def _send(self, data, address):
        assert self._sock is not None and self._protocol is not None
        try:
            if self._extra["peername"] is None:
                self._sock.sendto(data, address)
            else:
                self._sock.send(data)
        except (BlockingIOError, InterruptedError):
            return False
        except OSError as exc:
            self._protocol.error_received(exc)
        return True

    def sendto(self, data, addr=None):
        if self._closing:
            return
        if not isinstance(data, (bytes, bytearray, memoryview)):
            raise TypeError("data must be bytes-like")
        self._validate_address(addr)
        if not self._buffer:
            if self._send(data, addr):
                return
            self._loop._watch_datagram(self._fd, True, self._write_ready)

        packet = bytes(data)
        self._buffer.append((packet, addr))
        self._buffer_size += len(packet)
        self._maybe_pause_protocol()

    def _write_ready(self):
        # Remove the packet before notifying the protocol of an error so a
        # callback can abort (clear the queue) or enqueue another packet.
        while self._buffer:
            packet, address = self._buffer.popleft()
            self._buffer_size -= len(packet)
            try:
                sent = self._send(packet, address)
            except Exception as exc:
                self._loop.call_exception_handler(
                    {
                        "message": "error while sending a buffered datagram",
                        "exception": exc,
                        "transport": self,
                        "protocol": self._protocol,
                    }
                )
                continue
            if not sent:
                self._buffer.appendleft((packet, address))
                self._buffer_size += len(packet)
                break

        if self._close_handle is None:
            self._maybe_resume_protocol()
        if not self._buffer:
            self._loop._watch_datagram(self._fd, True, None)
            if self._closing:
                self._schedule_close()

    def close(self):
        if self._closing:
            return
        self._closing = True
        self.pause_reading()
        if not self._buffer:
            self._schedule_close()

    def abort(self):
        if self._sock is None:
            return
        self._closing = True
        self.pause_reading()
        self._buffer.clear()
        self._buffer_size = 0
        self._loop._watch_datagram(self._fd, True, None)
        self._schedule_close()

    def _schedule_close(self):
        if self._close_handle is None:
            self._close_handle = self._loop.call_soon(self._connection_lost)

    def _connection_lost(self):
        assert self._protocol is not None
        try:
            self._protocol.connection_lost(None)
        finally:
            self._loop_close_teardown()

    def _loop_close_teardown(self):
        self._closing = True
        self._reading = False
        self._buffer.clear()
        self._buffer_size = 0
        if self._close_handle is not None:
            self._close_handle.cancel()
            self._close_handle = None
        self._transports.pop(self._fd, None)
        if self._sock is not None:
            self._sock.close()
        self._sock = None
        self._protocol = None
