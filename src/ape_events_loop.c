/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_common.h"
#include "ape_events.h"
#include "ape_socket.h"
#include "ape_timers_next.h"
#include "ape_events_loop.h"
#include "ape_dns.h"

#ifndef _WIN32
#include <sys/time.h>
#include <poll.h>
#endif
#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>

#ifdef _WIN32
typedef WSAPOLLFD ape_pollfd;
#define ape_poll(fds, n, ms) WSAPoll((fds), (ULONG)(n), (ms))
#else
typedef struct pollfd ape_pollfd;
#define ape_poll(fds, n, ms) poll((fds), (nfds_t)(n), (ms))
#endif

extern int ape_running;

void APE_loop_stop()
{
    ape_running = 0;
}

/*
    Without a handler able to interrupt its poll(), the loop looks at the
    flag at this interval
*/
#define APE_WAKEUP_POLL_INTERVAL_MS 8

int APE_loop_add_wakeup_callback(ape_global *ape,
                                 ape_wakeup_callback_t callback, void *arg)
{
    int i;

    for (i = 0; i < APE_WAKEUP_CALLBACKS_MAX; i++) {
        if (ape->wakeup.callbacks[i].callback == NULL) {
            ape->wakeup.callbacks[i].callback = callback;
            ape->wakeup.callbacks[i].arg      = arg;

            return 1;
        }
    }

    return 0;
}

void APE_loop_remove_wakeup_callback(ape_global *ape,
                                     ape_wakeup_callback_t callback, void *arg)
{
    int i;

    for (i = 0; i < APE_WAKEUP_CALLBACKS_MAX; i++) {
        if (ape->wakeup.callbacks[i].callback == callback
            && ape->wakeup.callbacks[i].arg == arg) {
            ape->wakeup.callbacks[i].callback = NULL;
            ape->wakeup.callbacks[i].arg      = NULL;
        }
    }
}

void APE_loop_wakeup(ape_global *ape)
{
    /* Already asked, and not handled yet : the loop is going to see it */
    if (__atomic_exchange_n(&ape->wakeup.pending, 1, __ATOMIC_SEQ_CST)) {
        return;
    }

    if (ape->events.wakeup) {
        ape->events.wakeup(&ape->events);
    }
}

int APE_loop_fd(ape_global *ape)
{
#ifdef USE_KQUEUE_HANDLER
    return ape->events.kq_fd;
#elif defined USE_EPOLL_HANDLER
    return ape->events.epoll_fd;
#else
    return -1;
#endif
}

void *APE_loop_handle(ape_global *ape)
{
#ifdef USE_IOCP_HANDLER
    return ape->events.port;
#else
    (void)ape;
    return NULL;
#endif
}

/*
    The events |bitev| (EVENT_READ, EVENT_WRITE) of |cursocket|, as the loop
    handles them : accept, read, the jobs waiting to be written, connected
*/
static void ape_loop_dispatch_socket(ape_global *ape,
                                     ape_socket *cursocket,
                                     int bitev)
{
    int fd = cursocket->s.fd;

    if (cursocket->states.type == APE_SOCKET_TP_SERVER) {
        if (bitev & EVENT_READ) {
            if (cursocket->states.proto == APE_SOCKET_PT_TCP
                || cursocket->states.proto == APE_SOCKET_PT_SSL) {
                ape_socket_accept(cursocket);
            } else {
                ape_socket_read_udp(cursocket);
            }
        }
    } else if (cursocket->states.type == APE_SOCKET_TP_CLIENT) {
        /* unset this before READ event because read can invoke
         * writes */
        if (bitev & EVENT_WRITE) {
            cursocket->states.flags &= ~APE_SOCKET_WOULD_BLOCK;
        }

        if (cursocket->states.proto != APE_SOCKET_PT_UDP && (bitev & EVENT_READ)
            && ape_socket_read(cursocket) == -1) {

            /* ape_socket is planned to be released after the
             * for block */
            return;
        } else if (cursocket->states.proto == APE_SOCKET_PT_UDP
                   && (bitev & EVENT_READ)) {

            ape_socket_read_udp(cursocket);
        }

        if (bitev & EVENT_WRITE) {
            if (cursocket->states.state == APE_SOCKET_ST_ONLINE
                && !(cursocket->states.flags & APE_SOCKET_WOULD_BLOCK)) {

                /*
                    Execute the jobs list.
                    If the job list is done (returns 1), call
                   drain callback.
                */
                // APE_DEBUG("libapenetwork", "[Loop] Do job...%d\n",
                // (cursocket->states.events_flags &
                // EVENT_WRITE));
                if (ape_socket_do_jobs(cursocket) == 1
                    && cursocket->callbacks.on_drain != NULL) {
                    cursocket->callbacks.on_drain(cursocket, ape,
                                                  cursocket->callbacks.arg);
                }

            } else if (cursocket->states.state == APE_SOCKET_ST_PROGRESS) {
                int ret;
                /* An int : Winsock fails with less */
                int serror           = 0;
                socklen_t serror_len = sizeof(serror);

                if ((ret = getsockopt(fd, SOL_SOCKET, SO_ERROR, &serror,
                                      &serror_len))
                        == 0
                    && serror == 0) {

                    cursocket->states.state = APE_SOCKET_ST_ONLINE;

                    ape_socket_connected(cursocket);

                    /*
                        What the server sent before this was told already
                        (the read above did nothing : it wasn't connected),
                        and with TLS this starts the handshake, that a server
                        that speaks first waits for.
                    */
                    if (cursocket->states.state == APE_SOCKET_ST_ONLINE) {
                        ape_socket_read(cursocket);
                    }

                } else {
                    ape_socket_destroy(cursocket);
                }
            }
        }
    } /* else if (cursocket->states.type ==
     APE_SOCKET_TP_UNKNOWN) {

     }*/
}

int APE_loop_run_sockets(ape_global *ape,
                         ape_socket **sockets,
                         int count,
                         int timeout_ms)
{
    ape_pollfd stackfds[16];
    ape_socket *stacksockets[16];
    ape_pollfd *fds     = stackfds;
    ape_socket **polled = stacksockets;
    int i, n = 0, nfd, handled = 0;

    if (count > 16) {
        fds    = malloc(sizeof(*fds) * count);
        polled = malloc(sizeof(*polled) * count);
        if (fds == NULL || polled == NULL) {
            free(fds);
            free(polled);
            return -1;
        }
    }

    for (i = 0; i < count; i++) {
        ape_socket *socket = sockets[i];

        /* Closed : its descriptor is gone (the memory stays until the timers run) */
        if (socket == NULL || socket->states.state == APE_SOCKET_ST_OFFLINE
            || socket->states.state == APE_SOCKET_ST_SHUTDOWN) {
            continue;
        }

        fds[n].fd      = socket->s.fd;
        fds[n].events  = POLLIN;
        fds[n].revents = 0;

        /* Writable only matters when something waits to be written, or to
           know a connection is established (the loop asks for the same) */
        if (socket->states.type == APE_SOCKET_TP_CLIENT
            && ((socket->states.flags & APE_SOCKET_WOULD_BLOCK)
                || socket->states.state == APE_SOCKET_ST_PROGRESS)) {
            fds[n].events |= POLLOUT;
        }

        polled[n++] = socket;
    }

    if (n == 0) {
        handled = 0;
        goto done;
    }

    nfd = ape_poll(fds, n, timeout_ms < 0 ? -1 : timeout_ms);

    if (nfd < 0) {
        handled = -1;
        goto done;
    }

    for (i = 0; i < n && nfd > 0; i++) {
        int bitev = 0;

        if (fds[i].revents == 0) {
            continue;
        }

        if (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
            bitev |= EVENT_READ;
        }
        if (fds[i].revents & POLLOUT) {
            bitev |= EVENT_WRITE;
        }

        /* Closed by the events of a socket before it in the list */
        if (bitev && polled[i]->states.state != APE_SOCKET_ST_OFFLINE) {
            ape_loop_dispatch_socket(ape, polled[i], bitev);
            handled++;
        }
    }

done:
    if (fds != stackfds) {
        free(fds);
        free(polled);
    }

    return handled;
}

int64_t APE_loop_step(ape_global *ape, int64_t nexttimeout)
{
    int nfd, fd, bitev;
    ape_event_descriptor *evd;
    ape_socket *cursocket;
    int i;

    events_shrink(&ape->events);

    if (ape->events.wakeup == NULL
        && nexttimeout > (int64_t)APE_WAKEUP_POLL_INTERVAL_MS * 1000000) {
        nexttimeout = (int64_t)APE_WAKEUP_POLL_INTERVAL_MS * 1000000;
    }

    if ((nfd = events_poll(&ape->events, nexttimeout)) == -1) {
        nfd = 0;
    }

    if (ape->turn.begin) {
        ape->turn.begin(ape, ape->turn.arg);
    }

    for (i = 0; i < nfd; i++) {
        if ((evd = events_get_current_evd(&ape->events, i)) == NULL) {
            continue;
        }

        cursocket = APE_EVENT_SOCKET_PTR(evd);

        /*
            Closed by an event before this one : its descriptor is gone, or
            is already the one of something else. Only sockets have a state,
            the other descriptors are smaller.
        */
        if (evd->type == APE_EVENT_SOCKET
            && cursocket->states.state == APE_SOCKET_ST_OFFLINE) {
            continue;
        }

        bitev = events_revent(&ape->events, i);

        /* assuming that ape_event_descriptor is the first member */
        fd = evd->fd;

        switch (evd->type) {
            case APE_EVENT_SOCKET:
                ape_loop_dispatch_socket(ape, cursocket, bitev);
                break;
            case APE_EVENT_DELEGATE:
                ((struct _ape_fd_delegate *)evd)
                    ->on_io(fd, bitev,
                            ((struct _ape_fd_delegate *)evd)->data,
                            ape); /* punning */
                break;
            case APE_EVENT_WAKEUP:
                if (ape->events.wakeup_ack) {
                    ape->events.wakeup_ack(&ape->events);
                }
                break;
            default:
                break;
        }
    }

    /*
        The flag is cleared before the callback runs : a wake up asked
        while it runs gives another call.
    */
    if (__atomic_exchange_n(&ape->wakeup.pending, 0, __ATOMIC_SEQ_CST)) {
#ifdef _WIN32
        ape_dns_answers(ape);
#endif
        for (i = 0; i < APE_WAKEUP_CALLBACKS_MAX; i++) {
            /* A callback can remove itself, or another one */
            if (ape->wakeup.callbacks[i].callback) {
                ape->wakeup.callbacks[i].callback(
                    ape, ape->wakeup.callbacks[i].arg);
            }
        }
    }

    ape_timers_process(ape);

    if (ape->turn.end) {
        ape->turn.end(ape, ape->turn.arg);
    }

    /* Last : what ends the turn makes timers too */
    return ape_timers_next_ns(ape);
}

void APE_loop_run(ape_global *ape)
{
    /* In nanoseconds */
    int64_t nexttimeout = 1000000;

event_loop:
    while (ape->is_running && ape_running) {
        nexttimeout = APE_loop_step(ape, nexttimeout);
    }

    if (ape->is_running && ape->kill_handler && ape->kill_handler(0, ape)) {
        ape_running = 1;
        goto event_loop;
    }
#ifdef DEBUG
    APE_DEBUG("libapenetwork", "[Loop] exiting event loop...\n");
#endif
}

