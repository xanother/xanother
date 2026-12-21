// Copyright (c) lezginskiy <xanother-x12@proton.me>
// SPDX-License-Identifier: MIT

// entry point: a unix socket, a tcp port or a tls port, poll loop,
// accepts clients and hands their frames to the dispatch table. this
// file owns no protocol logic

#include <errno.h>
#include <glob.h>
#include <limits.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "conn.h"
#include "dispatch.h"
#include "handlers.h"
#include "x12_limits.h"
#include "output.h"
#include "buffer.h"
#include "frame.h"
#include "windows.h"
#include "compositor.h"
#include "backend.h"
#include "input.h"
#include "gpu.h"
#include "source.h"
#include "selection.h"
#include "x12_net.h"

const struct x12_backend_ops *x12_backend;

// the reap path gives everything back: surfaces retire their buffers,
// pools unmap and parked fds close before the socket goes away
static void client_teardown(struct x12_conn *c) {
    // a dying selection owner drops both slots, the readers learn the
    // generation moved and their offers are finished
    x12_selection_release_owner(c);
    // output bindings go with the connection, the fan out skips dead
    // pointers but the slot goes back now
    x12_output_unbind(c);
    // scanout credits go nowhere now, drop the sessions
    x12_comp_scanout_drop(c);
    x12_windows_remove_client(c);
    for (uint32_t id = 1; id < X12_MAX_OBJECTS; id++) {
        struct x12_object *o = x12_objects_get(&c->objects, id);
        if (o && o->kind == OBJ_SURFACE) {
            x12_frame_destroy(c, &o->as.surface);
        }
    }
    x12_buffers_teardown(c);
    x12_conn_release_fds(c);
}

static volatile sig_atomic_t running = 1;

static void on_term(int sig) {
    (void)sig;
    running = 0;
}

// cables move while the server runs: outputs announce themselves, dead
// heads say so and the canvas follows the bounding box of the live ones
static void sync_outputs(struct x12_conn *conns, size_t n) {
    struct x12_output_event ev;
    int changed = 0;
    while (x12_backend->output_poll && x12_backend->output_poll(&ev)) {
        if (ev.kind == X12_OUTPUT_REMOVED) {
            changed = 1;
            x12_output_drop(ev.out);
            x12_output_removed(ev.out);
            continue;
        }
        struct x12_out_info oi;
        struct x12_output_desc d;
        if (!x12_backend->output_info || !x12_backend->output_info(ev.out, &oi)) {
            // A stale add/change event has no description to announce.
            // A subsequent removal event owns the actual teardown.
            continue;
        }
        {
            struct x12_output_desc before;
            if (!x12_output_describe(ev.out, &before) || before.w != oi.width ||
                before.h != oi.height || before.x != oi.x || before.y != oi.y)
                changed = 1;
            memset(&d, 0, sizeof d);
            snprintf(d.name, sizeof d.name, "%s",
                     oi.name ? oi.name : "X12");
            d.x = oi.x;
            d.y = oi.y;
            d.w = oi.width;
            d.h = oi.height;
            d.mm_w = oi.mm_width;
            d.mm_h = oi.mm_height;
            d.refresh_millihz = oi.refresh_millihz;
            x12_output_set(ev.out, &d);
        }
        // the bindings that survived hear the screen is back and every
        // connection up now learns the instance for fresh binds
        x12_output_refresh(ev.out);
        for (size_t i = 0; ev.kind == X12_OUTPUT_ADDED && i < n; i++) {
            if (conns[i].fd >= 0 && !conns[i].dead) {
                x12_announce_output(&conns[i], (uint32_t)ev.out);
            }
        }
    }
    if (!changed) {
        return;
    }
    uint32_t w = 0, h = 0;
    x12_backend->get_size(&w, &h);
    if (w == 0 || h == 0) {
        // every head is down, the canvas keeps its last size until one
        // of them comes home
        return;
    }
    x12_comp_set_size(w, h);
    x12_windows_set_output(w, h);
    x12_comp_full_damage();
}

static int output_control_fd(void) {
    const char *value = getenv("X12_OUTPUT_CONTROL_FD");
    if (!value) return -1;
    char *end;
    long fd = strtol(value, &end, 10);
    if (*end || fd < 3 || fd > INT_MAX) return -1;
    int type;
    socklen_t len = sizeof type;
    if (getsockopt((int)fd, SOL_SOCKET, SO_TYPE, &type, &len) ||
        type != SOCK_SEQPACKET) return -1;
    return (int)fd;
}

static int handle_output_control(int fd, struct x12_conn *conns) {
    struct x12_monitor_request request;
    ssize_t size = recv(fd, &request, sizeof request, MSG_TRUNC | MSG_DONTWAIT);
    if (size <= 0) return 0;
    struct x12_monitor_reply reply = {0};
    if (size == (ssize_t)sizeof request && request.command == X12_MONITOR_LIST &&
        x12_backend->output_modes) {
        reply.count = x12_backend->output_modes(request.output, reply.modes, X12_MONITOR_MODES);
        reply.ok = reply.count > 0;
    } else if (size == (ssize_t)sizeof request && request.command == X12_MONITOR_CONFIGURE &&
               x12_backend->configure_output) {
        reply.ok = x12_backend->configure_output(&request);
        if (reply.ok) {
            x12_comp_scanout_pump();
            sync_outputs(conns, X12_MAX_CLIENTS);
        }
    }
    return send(fd, &reply, sizeof reply, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)sizeof reply;
}

// the resume window, tests shrink it through the environment
static uint64_t session_ttl_ns = X12_SESSION_TTL_NS;

// a network listener only exists behind a shared token: without one
// any peer that can reach the port gets a full session. plain tcp
// additionally needs an explicit opt-in, the token rides it in the
// clear and only loopback or a trusted lan should ever accept that
static int network_listen_allowed(const struct x12_net_addr *addr)
{
    const char *token = getenv("X12_AUTH_TOKEN");
    if (!token || strlen(token) < 16) {
        fprintf(stderr,
                "x12-server: network listen needs X12_AUTH_TOKEN "
                "(at least 16 characters)\n");
        return 0;
    }
    if (addr->kind == X12_NET_TCP) {
        const char *plain = getenv("X12_ALLOW_PLAIN_TCP");
        if (!plain || !*plain || !strcmp(plain, "0")) {
            fprintf(stderr,
                    "x12-server: plain tcp refused, set X12_ALLOW_PLAIN_TCP=1 "
                    "for loopback or a trusted lan, tls: otherwise\n");
            return 0;
        }
        fprintf(stderr,
                "x12-server: warning: plain tcp, the auth token and "
                "the session travel unencrypted\n");
    }
    return 1;
}

// unix sockets authenticate by peer uid: only clients of the user
// that runs the server may open a session, everybody else is refused
// before the transport even wraps
static int unix_peer_uid_ok(int fd)
{
    struct ucred cred;
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) {
        return 0;
    }
    return cred.uid == getuid();
}

// the resume binding identity of a fresh connection: the peer ip on
// network transports, the uid on unix sockets
static void peer_identity(const struct x12_net_addr *addr, int fd,
                          char *buf, size_t cap)
{
    buf[0] = 0;
    if (addr->kind == X12_NET_UNIX) {
        struct ucred cred;
        socklen_t len = sizeof cred;
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0) {
            snprintf(buf, cap, "unix:%u", (unsigned)cred.uid);
        }
        return;
    }
    struct sockaddr_storage ss;
    socklen_t len = sizeof ss;
    if (getpeername(fd, (struct sockaddr *)&ss, &len) != 0) {
        return;
    }
    const void *src = NULL;
    if (ss.ss_family == AF_INET) {
        src = &((struct sockaddr_in *)&ss)->sin_addr;
    } else if (ss.ss_family == AF_INET6) {
        src = &((struct sockaddr_in6 *)&ss)->sin6_addr;
    }
    if (src) {
        inet_ntop(ss.ss_family, src, buf, (socklen_t)cap);
    }
}

int main(int argc, char **argv) {
    const char *sock_path = argc > 1 ? argv[1] : "/tmp/x12.sock";
    struct sigaction sa;

    int nested = 0;
    int ready_fd = -1;
    if (argc == 2 && !strcmp(argv[1], "--features")) {
        puts("kms"
#ifdef X12_HAVE_X11
             " x11-window"
#endif
#ifdef X12_HAVE_LIBINPUT
             " libinput"
#endif
             " ready-fd"
             " stage6" /* Compatibility with installed launchers that check this token. */
        );
        return 0;
    }
    x12_backend = &x12_backend_headless;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--ready-fd") && i + 1 < argc) {
            char *end;
            long value = strtol(argv[++i], &end, 10);
            if (*end || value < 3 || value > 0x7fffffff || ready_fd >= 0) return 1;
            ready_fd = (int)value;
        } else if (strcmp(argv[i], "--kms") == 0) {
            x12_backend = &x12_backend_kms;
        } else if (!strcmp(argv[i], "--x11-window")) {
#ifdef X12_HAVE_X11
            extern const struct x12_backend_ops x12_backend_x11;
            nested = 1;
            x12_backend = &x12_backend_x11;
#else
            fprintf(stderr, "rebuild with libX11 development files\n");
            return 1;
#endif
        }
    }
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;
    sigaction(SIGINT, &sa, 0);
    sigaction(SIGTERM, &sa, 0);
    signal(SIGPIPE, SIG_IGN);

    // the positional argument is an address: a bare path or unix: for
    // a local socket, tcp:HOST:PORT and tls:HOST:PORT for the network
    // transports. the wire above never learns which one it got
    struct x12_net_addr addr;
    void *tls_ctx = NULL;
    if (x12_net_parse(sock_path, &addr) != 0) {
        fprintf(stderr, "x12-server: bad listen address %s\n", sock_path);
        return 1;
    }
    if (addr.kind != X12_NET_UNIX && !network_listen_allowed(&addr)) {
        return 1;
    }
    int srv = x12_net_listen(&addr, &tls_ctx);
    if (srv < 0) {
        return 1;
    }
    if (x12_backend->init(argc, argv) != 0) {
        fprintf(stderr, "x12-server: backend initialization failed\n");
        close(srv);
        // the socket file stays behind otherwise and the next spawn
        // connects into the void instead of a fresh server
        if (addr.kind == X12_NET_UNIX) {
            unlink(addr.path);
        }
        return 1;
    }
    uint32_t canvas_w = 0, canvas_h = 0;
    x12_backend->get_size(&canvas_w, &canvas_h);
    // the output globals report the real screens the backend drives
    for (int i = 0; i < x12_backend->output_count(); i++) {
        struct x12_out_info oi;
        struct x12_output_desc d;
        if (!x12_backend->output_info(i, &oi)) {
            continue;
        }
        memset(&d, 0, sizeof d);
        snprintf(d.name, sizeof d.name, "%s", oi.name ? oi.name : "X12");
        d.x = oi.x;
        d.y = oi.y;
        d.w = oi.width;
        d.h = oi.height;
        d.mm_w = oi.mm_width;
        d.mm_h = oi.mm_height;
        d.refresh_millihz = oi.refresh_millihz;
        x12_output_set(i, &d);
    }
    x12_windows_init();
    x12_windows_set_output(canvas_w, canvas_h);

    // input sources feed the router, --input opens the event line file
    // and --evdev may repeat for every device node. libinput is the
    // default seat input when the build found libinput and the seat
    // answers, --no-libinput pins the raw evdec path, --libinput
    // forces the attempt even on a build that never had it (the stub
    // refuses politely)
    // -1 = auto, 1 = forced on, 0 = off
    int want_libinput = -1;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            i++;
            if (x12_input_file_open(argv[i]) != 0) {
                fprintf(stderr, "x12-server: cannot open input %s\n", argv[i]);
                close(srv);
                // same reason as the backend path: a stale socket file
                // would swallow the next spawn
                if (addr.kind == X12_NET_UNIX) {
                    unlink(addr.path);
                }
                return 1;
            }
        } else if (strcmp(argv[i], "--evdev") == 0 && i + 1 < argc) {
            i++;
            if (x12_evdev_add(argv[i]) != 0) {
                fprintf(stderr, "x12-server: cannot open evdev %s\n", argv[i]);
                close(srv);
                if (addr.kind == X12_NET_UNIX) {
                    unlink(addr.path);
                }
                return 1;
            }
        } else if (strcmp(argv[i], "--libinput") == 0) {
            want_libinput = 1;
        } else if (strcmp(argv[i], "--no-libinput") == 0) {
            want_libinput = 0;
        }
    }

    // the seat input: libinput carries calibration, acceleration and
    // device hotplug that the raw evdec lacks. auto stands for "when
    // the build had libinput", a failed seat start still leaves the
    // server alive, the raw paths keep feeding the router
    int libinput_on = want_libinput;
#ifdef X12_HAVE_LIBINPUT
    if (libinput_on < 0) {
        libinput_on = 1;
    }
#endif
    if (!nested && libinput_on > 0) {
        if (x12_libinput_start() == 0) {
            fprintf(stderr, "x12-server: libinput seat0 armed\n");
        } else {
            fprintf(stderr,
                    "x12-server: libinput unavailable, evdev only\n");
        }
    }

    if (want_libinput > 0 && x12_backend == &x12_backend_kms && !x12_input_devices()) {
        fprintf(stderr, "X12: no accessible input devices, cancelling KMS session\n");
        x12_libinput_stop();
        x12_backend->shutdown();
        close(srv);
        if (addr.kind == X12_NET_UNIX) unlink(addr.path);
        return 1;
    }

    // --gpu blends through the gl canvas, --gpu-node puts the context
    // on a render node so the gbm present can share its device. a gl
    // stack that does not come up degrades to the cpu path, the server
    // never dies over missing gpu support
    int want_gpu = 0;
    const char *gpu_node = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--gpu") == 0) {
            want_gpu = 1;
        } else if (strcmp(argv[i], "--gpu-node") == 0 && i + 1 < argc) {
            want_gpu = 1;
            gpu_node = argv[++i];
        }
    }
    if (want_gpu) {
        char *matched = NULL;
        glob_t nodes = {0};
        if (!gpu_node && x12_backend->render_node) {
            matched = x12_backend->render_node();
            gpu_node = matched;
        } else if (!gpu_node && glob("/dev/dri/renderD[0-9]*", 0, NULL, &nodes) == 0) {
            for (size_t i = 0; i < nodes.gl_pathc; ++i) {
                if (access(nodes.gl_pathv[i], R_OK | W_OK) == 0) {
                    gpu_node = nodes.gl_pathv[i];
                    break;
                }
            }
        }
        if (!gpu_node && x12_backend->render_node) {
            fprintf(stderr, "x12-server: no render node for active KMS card, cpu path\n");
        } else {
            fprintf(stderr, "x12-server: render node %s\n",
                    gpu_node ? gpu_node : "EGL default (headless)");
            if (!x12_gpu_init(gpu_node)) {
                fprintf(stderr, "x12-server: gpu engine unavailable, cpu path\n");
            }
        }
        globfree(&nodes);
        free(matched);
    }
    // Both startup and hotplug build the canvas before allocating scanout BOs.
    // GPU initialization must precede the first canvas allocation.
    x12_comp_set_size(canvas_w, canvas_h);
    if (x12_gpu_ready()) {
        fprintf(stderr, "x12-server: gpu canvas active\n");
    } else if (want_gpu) {
        fprintf(stderr, "x12-server: gpu canvas unavailable, cpu path\n");
    }
    fprintf(stderr, "x12-server: listening on %s, canvas %ux%u\n",
            sock_path, canvas_w, canvas_h);

    {
        const char *ttl = getenv("X12_SESSION_TTL_MS");
        if (ttl && atoi(ttl) > 0) {
            session_ttl_ns = (uint64_t)atoi(ttl) * 1000000ull;
        }
    }
    // Keep connection buffers and the full object tables in BSS rather
    // than putting the multi-client allocation on the stack.
    static struct x12_conn conns[X12_MAX_CLIENTS];
    for (size_t i = 0; i < X12_MAX_CLIENTS; i++) {
        conns[i].fd = -1;
    }
    x12_selection_init(conns, X12_MAX_CLIENTS);
    if (ready_fd >= 0) {
        // A single short record, written after KMS, input and GPU setup.
        if (dprintf(ready_fd, "%u %u %d\n", canvas_w, canvas_h,
                    x12_gpu_ready() ? 1 : 0) < 0) running = 0;
        close(ready_fd);
    }

    // Optional bounded poll for bursts of local interactive requests.
    // Avoid stealing the client's timeslice on a single allowed CPU.
    uint64_t spin_ns = 0;
    int recent_input = 0;
    const char *spin = getenv("X12_POLL_US");
    cpu_set_t allowed;
    if (spin && addr.kind == X12_NET_UNIX &&
        !sched_getaffinity(0, sizeof allowed, &allowed) && CPU_COUNT(&allowed)>1) {
        char *end;
        long us = strtol(spin, &end, 10);
        if (!*end && us > 0 && us <= 50) spin_ns = (uint64_t)us * 1000;
    }
    int control_fd = output_control_fd();
    while (running) {
        struct pollfd pfd[2 + X12_MAX_CLIENTS + X12_EVDEV_MAX + 4];
        size_t slot_of[1 + X12_MAX_CLIENTS];
        pfd[0].fd = srv;
        pfd[0].events = POLLIN;
        nfds_t n = 1;
        for (size_t i = 0; i < X12_MAX_CLIENTS; i++) {
            if (conns[i].fd < 0) {
                continue;
            }
            pfd[n].fd = conns[i].fd;
            pfd[n].events = conns[i].tls_handshaking ? conns[i].tls_wait_events : POLLIN;
            if (!conns[i].tls_handshaking && conns[i].out_len > 0) {
                pfd[n].events |= POLLOUT;
            }
            slot_of[n] = i;
            n++;
        }
        // input sources join the same poll round behind the clients
        nfds_t n_clients = n;
        int n_file = x12_input_file_fill(&pfd[n], 1);
        n += (nfds_t)n_file;
        int n_ev = x12_evdev_fill(&pfd[n], X12_EVDEV_MAX);
        n += (nfds_t)n_ev;
        int n_li = x12_libinput_fill(&pfd[n], 1);
        n += (nfds_t)n_li;
        // Wake for KMS flips even when no new client requests arrive.
        int drm_fd = x12_backend->event_fd ? x12_backend->event_fd() : -1;
        if (drm_fd >= 0) pfd[n++] = (struct pollfd){.fd = drm_fd, .events = POLLIN};
        int delay = x12_backend->frame_wait_ms ? x12_backend->frame_wait_ms() : 0;
        int wait_fd = delay ? -1 : x12_comp_wait_fd();
        if (wait_fd >= 0)
            pfd[n++] = (struct pollfd){.fd = wait_fd, .events = POLLIN};
        nfds_t control_index = n;
        if (control_fd >= 0)
            pfd[n++] = (struct pollfd){.fd = control_fd, .events = POLLIN};
        int rc = 0;
        if (recent_input && spin_ns && n_clients > 1 && !delay && wait_fd < 0) {
            uint64_t until = x12_now_ns() + spin_ns;
            do {
                rc = poll(pfd, n, 0);
            } while (!rc && x12_now_ns() < until);
        }
        recent_input = 0;
        if (!rc) rc = poll(pfd, n, delay ? delay : (wait_fd >= 0 ? 8 : 250));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }
        if (x12_backend->halt_requested()) {
            break;
        }

        if (pfd[0].revents & POLLIN) {
            int fd = accept(srv, 0, 0);
            if (fd >= 0) {
                size_t i;
                for (i = 0; i < X12_MAX_CLIENTS; i++) {
                    if (conns[i].fd < 0 && !conns[i].parked) {
                        break;
                    }
                }
                if (i == X12_MAX_CLIENTS) {
                    // the limit is loud, the extra peer just never joins
                    fprintf(stderr, "x12-server: refusing client, connection limit\n");
                    close(fd);
                } else if (addr.kind == X12_NET_UNIX &&
                           !unix_peer_uid_ok(fd)) {
                    // another local user reached for the socket: the
                    // file mode should have stopped them, the peer
                    // credential is the second lock
                    fprintf(stderr,
                            "x12-server: refusing unix client, peer uid mismatch\n");
                    close(fd);
                } else {
                    void *tls = NULL;
                    if (x12_net_accept(tls_ctx, &addr, fd, &tls) != 0) {
                        close(fd);
                    } else {
                        x12_conn_init(&conns[i], fd);
                        conns[i].tls = tls;
                        if (tls) {
                            conns[i].tls_handshaking = 1;
                            conns[i].tls_wait_events = POLLIN;
                            conns[i].tls_deadline = x12_now_ns() + 10000000000ull;
                        }
                        conns[i].net = addr.kind != X12_NET_UNIX;
                        conns[i].authed = addr.kind == X12_NET_UNIX;
                        peer_identity(&addr, fd, conns[i].peer,
                                      sizeof conns[i].peer);
                    }
                }
            }
        }

        for (nfds_t k = 1; k < n_clients; k++) {
            struct x12_conn *c = &conns[slot_of[k]];
            if (c->tls_handshaking) {
                if (x12_now_ns() >= c->tls_deadline ||
                    (pfd[k].revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    x12_conn_kill(c, "TLS handshake failed or timed out");
                } else if (pfd[k].revents & c->tls_wait_events) {
                    int result = x12_net_handshake(c->tls, &c->tls_wait_events);
                    if (result < 0) x12_conn_kill(c, "TLS handshake failed");
                    else if (result > 0) c->tls_handshaking = 0;
                }
                if (!c->dead) continue;
            }
            if ((pfd[k].revents & (POLLERR | POLLHUP | POLLNVAL)) &&
                !(pfd[k].revents & POLLIN)) {
                x12_conn_kill(c, "poll error");
            } else {
                if (pfd[k].revents & POLLIN) {
                    recent_input = 1;
                    x12_conn_read(c, x12_dispatch);
                }
                if (pfd[k].revents & POLLOUT) {
                    x12_conn_flush(c);
                }
                // a resume moved a half dispatched batch over, it reads
                // as already arrived input
                if (c->in_len >= X12_HEADER_SIZE) {
                    x12_conn_pump(c, x12_dispatch);
                }
            }
            if (c->dead) {
                // the final error events go out before the fd goes away,
                // a loud disconnect names its reason
                x12_conn_flush(c);
                // a session survives its transport: the objects and the
                // scene presence wait behind the resume token
                if (!x12_conn_park(c, session_ttl_ns)) {
                    client_teardown(c);
                    // fully reaped: the later pass must not run the
                    // teardown a second time
                    c->dead = 0;
                }
                else {
                    // the transport is gone: a parked client cannot
                    // serve a selection transfer, but its windows and
                    // scene presence wait for the resume
                    x12_selection_release_owner(c);
                }
                x12_net_tls_free(c->tls);
                c->tls = 0;
                close(c->fd);
                c->fd = -1;
            }
        }
        // the resume window of disconnected sessions runs out here
        x12_conn_parked_sweep((uint64_t)x12_now_ns(), client_teardown);
        // drain whatever queued while handlers were answering, and let
        // fences that signaled between passes retire their frames
        for (size_t i = 0; i < X12_MAX_CLIENTS; i++) {
            if (conns[i].fd >= 0) {
                x12_frame_drain_client(&conns[i]);
            }
            if (conns[i].fd >= 0 && conns[i].out_len > 0) {
                x12_conn_flush(&conns[i]);
            }
            if (conns[i].dead && conns[i].fd >= 0) {
                x12_conn_flush(&conns[i]);
                if (!x12_conn_park(&conns[i], session_ttl_ns)) {
                    client_teardown(&conns[i]);
                    conns[i].dead = 0;
                }
                else {
                    x12_selection_release_owner(&conns[i]);
                }
                x12_net_tls_free(conns[i].tls);
                conns[i].tls = 0;
                close(conns[i].fd);
                conns[i].fd = -1;
            }
            if (conns[i].dead && conns[i].fd < 0 && !conns[i].parked) {
                // the transport went to a resumed session, whatever the
                // fresh conn owned goes now
                client_teardown(&conns[i]);
                conns[i].dead = 0;
            }
        }
        // sources pump what arrived this round, the router turns it into
        // seat events before the composite pass reads the pointer
        x12_input_file_pump(&pfd[n_clients], n_file);
        x12_evdev_pump(&pfd[n_clients + n_file], n_ev);
        x12_libinput_pump(&pfd[n_clients + n_file + n_ev], n_li);
        if (nested) x12_backend->pump();
        x12_input_dispatch();
        // the composite pass repaints whatever the commits damaged, one
        // pass per loop round keeps the damage accounting single writer
        if (x12_backend->frame_wait_ms) x12_backend->pump();
        if (control_fd >= 0 && pfd[control_index].revents &&
            !handle_output_control(control_fd, conns)) {
            close(control_fd);
            control_fd = -1;
        }
        if (x12_backend->repaint_requested && x12_backend->repaint_requested())
            x12_comp_full_damage();
        if (!x12_backend->frame_wait_ms || !x12_backend->frame_wait_ms()) {
            uint64_t start = x12_now_ns();
            x12_comp_pass(conns, X12_MAX_CLIENTS);
            uint64_t elapsed = x12_now_ns() - start;
            static uint64_t last_warning;
            if (elapsed >= 50000000 && start - last_warning >= 1000000000) {
                fprintf(stderr, "x12-server: slow composition %.1f ms\n", elapsed / 1e6);
                last_warning = start;
            }
        }
        if (!nested && !x12_backend->frame_wait_ms) x12_backend->pump();
        // flip landings become present feedback, replacements become
        // release credits for the buffers that waited on screen
        x12_comp_scanout_pump();
        // cables move: outputs announce themselves, dead heads say so
        // and the canvas follows the bounding box of the live ones
        sync_outputs(conns, X12_MAX_CLIENTS);
    }

    for (size_t i = 0; i < X12_MAX_CLIENTS; i++) {
        if (conns[i].parked || conns[i].fd >= 0) {
            client_teardown(&conns[i]);
        }
        x12_net_tls_free(conns[i].tls);
        conns[i].tls = NULL;
        if (conns[i].fd >= 0) {
            close(conns[i].fd);
            conns[i].fd = -1;
        }
    }
    x12_comp_shutdown();
    x12_gpu_shutdown();
    x12_libinput_stop();
    x12_backend->shutdown();
    if (control_fd >= 0) close(control_fd);
    close(srv);
    if (addr.kind == X12_NET_UNIX) {
        unlink(addr.path);
    }
    fprintf(stderr, "x12-server: bye\n");
    return 0;
}
