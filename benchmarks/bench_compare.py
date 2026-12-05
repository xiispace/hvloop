"""Paired hvloop/uvloop throughput. Run with a Release build and uvloop installed.

Each sample uses a fresh loop, with one untimed warmup sample per implementation.
The TCP cases use the repository's echo protocol and include connection setup.
Use --case to isolate a workload under a profiler and --loop to select a backend.
"""

import argparse
import asyncio
import gc
import importlib
import platform
import statistics
import time

from bench_tcp_echo import _run as tcp_echo


def callbacks(loop, count):
    """Enqueue and dispatch one argument per callback, in batches of 256."""

    def noop(value):
        pass

    def batch(remaining):
        n = min(remaining, 256)
        for i in range(n):
            loop.call_soon(noop, i)
        if remaining > n:
            loop.call_soon(batch, remaining - n)
        else:
            loop.call_soon(loop.stop)

    loop.call_soon(batch, count)
    loop.run_forever()


async def yields(count):
    for _ in range(count):
        await asyncio.sleep(0)


def sample(factory, case):
    gc.collect()
    loop = factory()
    try:
        if case.startswith("tcp"):
            size = {"tcp-64": 64, "tcp-10k": 10240}[case]
            elapsed = loop.run_until_complete(tcp_echo(loop, 100, size, 100))
            return 10000 / elapsed
        count = 100000
        start = time.perf_counter()
        if case == "callbacks":
            callbacks(loop, count)
        else:
            loop.run_until_complete(yields(count))
        return count / (time.perf_counter() - start)
    finally:
        loop.close()


def main():
    cases = ("callbacks", "yield", "tcp-64", "tcp-10k")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--case", choices=cases, action="append")
    parser.add_argument("--loop", choices=("hvloop", "uvloop"), action="append")
    parser.add_argument("--repeat", type=int, default=7)
    args = parser.parse_args()
    if args.repeat < 1:
        parser.error("--repeat must be positive")
    names = args.loop or ["hvloop", "uvloop"]
    backends = {name: importlib.import_module(name) for name in names}
    print(f"Python {platform.python_version()}, {platform.platform()}")
    for name, backend in backends.items():
        print(name, backend.__version__)
    for case in args.case or cases:
        samples = {name: [] for name in names}
        for i in range(args.repeat + 1):
            for name in (names if i % 2 else reversed(names)):
                rate = sample(backends[name].new_event_loop, case)
                if i:
                    samples[name].append(rate)
        for name, rates in samples.items():
            print(
                f"{case:10} {name:8} {statistics.median(rates):12,.0f} ops/s"
                f"   [{', '.join(f'{r:.0f}' for r in rates)}]",
                flush=True,
            )


if __name__ == "__main__":
    main()
