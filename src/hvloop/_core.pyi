"""Type declarations for the compiled hvloop extension."""

import asyncio
import socket
from collections.abc import Awaitable, Buffer, Callable, Coroutine, Iterable
from concurrent.futures import Executor
from contextvars import Context
from ssl import SSLContext
from types import TracebackType
from typing import Any, Protocol, Self, TypeVar

from ._udp import _DatagramTransport

_Result = TypeVar("_Result")
_StreamProtocol = TypeVar("_StreamProtocol", bound=asyncio.BaseProtocol)
_DatagramProtocol = TypeVar("_DatagramProtocol", bound=asyncio.DatagramProtocol)
_ExceptionHandler = Callable[[asyncio.AbstractEventLoop, dict[str, Any]], Any]
_TaskFactory = Callable[..., asyncio.Future[Any]]

class _HasFileno(Protocol):
    def fileno(self) -> int: ...

class _Callback:
    def cancel(self) -> None: ...
    def cancelled(self) -> bool: ...

class Handle(_Callback):
    def __init__(
        self,
        callback: Callable[..., object],
        args: tuple[Any, ...],
        loop: Loop,
        context: Context | None,
    ) -> None: ...

class TimerHandle(_Callback):
    def __init__(
        self,
        loop: Loop,
        callback: Callable[..., object],
        args: tuple[Any, ...],
        delay_ms: int,
        when: float,
        context: Context | None,
    ) -> None: ...
    def when(self) -> float: ...

class Server:
    def get_loop(self) -> Loop: ...
    def is_serving(self) -> bool: ...
    @property
    def sockets(self) -> tuple[socket.socket, ...]: ...
    def close(self) -> None: ...
    async def start_serving(self) -> None: ...
    async def serve_forever(self) -> None: ...
    async def wait_closed(self) -> None: ...
    async def __aenter__(self) -> Self: ...
    async def __aexit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        traceback: TracebackType | None,
        /,
    ) -> None: ...

class Loop:
    def run_forever(self) -> None: ...
    def run_until_complete(self, future: Awaitable[_Result]) -> _Result: ...
    def stop(self) -> None: ...
    def is_running(self) -> bool: ...
    def is_closed(self) -> bool: ...
    def close(self) -> None: ...
    def __enter__(self) -> Self: ...
    def __exit__(
        self,
        exc_type: type[BaseException] | None,
        exc: BaseException | None,
        traceback: TracebackType | None,
        /,
    ) -> None: ...
    def time(self) -> float: ...
    def call_soon[*Args](
        self,
        callback: Callable[[*Args], object],
        *args: *Args,
        context: Context | None = None,
    ) -> Handle: ...
    def call_soon_threadsafe[*Args](
        self,
        callback: Callable[[*Args], object],
        *args: *Args,
        context: Context | None = None,
    ) -> Handle: ...
    def call_later[*Args](
        self,
        delay: float,
        callback: Callable[[*Args], object],
        *args: *Args,
        context: Context | None = None,
    ) -> TimerHandle: ...
    def call_at[*Args](
        self,
        when: float,
        callback: Callable[[*Args], object],
        *args: *Args,
        context: Context | None = None,
    ) -> TimerHandle: ...
    def create_future(self) -> asyncio.Future[Any]: ...
    def create_task(
        self,
        coro: Coroutine[Any, Any, _Result],
        *,
        name: str | None = None,
        context: Context | None = None,
    ) -> asyncio.Task[_Result]: ...
    def set_task_factory(self, factory: _TaskFactory | None) -> None: ...
    def get_task_factory(self) -> _TaskFactory | None: ...
    def run_in_executor[Result, *Args](
        self,
        executor: Executor | None,
        func: Callable[[*Args], Result],
        *args: *Args,
    ) -> asyncio.Future[Result]: ...
    def set_default_executor(self, executor: Executor) -> None: ...
    async def getaddrinfo(
        self,
        host: str | bytes | None,
        port: str | bytes | int | None,
        *,
        family: int = 0,
        type: int = 0,
        proto: int = 0,
        flags: int = 0,
    ) -> socket._GetAddrInfoResult: ...
    async def getnameinfo(
        self,
        sockaddr: tuple[str, int] | tuple[str, int, int, int],
        flags: int = 0,
    ) -> tuple[str, str]: ...
    async def sock_recv(self, sock: socket.socket, n: int) -> bytes: ...
    async def sock_recv_into(self, sock: socket.socket, buf: Buffer) -> int: ...
    async def sock_recvfrom(
        self,
        sock: socket.socket,
        bufsize: int,
    ) -> tuple[bytes, socket._RetAddress]: ...
    async def sock_recvfrom_into(
        self,
        sock: socket.socket,
        buf: Buffer,
        nbytes: int = 0,
    ) -> tuple[int, socket._RetAddress]: ...
    async def sock_sendto(
        self, sock: socket.socket, data: Buffer, address: socket._Address
    ) -> int: ...
    async def sock_sendall(self, sock: socket.socket, data: Buffer) -> None: ...
    async def sock_connect(
        self, sock: socket.socket, address: socket._Address
    ) -> None: ...
    async def sock_accept(
        self, sock: socket.socket
    ) -> tuple[socket.socket, socket._RetAddress]: ...
    def add_reader(
        self, fd: int | _HasFileno, callback: Callable[..., object], *args: Any
    ) -> None: ...
    def remove_reader(self, fd: int | _HasFileno) -> bool: ...
    def add_writer(
        self, fd: int | _HasFileno, callback: Callable[..., object], *args: Any
    ) -> None: ...
    def remove_writer(self, fd: int | _HasFileno) -> bool: ...
    def add_signal_handler(
        self, sig: int, callback: Callable[..., object], *args: Any
    ) -> None: ...
    def remove_signal_handler(self, sig: int) -> bool: ...
    async def create_connection(
        self,
        protocol_factory: Callable[[], _StreamProtocol],
        host: str | None = None,
        port: int | None = None,
        *,
        ssl: SSLContext | bool | None = None,
        family: int = 0,
        proto: int = 0,
        flags: int = 0,
        sock: socket.socket | None = None,
        local_addr: tuple[str, int] | None = None,
        server_hostname: str | None = None,
        ssl_handshake_timeout: float | None = None,
        ssl_shutdown_timeout: float | None = None,
        happy_eyeballs_delay: float | None = None,
        interleave: int | None = None,
        all_errors: bool = False,
    ) -> tuple[asyncio.Transport, _StreamProtocol]: ...
    async def create_datagram_endpoint(
        self,
        protocol_factory: Callable[[], _DatagramProtocol],
        local_addr: tuple[str | None, int] | None = None,
        remote_addr: tuple[str | None, int] | None = None,
        *,
        family: int = 0,
        proto: int = 0,
        flags: int = 0,
        reuse_address: bool | None = ...,
        reuse_port: bool | None = None,
        allow_broadcast: bool | None = None,
        sock: socket.socket | None = None,
    ) -> tuple[_DatagramTransport, _DatagramProtocol]: ...
    async def create_server(
        self,
        protocol_factory: Callable[[], asyncio.BaseProtocol],
        host: str | Iterable[str] | None = None,
        port: int | None = None,
        *,
        family: int = ...,
        flags: int = ...,
        sock: socket.socket | None = None,
        backlog: int = 100,
        ssl: SSLContext | None = None,
        reuse_address: bool | None = None,
        reuse_port: bool | None = None,
        keep_alive: bool | None = None,
        ssl_handshake_timeout: float | None = None,
        ssl_shutdown_timeout: float | None = None,
        start_serving: bool = True,
    ) -> Server: ...
    async def shutdown_default_executor(self, timeout: float | None = None) -> None: ...
    async def shutdown_asyncgens(self) -> None: ...
    def get_debug(self) -> bool: ...
    def set_debug(self, enabled: bool) -> None: ...
    def get_exception_handler(self) -> _ExceptionHandler | None: ...
    def set_exception_handler(self, handler: _ExceptionHandler | None) -> None: ...
    def default_exception_handler(self, context: dict[str, Any]) -> None: ...
    def call_exception_handler(self, context: dict[str, Any]) -> None: ...
    def _check_datagram_socket(self, fd: int, check_watchers: bool = False) -> None: ...
    def _watch_datagram(
        self, fd: int, write: bool, callback: Callable[[], None] | None
    ) -> None: ...
