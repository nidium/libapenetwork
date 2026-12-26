/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_EVENTS_H_
#define __APE_EVENTS_H_

#include "ape_common.h"

#ifdef USE_KQUEUE_HANDLER
#include <sys/event.h>
#endif
#ifdef USE_EPOLL_HANDLER
#include <sys/epoll.h>
#endif

#include "ape_hash.h"

/* Generics flags */
#define EVENT_READ 0x01
#define EVENT_WRITE 0x02
#define EVENT_LEVEL 0x04

#define _APE_FD_DELEGATE_TPL                                                   \
    ape_event_descriptor s;                                                    \
    void (*on_io)(int fd, int ev, void *data, ape_global *ape);                \
    void *data;

typedef enum {
    EVENT_UNKNOWN,
    EVENT_EPOLL,   /* Linux */
    EVENT_KQUEUE,  /* BSD */
    EVENT_IOCP     /* Windows */
} fdevent_handler_t;

typedef enum {
    APE_EVENT_SOCKET,
    APE_EVENT_DELEGATE,
    APE_EVENT_WAKEUP /* APE_loop_wakeup() was called */
} ape_event_t;

typedef struct {
    int fd;
    ape_event_t type;
    int slot; /* Windows : its registration, see ape_event_iocp.c */
} ape_event_descriptor;

struct _ape_fd_delegate {
    _APE_FD_DELEGATE_TPL
};

struct _fdevent {
    /* Interface */
    int (*add)(struct _fdevent *ev, ape_event_descriptor *evd, int bitadd);
    int (*mod)(struct _fdevent *ev, ape_event_descriptor *evd, int bitadd);
    int (*del)(struct _fdevent *ev, ape_event_descriptor *evd);
    /* See events_want_write() (optional) */
    void (*want_write)(struct _fdevent *ev, ape_event_descriptor *evd);
    /* The timeout is in nanoseconds */
    int (*poll)(struct _fdevent *ev, int64_t timeout_ns);
    int (*revent)(struct _fdevent *ev, int idx);
    void (*setsize)(struct _fdevent *ev, int size);
    ape_event_descriptor *(*get_current_evd)(struct _fdevent *, int idx);
    /*
        Make poll() return, from any thread : it then reports |wakeup_evd|.
        NULL when the handler can't, the loop then polls for it.
    */
    void (*wakeup)(struct _fdevent *ev);
    /* Called by the loop when |wakeup_evd| was reported (optional) */
    void (*wakeup_ack)(struct _fdevent *ev);

    /* What the handler has to free (optional) */
    void (*cleanup)(struct _fdevent *ev);

    ape_event_descriptor wakeup_evd;

/* Specifics values */
#ifdef USE_KQUEUE_HANDLER
    struct kevent *events;
    int kq_fd;
#elif defined USE_EPOLL_HANDLER
    struct epoll_event *events;
    int epoll_fd;
#elif defined USE_IOCP_HANDLER
    OVERLAPPED_ENTRY *events;
    HANDLE port;
    HANDLE timer;
    struct _ape_iocp_slot *slots;
    int nslots;
    int free_slot;
#endif
    int basemem;               /* Number of elements in events */
    int nfd;                   /* Number of managed file descriptor */
    fdevent_handler_t handler; /* Type of handler (enum) */
};

#ifdef __cplusplus
extern "C" {
#endif

int events_init(ape_global *ape);
int events_add(ape_event_descriptor *evd, int bitadd, ape_global *ape);
int events_mod(ape_event_descriptor *evd, int bitadd, ape_global *ape);
/*
    A socket took less than what it was given : tell when it can take more.
    The handlers that do it anyway have nothing to do.
*/
void events_want_write(ape_event_descriptor *evd, ape_global *ape);
/* Before its descriptor is closed */
int events_del(ape_event_descriptor *evd, ape_global *ape);
ape_event_descriptor *events_get_current_evd(struct _fdevent *ev, int i);
int events_poll(struct _fdevent *ev, int64_t timeout_ns);
void events_shrink(struct _fdevent *ev);
void events_setsize(struct _fdevent *ev, int size);

int event_kqueue_init(struct _fdevent *ev);
int event_epoll_init(struct _fdevent *ev);
int event_iocp_init(struct _fdevent *ev);
int events_revent(struct _fdevent *ev, int i);
void events_destroy(struct _fdevent *ev);

#ifdef __cplusplus
}
#endif

#endif

