# cython: language_level=3
#
# libhv C API declarations (subset needed for the M1 loop core).
#
# Truth source: vendor/libhv/event/hloop.h
#
# NOTE on GIL discipline: every C callback typedef below is invoked by libhv
# from inside ``hloop_process_events`` while we have released the GIL. The
# Cython functions we hand to these typedefs are therefore declared
# ``noexcept nogil`` and re-acquire the GIL with ``with gil`` internally.
# Functions that may block (``hloop_process_events``) are declared ``nogil``
# so they can be called inside a ``with nogil:`` block.

from libc.stdint cimport uint8_t, uint32_t, int64_t
from cpython.object cimport PyObject


cdef extern from "hv/hloop.h" nogil:
    # ----- opaque / event types -------------------------------------------
    ctypedef struct hloop_t
    ctypedef struct htimer_t
    ctypedef struct hio_t

    # Opaque view of the C ``struct sockaddr`` (full definition comes from the
    # platform headers pulled in by hloop.h -> hplatform.h).
    cdef struct sockaddr:
        pass

    ctypedef void (*htimer_cb)  (htimer_t* timer) noexcept nogil

    # IO callbacks. libhv usually invokes these from hloop_process_events with
    # the GIL released, but a few fire synchronously from a Python-held-GIL
    # call (e.g. hio_write's direct-write completion, hio_close with an empty
    # write queue). ``with gil`` handles both (PyGILState_Ensure is reentrant).
    # Raw event-dispatch callback for hio_add. NOTE (M2b): hio_add REPLACES
    # the io's event-dispatch callback (hloop.c: io->cb = (hevent_cb)cb); the
    # high-level API installs nio.c's hio_handle_events there. Passing our own
    # hio_cb means libhv never reads/writes the fd itself and we get raw
    # readiness notifications (hio_revents) instead.
    ctypedef void (*hio_cb)     (hio_t* io) noexcept nogil

    ctypedef void (*haccept_cb) (hio_t* io) noexcept nogil
    ctypedef void (*hconnect_cb)(hio_t* io) noexcept nogil
    ctypedef void (*hread_cb)   (hio_t* io, void* buf, int readbytes) noexcept nogil
    ctypedef void (*hwrite_cb)  (hio_t* io, const void* buf, int writebytes) noexcept nogil
    ctypedef void (*hclose_cb)  (hio_t* io) noexcept nogil

    # The public hevent_t struct. We only touch the fields we need; libhv lays
    # the same header (HEVENT_FIELDS) at the start of htimer_t/hio_t,
    # so casting those to hevent_t* to reach ``userdata`` is valid.
    ctypedef struct hevent_t:
        void* userdata

    # ----- loop lifecycle -------------------------------------------------
    hloop_t* hloop_new(int flags)
    void     hloop_free(hloop_t** pp)

    # Single iteration: poll ios (blocking up to timeout_ms, but clamped to the
    # nearest htimer), then run timers/idles/pendings. Releases nothing on its
    # own; we wrap calls in ``with nogil``.
    int hloop_process_events(hloop_t* loop, int timeout_ms) nogil

    int hloop_stop(hloop_t* loop)
    int hloop_wakeup(hloop_t* loop)

    # ----- timers ---------------------------------------------------------
    htimer_t* htimer_add(hloop_t* loop, htimer_cb cb,
                         uint32_t timeout_ms, uint32_t repeat)
    void htimer_reset(htimer_t* timer, uint32_t timeout_ms)
    void htimer_del(htimer_t* timer)

    # ----- io (M2a: TCP transports / server) -------------------------------
    int HV_READ
    int HV_WRITE
    int HV_RDWR

    hio_t* hio_get(hloop_t* loop, int fd)
    int    hio_add(hio_t* io, hio_cb cb, int events)
    int    hio_del(hio_t* io, int events)

    # Readiness bits (HV_READ/HV_WRITE) accumulated by the iowatcher for the
    # current dispatch; cleared via hvloop_io_clear_revents (M2b fd watching).
    int    hio_revents(hio_t* io)

    int       hio_fd(hio_t* io)
    int       hio_error(hio_t* io)
    sockaddr* hio_localaddr(hio_t* io)
    sockaddr* hio_peeraddr(hio_t* io)
    void      hio_set_context(hio_t* io, void* ctx)
    void*     hio_context(hio_t* io)

    void hio_setcb_accept (hio_t* io, haccept_cb  accept_cb)
    void hio_setcb_connect(hio_t* io, hconnect_cb connect_cb)
    void hio_setcb_read   (hio_t* io, hread_cb    read_cb)
    void hio_setcb_write  (hio_t* io, hwrite_cb   write_cb)
    void hio_setcb_close  (hio_t* io, hclose_cb   close_cb)

    void   hio_set_readbuf(hio_t* io, void* buf, size_t len)
    void   hio_set_max_write_bufsize(hio_t* io, uint32_t size)
    size_t hio_write_bufsize(hio_t* io)
    void   hio_set_connect_timeout(hio_t* io, int timeout_ms)
    void   hio_set_peeraddr(hio_t* io, sockaddr* addr, int addrlen)

    int hio_accept (hio_t* io)
    int hio_connect(hio_t* io)
    # These two are #define'd in hloop.h (hio_read / hio_del(io, HV_READ));
    # declaring them as functions lets the C preprocessor expand them.
    int hio_read_start(hio_t* io)
    int hio_read_stop (hio_t* io)
    int hio_write  (hio_t* io, const void* buf, size_t len)
    int hio_close  (hio_t* io)


# ----- hsocket helpers (linked into hv_static from libhv/base) -------------
cdef extern from "hv/hsocket.h" nogil:
    ctypedef union sockaddr_u:
        sockaddr sa

    int sockaddr_set_ipport(sockaddr_u* addr, const char* host, int port)
    int sockaddr_len(sockaddr_u* addr)
    int tcp_nodelay(int sockfd, int on)


# Convenience setters mirroring the libhv macros (these are #defines in C, so
# we re-implement them as inline helpers here).
cdef inline void hevent_set_userdata(void* ev, void* udata) nogil:
    (<hevent_t*>ev).userdata = udata


cdef inline void* hevent_get_userdata(void* ev) nogil:
    return (<hevent_t*>ev).userdata


# ---------------------------------------------------------------------------
# Self-drive shim (src/hvloop/hvloop_shim.h).
#
# hvloop drives the loop via hloop_process_events rather than hloop_run, so the
# loop's status field stays at its initial HLOOP_STATUS_STOP. That makes
# hloop_process_events bail out right after the poll (hloop.c:170) and skip
# hloop_process_pendings, so IO callbacks (incl. the internal wakeup-fd reader)
# never run and the loop spins at 100% CPU. There is no public API to flip the
# status without entering hloop_run, so these helpers set it directly. We
# mirror hloop_run by setting RUNNING before the loop and STOP on exit.
# ---------------------------------------------------------------------------
cdef extern from "hvloop_shim.h" nogil:
    void hvloop_set_status_running(hloop_t* loop)
    void hvloop_set_status_stop(hloop_t* loop)

    # fd watching (M2b) helper; see hvloop_shim.h for rationale.
    void hvloop_io_clear_revents(hio_t* io)

    # TCP (M2a) helpers; see hvloop_shim.h for rationale.
    void hvloop_hio_set_error(hio_t* io, int err)
    int  hvloop_shutdown_wr(int fd)
    int  hvloop_sock_error(int fd)
    void hvloop_hio_release_external(hio_t* io)
    int  hvloop_sockaddr_info(sockaddr* sa, char* ip, int iplen, int* port,
                              uint32_t* flowinfo, uint32_t* scope_id)
    int  hvloop_fd_sockaddr_info(int fd, int peer, char* ip, int iplen, int* port,
                                 uint32_t* flowinfo, uint32_t* scope_id)

    enum:
        HVLOOP_USE_KQUEUE
        HVLOOP_FD_NONE
        HVLOOP_FD_TCP
        HVLOOP_FD_CONNECT
        HVLOOP_FD_LISTEN
        HVLOOP_FD_WATCH

    ctypedef struct hvloop_fd_t:
        int fd
        uint8_t kind
        uint8_t wanted
        uint8_t closed
        void* obj

    ctypedef struct hvloop_kq_t:
        pass

    hvloop_kq_t* hvloop_kq_new()
    void hvloop_kq_free(hvloop_kq_t* kq)
    void hvloop_kq_wakeup(hvloop_kq_t* kq)
    void hvloop_kq_drain_wakeup(hvloop_kq_t* kq)
    hvloop_fd_t* hvloop_kq_fd_alloc(hvloop_kq_t* kq, int fd, uint8_t kind, uint8_t external, void* obj)
    int hvloop_kq_set_events(hvloop_kq_t* kq, hvloop_fd_t* slot, uint8_t wanted)
    void hvloop_kq_fd_close(hvloop_kq_t* kq, hvloop_fd_t* slot)
    int hvloop_kq_poll(hvloop_kq_t* kq, hloop_t* loop, int timeout_ms) nogil
    void hvloop_kq_end_dispatch(hvloop_kq_t* kq)
    int hvloop_kq_ev_info(hvloop_kq_t* kq, int idx, void** out_udata, int* out_err, int64_t* out_data)
    void* hvloop_kq_ev_udata(hvloop_kq_t* kq, int idx)
    int hvloop_kq_ev_kind(hvloop_kq_t* kq, int idx, int* out_err)
    void hvloop_tune_unix_sockbuf(int fd)
    int hvloop_set_nonblocking(int fd)
    int64_t hvloop_recv_nb(int fd, void* buf, size_t len, int* out_err)
    int64_t hvloop_send_nb(int fd, const void* buf, size_t len, int* out_err)
    int hvloop_accept_nb(int listen_fd, int* out_err)
    int hvloop_connect_nb(int fd, sockaddr* addr, int addrlen, int* out_err)

cdef extern from "hvloop_shim.h":
    PyObject* hvloop_recv_pybytes(int fd, int64_t avail, int* out_err) noexcept

    ctypedef struct hvloop_ready_t:
        PyObject** buf
        Py_ssize_t head
        Py_ssize_t tail
        Py_ssize_t cap

    ctypedef PyObject* (*hvloop_handle_repr_fn)(PyObject* handle, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args, int cancelled)
    ctypedef int (*hvloop_handle_exc_fn)(PyObject* loop, PyObject* handle, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args)
    ctypedef int (*hvloop_custom_ctx_run_fn)(PyObject* ctx, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args)
    ctypedef int (*hvloop_debug_check_cb_fn)(PyObject* loop, PyObject* cb, int threadsafe)
    ctypedef int (*hvloop_timer_run_fn)(PyObject* timer_handle)

    object hvloop_init_handle_runtime(
        hvloop_handle_repr_fn repr_cb,
        hvloop_handle_exc_fn exc_cb,
        hvloop_custom_ctx_run_fn custom_ctx_cb,
        hvloop_debug_check_cb_fn debug_cb,
        PyObject* kw_context_str,
        PyObject* kw_callback_str,
    )
    int hvloop_ready_init(hvloop_ready_t* r, Py_ssize_t init_cap) except -1
    void hvloop_ready_clear(hvloop_ready_t* r)
    void hvloop_ready_free(hvloop_ready_t* r)
    int hvloop_ready_push(hvloop_ready_t* r, PyObject* item) except -1
    object hvloop_new_handle_c(PyObject* callback, PyObject* cb_args, PyObject* loop_obj, PyObject* context, uint8_t repeat)
    void hvloop_handle_cancel_c(PyObject* handle_obj)
    int hvloop_handle_cancelled_c(PyObject* handle_obj)
    int hvloop_handle_run_c(PyObject* handle_obj) except -1
    PyObject* hvloop_call_soon_c(
        PyObject* loop_obj,
        hvloop_ready_t* r,
        int closed,
        int debug,
        int threadsafe,
        PyObject* const* args,
        Py_ssize_t nargs,
        PyObject* kwnames,
        int* out_need_wakeup,
    )
    int hvloop_ready_drain(
        hvloop_ready_t* r,
        int* stopping,
        PyObject* hio_objs,
        PyObject* timer_handles,
        Py_ssize_t burst_limit,
        hvloop_timer_run_fn timer_run_cb,
    ) except -1
