"""Public behavior adapted from uvloop v0.23.0 (see LICENSE-uvloop).

Upstream tests/test_base.py: test_handle_weakref, test_call_soon_1/2/3,
test_call_later_3/4.
Upstream tests/test_context.py: test_task_context_1/2.
Upstream tests/test_tcp.py: test_create_connection_wrong_sock, test_create_server_wrong_sock.
Upstream tests/test_dns.py: test_getaddrinfo_12/13/14/15.
"""

import asyncio
import contextvars
import functools
import socket
import weakref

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


def test_ready_handle_weakref(loop):
    handle = loop.call_soon(loop.stop)
    ref = weakref.ref(handle)
    assert ref() is handle
    del handle
    loop.run_forever()
    assert ref() is None


def test_call_soon_cancel_in_batch(loop):
    seen = []

    def record(value):
        seen.append(value)
        loop.stop()

    loop.call_soon(record, 10)
    handle = loop.call_soon(record, 100)
    assert "record" in repr(handle)
    handle.cancel()
    assert "cancelled" in repr(handle)
    loop.call_soon(record, 1)
    loop.run_forever()
    assert seen == [10, 1]


@pytest.mark.parametrize("schedule", ["soon", "later"])
@pytest.mark.parametrize("capture", ["argument", "default"])
def test_completed_callback_releases_future(loop, schedule, capture):
    future = loop.create_future()
    ref = weakref.ref(future)
    schedule_cb = (
        loop.call_soon
        if schedule == "soon"
        else (functools.partial(loop.call_later, 0.001))
    )
    if capture == "argument":
        schedule_cb(lambda f: f.set_result(None), future)
    else:
        schedule_cb(lambda f=future: f.set_result(None))
    loop.run_until_complete(future)
    del future
    assert ref() is None


def test_child_task_inherits_creation_context(loop):
    var = contextvars.ContextVar("value", default="initial")

    async def child():
        await asyncio.sleep(0)
        assert var.get() == "initial"
        var.set("child")

    async def parent():
        task = loop.create_task(child())
        var.set("parent")
        await task
        assert var.get() == "parent"

    loop.run_until_complete(parent())
    assert var.get() == "initial"


def test_done_callback_context_isolated_from_task(loop):
    var = contextvars.ContextVar("value", default="outer")
    seen = []

    def on_done(future):
        seen.append(var.get())
        var.set("callback")

    async def main():
        for i in range(2):
            var.set(i)
            future = loop.create_future()
            future.add_done_callback(on_done)
            var.set("task")
            loop.call_soon(future.set_result, None)
            await future
            assert var.get() == "task"

    loop.run_until_complete(main())
    assert seen == [0, 1]
    assert var.get() == "outer"


@pytest.mark.parametrize(
    ("host", "port"),
    [
        ("127.0.0.1", 80),
        ("::1", 80),
        ("127.0.0.1", "80"),
        (b"127.0.0.1", b"80"),
        (b"127.0.0.1", b"http"),
        ("127.0.0.1", "http"),
    ],
)
def test_resolve_loopback(loop, host, port):
    kwargs = {"type": socket.SOCK_STREAM}
    try:
        expected = socket.getaddrinfo(host, port, **kwargs)
    except socket.gaierror as exc:
        # The system services database may be unavailable.
        with pytest.raises(socket.gaierror) as caught:
            loop.run_until_complete(loop.getaddrinfo(host, port, **kwargs))
        assert caught.value.errno == exc.errno
    else:
        actual = loop.run_until_complete(loop.getaddrinfo(host, port, **kwargs))

        # musl can supply a canonical name even without AI_CANONNAME.
        def addresses(infos):
            return [(af, kind, proto, addr) for af, kind, proto, _, addr in infos]

        assert addresses(actual) == addresses(expected)


@pytest.mark.parametrize("method", ["create_connection", "create_server"])
def test_tcp_rejects_datagram_socket(loop, method):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        with pytest.raises(ValueError, match="Stream Socket"):
            loop.run_until_complete(getattr(loop, method)(asyncio.Protocol, sock=sock))
