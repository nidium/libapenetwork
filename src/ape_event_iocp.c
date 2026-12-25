/*
   Copyright 2026 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

/*
    The event handler of Windows : an I/O completion port, told of the state of
    the sockets by Winsock (ProcessSocketNotifications(), Windows 11). It is
    what kqueue and epoll are : edge triggered, the sockets read until EAGAIN
    and wait to be writable after a write that would block.

    What differs, measured on Windows 11 26H2 :

    - What already holds when a socket is registered (data that came before the
      accept, a connection made at once) is not an edge : nothing would ever
      tell it. The state is asked for once registered, and posted.
    - More data on a socket that wasn't read until EAGAIN isn't an edge either.
    - The packets of a socket may be read after it was closed, and the one that
      says it's the last (SOCK_NOTIFY_EVENT_REMOVE) is dropped if the socket is
      closed first. So a packet has a number, not a pointer : a slot and its
      generation, which isn't the one of the slot anymore when it's too late.

    The wait of a port is rounded to the tick of the system (15.6 ms, or 1 ms
    for the whole computer with timeBeginPeriod()). The timers of the loop are
    the frames : it waits for the port and for a high resolution timer.
*/

#include "ape_common.h"
#include "ape_events.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef USE_IOCP_HANDLER

struct _ape_iocp_slot {
    ape_event_descriptor *evd; /* NULL : free */
    uint32_t generation;
    int next; /* The next free one, -1 : none */
};

/* The one of APE_loop_wakeup(). The slots start at 1 */
#define IOCP_KEY_WAKEUP 0

#define IOCP_KEY(ev, slot)                                                     \
    (((ULONG_PTR)(ev)->slots[slot].generation << 32) | (ULONG_PTR)((slot) + 1))

static int event_iocp_slot_new(struct _fdevent *ev, ape_event_descriptor *evd)
{
    int slot = ev->free_slot;

    if (slot == -1) {
        int i, count = ev->nslots ? ev->nslots * 2 : 64;
        struct _ape_iocp_slot *slots
            = realloc(ev->slots, sizeof(*slots) * (size_t)count);

        if (slots == NULL) {
            return -1;
        }

        for (i = ev->nslots; i < count; i++) {
            slots[i].evd        = NULL;
            slots[i].generation = 0;
            slots[i].next       = i + 1 < count ? i + 1 : -1;
        }

        slot       = ev->nslots;
        ev->slots  = slots;
        ev->nslots = count;
    }

    ev->free_slot       = ev->slots[slot].next;
    ev->slots[slot].evd = evd;

    return slot;
}

static void event_iocp_slot_free(struct _fdevent *ev, int slot)
{
    ev->slots[slot].evd = NULL;
    ev->slots[slot].generation++;
    ev->slots[slot].next = ev->free_slot;
    ev->free_slot        = slot;
}

static int event_iocp_register(struct _fdevent *ev, ape_event_descriptor *evd,
                               int operation, int bitadd)
{
    SOCK_NOTIFY_REGISTRATION registration;
    DWORD err;

    memset(&registration, 0, sizeof(registration));
    registration.socket        = (SOCKET)evd->fd;
    registration.completionKey = (PVOID)IOCP_KEY(ev, evd->slot);
    registration.operation     = (UINT8)operation;

    if (operation == SOCK_NOTIFY_OP_ENABLE) {
        registration.eventFilter
            = SOCK_NOTIFY_REGISTER_EVENT_HANGUP
              | (bitadd & EVENT_READ ? SOCK_NOTIFY_REGISTER_EVENT_IN : 0)
              | (bitadd & EVENT_WRITE ? SOCK_NOTIFY_REGISTER_EVENT_OUT : 0);
        registration.triggerFlags
            = SOCK_NOTIFY_TRIGGER_PERSISTENT
              | (bitadd & EVENT_LEVEL ? SOCK_NOTIFY_TRIGGER_LEVEL
                                      : SOCK_NOTIFY_TRIGGER_EDGE);
    }

    err = ProcessSocketNotifications(ev->port, 1, &registration, 0, 0, NULL,
                                     NULL);

    if (err != ERROR_SUCCESS
        || (err = registration.registrationResult) != ERROR_SUCCESS) {
        APE_ERROR("libapenetwork", "[Event] Socket %d not registered (%lu)\n",
                  evd->fd, err);
        return -1;
    }

    return 1;
}

/* What holds already, and that no edge will tell */
static void event_iocp_post_state(struct _fdevent *ev,
                                  ape_event_descriptor *evd, int bitadd)
{
    WSAPOLLFD poll;
    DWORD events = 0;

    poll.fd      = (SOCKET)evd->fd;
    poll.events  = (bitadd & EVENT_READ ? POLLRDNORM : 0)
                   | (bitadd & EVENT_WRITE ? POLLWRNORM : 0);
    poll.revents = 0;

    if (WSAPoll(&poll, 1, 0) != 1) {
        return;
    }

    if (poll.revents & POLLRDNORM) {
        events |= SOCK_NOTIFY_EVENT_IN;
    }
    if (poll.revents & POLLWRNORM) {
        events |= SOCK_NOTIFY_EVENT_OUT;
    }
    if (poll.revents & POLLHUP) {
        events |= SOCK_NOTIFY_EVENT_HANGUP;
    }
    if (poll.revents & POLLERR) {
        events |= SOCK_NOTIFY_EVENT_ERR;
    }

    if (events) {
        PostQueuedCompletionStatus(ev->port, events, IOCP_KEY(ev, evd->slot),
                                   NULL);
    }
}

static int event_iocp_add(struct _fdevent *ev, ape_event_descriptor *evd,
                          int bitadd)
{
    if ((evd->slot = event_iocp_slot_new(ev, evd)) == -1) {
        return -1;
    }

    if (event_iocp_register(ev, evd, SOCK_NOTIFY_OP_ENABLE, bitadd) == -1) {
        event_iocp_slot_free(ev, evd->slot);
        evd->slot = -1;
        return -1;
    }

    if (!(bitadd & EVENT_LEVEL)) {
        event_iocp_post_state(ev, evd, bitadd);
    }

    return 1;
}

static int event_iocp_mod(struct _fdevent *ev, ape_event_descriptor *evd,
                          int bitadd)
{
    if (evd->slot == -1
        || event_iocp_register(ev, evd, SOCK_NOTIFY_OP_ENABLE, bitadd) == -1) {
        return -1;
    }

    if (!(bitadd & EVENT_LEVEL)) {
        event_iocp_post_state(ev, evd, bitadd);
    }

    return 1;
}

/* Before the socket is closed */
static int event_iocp_del(struct _fdevent *ev, ape_event_descriptor *evd)
{
    if (evd->slot == -1) {
        return -1;
    }

    event_iocp_register(ev, evd, SOCK_NOTIFY_OP_REMOVE, 0);
    event_iocp_slot_free(ev, evd->slot);
    evd->slot = -1;

    return 1;
}

static int event_iocp_dequeue(struct _fdevent *ev, DWORD timeout_ms)
{
    ULONG count = 0;

    if (!GetQueuedCompletionStatusEx(ev->port, ev->events, (ULONG)ev->basemem,
                                     &count, timeout_ms, FALSE)) {
        return GetLastError() == WAIT_TIMEOUT ? 0 : -1;
    }

    return (int)count;
}

static int event_iocp_poll(struct _fdevent *ev, int64_t timeout_ns)
{
    HANDLE handles[2];
    LARGE_INTEGER due;
    int count = event_iocp_dequeue(ev, 0);

    if (count != 0 || timeout_ns <= 0) {
        return count;
    }

    /* In 100 ns, negative : from now. Rounded up, a timer is never early */
    due.QuadPart = -((timeout_ns + 99) / 100);

    if (ev->timer == NULL
        || !SetWaitableTimerEx(ev->timer, &due, 0, NULL, NULL, NULL, 0)) {
        int64_t timeout_ms = (timeout_ns + 999999) / 1000000;

        return event_iocp_dequeue(
            ev, timeout_ms > INT32_MAX ? INT32_MAX : (DWORD)timeout_ms);
    }

    handles[0] = ev->port;
    handles[1] = ev->timer;

    if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0) {
        return 0;
    }

    return event_iocp_dequeue(ev, 0);
}

static ape_event_descriptor *event_iocp_get_evd(struct _fdevent *ev, int i)
{
    ULONG_PTR key = ev->events[i].lpCompletionKey;
    int slot;

    if (key == IOCP_KEY_WAKEUP) {
        return &ev->wakeup_evd;
    }

    slot = (int)(key & 0xffffffff) - 1;

    /* A socket that was closed since, maybe by the event before this one */
    if (slot < 0 || slot >= ev->nslots || ev->slots[slot].evd == NULL
        || ev->slots[slot].generation != (uint32_t)(key >> 32)) {
        return NULL;
    }

    return ev->slots[slot].evd;
}

static void event_iocp_setsize(struct _fdevent *ev, int size)
{
    ev->events = realloc(ev->events, sizeof(*ev->events) * (size_t)size);
}

static int event_iocp_revent(struct _fdevent *ev, int i)
{
    UINT32 events = SocketNotificationRetrieveEvents(&ev->events[i]);
    int bitret    = 0;

    /* The end of the connection, and an error (a failed connect(), a reset),
       are what the next read gives */
    if (events & (SOCK_NOTIFY_EVENT_IN | SOCK_NOTIFY_EVENT_HANGUP
                  | SOCK_NOTIFY_EVENT_ERR)) {
        bitret |= EVENT_READ;
    }
    if (events & (SOCK_NOTIFY_EVENT_OUT | SOCK_NOTIFY_EVENT_ERR)) {
        bitret |= EVENT_WRITE;
    }

    return bitret;
}

/* Thread safe */
static void event_iocp_wakeup(struct _fdevent *ev)
{
    PostQueuedCompletionStatus(ev->port, 0, IOCP_KEY_WAKEUP, NULL);
}

static void event_iocp_cleanup(struct _fdevent *ev)
{
    if (ev->timer != NULL) {
        CloseHandle(ev->timer);
    }
    CloseHandle(ev->port);
    free(ev->slots);

    ev->timer  = NULL;
    ev->port   = NULL;
    ev->slots  = NULL;
    ev->nslots = 0;
}

int event_iocp_init(struct _fdevent *ev)
{
    ape_winsock_init();

    if ((ev->port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 1))
        == NULL) {
        return 0;
    }

    ev->timer = CreateWaitableTimerExW(
        NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
        SYNCHRONIZE | TIMER_MODIFY_STATE);

    ev->events    = malloc(sizeof(*ev->events) * (size_t)ev->basemem);
    ev->slots     = NULL;
    ev->nslots    = 0;
    ev->free_slot = -1;

    ev->add             = event_iocp_add;
    ev->del             = event_iocp_del;
    ev->poll            = event_iocp_poll;
    ev->get_current_evd = event_iocp_get_evd;
    ev->setsize         = event_iocp_setsize;
    ev->revent          = event_iocp_revent;
    /* Only for a fork() */
    ev->reload          = NULL;
    ev->mod             = event_iocp_mod;
    ev->wakeup          = event_iocp_wakeup;
    ev->cleanup         = event_iocp_cleanup;

#ifdef DEBUG
    APE_DEBUG("libapenetwork",
              "[Event] Event loop started using a completion port\n");
#endif
    return 1;
}

#else
int event_iocp_init(struct _fdevent *ev)
{
    (void)ev;
    return 0;
}
#endif
