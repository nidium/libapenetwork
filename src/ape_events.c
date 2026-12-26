/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_common.h"
#include "ape_events.h"
#include "ape_socket.h"

#include <stdlib.h>
#include <stdio.h>
#ifndef _WIN32
#include <unistd.h>
#endif

#define APE_DEFAULT_EVENTS_SIZE 32


int events_add(ape_event_descriptor *evd, int bitadd, ape_global *ape)
{
    struct _fdevent *ev = &ape->events;

    ev->nfd++;

    if (ev->nfd > ev->basemem) {
        events_setsize(ev, ev->basemem << 1);
    }

    evd->slot = -1;

    if (ev->add(ev, evd, bitadd) == -1) {
        return -1;
    }

    return 1;
}

int events_mod(ape_event_descriptor *evd, int bitadd, ape_global *ape)
{
    struct _fdevent *ev = &ape->events;

    return ev->mod ? ev->mod(ev, evd, bitadd) : -1;
}

void events_want_write(ape_event_descriptor *evd, ape_global *ape)
{
    struct _fdevent *ev = &ape->events;

    if (ev->want_write) {
        ev->want_write(ev, evd);
    }
}

int events_del(ape_event_descriptor *evd, ape_global *ape)
{
    struct _fdevent *ev = &ape->events;
    ape->events.nfd--;

    if (ev->del) {
        ev->del(ev, evd);
    }

    return 1;
}

/*
    http://graphics.stanford.edu/~seander/bithacks.html#RoundUpPowerOf2
*/
static unsigned int _nextpoweroftwo(unsigned int v)
{
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    v++;
    return v;
}

void events_shrink(struct _fdevent *ev)
{
    int curmem = ev->basemem;

    if (curmem == APE_DEFAULT_EVENTS_SIZE) {
        return;
    }

    int prevmem = curmem >> 1;

    if (ev->nfd >= prevmem) {
        return;
    }

    events_setsize(ev,
                   ape_max(APE_DEFAULT_EVENTS_SIZE, _nextpoweroftwo(ev->nfd)));
}

int events_poll(struct _fdevent *ev, int64_t timeout_ns)
{
    int nfds;

    if ((nfds = ev->poll(ev, timeout_ns)) == -1) {
        return -1;
    }

    return nfds;
}


ape_event_descriptor *events_get_current_evd(struct _fdevent *ev, int i)
{
    return ev->get_current_evd(ev, i);
}


void events_setsize(struct _fdevent *ev, int size)
{
    ev->basemem = size;
    ev->setsize(ev, size);
}

int events_revent(struct _fdevent *ev, int i)
{
    return ev->revent(ev, i);
}

int events_init(ape_global *ape)
{
    ape->events.basemem = APE_DEFAULT_EVENTS_SIZE;
    ape->events.nfd     = 0;

    ape->events.want_write      = NULL;
    ape->events.wakeup          = NULL;
    ape->events.wakeup_ack      = NULL;
    ape->events.cleanup         = NULL;
    ape->events.wakeup_evd.fd   = -1;
    ape->events.wakeup_evd.type = APE_EVENT_WAKEUP;

    switch (ape->events.handler) {
        case EVENT_EPOLL:
            return event_epoll_init(&ape->events);
            break;
        case EVENT_KQUEUE:
            return event_kqueue_init(&ape->events);
            break;
        case EVENT_IOCP:
            return event_iocp_init(&ape->events);
            break;
        case EVENT_UNKNOWN:
        default:
            break;
    }

    return -1;
}

void events_destroy(struct _fdevent *ev)
{
    /* free should be delegated to the corresponding subclass */
    free(ev->events);

#ifdef USE_KQUEUE_HANDLER
    close(ev->kq_fd);
#elif defined USE_EPOLL_HANDLER
    close(ev->epoll_fd);
#endif

    ev->add             = NULL;
    ev->mod             = NULL;
    ev->del             = NULL;
    ev->want_write      = NULL;
    ev->poll            = NULL;
    ev->revent          = NULL;
    ev->setsize         = NULL;
    ev->get_current_evd = NULL;
    ev->wakeup          = NULL;
    ev->wakeup_ack      = NULL;

    if (ev->cleanup) {
        ev->cleanup(ev);
        ev->cleanup = NULL;
    }

    if (ev->wakeup_evd.fd != -1) {
        close(ev->wakeup_evd.fd);
        ev->wakeup_evd.fd = -1;
    }
}

