/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_netlib.h>

//@TODO: int events_add(ape_event_descriptor *evd, int bitadd, ape_global *ape);
//@TODO: int events_mod(ape_event_descriptor *evd, int bitadd, ape_global *ape);
//@TODO: int events_del(int fd, ape_global *ape);
//@TODO: ape_event_descriptor *events_get_current_evd(struct _fdevent *ev, int
//i);
//@TODO: int events_poll(struct _fdevent *ev, int timeout_ms);
//@TODO: void events_shrink(struct _fdevent *ev);
//@TODO: void events_setsize(struct _fdevent *ev, int size);
//@TODO: int event_kqueue_init(struct _fdevent *ev);
//@TODO: int event_epoll_init(struct _fdevent *ev);
//@TODO: int events_revent(struct _fdevent *ev, int i);

TEST(Events, Init)
{
    ape_global *g_ape;


    g_ape = APE_init();
    EXPECT_TRUE(g_ape->events.basemem > 0);
    EXPECT_EQ(g_ape->events.nfd, 0);
    EXPECT_TRUE(g_ape->events.handler != 0);

    APE_destroy(g_ape);
}


// {{{ APE_loop_wakeup()
#include <pthread.h>
#include <unistd.h>
#include <time.h>

#include <ape_events_loop.h>

static uint64_t wakeup_now_ms()
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);

    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

struct wakeup_test {
    ape_global *ape;
    int called;
    int timedout;
    int wakeAgain;
    uint64_t calledAt;
};

static void wakeup_callback(ape_global *ape, void *arg)
{
    struct wakeup_test *test = (struct wakeup_test *)arg;

    test->called++;
    test->calledAt = wakeup_now_ms();

    if (test->wakeAgain > 0) {
        test->wakeAgain--;
        APE_loop_wakeup(ape);
        // Asked twice before the loop handles it : still one call
        APE_loop_wakeup(ape);
        return;
    }

    APE_loop_stop();
}

static int wakeup_timeout(void *arg)
{
    struct wakeup_test *test = (struct wakeup_test *)arg;

    test->timedout = 1;
    APE_loop_stop();

    return 0;
}

static void *wakeup_thread(void *arg)
{
    struct wakeup_test *test = (struct wakeup_test *)arg;

    usleep(50 * 1000);
    APE_loop_wakeup(test->ape);

    return NULL;
}

// A thread interrupts a loop that has nothing to do before a long time
TEST(Events, WakeupFromThread)
{
    struct wakeup_test test = { APE_init(), 0, 0, 0, 0 };
    pthread_t thread;

    ape_running = 1;

    EXPECT_TRUE(test.ape->events.wakeup != NULL);

    APE_loop_add_wakeup_callback(test.ape, wakeup_callback, &test);
    APE_timer_create(test.ape, 5000, wakeup_timeout, &test);

    uint64_t start = wakeup_now_ms();

    pthread_create(&thread, NULL, wakeup_thread, &test);
    APE_loop_run(test.ape);
    pthread_join(thread, NULL);

    EXPECT_EQ(test.called, 1);
    EXPECT_EQ(test.timedout, 0);
    EXPECT_GE(test.calledAt - start, 40u);
    EXPECT_LT(test.calledAt - start, 1000u);

    ape_running = 1;
    APE_destroy(test.ape);
}

// Asked before the loop runs, several times : one call
TEST(Events, WakeupBeforeTheLoop)
{
    struct wakeup_test test = { APE_init(), 0, 0, 0, 0 };

    ape_running = 1;

    APE_loop_add_wakeup_callback(test.ape, wakeup_callback, &test);
    APE_timer_create(test.ape, 5000, wakeup_timeout, &test);

    APE_loop_wakeup(test.ape);
    APE_loop_wakeup(test.ape);
    APE_loop_wakeup(test.ape);

    APE_loop_run(test.ape);

    EXPECT_EQ(test.called, 1);
    EXPECT_EQ(test.timedout, 0);

    ape_running = 1;
    APE_destroy(test.ape);
}

// Asked by the callback itself : called again
TEST(Events, WakeupFromTheCallback)
{
    struct wakeup_test test = { APE_init(), 0, 0, 2, 0 };

    ape_running = 1;

    APE_loop_add_wakeup_callback(test.ape, wakeup_callback, &test);
    APE_timer_create(test.ape, 5000, wakeup_timeout, &test);

    APE_loop_wakeup(test.ape);
    APE_loop_run(test.ape);

    EXPECT_EQ(test.called, 3);
    EXPECT_EQ(test.timedout, 0);

    ape_running = 1;
    APE_destroy(test.ape);
}
// }}}

struct wakeup_many {
    ape_global *ape;
    int first;
    int second;
};

static void wakeup_first(ape_global *ape, void *arg);

static void wakeup_second(ape_global *ape, void *arg)
{
    struct wakeup_many *test = (struct wakeup_many *)arg;

    test->second++;

    if (test->second == 1) {
        // The first one is not called anymore
        APE_loop_remove_wakeup_callback(ape, wakeup_first, test);
        APE_loop_wakeup(ape);
    } else {
        APE_loop_stop();
    }
}

static void wakeup_first(ape_global *ape, void *arg)
{
    ((struct wakeup_many *)arg)->first++;
}

// Several callbacks : all are called, until they are removed
TEST(Events, WakeupCallbacks)
{
    struct wakeup_many test = { APE_init(), 0, 0 };
    struct wakeup_test timeout = { test.ape, 0, 0, 0, 0 };

    ape_running = 1;

    EXPECT_EQ(APE_loop_add_wakeup_callback(test.ape, wakeup_first, &test), 1);
    EXPECT_EQ(APE_loop_add_wakeup_callback(test.ape, wakeup_second, &test), 1);
    APE_timer_create(test.ape, 5000, wakeup_timeout, &timeout);

    APE_loop_wakeup(test.ape);
    APE_loop_run(test.ape);

    EXPECT_EQ(test.first, 1);
    EXPECT_EQ(test.second, 2);
    EXPECT_EQ(timeout.timedout, 0);

    // No more room after APE_WAKEUP_CALLBACKS_MAX
    int added = 0;

    for (int i = 0; i < APE_WAKEUP_CALLBACKS_MAX + 2; i++) {
        added += APE_loop_add_wakeup_callback(test.ape, wakeup_first, &added);
    }

    EXPECT_EQ(added, APE_WAKEUP_CALLBACKS_MAX - 1);

    ape_running = 1;
    APE_destroy(test.ape);
}
