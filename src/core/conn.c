// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

#include "conn.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "x12_protocol.h"
#include <stdlib.h>

#include "x12_net.h"

uint64_t x12_now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

void x12_conn_init(struct x12_conn *c, int fd) {
    static uint64_t next_incarnation;
    // a caller may re-use a slot after teardown; close any descriptors
    // whose ownership had not yet been consumed before zeroing the record.
    if (c->fd >= 0 || c->parked || c->n_in_fds || c->n_out_fds || c->netbuf) {
        x12_conn_release_fds(c);
        free(c->netbuf);
    }
    memset(c, 0, sizeof *c);
    c->fd = fd;
    c->incarnation = ++next_incarnation;
    // the caller attaches the tls object and the net flag for network
    // transports right after, unix starts with fd passing live
    x12_objects_init(&c->objects);
    // well known singletons, the client talks to them before anything else
    x12_objects_alloc(&c->objects, X12_OBJ_ID_CONNECTION,
                      OBJ_CONNECTION, x12_iface_find("x12_connection"));
    x12_objects_alloc(&c->objects, X12_OBJ_ID_REGISTRY,
                      OBJ_REGISTRY, x12_iface_find("x12_registry"));
}

void x12_conn_kill(struct x12_conn *c, const char *why) {
    if (c->dead) {
        return;
    }
    c->dead = 1;
    free(c->netbuf);
    c->netbuf = 0;
    c->netbuf_len = 0;
    fprintf(stderr, "x12-server: disconnecting client fd %d, %s\n",
            c->fd, why);
}

// parked sessions, slots in the conns array that lost their transport
// but kept their identity. the scene keys clients by pointer so a
// parked session never moves
static struct x12_conn *parked[X12_MAX_CLIENTS];
static size_t n_parked;
// set by resume while a batch is mid dispatch, the pump moves the
// remainder of the batch to the session that took the transport over
static struct x12_conn *resume_target;

uint64_t x12_conn_mint_session(struct x12_conn *c) {
    // the token names the session across reconnects, it only has to be
    // unguessable inside the resume window
    uint64_t token = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t used = 0;
        while (used < sizeof token) {
            ssize_t n = read(fd, (uint8_t *)&token + used, sizeof token - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            used += (size_t)n;
        }
        close(fd);
        if (used != sizeof token) token = 0;
    }
    if (token == 0) {
        fprintf(stderr, "x12-server: cannot create session token without entropy\n");
        c->resume_token = 0;
        return 0;
    }
    c->resume_token = token;
    return token;
}

// a session is worth a resume slot only when it built something: a
// hello only probe parks nothing, its object table still holds the
// two singletons and nothing else
static int conn_has_state(const struct x12_conn *c) {
    for (uint32_t id = X12_OBJ_ID_REGISTRY + 1; id < X12_MAX_OBJECTS; id++) {
        if (c->objects.slots[id].kind != OBJ_FREE) {
            return 1;
        }
    }
    return 0;
}

int x12_conn_park(struct x12_conn *c, uint64_t ttl_ns) {
    // one slot always stays open for a fresh client, parked sessions
    // must not be able to wall the door shut by cycling connections
    if (c->resume_token == 0 || !conn_has_state(c) ||
        n_parked >= X12_MAX_CLIENTS - 1) {
        return 0;
    }
    // whatever the transport had not finished dies with it, the client
    // rebuilds its state on resume. descriptors that never reached
    // either side go back to the kernel instead of vanishing with the
    // counters
    x12_conn_release_fds(c);
    free(c->netbuf);
    c->netbuf = NULL;
    c->netbuf_len = 0;
    c->in_len = 0;
    c->motion_tail = 0;
    c->out_len = 0;
    c->parked = 1;
    c->park_deadline = x12_now_ns() + ttl_ns;
    parked[n_parked++] = c;
    return 1;
}

struct x12_conn *x12_conn_resume(struct x12_conn *fresh, uint64_t token) {
    if (token == 0) {
        return 0;
    }
    for (size_t i = 0; i < n_parked; i++) {
        struct x12_conn *p = parked[i];
        if (p->resume_token != token) {
            continue;
        }
        // the token alone is a bearer secret: a network resume must
        // also come from the peer identity that parked the session,
        // unix resumes are already bound by the accept-time uid check
        // A missing peer identity cannot safely authenticate a network
        // resume; the token must never be its only binding.
        if (p->net && (!p->peer[0] || !fresh->peer[0] ||
                       strcmp(p->peer, fresh->peer) != 0)) {
            return 0;
        }
        if (p->net && !fresh->authed) {
            return 0;
        }
        // the transport moves into the parked slot and the fresh conn
        // closes: the scene keeps pointing at the session it knows. the
        // out queue moves too, the events hello already earned are
        // owed to the client on the other side of this fd
        p->fd = fresh->fd;
        p->tls = fresh->tls;
        p->net = fresh->net;
        p->netbuf = fresh->netbuf;
        p->netbuf_len = fresh->netbuf_len;
        memcpy(p->out, fresh->out, fresh->out_len);
        p->out_len = fresh->out_len;
        p->motion_tail = 0;
        memcpy(p->out_fds, fresh->out_fds,
               fresh->n_out_fds * sizeof fresh->out_fds[0]);
        p->n_out_fds = fresh->n_out_fds;
        p->out_fds_sent = fresh->out_fds_sent;
        memcpy(p->in_fds, fresh->in_fds,
               fresh->n_in_fds * sizeof fresh->in_fds[0]);
        p->n_in_fds = fresh->n_in_fds;
        fresh->n_in_fds = 0;
        p->parked = 0;
        p->dead = 0;
        p->authed = fresh->authed;
        snprintf(p->peer, sizeof p->peer, "%s", fresh->peer);
        // the token belonged to the session that just came home, the
        // fresh conn loses it: a later disconnect of its own must not
        // park a session that does not exist under a stale token
        fresh->resume_token = 0;
        // the fresh conn owns nothing any more, the pump moves the rest
        // of its input batch over before it goes
        fresh->fd = -1;
        fresh->tls = 0;
        fresh->netbuf = 0;
        fresh->netbuf_len = 0;
        fresh->out_len = 0;
        fresh->n_out_fds = 0;
        parked[i] = parked[--n_parked];
        resume_target = p;
        return p;
    }
    return 0;
}

void x12_conn_parked_sweep(uint64_t now,
                           void (*teardown)(struct x12_conn *)) {
    for (size_t i = 0; i < n_parked; i++) {
        struct x12_conn *p = parked[i];
        if (now < p->park_deadline) {
            continue;
        }
        // the resume window closed, the session goes away for good
        parked[i] = parked[--n_parked];
        i--;
        p->parked = 0;
        teardown(p);
        // Consume the teardown flag. main.c also sweeps dead, unparked
        // slots with fd < 0 and would otherwise run teardown twice.
        p->dead = 0;
    }
}

uint32_t x12_conn_next_serial(struct x12_conn *c) {
    c->serial++;
    return c->serial;
}

uint64_t x12_conn_next_token(struct x12_conn *c) {
    c->token++;
    return c->token;
}

int x12_conn_take_fd(struct x12_conn *c, uint32_t index, int *out_fd) {
    if (index >= c->n_in_fds) {
        return -1;
    }
    *out_fd = c->in_fds[index];
    memmove(&c->in_fds[index], &c->in_fds[index + 1],
            (c->n_in_fds - index - 1) * sizeof(int));
    c->n_in_fds--;
    return 0;
}

void x12_conn_release_fds(struct x12_conn *c) {
    for (size_t i = 0; i < c->n_in_fds; i++) {
        close(c->in_fds[i]);
    }
    c->n_in_fds = 0;
    for (size_t i = 0; i < c->n_out_fds; i++) {
        close(c->out_fds[i]);
    }
    c->n_out_fds = 0;
}

int x12_conn_event(struct x12_conn *c, const x12_iface_desc *iface,
                   const char *evt, uint32_t object,
                   const x12_arg *args, size_t nargs) {
    return x12_conn_event_ts(c, iface, evt, object, args, nargs, 0);
}

// ts zero means now; presentation feedback carries the real scanout
// moment instead and must not be rewritten on the way out
int x12_conn_event_ts(struct x12_conn *c, const x12_iface_desc *iface,
                      const char *evt, uint32_t object,
                      const x12_arg *args, size_t nargs, uint64_t ts) {
    if (c->dead) {
        return -1;
    }
    if (c->parked) {
        // nobody is listening, a queued event would only fill the out
        // buffer and kill the parked session later
        return 0;
    }
    const x12_msg_desc *msg = x12_msg_find_name(iface, X12_EVENT, evt);
    if (!msg) {
        x12_conn_kill(c, "unknown event in server code");
        return -1;
    }
    if (ts == 0) {
        ts = x12_now_ns();
    }
    size_t written = 0;
    int rc = x12_encode(iface, msg, object, ts,
                        args, nargs, c->frame_scratch, sizeof c->frame_scratch,
                        &written);
    if (rc == X12_ERR_CAP) {
        // the client stopped reading its events, dropping them would
        // fake progress so the connection dies loudly instead
        x12_conn_kill(c, "event exceeds encoding buffer");
        return -1;
    }
    if (rc != X12_OK) {
        x12_conn_kill(c, "event encode failed");
        return -1;
    }
    // Replace only a complete unsent absolute position. Never cross a
    // click, focus transition, other event, surface or socket envelope.
    int motion = !c->net && !c->tls && nargs == 3 &&
                 !strcmp(evt, "motion") && !strcmp(iface->name, "x12_pointer");
    if (motion && c->motion_tail == written && written <= c->out_len &&
        c->motion_object == object && c->motion_surface == args[0].u64) {
        memcpy(c->out + c->out_len - written, c->frame_scratch, written);
        return 0;
    }
    c->motion_tail = 0;
    // network transports pay the envelope cost, compression inside it
    // keeps the big payloads small on the wire
    size_t wrapped = x12_net_wrap(c->net, c->out + c->out_len,
                                  X12_IO_BUF - c->out_len,
                                  c->frame_scratch, written);
    if (wrapped == 0) {
        fprintf(stderr, "x12-server: stalled fd=%d queued=%zu next=%s bytes=%zu\n",
                c->fd, c->out_len, evt, written);
        x12_conn_kill(c, "out buffer full");
        return -1;
    }
    c->out_len += wrapped;
    if (motion && wrapped == written) {
        c->motion_tail = written;
        c->motion_object = object;
        c->motion_surface = (uint32_t)args[0].u64;
    }
    return 0;
}

int x12_conn_event_fd(struct x12_conn *c, const x12_iface_desc *iface,
                      const char *evt, uint32_t object, x12_arg *args,
                      size_t nargs, size_t fd_arg_index, int fd) {
    if (fd_arg_index >= nargs || fd < 0) {
        if (fd >= 0) close(fd);
        return -1;
    }
    if (c->tls || c->net) {
        // fd passing does not exist past unix sockets: refuse the
        // event loudly instead of queueing a descriptor the flush
        // would ignore and leak
        fprintf(stderr,
                "x12-server: fd passing refused on network transport\n");
        x12_conn_error(c, X12_ERROR_CODE_BAD_VALUE, object);
        close(fd);
        return -1;
    }
    if (c->dead || c->parked) {
        // the event itself would be dropped the same way, the
        // descriptor must not queue up behind it
        close(fd);
        return -1;
    }
    if (c->n_out_fds >= X12_MAX_FDS) {
        close(fd);
        return -1;
    }
    // the wire slot names this fd by its position in the whole
    // connection fd stream, the client maps it onto a growing received
    // list; the counter never resets, a second fd event on the same
    // connection must not collide with the first
    const uint64_t fd_index = c->out_fds_sent;
    args[fd_arg_index].u64 = fd_index;
    c->out_fds[c->n_out_fds++] = fd;
    if (x12_conn_event(c, iface, evt, object, args, nargs) != 0) {
        c->n_out_fds--;
        close(fd);
        return -1;
    }
    c->out_fds_sent = fd_index + 1;
    x12_conn_flush(c);
    return 0;
}

int x12_conn_error(struct x12_conn *c, uint32_t code, uint32_t object) {
    x12_arg args[2] = {
        { .u64 = code },
        { .u64 = object },
    };
    return x12_conn_event(c, x12_iface_find("x12_connection"), "error",
                          X12_OBJ_ID_CONNECTION, args, 2);
}

void x12_conn_flush(struct x12_conn *c) {
    // works even for a dead connection, the reap path sends the final
    // error events before the fd goes away
    size_t off = 0;
    while (off < c->out_len) {
        ssize_t n;
        if (c->tls || c->net) {
            // fd passing does not exist past unix sockets, the events
            // that must carry one are refused upstream. the bytes
            // themselves travel the same
            n = x12_net_write(c->tls, c->fd, c->out + off, c->out_len - off);
        }
        else if (c->n_out_fds > 0) {
            union { char buf[CMSG_SPACE(sizeof(int) * X12_MAX_FDS)]; struct cmsghdr align; } ctl;
            memset(ctl.buf, 0, sizeof ctl.buf);
            struct iovec iov = { c->out + off, c->out_len - off };
            struct msghdr msg;
            memset(&msg, 0, sizeof msg);
            msg.msg_iov = &iov;
            msg.msg_iovlen = 1;
            msg.msg_control = ctl.buf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * c->n_out_fds);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * c->n_out_fds);
            memcpy(CMSG_DATA(cm), c->out_fds, sizeof(int) * c->n_out_fds);
            n = sendmsg(c->fd, &msg, MSG_NOSIGNAL);
            if (n > 0) {
                // the fds ride with the first bytes regardless of how
                // much of the payload made it, the kernel holds its own
                // references now. nothing was sent on a stall, so the
                // descriptors wait with the bytes for the next pass
                for (size_t i = 0; i < c->n_out_fds; i++) {
                    close(c->out_fds[i]);
                }
                c->n_out_fds = 0;
            }
        } else {
            n = x12_net_write(NULL, c->fd, c->out + off, c->out_len - off);
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // the kernel buffer is full, the remainder stays queued until
            // the next loop pass drains it
            break;
        }
        if (n <= 0) {
            x12_conn_kill(c, "socket write failed");
            break;
        }
        off += (size_t)n;
    }
    // a partial send keeps its tail queued, events are never dropped to
    // fake progress
    if (c->out_len - off < c->motion_tail) c->motion_tail = 0;
    if (off == c->out_len) {
        c->out_len = 0;
    } else {
        memmove(c->out, c->out + off, c->out_len - off);
        c->out_len -= off;
    }
}

int x12_conn_read(struct x12_conn *c,
                  int (*on_frame)(struct x12_conn *, const uint8_t *, size_t)) {
    if (c->dead) {
        return -1;
    }
    ssize_t n;
    struct msghdr mh;
    if (c->net) {
        // the envelope staging grows once per network connection and
        // only ever holds bytes that have not peeled into in yet
        if (!c->netbuf) {
            c->netbuf = malloc(X12_NET_STAGING);
            if (!c->netbuf) {
                x12_conn_kill(c, "out of memory");
                return -1;
            }
        }
    }
    union {
        struct cmsghdr h;
        uint8_t buf[CMSG_SPACE(sizeof(int) * X12_MAX_FDS)];
    } ctl;
    struct iovec iov = {
        c->in + c->in_len,
        X12_IO_BUF - c->in_len,
    };
    // a zero length read reports eof, never ask for one
    if (iov.iov_len == 0) {
        x12_conn_kill(c, "input buffer full");
        return -1;
    }
    if (c->tls || c->net) {
        // no scm rights on the network transports
        memset(&mh, 0, sizeof mh);
        if (c->net) {
            // envelopes land in the staging area and peel into in as
            // whole frames
            iov.iov_base = c->netbuf + c->netbuf_len;
            iov.iov_len = X12_NET_STAGING - c->netbuf_len;
        }
        n = x12_net_read(c->tls, c->fd, iov.iov_base, iov.iov_len);
    }
    else {
        memset(&mh, 0, sizeof mh);
        mh.msg_iov = &iov;
        mh.msg_iovlen = 1;
        mh.msg_control = ctl.buf;
        mh.msg_controllen = sizeof ctl.buf;
        n = recvmsg(c->fd, &mh, 0);
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
        // non blocking socket, the rest of the frame arrives later and
        // the buffered prefix must survive until then
        return 0;
    }
    if (n <= 0) {
        // peer closed or errored, the main loop reaps the connection
        x12_conn_kill(c, "peer closed");
        return -1;
    }
    if (c->net) {
        c->netbuf_len += (size_t)n;
        if (x12_net_peel(c->netbuf, &c->netbuf_len,
                         c->in, &c->in_len, X12_IO_BUF) != 0) {
            x12_conn_error(c, X12_ERROR_CODE_BAD_VALUE, 0);
            x12_conn_kill(c, "bad frame envelope");
            return -1;
        }
    }
    else {
        c->in_len += (size_t)n;
    }
    int fd_overflow = (mh.msg_flags & MSG_CTRUNC) != 0;
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&mh); cm; cm = CMSG_NXTHDR(&mh, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) {
            continue;
        }
        int *fds = (int *)CMSG_DATA(cm);
        size_t cnt = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < cnt; i++) {
            if (c->n_in_fds < X12_MAX_FDS) {
                c->in_fds[c->n_in_fds++] = fds[i];
            } else {
                close(fds[i]);
                fd_overflow = 1;
            }
        }
    }
    if (fd_overflow) {
        x12_conn_kill(c, "incoming file descriptor queue overflow");
        return -1;
    }
    return x12_conn_pump(c, on_frame);
}

int x12_conn_pump(struct x12_conn *c,
                  int (*on_frame)(struct x12_conn *, const uint8_t *,
                                  size_t)) {
    size_t off = 0;
    while (c->in_len - off >= X12_HEADER_SIZE) {
        const uint8_t *frame = c->in + off;
        uint32_t size = (uint32_t)frame[0] | ((uint32_t)frame[1] << 8) |
                        ((uint32_t)frame[2] << 16) | ((uint32_t)frame[3] << 24);
        // a size smaller than the header or bigger than the input buffer
        // is a framing violation and unfixable mid stream, bigger than
        // the buffered bytes just means the rest has not arrived yet
        if (size < X12_HEADER_SIZE || size > X12_IO_BUF) {
            x12_conn_error(c, X12_ERROR_CODE_BAD_VALUE, 0);
            x12_conn_kill(c, "bad frame size");
            return -1;
        }
        if (size > c->in_len - off) {
            break;
        }
        int rc = on_frame(c, frame, size);
        off += size;
        // a resume moved the transport elsewhere mid batch: the rest of
        // the batch belongs to that session now. this runs even when the
        // handler returned -1, the resume handler always does
        if (resume_target) {
            struct x12_conn *p = resume_target;
            resume_target = 0;
            // Keep the destination bound explicit: the fresh connection
            // can already contain bytes delivered with the resume request.
            size_t rest = c->in_len - off;
            if (p->in_len > X12_IO_BUF || rest > X12_IO_BUF - p->in_len) {
                x12_conn_kill(p, "resumed input batch overflow");
                c->in_len = 0;
                return -1;
            }
            memcpy(p->in + p->in_len, c->in + off, rest);
            p->in_len += rest;
            c->in_len = 0;
            return 0;
        }
        if (rc != 0) {
            return -1;
        }
    }
    memmove(c->in, c->in + off, c->in_len - off);
    c->in_len -= off;
    return 0;
}
