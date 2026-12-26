/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_common.h"
#include "ape_events.h"
#ifndef _WIN32
#include <sys/time.h>
#include <unistd.h>
#endif
#include <errno.h>
#include <stdint.h>
#include <time.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>


#include "ape_socket.h"

#ifdef USE_EPOLL_HANDLER

#include <sys/eventfd.h>
#include <sys/syscall.h>

static int event_epoll_add(struct _fdevent *ev, ape_event_descriptor *evd,
                           int bitadd)
{
    struct epoll_event kev;

    kev.data.u64 = 0;
    kev.events   = ((bitadd & EVENT_LEVEL ? 0 : EPOLLET)) | EPOLLPRI;

    if (bitadd & EVENT_READ) {
        kev.events |= EPOLLIN;
    }

    if (bitadd & EVENT_WRITE) {
        kev.events |= EPOLLOUT;
    }

    kev.data.ptr = evd;

    if (epoll_ctl(ev->epoll_fd, EPOLL_CTL_ADD, evd->fd, &kev) == -1) {
        return -1;
    }

    return 1;
}

static int event_epoll_mod(struct _fdevent *ev, ape_event_descriptor *evd,
                           int bitadd)
{
    struct epoll_event kev;

    kev.data.u64 = 0;
    kev.events   = ((bitadd & EVENT_LEVEL ? 0 : EPOLLET)) | EPOLLPRI;

    if (bitadd & EVENT_READ) {
        kev.events |= EPOLLIN;
    }

    if (bitadd & EVENT_WRITE) {
        kev.events |= EPOLLOUT;
    }

    kev.data.ptr = evd;

    if (epoll_ctl(ev->epoll_fd, EPOLL_CTL_MOD, evd->fd, &kev) == -1) {
        return -1;
    }
    return 1;
}

static int event_epoll_poll(struct _fdevent *ev, int64_t timeout_ns)
{
    int nfds;

#ifdef SYS_epoll_pwait2
    /* Linux 5.11 : a timeout in nanoseconds, epoll_wait() only has milliseconds */
    static int has_pwait2 = 1;

    if (has_pwait2) {
        struct timespec ts;

        ts.tv_sec  = timeout_ns / 1000000000;
        ts.tv_nsec = timeout_ns % 1000000000;

        nfds = syscall(SYS_epoll_pwait2, ev->epoll_fd, ev->events, ev->basemem,
                       &ts, NULL, 0);

        if (nfds != -1 || errno != ENOSYS) {
            return nfds;
        }

        has_pwait2 = 0;
    }
#endif

    /* Rounded up : a timer is never executed before its time */
    if ((nfds = epoll_wait(ev->epoll_fd, ev->events, ev->basemem,
                           (int)((timeout_ns + 999999) / 1000000)))
        == -1) {
        return -1;
    }

    return nfds;
}

static ape_event_descriptor *event_epoll_get_evd(struct _fdevent *ev, int i)
{
    /* the value must start by ape_fds */
    return (ape_event_descriptor *)ev->events[i].data.ptr;
}

static void event_epoll_setsize(struct _fdevent *ev, int size)
{
    ev->events = realloc(ev->events, sizeof(struct epoll_event) * (size));
}

static int event_epoll_revent(struct _fdevent *ev, int i)
{
    int bitret = 0;

    if (ev->events[i].events & EPOLLIN) {
        bitret = EVENT_READ;
    }
    if (ev->events[i].events & EPOLLOUT) {
        bitret |= EVENT_WRITE;
    }

    return bitret;
}


/* Thread safe */
static void event_epoll_wakeup(struct _fdevent *ev)
{
    uint64_t one = 1;
    ssize_t ret;

    do {
        ret = write(ev->wakeup_evd.fd, &one, sizeof(one));
    } while (ret == -1 && errno == EINTR);
}

/* The eventfd is level triggered : read it, or epoll keeps reporting it */
static void event_epoll_wakeup_ack(struct _fdevent *ev)
{
    uint64_t count;
    ssize_t ret;

    do {
        ret = read(ev->wakeup_evd.fd, &count, sizeof(count));
    } while (ret == -1 && errno == EINTR);
}

static int event_epoll_reload(struct _fdevent *ev)
{
    int nfd;
    if ((nfd = dup(ev->epoll_fd)) != -1) {
        close(nfd);
        close(ev->epoll_fd);
    }
    if ((ev->epoll_fd = epoll_create(1)) == -1) {
        return 0;
    }

    if (ev->wakeup) {
        event_epoll_add(ev, &ev->wakeup_evd, EVENT_READ | EVENT_LEVEL);
    }

    return 1;
}

int event_epoll_init(struct _fdevent *ev)
{
    if ((ev->epoll_fd = epoll_create1(EPOLL_CLOEXEC)) == -1) {
        return 0;
    }

    ev->events = malloc(sizeof(struct epoll_event) * (ev->basemem));

    ev->add             = event_epoll_add;
    ev->del             = NULL;
    ev->poll            = event_epoll_poll;
    ev->get_current_evd = event_epoll_get_evd;
    ev->setsize         = event_epoll_setsize;
    ev->revent          = event_epoll_revent;
    ev->reload          = event_epoll_reload;
    ev->mod             = event_epoll_mod;

    if ((ev->wakeup_evd.fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) != -1) {
        if (event_epoll_add(ev, &ev->wakeup_evd, EVENT_READ | EVENT_LEVEL)
            != -1) {
            ev->wakeup     = event_epoll_wakeup;
            ev->wakeup_ack = event_epoll_wakeup_ack;
        } else {
            close(ev->wakeup_evd.fd);
            ev->wakeup_evd.fd = -1;
        }
    }

#ifdef DEBUG
    APE_DEBUG("libapenetwork", "[Event] Event loop started using epoll()\n");
#endif
    return 1;
}

#else
int event_epoll_init(struct _fdevent *ev)
{
    return 0;
}
#endif

