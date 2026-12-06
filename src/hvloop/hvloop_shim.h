#ifndef HVLOOP_SHIM_H
#define HVLOOP_SHIM_H
/* hloop_t is opaque in the public hloop.h; the struct definition lives in
 * libhv's internal header event/hevent.h, which is already on our include
 * path. Including the real header keeps field offsets correct for the
 * vendored libhv version. */
#include "hevent.h"

static inline void hvloop_set_status_running(hloop_t* loop) {
    loop->status = HLOOP_STATUS_RUNNING;
}
static inline void hvloop_set_status_stop(hloop_t* loop) {
    loop->status = HLOOP_STATUS_STOP;
}

/* ---------------------------------------------------------------------------
 * TCP (M2a) helpers.
 * ------------------------------------------------------------------------- */

/* hio_close() defers the actual close while the write queue is non-empty and
 * io->error == 0 (graceful flush, nio.c). Setting an error first forces the
 * immediate-close path; transport.abort() uses this to discard the buffer. */
static inline void hvloop_hio_set_error(hio_t* io, int err) {
    io->error = err;
}

/* shutdown(SHUT_WR) for transport.write_eof(); libhv has no half-close API
 * (tech design section 6). SD_SEND == SHUT_WR == 1, but spell both out. */
static inline int hvloop_shutdown_wr(int fd) {
#ifdef OS_WIN
    return shutdown(fd, SD_SEND);
#else
    return shutdown(fd, SHUT_WR);
#endif
}

/* Release an hio that wraps a *caller-owned* fd (create_server(sock=...))
 * WITHOUT closing the fd (tech design section 7: the fd stays owned by the
 * Python socket object).
 *   - all callbacks/context are cleared so nothing re-enters Python;
 *   - io_type is reset to HIO_TYPE_UNKNOWN so hio_close() skips
 *     closesocket(io->fd) (nio.c only closes HIO_TYPE_SOCKET/PIPE fds);
 *   - hio_close() then unregisters the fd from the io watcher (hio_done ->
 *     hio_del) and clears any pending-event flags.
 * The hio_t struct itself intentionally stays in loop->ios: freeing it here
 * (hio_detach + hio_free) could leave a dangling pointer in the loop's
 * pending-event queue if this runs from inside an io callback of the same
 * poll iteration. libhv reuses the slot on the next hio_get(fd) and frees it
 * in hloop_free. */
static inline void hvloop_hio_release_external(hio_t* io) {
    hio_setcb_accept(io, NULL);
    hio_setcb_connect(io, NULL);
    hio_setcb_read(io, NULL);
    hio_setcb_write(io, NULL);
    hio_setcb_close(io, NULL);
    hio_set_context(io, NULL);
    hevent_set_userdata(io, NULL);
    hio_set_type(io, HIO_TYPE_UNKNOWN);
    hio_close(io);
}

/* ---------------------------------------------------------------------------
 * fd watching (M2b) helpers.
 * ------------------------------------------------------------------------- */

/* Clear io->revents after the raw fd-watcher callback dispatched the
 * reader/writer handles. hio_add(io, cb, events) REPLACES the io's
 * event-dispatch callback (hloop.c: io->cb = cb), so nio.c's
 * hio_handle_events never runs for watched fds and its end-of-dispatch
 * ``io->revents = 0`` must be mirrored here: the iowatcher backends
 * accumulate readiness with |= (e.g. kqueue.c: io->revents |= HV_READ), so a
 * stale bit would mis-dispatch the wrong direction on the io's next wakeup. */
static inline void hvloop_io_clear_revents(hio_t* io) {
    io->revents = 0;
}

/* Pending socket error (SO_ERROR). libhv's nio_connect reports a failed
 * connect via getpeername()'s errno (EINVAL on macOS, ENOTCONN on Linux)
 * instead of the real connect error; the close dispatch for a connecting
 * transport queries SO_ERROR to recover e.g. ECONNREFUSED. Returns the
 * pending error, 0 if none, -1 if getsockopt itself failed. */
static inline int hvloop_sock_error(int fd) {
    int err = 0;
    socklen_t len = (socklen_t)sizeof(err);
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&err, &len) != 0) {
        return -1;
    }
    return err;
}

/* Decode a sockaddr into (family, ip, port, flowinfo, scope_id) for
 * transport.get_extra_info('sockname'/'peername'). Returns the address
 * family, or -1 if sa is NULL / undecodable. */
static inline int hvloop_sockaddr_info(struct sockaddr* sa,
                                       char* ip, int iplen, int* port,
                                       uint32_t* flowinfo, uint32_t* scope_id) {
    *port = 0;
    *flowinfo = 0;
    *scope_id = 0;
    /* Families other than INET/INET6 return without writing ip; a caller that
     * only checks for -1 must not read stale stack content as an address. */
    if (ip != NULL && iplen > 0) ip[0] = '\0';
    if (sa == NULL) return -1;
    if (sa->sa_family == AF_INET) {
        struct sockaddr_in* sin = (struct sockaddr_in*)sa;
        if (inet_ntop(AF_INET, &sin->sin_addr, ip, iplen) == NULL) return -1;
        *port = (int)ntohs(sin->sin_port);
        return AF_INET;
    }
    if (sa->sa_family == AF_INET6) {
        struct sockaddr_in6* sin6 = (struct sockaddr_in6*)sa;
        if (inet_ntop(AF_INET6, &sin6->sin6_addr, ip, iplen) == NULL) return -1;
        *port = (int)ntohs(sin6->sin6_port);
        *flowinfo = ntohl(sin6->sin6_flowinfo);
        *scope_id = (uint32_t)sin6->sin6_scope_id;
        return AF_INET6;
    }
    return (int)sa->sa_family;
}

static inline int hvloop_fd_sockaddr_info(int fd, int peer,
                                          char* ip, int iplen, int* port,
                                          uint32_t* flowinfo, uint32_t* scope_id) {
    struct sockaddr_storage ss;
    socklen_t len = (socklen_t)sizeof(ss);
    int rc = peer ? getpeername(fd, (struct sockaddr*)&ss, &len)
                  : getsockname(fd, (struct sockaddr*)&ss, &len);
    if (rc != 0) {
        *port = 0;
        *flowinfo = 0;
        *scope_id = 0;
        if (ip != NULL && iplen > 0) ip[0] = '\0';
        return -1;
    }
    return hvloop_sockaddr_info((struct sockaddr*)&ss, ip, iplen, port, flowinfo, scope_id);
}

/* ---------------------------------------------------------------------------
 * Fast batched-delta kqueue poller & direct non-blocking socket helpers.
 * Enabled on kqueue platforms (macOS / BSD); Linux / Windows keep libhv path.
 * ------------------------------------------------------------------------- */
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
#define HVLOOP_USE_KQUEUE 1
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

#define HVLOOP_FD_NONE    0
#define HVLOOP_FD_TCP     1
#define HVLOOP_FD_CONNECT 2
#define HVLOOP_FD_LISTEN  3
#define HVLOOP_FD_WATCH   4

typedef struct hvloop_fd_s {
    int fd;
    uint8_t kind;
    uint8_t wanted;
    uint8_t armed;
    uint8_t in_dirty;
    uint8_t external;
    uint8_t closed;
    void* obj;
    struct hvloop_fd_s* next_free;
} hvloop_fd_t;

typedef struct hvloop_kq_s {
    int kqfd;
    int wake_pipe[2];
    int use_evfilt_user;
    int in_dispatch;
    int change_count;
    int change_cap;
    struct kevent* changes;
    int event_cap;
    int grow_events;
    struct kevent* events;
    int dirty_count;
    int dirty_cap;
    hvloop_fd_t** dirty;
    hvloop_fd_t* deferred_free;
    hvloop_fd_t* slot_freelist;
    int slot_freecount;
} hvloop_kq_t;

static inline int hvloop_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    if ((flags & O_NONBLOCK) == 0) {
        if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) return -1;
    }
    return 0;
}

static inline void hvloop_tune_unix_sockbuf(int fd) {
    int cur = 0;
    socklen_t len = sizeof(cur);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &cur, &len) == 0 && cur == 8192) {
        int sz = 65536;
        (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
    }
    cur = 0;
    len = sizeof(cur);
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &cur, &len) == 0 && cur == 8192) {
        int sz = 65536;
        (void)setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    }
}

static inline int64_t hvloop_recv_nb(int fd, void* buf, size_t len, int* out_err) {
    ssize_t n;
    for (;;) {
        n = read(fd, buf, len);
        if (n >= 0) return (int64_t)n;
        int err = errno;
        if (err == EINTR) continue;
        *out_err = err;
        return -1;
    }
}

static inline int64_t hvloop_send_nb(int fd, const void* buf, size_t len, int* out_err) {
    ssize_t n;
    for (;;) {
        n = write(fd, buf, len);
        if (n >= 0) return (int64_t)n;
        int err = errno;
        if (err == EINTR) continue;
        *out_err = err;
        return -1;
    }
}

static inline int hvloop_accept_nb(int listen_fd, int* out_err) {
    for (;;) {
        int cfd = accept(listen_fd, NULL, NULL);
        if (cfd >= 0) {
            hvloop_set_nonblocking(cfd);
            return cfd;
        }
        int err = errno;
        if (err == EINTR) continue;
        *out_err = err;
        return -1;
    }
}

static inline int hvloop_connect_nb(int fd, struct sockaddr* addr, int addrlen, int* out_err) {
    int rc = connect(fd, addr, (socklen_t)addrlen);
    if (rc == 0) return 0;
    int err = errno;
    if (err == EINPROGRESS) return 1;
    *out_err = err;
    return -1;
}

static inline hvloop_kq_t* hvloop_kq_new(void) {
    hvloop_kq_t* kq = (hvloop_kq_t*)calloc(1, sizeof(hvloop_kq_t));
    if (kq == NULL) return NULL;
    kq->wake_pipe[0] = -1;
    kq->wake_pipe[1] = -1;
    kq->kqfd = kqueue();
    if (kq->kqfd < 0) {
        free(kq);
        return NULL;
    }
    fcntl(kq->kqfd, F_SETFD, FD_CLOEXEC);
    kq->change_cap = 256;
    kq->event_cap = 512;
    kq->dirty_cap = 256;
    kq->changes = (struct kevent*)malloc(sizeof(struct kevent) * (size_t)kq->change_cap);
    kq->events = (struct kevent*)malloc(sizeof(struct kevent) * (size_t)kq->event_cap);
    kq->dirty = (hvloop_fd_t**)malloc(sizeof(hvloop_fd_t*) * (size_t)kq->dirty_cap);
    if (!kq->changes || !kq->events || !kq->dirty) {
        free(kq->changes);
        free(kq->events);
        free(kq->dirty);
        close(kq->kqfd);
        free(kq);
        return NULL;
    }
#ifdef EVFILT_USER
    {
        struct kevent ev;
        EV_SET(&ev, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, NULL);
        if (kevent(kq->kqfd, &ev, 1, NULL, 0, NULL) == 0) {
            kq->use_evfilt_user = 1;
        }
    }
#endif
    if (!kq->use_evfilt_user) {
        if (pipe(kq->wake_pipe) != 0) {
            free(kq->changes);
            free(kq->events);
            free(kq->dirty);
            close(kq->kqfd);
            free(kq);
            return NULL;
        }
        hvloop_set_nonblocking(kq->wake_pipe[0]);
        hvloop_set_nonblocking(kq->wake_pipe[1]);
        fcntl(kq->wake_pipe[0], F_SETFD, FD_CLOEXEC);
        fcntl(kq->wake_pipe[1], F_SETFD, FD_CLOEXEC);
        struct kevent ev;
        EV_SET(&ev, (uintptr_t)kq->wake_pipe[0], EVFILT_READ, EV_ADD | EV_ENABLE, 0, 0, NULL);
        kevent(kq->kqfd, &ev, 1, NULL, 0, NULL);
    }
    return kq;
}

static inline void hvloop_kq_free(hvloop_kq_t* kq) {
    if (kq == NULL) return;
    hvloop_fd_t* cur = kq->deferred_free;
    while (cur != NULL) {
        hvloop_fd_t* nxt = cur->next_free;
        free(cur);
        cur = nxt;
    }
    kq->deferred_free = NULL;
    cur = kq->slot_freelist;
    while (cur != NULL) {
        hvloop_fd_t* nxt = cur->next_free;
        free(cur);
        cur = nxt;
    }
    kq->slot_freelist = NULL;
    kq->slot_freecount = 0;
    if (kq->wake_pipe[0] >= 0) close(kq->wake_pipe[0]);
    if (kq->wake_pipe[1] >= 0) close(kq->wake_pipe[1]);
    if (kq->kqfd >= 0) close(kq->kqfd);
    free(kq->changes);
    free(kq->events);
    free(kq->dirty);
    free(kq);
}

static inline void hvloop_kq_wakeup(hvloop_kq_t* kq) {
    if (kq == NULL) return;
#ifdef EVFILT_USER
    if (kq->use_evfilt_user) {
        struct kevent ev;
        EV_SET(&ev, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
        kevent(kq->kqfd, &ev, 1, NULL, 0, NULL);
        return;
    }
#endif
    if (kq->wake_pipe[1] >= 0) {
        char b = 1;
        ssize_t r = write(kq->wake_pipe[1], &b, 1);
        (void)r;
    }
}

static inline void hvloop_kq_drain_wakeup(hvloop_kq_t* kq) {
    if (kq->use_evfilt_user || kq->wake_pipe[0] < 0) return;
    char buf[64];
    while (read(kq->wake_pipe[0], buf, sizeof(buf)) > 0) {}
}

static inline hvloop_fd_t* hvloop_kq_fd_alloc(hvloop_kq_t* kq, int fd, uint8_t kind, uint8_t external, void* obj) {
    hvloop_fd_t* slot;
    if (kq != NULL && kq->slot_freelist != NULL) {
        slot = kq->slot_freelist;
        kq->slot_freelist = slot->next_free;
        kq->slot_freecount--;
    } else {
        slot = (hvloop_fd_t*)malloc(sizeof(hvloop_fd_t));
        if (slot == NULL) return NULL;
    }
    slot->fd = fd;
    slot->kind = kind;
    slot->wanted = 0;
    slot->armed = 0;
    slot->in_dirty = 0;
    slot->external = external;
    slot->closed = 0;
    slot->obj = obj;
    slot->next_free = NULL;
    return slot;
}

static inline int hvloop_kq_set_events(hvloop_kq_t* kq, hvloop_fd_t* slot, uint8_t wanted) {
    if (slot == NULL || slot->closed) return 0;
    slot->wanted = wanted;
    if (slot->wanted != slot->armed && !slot->in_dirty) {
        if (kq->dirty_count == kq->dirty_cap) {
            int new_cap = kq->dirty_cap * 2;
            hvloop_fd_t** p = (hvloop_fd_t**)realloc(kq->dirty, sizeof(hvloop_fd_t*) * (size_t)new_cap);
            if (p == NULL) return -1;
            kq->dirty = p;
            kq->dirty_cap = new_cap;
        }
        kq->dirty[kq->dirty_count++] = slot;
        slot->in_dirty = 1;
    }
    return 0;
}

static inline void hvloop_kq_fd_close(hvloop_kq_t* kq, hvloop_fd_t* slot) {
    if (slot == NULL || slot->closed) return;
    slot->closed = 1;
    slot->obj = NULL;
    slot->wanted = 0;
    if (slot->external) {
        if (slot->armed != 0 && kq != NULL && kq->kqfd >= 0) {
            struct kevent dels[2];
            int nd = 0;
            if (slot->armed & HV_READ) {
                EV_SET(&dels[nd++], (uintptr_t)slot->fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
            }
            if (slot->armed & HV_WRITE) {
                EV_SET(&dels[nd++], (uintptr_t)slot->fd, EVFILT_WRITE, EV_DELETE, 0, 0, NULL);
            }
            if (nd > 0) {
                kevent(kq->kqfd, dels, nd, NULL, 0, NULL);
            }
        }
        slot->armed = 0;
    } else {
        close(slot->fd);
        slot->armed = 0;
    }
    if (kq != NULL && (kq->in_dispatch || slot->in_dirty)) {
        slot->next_free = kq->deferred_free;
        kq->deferred_free = slot;
    } else if (kq != NULL && kq->slot_freecount < 512) {
        slot->next_free = kq->slot_freelist;
        kq->slot_freelist = slot;
        kq->slot_freecount++;
    } else {
        free(slot);
    }
}

static inline int hvloop_kq_push_change(hvloop_kq_t* kq, uintptr_t ident, int16_t filter, uint16_t flags, void* udata) {
    if (kq->change_count == kq->change_cap) {
        int new_cap = kq->change_cap * 2;
        struct kevent* p = (struct kevent*)realloc(kq->changes, sizeof(struct kevent) * (size_t)new_cap);
        if (p == NULL) return -1;
        kq->changes = p;
        kq->change_cap = new_cap;
    }
    EV_SET(&kq->changes[kq->change_count++], ident, filter, flags, 0, 0, udata);
    return 0;
}

static inline void hvloop_kq_flush_changes(hvloop_kq_t* kq) {
    int n = kq->dirty_count;
    kq->dirty_count = 0;
    kq->change_count = 0;
    for (int i = 0; i < n; ++i) {
        hvloop_fd_t* s = kq->dirty[i];
        s->in_dirty = 0;
        if (s->closed) continue;
        uint8_t diff = s->wanted ^ s->armed;
        if (diff == 0) continue;
        if (diff & HV_READ) {
            uint16_t fl = (s->wanted & HV_READ) ? (EV_ADD | EV_ENABLE) : EV_DELETE;
            hvloop_kq_push_change(kq, (uintptr_t)s->fd, EVFILT_READ, fl, s);
        }
        if (diff & HV_WRITE) {
            uint16_t fl;
            if (s->wanted & HV_WRITE) {
                fl = (s->kind == HVLOOP_FD_TCP || s->kind == HVLOOP_FD_CONNECT)
                         ? (EV_ADD | EV_ENABLE | EV_ONESHOT)
                         : (EV_ADD | EV_ENABLE);
            } else {
                fl = EV_DELETE;
            }
            hvloop_kq_push_change(kq, (uintptr_t)s->fd, EVFILT_WRITE, fl, s);
        }
        s->armed = s->wanted;
    }
}

static inline int hvloop_kq_poll(hvloop_kq_t* kq, hloop_t* loop, int timeout_ms) {
    if (kq->grow_events) {
        int new_cap = kq->event_cap * 2;
        struct kevent* p = (struct kevent*)realloc(kq->events, sizeof(struct kevent) * (size_t)new_cap);
        if (p != NULL) {
            kq->events = p;
            kq->event_cap = new_cap;
        }
        kq->grow_events = 0;
    }
    int block_ms = timeout_ms;
    if (loop->ntimers > 0) {
        uint64_t now_hr = gethrtime_us();
        int64_t block_us = (int64_t)block_ms * 1000;
        if (loop->timers.root != NULL) {
            int64_t min_t = (int64_t)TIMER_ENTRY(loop->timers.root)->next_timeout - (int64_t)now_hr;
            if (min_t < block_us) block_us = min_t;
        }
        if (block_us <= 0) {
            block_ms = 0;
        } else {
            int64_t ms = block_us / 1000 + 1;
            if (ms < block_ms) block_ms = (int)ms;
        }
    }
    if (kq->dirty_count > 0) {
        hvloop_kq_flush_changes(kq);
    }
    struct timespec ts;
    struct timespec* tp = NULL;
    if (block_ms >= 0) {
        ts.tv_sec = block_ms / 1000;
        ts.tv_nsec = (long)(block_ms % 1000) * 1000000L;
        tp = &ts;
    }
    int nev = kevent(kq->kqfd, kq->changes, kq->change_count, kq->events, kq->event_cap, tp);
    kq->change_count = 0;
    if (nev < 0) {
        if (errno == EINTR) nev = 0;
        else nev = 0;
    }
    if (nev == kq->event_cap) {
        kq->grow_events = 1;
    }
    if (loop->ntimers > 0) {
        hloop_update_time(loop);
        if (loop->timers.root != NULL && TIMER_ENTRY(loop->timers.root)->next_timeout <= loop->cur_hrtime) {
            hloop_process_events(loop, -1);
        }
    }
    kq->in_dispatch = 1;
    return nev;
}

static inline void hvloop_kq_end_dispatch(hvloop_kq_t* kq) {
    kq->in_dispatch = 0;
    hvloop_fd_t* cur = kq->deferred_free;
    hvloop_fd_t* keep = NULL;
    kq->deferred_free = NULL;
    while (cur != NULL) {
        hvloop_fd_t* nxt = cur->next_free;
        if (cur->in_dirty) {
            cur->next_free = keep;
            keep = cur;
        } else if (kq->slot_freecount < 512) {
            cur->next_free = kq->slot_freelist;
            kq->slot_freelist = cur;
            kq->slot_freecount++;
        } else {
            free(cur);
        }
        cur = nxt;
    }
    kq->deferred_free = keep;
}

static inline int hvloop_kq_ev_info(hvloop_kq_t* kq, int idx, void** out_udata, int* out_err, int64_t* out_data) {
    struct kevent* ev = &kq->events[idx];
    void* u = ev->udata;
    *out_udata = u;
    if (u == NULL) {
        *out_err = 0;
        *out_data = 0;
        return 0; /* wakeup */
    }
    if (ev->flags & EV_ERROR) {
        *out_err = (int)ev->data;
        *out_data = 0;
        return 3; /* error */
    }
    *out_err = 0;
    *out_data = (int64_t)ev->data;
    if (ev->filter == EVFILT_READ) return 1;
    if (ev->filter == EVFILT_WRITE) {
        hvloop_fd_t* s = (hvloop_fd_t*)u;
        if (s->kind == HVLOOP_FD_TCP || s->kind == HVLOOP_FD_CONNECT) {
            /* EV_ONESHOT removed the EVFILT_WRITE knote on delivery */
            s->armed &= (uint8_t)(~HV_WRITE);
            s->wanted &= (uint8_t)(~HV_WRITE);
        }
        return 2;
    }
    return 0;
}

static inline void* hvloop_kq_ev_udata(hvloop_kq_t* kq, int idx) {
    return kq->events[idx].udata;
}

static inline int hvloop_kq_ev_kind(hvloop_kq_t* kq, int idx, int* out_err) {
    struct kevent* ev = &kq->events[idx];
    if (ev->udata == NULL) return 0; /* wakeup */
    if (ev->flags & EV_ERROR) {
        *out_err = (int)ev->data;
        return 3; /* error */
    }
    *out_err = 0;
    if (ev->filter == EVFILT_READ) return 1;
    if (ev->filter == EVFILT_WRITE) {
        hvloop_fd_t* s = (hvloop_fd_t*)ev->udata;
        if (s->kind == HVLOOP_FD_TCP || s->kind == HVLOOP_FD_CONNECT) {
            /* EV_ONESHOT removed the EVFILT_WRITE knote on delivery */
            s->armed &= (uint8_t)(~HV_WRITE);
            s->wanted &= (uint8_t)(~HV_WRITE);
        }
        return 2;
    }
    return 0;
}

#else
#define HVLOOP_USE_KQUEUE 0
#define HVLOOP_FD_NONE    0
#define HVLOOP_FD_TCP     1
#define HVLOOP_FD_CONNECT 2
#define HVLOOP_FD_LISTEN  3
#define HVLOOP_FD_WATCH   4
typedef struct hvloop_fd_s { int fd; uint8_t kind; uint8_t wanted; uint8_t closed; void* obj; } hvloop_fd_t;
typedef struct hvloop_kq_s { int dummy; } hvloop_kq_t;
static inline hvloop_kq_t* hvloop_kq_new(void) { return NULL; }
static inline void hvloop_kq_free(hvloop_kq_t* kq) { (void)kq; }
static inline void hvloop_kq_wakeup(hvloop_kq_t* kq) { (void)kq; }
static inline void hvloop_kq_drain_wakeup(hvloop_kq_t* kq) { (void)kq; }
static inline hvloop_fd_t* hvloop_kq_fd_alloc(hvloop_kq_t* kq, int fd, uint8_t kind, uint8_t external, void* obj) { (void)kq; (void)fd; (void)kind; (void)external; (void)obj; return NULL; }
static inline int hvloop_kq_set_events(hvloop_kq_t* kq, hvloop_fd_t* slot, uint8_t wanted) { (void)kq; (void)slot; (void)wanted; return 0; }
static inline void hvloop_kq_fd_close(hvloop_kq_t* kq, hvloop_fd_t* slot) { (void)kq; (void)slot; }
static inline int hvloop_kq_poll(hvloop_kq_t* kq, hloop_t* loop, int timeout_ms) { (void)kq; (void)loop; (void)timeout_ms; return 0; }
static inline void hvloop_kq_end_dispatch(hvloop_kq_t* kq) { (void)kq; }
static inline int hvloop_kq_ev_info(hvloop_kq_t* kq, int idx, void** out_udata, int* out_err, int64_t* out_data) { (void)kq; (void)idx; *out_udata = NULL; *out_err = 0; *out_data = 0; return 0; }
static inline void* hvloop_kq_ev_udata(hvloop_kq_t* kq, int idx) { (void)kq; (void)idx; return NULL; }
static inline int hvloop_kq_ev_kind(hvloop_kq_t* kq, int idx, int* out_err) { (void)kq; (void)idx; *out_err = 0; return 0; }
static inline void hvloop_tune_unix_sockbuf(int fd) { (void)fd; }
static inline int hvloop_set_nonblocking(int fd) { (void)fd; return 0; }
static inline int64_t hvloop_recv_nb(int fd, void* buf, size_t len, int* out_err) { (void)fd; (void)buf; (void)len; (void)out_err; return -1; }
static inline int64_t hvloop_send_nb(int fd, const void* buf, size_t len, int* out_err) { (void)fd; (void)buf; (void)len; (void)out_err; return -1; }
static inline int hvloop_accept_nb(int listen_fd, int* out_err) { (void)listen_fd; (void)out_err; return -1; }
static inline int hvloop_connect_nb(int fd, struct sockaddr* addr, int addrlen, int* out_err) { (void)fd; (void)addr; (void)addrlen; (void)out_err; return -1; }
#endif

/* ---------------------------------------------------------------------------
 * Python-specific helpers for kqueue TCP reads and the ready queue.
 * Compiled only when included from Cython (<Python.h> already included).
 * ------------------------------------------------------------------------- */
#ifdef Py_PYTHON_H

#include <errno.h>
#include <stddef.h>
#include <string.h>

static inline PyObject* hvloop_recv_pybytes(int fd, int64_t avail, int* out_err) {
#if HVLOOP_USE_KQUEUE
    size_t want = (avail > 65536) ? 65536 : (size_t)avail;
    PyObject* b = PyBytes_FromStringAndSize(NULL, (Py_ssize_t)want);
    if (b == NULL) {
        *out_err = ENOMEM;
        return NULL;
    }
    *out_err = 0;
    int64_t n = hvloop_recv_nb(fd, PyBytes_AS_STRING(b), want, out_err);
    if (n <= 0) {
        Py_DECREF(b);
        return NULL;
    }
    if ((size_t)n < want && _PyBytes_Resize(&b, (Py_ssize_t)n) < 0) {
        *out_err = ENOMEM;
        return NULL;
    }
    return b;
#else
    (void)fd;
    (void)avail;
    *out_err = ENOSYS;
    return NULL;
#endif
}

typedef struct hvloop_ready_s {
    PyObject** buf;
    Py_ssize_t head;
    Py_ssize_t tail;
    Py_ssize_t cap;
} hvloop_ready_t;

typedef struct hvloop_handle_s {
    PyObject_HEAD
    PyObject* callback;
    PyObject* args;
    PyObject* arg0;
    PyObject* loop;
    PyObject* context;
    PyObject* weakreflist;
    Py_ssize_t nargs;
    uint8_t cancelled;
    uint8_t repeat;
    struct hvloop_handle_s* next_free;
} hvloop_handle_t;

typedef PyObject* (*hvloop_handle_repr_fn)(PyObject* handle, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args, int cancelled);
typedef int (*hvloop_handle_exc_fn)(PyObject* loop, PyObject* handle, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args);
typedef int (*hvloop_custom_ctx_run_fn)(PyObject* ctx, PyObject* cb, Py_ssize_t nargs, PyObject* arg0, PyObject* args);
typedef int (*hvloop_debug_check_cb_fn)(PyObject* loop, PyObject* cb, int threadsafe);
typedef int (*hvloop_timer_run_fn)(PyObject* timer_handle);

static hvloop_handle_t* hv_handle_freelist = NULL;
static int hv_handle_freelist_count = 0;
static hvloop_handle_repr_fn hv_handle_repr_cb = NULL;
static hvloop_handle_exc_fn hv_handle_exc_cb = NULL;
static hvloop_custom_ctx_run_fn hv_custom_ctx_run_cb = NULL;
static hvloop_debug_check_cb_fn hv_debug_check_cb = NULL;
static PyObject* hv_kw_context_str = NULL;
static PyObject* hv_kw_callback_str = NULL;
static int hv_handle_type_ready = 0;

static PyTypeObject HvHandle_Type;

static void HvHandle_dealloc(PyObject* self_obj) {
    hvloop_handle_t* h = (hvloop_handle_t*)self_obj;
    if (h->weakreflist != NULL) {
        PyObject_ClearWeakRefs(self_obj);
    }
    Py_XDECREF(h->callback);
    Py_XDECREF(h->args);
    Py_XDECREF(h->arg0);
    Py_XDECREF(h->loop);
    Py_XDECREF(h->context);
    if (Py_IS_TYPE(self_obj, &HvHandle_Type) && hv_handle_freelist_count < 1024) {
        h->next_free = hv_handle_freelist;
        hv_handle_freelist = h;
        hv_handle_freelist_count++;
    } else {
        Py_TYPE(self_obj)->tp_free(self_obj);
    }
}

static PyObject* HvHandle_cancel(PyObject* self_obj, PyObject* Py_UNUSED(ignored)) {
    hvloop_handle_t* h = (hvloop_handle_t*)self_obj;
    if (!h->cancelled) {
        h->cancelled = 1;
        Py_CLEAR(h->callback);
        Py_CLEAR(h->args);
        Py_CLEAR(h->arg0);
    }
    Py_RETURN_NONE;
}

static PyObject* HvHandle_cancelled(PyObject* self_obj, PyObject* Py_UNUSED(ignored)) {
    hvloop_handle_t* h = (hvloop_handle_t*)self_obj;
    return PyBool_FromLong(h->cancelled);
}

static PyObject* HvHandle_repr(PyObject* self_obj) {
    hvloop_handle_t* h = (hvloop_handle_t*)self_obj;
    if (hv_handle_repr_cb != NULL) {
        return hv_handle_repr_cb(self_obj, h->callback, h->nargs, h->arg0, h->args, (int)h->cancelled);
    }
    return PyUnicode_FromString("<Handle>");
}

static inline hvloop_handle_t* hvloop_handle_pop(void) {
    hvloop_handle_t* h = hv_handle_freelist;
    if (h != NULL) {
        hv_handle_freelist = h->next_free;
        hv_handle_freelist_count--;
        Py_SET_REFCNT((PyObject*)h, 1);
    } else {
        h = (hvloop_handle_t*)PyObject_Malloc(sizeof(hvloop_handle_t));
        if (h == NULL) {
            return (hvloop_handle_t*)PyErr_NoMemory();
        }
        PyObject_Init((PyObject*)h, &HvHandle_Type);
    }
    h->weakreflist = NULL;
    return h;
}

static PyObject* HvHandle_new(PyTypeObject* subtype, PyObject* args, PyObject* kwds) {
    static char* kwlist[] = {"callback", "args", "loop", "context", NULL};
    PyObject* callback = NULL;
    PyObject* cb_args = NULL;
    PyObject* loop = NULL;
    PyObject* context = Py_None;
    if (!PyArg_ParseTupleAndKeywords(args, kwds, "OO!O|O:Handle", kwlist,
                                     &callback, &PyTuple_Type, &cb_args,
                                     &loop, &context)) {
        return NULL;
    }
    PyObject* ctx_ref;
    if (context == Py_None || context == NULL) {
        ctx_ref = PyContext_CopyCurrent();
        if (ctx_ref == NULL) return NULL;
    } else {
        Py_INCREF(context);
        ctx_ref = context;
    }
    hvloop_handle_t* h;
    if (subtype == &HvHandle_Type) {
        h = hvloop_handle_pop();
    } else {
        h = (hvloop_handle_t*)subtype->tp_alloc(subtype, 0);
    }
    if (h == NULL) {
        Py_DECREF(ctx_ref);
        return NULL;
    }
    Py_INCREF(callback);
    Py_INCREF(cb_args);
    Py_INCREF(loop);
    h->callback = callback;
    h->args = cb_args;
    h->arg0 = NULL;
    h->loop = loop;
    h->context = ctx_ref;
    h->nargs = -1;
    h->cancelled = 0;
    h->repeat = 0;
    return (PyObject*)h;
}

static PyMethodDef HvHandle_methods[] = {
    {"cancel", HvHandle_cancel, METH_NOARGS, NULL},
    {"cancelled", HvHandle_cancelled, METH_NOARGS, NULL},
    {NULL, NULL, 0, NULL}
};

static PyTypeObject HvHandle_Type = {
    PyVarObject_HEAD_INIT(NULL, 0)
    .tp_name = "hvloop._core.Handle",
    .tp_basicsize = sizeof(hvloop_handle_t),
    .tp_dealloc = HvHandle_dealloc,
    .tp_repr = HvHandle_repr,
    .tp_flags = Py_TPFLAGS_DEFAULT,
    .tp_weaklistoffset = offsetof(hvloop_handle_t, weakreflist),
    .tp_methods = HvHandle_methods,
    .tp_new = HvHandle_new,
};

static inline PyObject* hvloop_init_handle_runtime(
    hvloop_handle_repr_fn repr_cb,
    hvloop_handle_exc_fn exc_cb,
    hvloop_custom_ctx_run_fn custom_ctx_cb,
    hvloop_debug_check_cb_fn debug_cb,
    PyObject* kw_context_str,
    PyObject* kw_callback_str
) {
    hv_handle_repr_cb = repr_cb;
    hv_handle_exc_cb = exc_cb;
    hv_custom_ctx_run_cb = custom_ctx_cb;
    hv_debug_check_cb = debug_cb;
    hv_kw_context_str = kw_context_str;
    hv_kw_callback_str = kw_callback_str;
    if (!hv_handle_type_ready) {
        if (PyType_Ready(&HvHandle_Type) < 0) {
            return NULL;
        }
        hv_handle_type_ready = 1;
    }
    Py_INCREF((PyObject*)&HvHandle_Type);
    return (PyObject*)&HvHandle_Type;
}

static inline int hvloop_ready_init(hvloop_ready_t* r, Py_ssize_t init_cap) {
    r->buf = (PyObject**)PyMem_Malloc((size_t)init_cap * sizeof(PyObject*));
    if (r->buf == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    r->cap = init_cap;
    r->head = 0;
    r->tail = 0;
    return 0;
}

static inline void hvloop_ready_clear(hvloop_ready_t* r) {
    PyObject** buf = r->buf;
    if (buf == NULL) return;
    Py_ssize_t mask = r->cap - 1;
    Py_ssize_t head = r->head;
    Py_ssize_t tail = r->tail;
    while (head < tail) {
        Py_ssize_t idx = head & mask;
        PyObject* ptr = buf[idx];
        buf[idx] = NULL;
        Py_XDECREF(ptr);
        head++;
    }
    r->head = 0;
    r->tail = 0;
}

static inline void hvloop_ready_free(hvloop_ready_t* r) {
    if (r->buf != NULL) {
        hvloop_ready_clear(r);
        PyMem_Free(r->buf);
        r->buf = NULL;
    }
}

static int hvloop_ready_grow(hvloop_ready_t* r) {
    Py_ssize_t old_cap = r->cap;
    Py_ssize_t new_cap = old_cap * 2;
    PyObject** new_buf = (PyObject**)PyMem_Malloc((size_t)new_cap * sizeof(PyObject*));
    if (new_buf == NULL) {
        PyErr_NoMemory();
        return -1;
    }
    PyObject** old_buf = r->buf;
    Py_ssize_t head = r->head;
    Py_ssize_t count = r->tail - head;
    Py_ssize_t mask = old_cap - 1;
    for (Py_ssize_t i = 0; i < count; ++i) {
        new_buf[i] = old_buf[(head + i) & mask];
    }
    PyMem_Free(old_buf);
    r->buf = new_buf;
    r->cap = new_cap;
    r->head = 0;
    r->tail = count;
    return 0;
}

static inline int hvloop_ready_push(hvloop_ready_t* r, PyObject* item) {
    if (r->tail - r->head == r->cap) {
        if (hvloop_ready_grow(r) < 0) return -1;
    }
    Py_INCREF(item);
    r->buf[r->tail & (r->cap - 1)] = item;
    r->tail++;
    return 0;
}

static inline PyObject* hvloop_new_handle_c(
    PyObject* callback,
    PyObject* cb_args,
    PyObject* loop_obj,
    PyObject* context,
    uint8_t repeat
) {
    PyObject* ctx_ref;
    if (context == NULL || context == Py_None) {
        ctx_ref = PyContext_CopyCurrent();
        if (ctx_ref == NULL) return NULL;
    } else {
        Py_INCREF(context);
        ctx_ref = context;
    }
    hvloop_handle_t* h = hvloop_handle_pop();
    if (h == NULL) {
        Py_DECREF(ctx_ref);
        return NULL;
    }
    Py_INCREF(callback);
    Py_INCREF(cb_args);
    Py_INCREF(loop_obj);
    h->callback = callback;
    h->args = cb_args;
    h->arg0 = NULL;
    h->loop = loop_obj;
    h->context = ctx_ref;
    h->nargs = -1;
    h->cancelled = 0;
    h->repeat = repeat;
    return (PyObject*)h;
}

static inline void hvloop_handle_cancel_c(PyObject* handle_obj) {
    hvloop_handle_t* h = (hvloop_handle_t*)handle_obj;
    if (!h->cancelled) {
        h->cancelled = 1;
        Py_CLEAR(h->callback);
        Py_CLEAR(h->args);
        Py_CLEAR(h->arg0);
    }
}

static inline int hvloop_handle_cancelled_c(PyObject* handle_obj) {
    return (int)((hvloop_handle_t*)handle_obj)->cancelled;
}

static inline int hvloop_handle_run_c(PyObject* handle_obj) {
    hvloop_handle_t* h = (hvloop_handle_t*)handle_obj;
    if (h->cancelled) return 0;
    PyObject* cb = h->callback;
    if (cb == NULL) return 0;
    Py_ssize_t nargs = h->nargs;
    PyObject* arg0 = h->arg0;
    PyObject* args = h->args;
    PyObject* ctx = h->context;
    if (!h->repeat) {
        h->callback = NULL;
        h->arg0 = NULL;
        h->args = NULL;
    } else {
        Py_INCREF(cb);
        Py_XINCREF(arg0);
        Py_XINCREF(args);
    }
    PyObject* res = NULL;
    if (PyContext_CheckExact(ctx)) {
        if (PyContext_Enter(ctx) != 0) {
            goto handle_exc;
        }
        if (nargs == 0) {
            res = PyObject_CallNoArgs(cb);
        } else if (nargs == 1) {
            res = PyObject_CallOneArg(cb, arg0);
        } else {
            Py_ssize_t tn = PyTuple_GET_SIZE(args);
            if (tn == 0) {
                res = PyObject_CallNoArgs(cb);
            } else if (tn == 1) {
                res = PyObject_CallOneArg(cb, PyTuple_GET_ITEM(args, 0));
            } else {
                res = PyObject_Vectorcall(cb, &PyTuple_GET_ITEM(args, 0), (size_t)tn, NULL);
            }
        }
        if (PyContext_Exit(ctx) != 0) {
            Py_XDECREF(res);
            res = NULL;
        }
        if (res != NULL) {
            Py_DECREF(res);
            Py_DECREF(cb);
            Py_XDECREF(arg0);
            Py_XDECREF(args);
            return 0;
        }
    } else {
        if (hv_custom_ctx_run_cb(ctx, cb, nargs, arg0, args) == 0) {
            Py_DECREF(cb);
            Py_XDECREF(arg0);
            Py_XDECREF(args);
            return 0;
        }
    }
handle_exc:
    if (PyErr_ExceptionMatches(PyExc_KeyboardInterrupt) ||
        PyErr_ExceptionMatches(PyExc_SystemExit)) {
        Py_DECREF(cb);
        Py_XDECREF(arg0);
        Py_XDECREF(args);
        return -1;
    }
    {
        int erc = hv_handle_exc_cb(h->loop, handle_obj, cb, nargs, arg0, args);
        Py_DECREF(cb);
        Py_XDECREF(arg0);
        Py_XDECREF(args);
        return erc;
    }
}

static inline PyObject* hvloop_call_soon_c(
    PyObject* loop_obj,
    hvloop_ready_t* r,
    int closed,
    int debug,
    int threadsafe,
    PyObject* const* args,
    Py_ssize_t nargs,
    PyObject* kwnames,
    int* out_need_wakeup
) {
    if (closed) {
        PyErr_SetString(PyExc_RuntimeError, "Event loop is closed");
        return NULL;
    }
    PyObject* callback = NULL;
    PyObject* context = NULL;
    Py_ssize_t pos_start = 1;
    if (kwnames == NULL) {
        if (nargs < 1) {
            PyErr_Format(PyExc_TypeError,
                         "%s() missing 1 required positional argument: 'callback'",
                         threadsafe ? "call_soon_threadsafe" : "call_soon");
            return NULL;
        }
        callback = args[0];
    } else if (nargs >= 1 && PyTuple_GET_SIZE(kwnames) == 1 &&
               (PyTuple_GET_ITEM(kwnames, 0) == hv_kw_context_str ||
                PyUnicode_CompareWithASCIIString(PyTuple_GET_ITEM(kwnames, 0), "context") == 0)) {
        callback = args[0];
        context = args[nargs];
        if (context == Py_None) context = NULL;
    } else {
        int have_callback = 0;
        if (nargs >= 1) {
            callback = args[0];
            have_callback = 1;
            pos_start = 1;
        } else {
            pos_start = 0;
        }
        Py_ssize_t nkwargs = PyTuple_GET_SIZE(kwnames);
        for (Py_ssize_t i = 0; i < nkwargs; ++i) {
            PyObject* kw = PyTuple_GET_ITEM(kwnames, i);
            if (kw == hv_kw_context_str || PyUnicode_CompareWithASCIIString(kw, "context") == 0) {
                context = args[nargs + i];
                if (context == Py_None) context = NULL;
            } else if (kw == hv_kw_callback_str || PyUnicode_CompareWithASCIIString(kw, "callback") == 0) {
                if (have_callback) {
                    PyErr_Format(PyExc_TypeError,
                                 "%s() got multiple values for argument 'callback'",
                                 threadsafe ? "call_soon_threadsafe" : "call_soon");
                    return NULL;
                }
                callback = args[nargs + i];
                have_callback = 1;
            } else {
                PyErr_Format(PyExc_TypeError,
                             "%s() got an unexpected keyword argument %R",
                             threadsafe ? "call_soon_threadsafe" : "call_soon", kw);
                return NULL;
            }
        }
        if (!have_callback) {
            PyErr_Format(PyExc_TypeError,
                         "%s() missing 1 required positional argument: 'callback'",
                         threadsafe ? "call_soon_threadsafe" : "call_soon");
            return NULL;
        }
    }
    if (debug && hv_debug_check_cb(loop_obj, callback, threadsafe) < 0) {
        return NULL;
    }
    PyObject* ctx_ref;
    if (context == NULL) {
        ctx_ref = PyContext_CopyCurrent();
        if (ctx_ref == NULL) return NULL;
    } else {
        Py_INCREF(context);
        ctx_ref = context;
    }
    hvloop_handle_t* h = hvloop_handle_pop();
    if (h == NULL) {
        Py_DECREF(ctx_ref);
        return NULL;
    }
    Py_ssize_t cb_nargs = nargs - pos_start;
    if (cb_nargs == 0) {
        h->nargs = 0;
        h->arg0 = NULL;
        h->args = NULL;
    } else if (cb_nargs == 1) {
        PyObject* a0 = args[pos_start];
        Py_INCREF(a0);
        h->nargs = 1;
        h->arg0 = a0;
        h->args = NULL;
    } else {
        PyObject* tup = PyTuple_New(cb_nargs);
        if (tup == NULL) {
            Py_DECREF(ctx_ref);
            h->callback = NULL;
            h->args = NULL;
            h->arg0 = NULL;
            h->loop = NULL;
            h->context = NULL;
            Py_DECREF((PyObject*)h);
            return NULL;
        }
        for (Py_ssize_t i = 0; i < cb_nargs; ++i) {
            PyObject* a = args[pos_start + i];
            Py_INCREF(a);
            PyTuple_SET_ITEM(tup, i, a);
        }
        h->nargs = -1;
        h->arg0 = NULL;
        h->args = tup;
    }
    Py_INCREF(callback);
    Py_INCREF(loop_obj);
    h->callback = callback;
    h->loop = loop_obj;
    h->context = ctx_ref;
    h->cancelled = 0;
    h->repeat = 0;

    if (r->tail - r->head == r->cap) {
        if (hvloop_ready_grow(r) < 0) {
            Py_DECREF((PyObject*)h);
            return NULL;
        }
    }
    Py_SET_REFCNT((PyObject*)h, 2);
    r->buf[r->tail & (r->cap - 1)] = (PyObject*)h;
    r->tail++;
    if (out_need_wakeup != NULL) {
        *out_need_wakeup = 1;
    }
    return (PyObject*)h;
}

static inline int hvloop_ready_drain(
    hvloop_ready_t* r,
    int* stopping,
    PyObject* hio_objs,
    PyObject* timer_handles,
    Py_ssize_t burst_limit,
    hvloop_timer_run_fn timer_run_cb
) {
    Py_ssize_t ready_callbacks = 0;
    for (;;) {
        Py_ssize_t ntodo = r->tail - r->head;
        if (ntodo <= 0) {
            return 1; /* empty -> block */
        }
        Py_ssize_t mask = r->cap - 1;
        if (ntodo == 1) {
            Py_ssize_t idx = r->head & mask;
            PyObject* obj = r->buf[idx];
            r->buf[idx] = NULL;
            r->head++;
            if (Py_IS_TYPE(obj, &HvHandle_Type)) {
                hvloop_handle_t* h = (hvloop_handle_t*)obj;
                int rc = hvloop_handle_run_c(obj);
                if (Py_REFCNT(obj) == 1 && h->weakreflist == NULL && !h->repeat) {
                    PyObject* lp = h->loop;
                    PyObject* ctx = h->context;
                    Py_DECREF(lp);
                    Py_DECREF(ctx);
                    if (hv_handle_freelist_count < 1024) {
                        h->next_free = hv_handle_freelist;
                        hv_handle_freelist = h;
                        hv_handle_freelist_count++;
                    } else {
                        PyObject_Free(h);
                    }
                } else {
                    Py_DECREF(obj);
                }
                if (rc < 0) return -1;
            } else {
                int rc = timer_run_cb(obj);
                Py_DECREF(obj);
                if (rc < 0) return -1;
            }
        } else {
            for (Py_ssize_t i = 0; i < ntodo; ++i) {
                Py_ssize_t idx = r->head & mask;
                PyObject* obj = r->buf[idx];
                r->buf[idx] = NULL;
                r->head++;
                if (Py_IS_TYPE(obj, &HvHandle_Type)) {
                    hvloop_handle_t* h = (hvloop_handle_t*)obj;
                    int rc = hvloop_handle_run_c(obj);
                    if (Py_REFCNT(obj) == 1 && h->weakreflist == NULL && !h->repeat) {
                        PyObject* lp = h->loop;
                        PyObject* ctx = h->context;
                        Py_DECREF(lp);
                        Py_DECREF(ctx);
                        if (hv_handle_freelist_count < 1024) {
                            h->next_free = hv_handle_freelist;
                            hv_handle_freelist = h;
                            hv_handle_freelist_count++;
                        } else {
                            PyObject_Free(h);
                        }
                    } else {
                        Py_DECREF(obj);
                    }
                    if (rc < 0) return -1;
                } else {
                    int rc = timer_run_cb(obj);
                    Py_DECREF(obj);
                    if (rc < 0) return -1;
                }
            }
        }
        if (*stopping) {
            return 2; /* stopped */
        }
        if (r->tail == r->head) {
            return 1; /* empty -> block */
        }
        ready_callbacks += ntodo;
        if (ready_callbacks >= burst_limit ||
            (PySet_GET_SIZE(hio_objs) | PySet_GET_SIZE(timer_handles)) != 0) {
            return 0; /* non-empty -> poll with timeout 0 */
        }
    }
}

#endif /* Py_PYTHON_H */

#endif
