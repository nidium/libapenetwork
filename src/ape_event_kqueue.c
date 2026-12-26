/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_common.h"
#include "ape_events.h"
#include "ape_socket.h"
#ifndef _WIN32
#include <sys/time.h>
#include <unistd.h>
#endif
#include <time.h>

#include <string.h>
#include <stdlib.h>
#include <stdio.h>

#ifdef USE_KQUEUE_HANDLER

/*
    kqueue tells that a socket can be written each time some of what it was
    given left, and not only when it was full as epoll does : a turn of the
    loop for each write, for nothing. So it's asked once, when the socket is
    added (it's connected), then by who finds it full (events_want_write()).
*/
#define APE_KQUEUE_WRITE_FLAGS(evd)                                            \
    (EV_ADD | ((evd)->type == APE_EVENT_SOCKET ? EV_ONESHOT : EV_CLEAR))

static int event_kqueue_add(struct _fdevent *ev, ape_event_descriptor *evd,
                            int bitadd)
{
    struct kevent kev[2];
    int n = 0;

    if (bitadd & EVENT_READ) {
        EV_SET(&kev[n++], evd->fd, EVFILT_READ,
               EV_ADD | (bitadd & EVENT_LEVEL ? 0 : EV_CLEAR), 0, 0, evd);
    }

    if (bitadd & EVENT_WRITE) {
        EV_SET(&kev[n++], evd->fd, EVFILT_WRITE,
               bitadd & EVENT_LEVEL ? EV_ADD : APE_KQUEUE_WRITE_FLAGS(evd), 0,
               0, evd);
    }

    return kevent(ev->kq_fd, kev, n, NULL, 0, NULL) == -1 ? -1 : 1;
}

/* Told at once if there is room again already */
static void event_kqueue_want_write(struct _fdevent *ev,
                                    ape_event_descriptor *evd)
{
    struct kevent kev;

    EV_SET(&kev, evd->fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, evd);
    kevent(ev->kq_fd, &kev, 1, NULL, 0, NULL);
}

static int event_kqueue_poll(struct _fdevent *ev, int64_t timeout_ns)
{
    int nfds;
    struct timespec ts;

    ts.tv_sec  = timeout_ns / 1000000000;
    ts.tv_nsec = timeout_ns % 1000000000;

    if ((nfds = kevent(ev->kq_fd, NULL, 0, ev->events, ev->basemem * 2, &ts))
        == -1) {
        return -1;
    }

    return nfds;
}

static ape_event_descriptor *event_kqueue_get_evd(struct _fdevent *ev, int i)
{
    return (ape_event_descriptor *)ev->events[i].udata;
}

static void event_kqueue_setsize(struct _fdevent *ev, int size)
{
    ev->events = realloc(ev->events, sizeof(struct kevent) * (size * 2));
}

static int event_kqueue_revent(struct _fdevent *ev, int i)
{
    int bitret = 0;

    if (ev->events[i].filter == EVFILT_READ) {
        bitret = EVENT_READ;
    } else if (ev->events[i].filter == EVFILT_WRITE) {
        bitret = EVENT_WRITE;
    }

    return bitret;
}


/* EVFILT_USER has its own identifiers, this isn't a file descriptor */
#define APE_KQUEUE_WAKEUP_IDENT 0

static int event_kqueue_add_wakeup(struct _fdevent *ev)
{
    struct kevent kev;

    /* EV_CLEAR : reported once per trigger */
    EV_SET(&kev, APE_KQUEUE_WAKEUP_IDENT, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0,
           &ev->wakeup_evd);

    return kevent(ev->kq_fd, &kev, 1, NULL, 0, NULL);
}

/* Thread safe */
static void event_kqueue_wakeup(struct _fdevent *ev)
{
    struct kevent kev;

    EV_SET(&kev, APE_KQUEUE_WAKEUP_IDENT, EVFILT_USER, 0, NOTE_TRIGGER, 0,
           &ev->wakeup_evd);

    kevent(ev->kq_fd, &kev, 1, NULL, 0, NULL);
}

int event_kqueue_init(struct _fdevent *ev)
{
    if ((ev->kq_fd = kqueue()) == -1) {
        APE_ERROR("libapenetwork", "[Event] Kqueue failed\n");
        return 0;
    }

    ev->events = malloc(sizeof(struct kevent) * (ev->basemem * 2));
    memset(ev->events, 0, sizeof(struct kevent) * (ev->basemem * 2));

    ev->add             = event_kqueue_add;
    ev->poll            = event_kqueue_poll;
    ev->get_current_evd = event_kqueue_get_evd;
    ev->setsize         = event_kqueue_setsize;
    ev->revent          = event_kqueue_revent;
    ev->del             = NULL;
    ev->mod             = NULL;
    ev->want_write      = event_kqueue_want_write;

    if (event_kqueue_add_wakeup(ev) != -1) {
        ev->wakeup = event_kqueue_wakeup;
    }

#ifdef DEBUG
    APE_DEBUG("libapenetwork", "[Event] Event loop started using kqueue()\n");
#endif

    return 1;
}

#else
int event_kqueue_init(struct _fdevent *ev)
{
    return 0;
}
#endif

