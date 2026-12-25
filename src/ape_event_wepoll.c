/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

/*
    The event handler of Windows : wepoll, the API of epoll on top of the
    "AFD" polling of Winsock (https://github.com/piscisaureus/wepoll).

    wepoll has no edge triggered mode (EPOLLET), which the sockets of
    libapenetwork are written for : they read until EAGAIN, and wait for
    EPOLLOUT only after a write that would block. A writable socket is always
    reported in level triggered mode, so EPOLLOUT is only asked for when a
    write blocked (events_want_write(), APE_EVD_WANT_WRITE), and removed once
    it was reported : what the edge of epoll gives. Reading until EAGAIN works
    the same in both modes.

    APE_loop_wakeup() sends a byte on a pair of UDP sockets of the loopback,
    since wepoll only polls sockets.
*/

#include "ape_common.h"
#include "ape_events.h"
#include "ape_socket.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef USE_WEPOLL_HANDLER

#include <mmsystem.h>

static uint32_t event_wepoll_mask(ape_event_descriptor *evd, int bitadd)
{
    uint32_t events = EPOLLPRI;

    if (bitadd & EVENT_READ) {
        events |= EPOLLIN | EPOLLRDHUP;
    }

    if (bitadd & EVENT_WRITE) {
        if (bitadd & EVENT_LEVEL) {
            events |= EPOLLOUT;
        } else {
            /* Reported once : the edge of a socket that becomes writable */
            evd->flags |= APE_EVD_WANT_WRITE;
        }
    }

    if (evd->flags & APE_EVD_WANT_WRITE) {
        events |= EPOLLOUT;
    }

    return events;
}

static int event_wepoll_ctl(struct _fdevent *ev, int op,
                            ape_event_descriptor *evd, uint32_t events)
{
    struct epoll_event kev;

    memset(&kev, 0, sizeof(kev));
    kev.events   = events;
    kev.data.ptr = evd;

    return epoll_ctl(ev->epoll_handle, op, (SOCKET)evd->fd, &kev) == -1 ? -1
                                                                         : 1;
}

static int event_wepoll_add(struct _fdevent *ev, ape_event_descriptor *evd,
                            int bitadd)
{
    evd->flags &= ~APE_EVD_WANT_WRITE;

    return event_wepoll_ctl(ev, EPOLL_CTL_ADD, evd,
                            event_wepoll_mask(evd, bitadd));
}

static int event_wepoll_mod(struct _fdevent *ev, ape_event_descriptor *evd,
                            int bitadd)
{
    return event_wepoll_ctl(ev, EPOLL_CTL_MOD, evd,
                            event_wepoll_mask(evd, bitadd));
}

static int event_wepoll_del(struct _fdevent *ev, int fd)
{
    /* A closed socket is removed by wepoll : this one is still open */
    epoll_ctl(ev->epoll_handle, EPOLL_CTL_DEL, (SOCKET)fd, NULL);

    return 1;
}

static int event_wepoll_poll(struct _fdevent *ev, int64_t timeout_ns)
{
    int nfds, i;
    /* Rounded up : a timer is never executed before its time */
    int64_t timeout_ms = (timeout_ns + 999999) / 1000000;

    if (timeout_ms > INT32_MAX) {
        timeout_ms = INT32_MAX;
    }

    nfds = epoll_wait(ev->epoll_handle, ev->events, ev->basemem,
                      (int)timeout_ms);

    if (nfds <= 0) {
        return nfds;
    }

    /*
        A socket that was waiting to be writable is told once : it goes back
        to reading only, before its callback asks for EPOLLOUT again if a
        write still blocks. Done here, while every descriptor reported is
        still alive (a callback can close a socket).
    */
    for (i = 0; i < nfds; i++) {
        ape_event_descriptor *evd = ev->events[i].data.ptr;

        if ((ev->events[i].events & (EPOLLOUT | EPOLLERR | EPOLLHUP))
            && (evd->flags & APE_EVD_WANT_WRITE)) {

            evd->flags &= ~APE_EVD_WANT_WRITE;
            event_wepoll_ctl(ev, EPOLL_CTL_MOD, evd,
                             EPOLLPRI | EPOLLIN | EPOLLRDHUP);
        }
    }

    return nfds;
}

static ape_event_descriptor *event_wepoll_get_evd(struct _fdevent *ev, int i)
{
    return (ape_event_descriptor *)ev->events[i].data.ptr;
}

static void event_wepoll_setsize(struct _fdevent *ev, int size)
{
    ev->events = realloc(ev->events, sizeof(struct epoll_event) * (size));
}

static int event_wepoll_revent(struct _fdevent *ev, int i)
{
    int bitret      = 0;
    uint32_t events = ev->events[i].events;

    if (events & (EPOLLIN | EPOLLRDHUP | EPOLLPRI)) {
        bitret = EVENT_READ;
    }
    if (events & EPOLLOUT) {
        bitret |= EVENT_WRITE;
    }
    /*
        An error (a failed connect(), a reset) : what epoll reports with
        EPOLLIN, the read gives the error
    */
    if (events & (EPOLLERR | EPOLLHUP)) {
        bitret |= EVENT_READ;
    }

    return bitret;
}

/* Thread safe */
static void event_wepoll_wakeup(struct _fdevent *ev)
{
    char one = 1;

    send((SOCKET)ev->wakeup_send_fd, &one, 1, 0);
}

/* The socket is level triggered : read it, or it keeps being reported */
static void event_wepoll_wakeup_ack(struct _fdevent *ev)
{
    char buf[64];

    while (recv((SOCKET)ev->wakeup_evd.fd, buf, sizeof(buf), 0) > 0) {
    }
}

static int event_wepoll_reload(struct _fdevent *ev)
{
    if (ev->epoll_handle) {
        epoll_close(ev->epoll_handle);
    }
    if ((ev->epoll_handle = epoll_create1(0)) == NULL) {
        return 0;
    }

    if (ev->wakeup) {
        event_wepoll_ctl(ev, EPOLL_CTL_ADD, &ev->wakeup_evd,
                         EPOLLIN | EPOLLPRI);
    }

    return 1;
}

/* Two UDP sockets of the loopback, the second one connected to the first */
static int event_wepoll_wakeup_pair(struct _fdevent *ev)
{
    struct sockaddr_in addr;
    int addrlen = sizeof(addr);
    u_long nonblocking = 1;
    SOCKET recv_fd, send_fd;

    recv_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    send_fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

    if (recv_fd == INVALID_SOCKET || send_fd == INVALID_SOCKET) {
        goto failed;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port        = 0;

    if (bind(recv_fd, (struct sockaddr *)&addr, sizeof(addr)) == SOCKET_ERROR
        || getsockname(recv_fd, (struct sockaddr *)&addr, &addrlen)
               == SOCKET_ERROR
        || connect(send_fd, (struct sockaddr *)&addr, sizeof(addr))
               == SOCKET_ERROR
        || ioctlsocket(recv_fd, FIONBIO, &nonblocking) == SOCKET_ERROR
        || ioctlsocket(send_fd, FIONBIO, &nonblocking) == SOCKET_ERROR) {
        goto failed;
    }

    ev->wakeup_evd.fd = (int)recv_fd;
    ev->wakeup_send_fd = (int)send_fd;

    return 1;

failed:
    if (recv_fd != INVALID_SOCKET) {
        closesocket(recv_fd);
    }
    if (send_fd != INVALID_SOCKET) {
        closesocket(send_fd);
    }

    return 0;
}

int event_wepoll_init(struct _fdevent *ev)
{
    ape_winsock_init();

    /*
        The waits of Windows are rounded to its timer resolution (15.6ms by
        default) : 1ms, for the timers of the loop (the frames, ...)
    */
    timeBeginPeriod(1);

    if ((ev->epoll_handle = epoll_create1(0)) == NULL) {
        return 0;
    }

    ev->events = malloc(sizeof(struct epoll_event) * (ev->basemem));

    ev->add             = event_wepoll_add;
    ev->del             = event_wepoll_del;
    ev->poll            = event_wepoll_poll;
    ev->get_current_evd = event_wepoll_get_evd;
    ev->setsize         = event_wepoll_setsize;
    ev->revent          = event_wepoll_revent;
    ev->reload          = event_wepoll_reload;
    ev->mod             = event_wepoll_mod;

    ev->wakeup_send_fd = -1;

    if (event_wepoll_wakeup_pair(ev)) {
        ev->wakeup_evd.flags = 0;

        if (event_wepoll_ctl(ev, EPOLL_CTL_ADD, &ev->wakeup_evd,
                             EPOLLIN | EPOLLPRI)
            != -1) {
            ev->wakeup     = event_wepoll_wakeup;
            ev->wakeup_ack = event_wepoll_wakeup_ack;
        } else {
            closesocket((SOCKET)ev->wakeup_evd.fd);
            closesocket((SOCKET)ev->wakeup_send_fd);
            ev->wakeup_evd.fd  = -1;
            ev->wakeup_send_fd = -1;
        }
    }

#ifdef DEBUG
    APE_DEBUG("libapenetwork", "[Event] Event loop started using wepoll\n");
#endif
    return 1;
}

#else
int event_wepoll_init(struct _fdevent *ev)
{
    (void)ev;
    return 0;
}
#endif
