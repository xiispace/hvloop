"""hvloop: an asyncio-compatible event loop backed by libhv.

Public API (M1):

    import hvloop

    hvloop.install()                 # set hvloop as the default policy
    loop = hvloop.new_event_loop()   # construct a Loop directly
    hvloop.run(main())               # run a coroutine to completion
"""

from __future__ import annotations

import asyncio as _asyncio
import typing as _typing

from ._core import Loop as _CoreLoop

__all__ = (
    "Loop",
    "EventLoopPolicy",
    "new_event_loop",
    "install",
    "uninstall",
    "run",
)

__version__ = "0.2.0"


class Loop(_CoreLoop, _asyncio.AbstractEventLoop):  # ty: ignore[incompatible-method-override, lost-keyword-for-regular-parameter]
    """The hvloop event loop.

    ``_core.Loop`` is a Cython ``cdef class`` and cannot directly inherit from
    the pure-Python ``AbstractEventLoop`` ABC, so we compose them here (the
    same pattern uvloop uses). The Cython handles and server expose their own
    types, and some methods support a narrower API than the asyncio base class.
    """

    if _typing.TYPE_CHECKING:
        # These concrete methods come from asyncio and raise NotImplementedError.
        async def _unsupported(self, *args: object, **kwargs: object) -> _typing.Never:
            raise NotImplementedError

        connect_accepted_socket = _unsupported
        connect_read_pipe = _unsupported
        connect_write_pipe = _unsupported
        create_unix_connection = _unsupported
        create_unix_server = _unsupported
        sendfile = _unsupported
        sock_sendfile = _unsupported
        start_tls = _unsupported
        subprocess_exec = _unsupported
        subprocess_shell = _unsupported


def new_event_loop() -> Loop:
    """Create and return a new hvloop event loop."""
    return Loop()


class EventLoopPolicy(_asyncio.DefaultEventLoopPolicy):
    """An event loop policy whose ``new_event_loop`` returns an hvloop Loop.

    Mirrors uvloop.EventLoopPolicy: only the loop factory changes; child
    watcher / loop bookkeeping is inherited from the default policy.
    """

    def _loop_factory(self) -> Loop:
        return new_event_loop()

    if _typing.TYPE_CHECKING:
        # The base class declares these; keep type checkers happy without
        # changing runtime behavior.
        def get_event_loop(self) -> Loop: ...

        def new_event_loop(self) -> Loop: ...


def install() -> None:
    """Set hvloop as the global asyncio event loop policy.

    Equivalent to ``asyncio.set_event_loop_policy(hvloop.EventLoopPolicy())``.
    """
    _asyncio.set_event_loop_policy(EventLoopPolicy())  # ty: ignore[deprecated]


def uninstall() -> None:
    """Restore the default asyncio event loop policy."""
    _asyncio.set_event_loop_policy(None)  # ty: ignore[deprecated]


def run[Result](
    main: _typing.Coroutine[_typing.Any, _typing.Any, Result],
    *,
    debug: bool | None = None,
    loop_factory: _typing.Callable[[], _asyncio.AbstractEventLoop] | None = None,
) -> Result:
    """Run a coroutine on a fresh hvloop event loop, then clean up.

    Delegate to ``asyncio.Runner`` for task cancellation and shutdown.
    """
    if not _asyncio.iscoroutine(main):
        raise ValueError(f"a coroutine was expected, got {main!r}")

    if loop_factory is None:
        loop_factory = new_event_loop

    with _asyncio.Runner(debug=debug, loop_factory=loop_factory) as runner:
        return runner.run(main)
