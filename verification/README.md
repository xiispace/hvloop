# Event-loop verification

The reference revision is `8044766` with libhv `b1a6cbd`. Run `python -m pytest tests` against a freshly built extension. Run `z3 verification/event_loop.smt2` to check the two model properties. Each query should return `unsat`.

## Counterexamples and proof scope

| Claim | Witness on the reference revision | Change and evidence |
| --- | --- | --- |
| A positive timer runs at or after its deadline | A one-second timer ran 45.8 ms early on Linux. In `htimer_add`, libhv rounds some deadlines down to a 100 ms boundary. Rounding the requested interval up to a millisecond still permits an early wake. | The loop uses a monotonic clock and compares the native wake with the original deadline. An early wake resets the same registration. The SMT induction checks at-most-once delivery and deadline safety over arbitrary wake, cancel and close sequences. The Python tests exercise real native timers around the rounding boundaries. |
| A successful send count can be used to slice the original buffer | A view of three 32-bit integers has length 3. The socket accepted all 12 bytes and the coroutine kept waiting for writability. | Pending writes retain a one-dimensional byte view. The SMT query checks offset bounds, exact completion and progress for each positive partial send. Socketpair tests compare received bytes with the input across four element formats and two sizes. |

The timer model assumes serialized operations, a monotonic clock and a successful native registration. Wake times are unconstrained, covering both coalescing and the uint32 interval cap. The send model assumes the OS accepts a prefix of the supplied buffer and returns its byte count. Eventual delivery requires the socket to become writable and the event loop to run. Verification of the Cython compiler, C pointer lifetimes, OS scheduling and the libhv implementation lies outside these two models.

## Regression coverage

| Historical evidence | Observable property | Check |
| --- | --- | --- |
| `14e0018` and M1 wakeup regressions | Posted callbacks wake the idle loop. Uncancelled callbacks from one producer run once in insertion order. | Existing idle latency and repeated wakeup tests, plus all eight cancellation masks for a batch of three callbacks. |
| `b698d45` | Replacing or resetting the exception handler takes effect immediately. | All 27 three-assignment traces over two handlers and the default. |
| M1 timer cleanup | Cancelling and closing release pending registrations. Repeated cancellation remains safe after close. | All distinct permutations of cancel, cancel and close for four timer intervals, plus weak-reference checks after teardown. |
| M1 exception dispatch and loop restart | Immediate and native timers propagate the original interrupt. A subsequent run can dispatch a timer again. | Both interrupt types crossed with both scheduling paths and both loop runners. |
| `6e5504c` | An explicit task context is accepted on Python 3.11+ and rejected on 3.10. Values remain isolated from the caller. | Three context values checked against the running interpreter's contract. Linux source builds also exercise PIC linkage. |
| `7ff1233` and the M2 watcher lifecycle | Reader and writer slots are independent. Removing a watcher leaves the caller's socket usable. | All 64 length-three add/remove traces, with a bidirectional data exchange after removal, plus the existing loop-close and flow-control tests. |
| `3265bed` | Address decoding initializes the address text, port, flow and scope for each socket family. | `sockaddr.c` checks the actual shim for IPv4, IPv6 and all remaining family values representable on the test platform, starting with nonzero output fields. |
| M3 Uvicorn factory wiring | The served request observes an hvloop loop under either supported configuration. | Parameterized real Uvicorn server and HTTP probe. |

After building the extension on Linux, install `z3-solver` and run `bash verification/check.sh` to execute the native shim property and verify both solver results. The Linux CI job uses the same command.

The recorded build fixes for Cython compatibility, Windows CMake paths, macOS cross-compilation and Make targets have platform or build-command acceptance checks. The table covers selected runtime contracts. Property coverage for earlier build toolchains and historical release environments remains open. Backpressure on Windows also remains an open question in the project's existing test suite.

## Measurements against `8044766`

The HTTP comparison used the existing Uvicorn/h11 benchmark, CPython 3.12.14 and Linux x86_64. Both builds ran with the same dependencies and load generator, 50 keep-alive connections, a 0.5-second warmup and a five-second measurement window. Each row contains six measurements interleaved across builds.

| Build | Requests per second | Median |
| --- | --- | ---: |
| Reference | 17,871, 17,535, 18,154, 17,079, 16,571, 18,391 | 17,703 |
| Working tree | 15,984, 16,982, 17,882, 17,895, 17,880, 17,731 | 17,806 |

The ranges overlap. The measured median ratio is 1.006×. An isolated timing of h11's receive-buffer append and request parser on the benchmark GET took 6.12–6.32 µs per request over five runs of 100,000 requests. The 100× target gives the entire single-process server about 0.56 µs per request on this host.

Counting physical source lines in Python, Cython, C, headers, CMake, Make, project and workflow configuration, shell and SMT gives 8,111 lines at the reference and 8,030 with the changes. Tests, benchmarks and verification code count toward both figures where present. The 50% target is at most 4,055 lines.
