/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_netlib.h>
#include <ape_events_loop.h>

static int counter;

static int shutdown_loop_on_timer(void *param)
{
    int *val;

    val = (int *)param;
    if (*val == 200) {
        counter--;
    }
    if (*val == 100) {
        counter--;
    }
    if (counter == 0) {
        ape_running = 0;
    }
    return 0;
}

static int shutdown_loop_on_timeout(void *param)
{
    int *val;

    val = (int *)param;
    if (*val == 199) {
        counter--;
    }
    if (counter == 0) {
        APE_loop_stop();
    }
    return 10;
}


TEST(TimersNg, Timer)
{
    ape_global *g_ape;
    ape_timer_t *timer1, *timer2, *dummy;
    int val1, val2, *dv;

    val1 = 20;
    val2 = 10;

    g_ape = APE_init();

    // see if we can find some none exisiting id
    dummy = APE_timer_getbyid(g_ape, 1);
    EXPECT_TRUE(dummy == NULL);

    // see if we can find some none exisiting id, 0 is the first right?
    dummy = APE_timer_getbyid(g_ape, 0);
    EXPECT_TRUE(dummy == NULL);

    // let's add a timer
    timer1
        = APE_timer_create(g_ape, val1, shutdown_loop_on_timer, (void *)&val1);
    EXPECT_EQ(APE_timer_getid(timer1), 1);
    dummy = APE_timer_getbyid(g_ape, 1);
    dv = (int *)APE_timer_getarg(dummy);
    EXPECT_EQ(*dv, val1);

    // let's add a another timer
    timer2
        = APE_timer_create(g_ape, val2, shutdown_loop_on_timer, (void *)&val2);
    EXPECT_EQ(APE_timer_getid(timer2), 2);
    dummy = APE_timer_getbyid(g_ape, 2);
    dv = (int *)APE_timer_getarg(dummy);
    EXPECT_EQ(*dv, val2);

    // can we still find the correct one?
    dummy = APE_timer_getbyid(g_ape, 2);
    EXPECT_EQ(dummy, timer2);

    // let's delete a timer
    APE_timer_destroy(g_ape, dummy);
    dummy = APE_timer_getbyid(g_ape, 2);
    EXPECT_TRUE(dummy == NULL);

    // let's add it again
    timer2
        = APE_timer_create(g_ape, val2, shutdown_loop_on_timer, (void *)&val2);
    EXPECT_EQ(APE_timer_getid(timer2), 3);

    ape_running = g_ape->is_running = 0;
    APE_loop_run(g_ape);

    // all timers should be clear
    dummy = APE_timer_getbyid(g_ape, 2);
    EXPECT_TRUE(dummy == NULL);

    // Add one and clear it
    timer2
        = APE_timer_create(g_ape, val2, shutdown_loop_on_timer, (void *)&val2);
    EXPECT_EQ(APE_timer_getid(timer2), 4);
    timer1
        = APE_timer_create(g_ape, val2, shutdown_loop_on_timer, (void *)&val2);
    EXPECT_EQ(APE_timer_getid(timer1), 5);
    APE_timer_clearbyid(g_ape, APE_timer_getid(timer2), 4);

    dummy = APE_timer_getbyid(g_ape, 5);
    EXPECT_TRUE(dummy == timer1);

    APE_destroy(g_ape);
}

TEST(TimersNg, Interval)
{
    ape_global *g_ape;
    ape_timer_t *interval, *dummy;
    int val;

    val   = 199;
    g_ape = APE_init();

    // let's add a timeout
    interval = APE_timer_create(g_ape, 1, shutdown_loop_on_timeout, &val);
    EXPECT_EQ(APE_timer_getid(interval), 1);

    counter     = 200;
    ape_running = 1;
    APE_loop_run(g_ape);

    // all timers should be clear
    dummy = APE_timer_getbyid(g_ape, 2);
    EXPECT_TRUE(dummy == NULL);

    APE_destroy(g_ape);
}


#include <vector>
#include <chrono>
#include <thread>

static uint64_t test_now_ns()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

static int stop_loop(void *param)
{
    APE_loop_stop();

    return 0;
}

struct order_timer {
    std::vector<const order_timer *> *order;
    int ms;
    /* When it was created */
    std::chrono::steady_clock::time_point before, after;
};

static int order_cb(void *param)
{
    struct order_timer *t = (struct order_timer *)param;

    t->order->push_back(t);

    return 0;
}

// The timers are executed by schedule, whatever the order they were created in
TEST(TimersNg, Order)
{
    ape_global *g_ape = APE_init();
    std::vector<const order_timer *> order;
    std::vector<order_timer> timers(300);

    srand(42);

    for (auto &t : timers) {
        t.order = &order;
        t.ms    = 1 + rand() % 40;

        t.before = std::chrono::steady_clock::now();
        APE_timer_create(g_ape, t.ms, order_cb, &t);
        t.after = std::chrono::steady_clock::now();
    }

    APE_timer_create(g_ape, 80, stop_loop, NULL);

    ape_running = 1;
    APE_loop_run(g_ape);

    EXPECT_EQ(order.size(), timers.size());

    /*
        Each was made at some time between |before| and |after|. Two of them are
        in the wrong order only if it's true whatever these times were : the
        machine can stop for a while between two (it did on the CI).
    */
    for (size_t i = 1; i < order.size(); i++) {
        const order_timer *a = order[i - 1], *b = order[i];

        EXPECT_LE(a->before + std::chrono::milliseconds(a->ms),
                  b->after + std::chrono::milliseconds(b->ms))
            << "at " << i;
    }

    APE_destroy(g_ape);
}

struct churn_state {
    ape_global *ape;
    std::vector<uint64_t> ids;
    int fired;
    int cleared;
    int clearfunc;
};

static int churn_cleared(void *param)
{
    ((struct churn_state *)param)->clearfunc++;

    return 0;
}

static int churn_cb(void *param)
{
    struct churn_state *st = (struct churn_state *)param;

    st->fired++;

    // Clear a random timer (maybe this one, maybe one already gone)
    if (!st->ids.empty()) {
        size_t idx = rand() % st->ids.size();

        if (APE_timer_getbyid(st->ape, st->ids[idx]) != NULL) {
            st->cleared++;
        }

        APE_timer_clearbyid(st->ape, st->ids[idx], 1);
        st->ids.erase(st->ids.begin() + idx);
    }

    // And create one from the callback, sometimes
    if (rand() % 3 == 0) {
        ape_timer_t *timer
            = APE_timer_create(st->ape, rand() % 10, churn_cb, st);

        APE_timer_setclearfunc(timer, churn_cleared);
        st->ids.push_back(APE_timer_getid(timer));
    }

    return rand() % 4 == 0 ? 0 : 1 + rand() % 5;
}

// Timers created, cleared and destroyed from callbacks : nothing is lost or freed twice
TEST(TimersNg, Churn)
{
    struct churn_state st;
    int created = 0;

    st.ape     = APE_init();
    st.fired   = 0;
    st.cleared = 0;
    st.clearfunc = 0;

    srand(1234);

    for (int i = 0; i < 500; i++) {
        ape_timer_t *timer
            = APE_timer_create(st.ape, rand() % 30, churn_cb, &st);

        APE_timer_setclearfunc(timer, churn_cleared);
        st.ids.push_back(APE_timer_getid(timer));
        created++;
    }

    APE_timer_create(st.ape, 60, stop_loop, NULL);

    ape_running = 1;
    APE_loop_run(st.ape);

    EXPECT_GT(st.fired, 500);
    EXPECT_GT(st.cleared, 0);

    uint64_t last = st.ape->timersng.last_identifier;

    APE_destroy(st.ape);

    // One clear function call per timer created (all but the one stopping the loop)
    EXPECT_EQ((uint64_t)st.clearfunc, last - 1);
}

struct inpass_state {
    ape_global *ape;
    int outer;
    int inner;
    int inner_when_outer_returned;
};

static int inpass_inner(void *param)
{
    ((struct inpass_state *)param)->inner++;

    return 0;
}

static int inpass_outer(void *param)
{
    struct inpass_state *st = (struct inpass_state *)param;

    st->outer++;

    // Already due, but must wait for the next ape_timers_process()
    APE_timer_create(st->ape, 0, inpass_inner, st);

    return 0;
}

TEST(TimersNg, CreatedDuringProcess)
{
    struct inpass_state st = { APE_init(), 0, 0, 0 };

    APE_timer_create(st.ape, 0, inpass_outer, &st);

    ape_timers_process(st.ape);

    EXPECT_EQ(st.outer, 1);
    EXPECT_EQ(st.inner, 0);

    ape_timers_process(st.ape);

    EXPECT_EQ(st.inner, 1);
    EXPECT_EQ(st.ape->timersng.heap_len, 0u);
    EXPECT_TRUE(st.ape->timersng.pending == NULL);

    APE_destroy(st.ape);
}

struct self_state {
    ape_global *ape;
    ape_timer_t *timer;
    int count;
    int cleared;
    int mode;
};

static int self_cleared(void *param)
{
    ((struct self_state *)param)->cleared++;

    return 0;
}

static int self_cb(void *param)
{
    struct self_state *st = (struct self_state *)param;

    st->count++;

    if (st->mode == 0) {
        APE_timer_clearbyid(st->ape, APE_timer_getid(st->timer), 1);
    } else {
        APE_timer_destroy(st->ape, st->timer);
    }

    // Still asks to be called again
    return 1;
}

// A timer clearing or destroying itself from its callback
TEST(TimersNg, ClearItself)
{
    for (int mode = 0; mode < 2; mode++) {
        struct self_state st = { APE_init(), NULL, 0, 0, mode };

        st.timer = APE_timer_create(st.ape, 1, self_cb, &st);
        APE_timer_setclearfunc(st.timer, self_cleared);

        APE_timer_create(st.ape, 20, stop_loop, NULL);

        ape_running = 1;
        APE_loop_run(st.ape);

        EXPECT_EQ(st.count, 1);
        EXPECT_EQ(st.cleared, 1);

        APE_destroy(st.ape);
    }
}

struct interval_state {
    uint64_t start;
    std::vector<uint64_t> times;
};

static int interval_cb(void *param)
{
    struct interval_state *st = (struct interval_state *)param;

    st->times.push_back(test_now_ns() - st->start);

    // Some work : the next call must not be delayed by it (not a sleep : the ones of
    // Windows are rounded to 15.6ms)
    for (uint64_t start = test_now_ns(); test_now_ns() - start < 1500000;) {
    }

    if (st->times.size() == 20) {
        APE_loop_stop();
        return 0;
    }

    return 5;
}

// An interval doesn't drift, and a timer is on time to a fraction of a millisecond
TEST(TimersNg, IntervalWithoutDrift)
{
    ape_global *g_ape = APE_init();
    struct interval_state st;

    st.start = test_now_ns();

    APE_timer_create(g_ape, 5, interval_cb, &st);
    // Only if the interval stopped being called
    APE_timer_create(g_ape, 2000, stop_loop, NULL);

    ape_running = 1;
    APE_loop_run(g_ape);

    /*
        EXPECT, not ASSERT : the loop is destroyed whatever failed. A thread has
        one loop, and the next test got none (a crash in Socket.Simple on the
        runner of the CI, 2026-12-20)
    */
    EXPECT_EQ(st.times.size(), 20u);

    /*
        20 calls of 1.5ms every 5ms : the last one 100ms after the start. It was
        130ms when the interval was counted from the call (some margin for a busy
        machine). Not on the runners of the CI, virtual machines whose timers can
        be several milliseconds late : a call more than an interval late skips
        the ones it missed, by design (19 calls in 130ms on GitHub's macOS)
    */
    if (!st.times.empty() && !getenv("CI")) {
        double last = st.times.back() / 1000000.;

        EXPECT_GT(last, 99.5);
        EXPECT_LT(last, 115.);
    }

    APE_destroy(g_ape);
}

static int never_called(void *param)
{
    return 0;
}

static int count_deleted(void *param)
{
    (*static_cast<int *>(param))++;

    return 0;
}

/* The ones that aren't protected all go, whatever the order they are in */
TEST(TimersNg, DestroyUnprotected)
{
    unsigned int seed = 1;

    for (int round = 0; round < 500; round++) {
        ape_global *g_ape = APE_init();
        int deleted = 0, unprotected = 0, kept = 0;
        const int count = 2 + round % 40;

        for (int i = 0; i < count; i++) {
            seed = seed * 1103515245 + 12345;

            ape_timer_t *timer = APE_timer_create(g_ape, 1000 + (seed >> 16) % 5000, never_called, &deleted);

            APE_timer_setclearfunc(timer, count_deleted);

            if ((seed >> 8) % 3) {
                APE_timer_unprotect(timer);
                unprotected++;
            } else {
                kept++;
            }
        }

        const size_t before = g_ape->timersng.heap_len;

        APE_timers_destroy_unprotected(g_ape);

        EXPECT_EQ(deleted, unprotected);
        EXPECT_EQ(g_ape->timersng.heap_len, before - unprotected);

        APE_timers_destroy_all(g_ape);
        EXPECT_EQ(deleted, unprotected + kept);

        APE_destroy(g_ape);
    }
}
