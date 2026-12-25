/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_EVENTS_LOOP_H_
#define __APE_EVENTS_LOOP_H_

#include "ape_common.h"

struct _ape_socket;

#ifdef __cplusplus
extern "C" {
#endif


/* Runs the loop until APE_loop_stop() : what calls it doesn't get back before */
void APE_loop_run(ape_global *ape);
void APE_loop_stop();

/*
    One turn of the loop, for a loop of the system that drives this one (a
    CFRunLoop, which has to own the main thread on iOS) : waits for events
    for |timeout_ns| at most (0 : doesn't wait), handles them, calls the wake
    up callbacks if a wake up was asked, and runs the timers that are due.
    Returns in how many nanoseconds the next timer is due (the time to wait
    at most before the next turn).
*/
int64_t APE_loop_step(ape_global *ape, int64_t timeout_ns);

/*
    A file descriptor that is readable when the loop has events to handle,
    wake ups included (its kqueue, or epoll) : what a loop of the system
    watches to call APE_loop_step(). -1 if there's none.
*/
int APE_loop_fd(ape_global *ape);

/*
    The same on Windows : a HANDLE (its completion port) that is signaled when
    the loop has events to handle, for MsgWaitForMultipleObjectsEx(). NULL
    elsewhere.
*/
void *APE_loop_handle(ape_global *ape);

/*
    A nested loop limited to some sockets (a debugger paused in a callback of
    the loop talks with its client) : waits at most |timeout_ms| (-1 : no
    limit) for the events of |sockets| and handles them as APE_loop_run()
    does (accept for a server, read, write what waits, connection). Nothing
    else runs : the timers, the other sockets, the wake up callbacks wait for
    the loop. The sockets that are closed are skipped.

    Returns the number of sockets that had events (0 : the time ran out),
    -1 on error.
*/
int APE_loop_run_sockets(ape_global *ape,
                         struct _ape_socket **sockets,
                         int count,
                         int timeout_ms);

typedef void (*ape_wakeup_callback_t)(ape_global *ape, void *arg);

/*
    Ask the loop to call the wake up callbacks, as soon as possible if it's
    waiting for events. This is the only function of the loop that can be
    called from any thread.
    The callbacks are called once on the thread of the loop, whatever the
    number of calls made before they run. All of them are called : each one
    has to check if it has something to do.
*/
void APE_loop_wakeup(ape_global *ape);

/*
    From the thread of the loop only. At most APE_WAKEUP_CALLBACKS_MAX
    callbacks : returns 0 when there is no room left.
*/
int APE_loop_add_wakeup_callback(ape_global *ape,
                                 ape_wakeup_callback_t callback, void *arg);
void APE_loop_remove_wakeup_callback(ape_global *ape,
                                     ape_wakeup_callback_t callback, void *arg);

#ifdef __cplusplus
}
#endif

#endif

