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
#include <chrono>
#include <thread>

#include <ape_events_loop.h>

static uint64_t wakeup_now_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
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

static void wakeup_thread(struct wakeup_test *test)
{
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    APE_loop_wakeup(test->ape);
}

// A thread interrupts a loop that has nothing to do before a long time
TEST(Events, WakeupFromThread)
{
    struct wakeup_test test = { APE_init(), 0, 0, 0, 0 };
    ape_running = 1;

    EXPECT_TRUE(test.ape->events.wakeup != NULL);

    APE_loop_add_wakeup_callback(test.ape, wakeup_callback, &test);
    APE_timer_create(test.ape, 5000, wakeup_timeout, &test);

    uint64_t start = wakeup_now_ms();

    std::thread thread(wakeup_thread, &test);
    APE_loop_run(test.ape);
    thread.join();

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

static int late_timer(void *arg)
{
    return 0;
}

static void late_turn_end(ape_global *ape, void *arg)
{
    if (*(int *)arg == 0) {
        *(int *)arg = 1;
        APE_timer_create(ape, 10, late_timer, NULL);
    }
}

// A timer made by what ends the turn counts in how long the loop waits next
TEST(Events, TimerOfTheEndOfATurn)
{
    ape_global *ape = APE_init();
    int made        = 0;

    ape->turn.end = late_turn_end;
    ape->turn.arg = &made;

    APE_timer_create(ape, 5000, late_timer, NULL);

    int64_t next = APE_loop_step(ape, 0);

    EXPECT_EQ(made, 1);
    EXPECT_LE(next, 10 * 1000000);

    APE_destroy(ape);
}

#ifndef _WIN32
#include <unistd.h>

// The number the next descriptor would have
static int free_descriptor()
{
    int fd = dup(0);

    close(fd);

    return fd;
}

TEST(Events, DestroyClosesItsDescriptors)
{
    // What is opened once, and kept
    APE_destroy(APE_init());

    int before = free_descriptor();

    for (int i = 0; i < 5; i++) {
        APE_destroy(APE_init());
    }

    EXPECT_EQ(free_descriptor(), before);
}
#endif
