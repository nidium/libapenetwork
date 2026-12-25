/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_timers_next.h"
#include "ape_common.h"
#include <stdlib.h>
#include <stdio.h>

static void process_async(ape_timers *timers);
static void del_async_all(ape_timers *timers);
static void ape_timer_destroy(ape_timers *timers, ape_timer_t *timer);

/*
    A timer is either in the heap (waiting for its schedule) or in the
    |pending| list : being executed, executed or created during the current
    ape_timers_process(), or cleared. The list goes back to the heap (or is
    destroyed) at the end of each ape_timers_process().
*/
#define TIMER_NOT_IN_HEAP ((size_t)-1)

struct _ape_timer_t {
    uint64_t identifier;
    int flags;
    /* Its callback is running */
    int executing;
    uint64_t ticks_needs;
    uint64_t schedule;
    /* Time of the last ape_timers_process() that executed it */
    uint64_t last_process;
    int nexec;
    APE_timer_callback_t callback;
    APE_timer_callback_t clearfunc;
    void *arg;

    struct {
        unsigned int nexec;
        unsigned int max;
        unsigned int min;
        unsigned int totaltime;
    } stats;

    /* Position in the heap, or TIMER_NOT_IN_HEAP */
    size_t heap_index;

    /* Pending list */
    struct _ape_timer_t *next;
    struct _ape_timer_t *prev;
};

struct _ape_timer_async_t {
    APE_timer_callback_t callback;
    APE_timer_callback_t clearfunc;

    void *arg;
    struct _ape_timer_async_t *next;
};

#if defined(__APPLE__)
#include <time.h>

static __inline uint64_t monotonic_time_ns()
{
    /*
        mach_absolute_time() converted to nanoseconds. Its unit isn't always
        the nanosecond : it's ~41.67ns on Apple Silicon.
    */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}
#elif defined(_WIN32)

static __inline uint64_t monotonic_time_ns()
{
    static LARGE_INTEGER frequency;
    LARGE_INTEGER counter;

    if (frequency.QuadPart == 0) {
        QueryPerformanceFrequency(&frequency);
    }
    QueryPerformanceCounter(&counter);

    /* In two parts : counter * 1e9 overflows after a few days */
    return (uint64_t)(counter.QuadPart / frequency.QuadPart) * 1000000000
           + (uint64_t)(counter.QuadPart % frequency.QuadPart) * 1000000000
                 / frequency.QuadPart;
}
#else
#include <time.h>

static __inline uint64_t monotonic_time_ns()
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);

    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
#endif

/*
    Binary heap : the first timer is the next one to execute, the one with
    the oldest schedule, then the first created.
*/
static __inline int timer_before(const ape_timer_t *a, const ape_timer_t *b)
{
    return a->schedule < b->schedule
           || (a->schedule == b->schedule && a->identifier < b->identifier);
}

static __inline void heap_set(ape_timers *timers, size_t i, ape_timer_t *timer)
{
    timers->heap[i]   = timer;
    timer->heap_index = i;
}

static void heap_sift_up(ape_timers *timers, size_t i)
{
    ape_timer_t *timer = timers->heap[i];

    while (i > 0) {
        size_t parent = (i - 1) / 2;

        if (!timer_before(timer, timers->heap[parent])) {
            break;
        }

        heap_set(timers, i, timers->heap[parent]);
        i = parent;
    }

    heap_set(timers, i, timer);
}

static void heap_sift_down(ape_timers *timers, size_t i)
{
    ape_timer_t *timer = timers->heap[i];

    for (;;) {
        size_t child = i * 2 + 1;

        if (child >= timers->heap_len) {
            break;
        }

        if (child + 1 < timers->heap_len
            && timer_before(timers->heap[child + 1], timers->heap[child])) {
            child++;
        }

        if (!timer_before(timers->heap[child], timer)) {
            break;
        }

        heap_set(timers, i, timers->heap[child]);
        i = child;
    }

    heap_set(timers, i, timer);
}

static void heap_push(ape_timers *timers, ape_timer_t *timer)
{
    if (timers->heap_len == timers->heap_size) {
        timers->heap_size = timers->heap_size ? timers->heap_size * 2 : 64;
        timers->heap      = (ape_timer_t **)realloc(
            timers->heap, sizeof(ape_timer_t *) * timers->heap_size);
    }

    timers->heap[timers->heap_len] = timer;
    timer->heap_index              = timers->heap_len;
    timers->heap_len++;

    heap_sift_up(timers, timer->heap_index);
}

static void heap_remove(ape_timers *timers, ape_timer_t *timer)
{
    size_t i = timer->heap_index;
    ape_timer_t *last;

    timer->heap_index = TIMER_NOT_IN_HEAP;
    timers->heap_len--;

    if (i == timers->heap_len) {
        return;
    }

    last = timers->heap[timers->heap_len];
    heap_set(timers, i, last);

    if (i > 0 && timer_before(last, timers->heap[(i - 1) / 2])) {
        heap_sift_up(timers, i);
    } else {
        heap_sift_down(timers, i);
    }
}

static void pending_add(ape_timers *timers, ape_timer_t *timer)
{
    timer->prev = NULL;
    timer->next = timers->pending;

    if (timers->pending != NULL) {
        timers->pending->prev = timer;
    }

    timers->pending = timer;
}

static void pending_remove(ape_timers *timers, ape_timer_t *timer)
{
    if (timer->prev == NULL) {
        timers->pending = timer->next;
    } else {
        timer->prev->next = timer->next;
    }
    if (timer->next != NULL) {
        timer->next->prev = timer->prev;
    }

    timer->next = timer->prev = NULL;
}

/* Take the timer out of the heap, until the end of ape_timers_process() */
static void timer_set_pending(ape_timers *timers, ape_timer_t *timer)
{
    if (timer->heap_index != TIMER_NOT_IN_HEAP) {
        heap_remove(timers, timer);
        pending_add(timers, timer);
    }
}

/*
    Give the pending timers back to the heap, and destroy the cleared ones.
    The ones being executed (by a caller, when this is reentered) stay.
*/
static void pending_flush(ape_timers *timers)
{
    ape_timer_t *cur = timers->pending, *next;

    for (; cur != NULL; cur = next) {
        next = cur->next;

        if (cur->executing) {
            continue;
        }

        if (cur->flags & APE_TIMER_IS_CLEARED) {
            /* The clear function could destroy the next one */
            ape_timer_destroy(timers, cur);
            next = timers->pending;
            continue;
        }

        pending_remove(timers, cur);
        heap_push(timers, cur);
    }
}

int64_t ape_timers_process_ns(ape_global *ape_ctx)
{
    ape_timers *timers = &ape_ctx->timersng;

    ape_timer_t *cur;
    uint64_t now, last_id;

    process_async(timers);

    now     = monotonic_time_ns();
    last_id = timers->last_identifier;

    /*
        The timers created from now on wait in the pending list : each timer
        is executed at most once, and the new ones are for the next call.
        TODO: paused timer
    */
    timers->processing++;

    while (timers->heap_len > 0) {
        uint64_t start, end;
        int ret;
        unsigned int duration;

        cur = timers->heap[0];

        if (now + 150000 < cur->schedule) {
            break;
        }

        /* Only when this is reentered from a callback */
        if (cur->last_process == now || cur->identifier > last_id) {
            break;
        }

        timer_set_pending(timers, cur);

        start = monotonic_time_ns();

        cur->last_process = now;
        cur->executing    = 1;

        ret = cur->callback(cur->arg);

        cur->executing = 0;

        //APE_DEBUG(libapenetwork", "[Timers] Timer returned %lld\n", ret);

        if (ret == 0 || (cur->flags & APE_TIMER_IS_CLEARED)) {
            ape_timer_destroy(timers, cur);
            continue;
        }

        end = monotonic_time_ns();

        if (ret != -1 && (uint64_t)ret * 1000000 != cur->ticks_needs) {
            /* A new delay, from the time it was called */
            cur->ticks_needs = (uint64_t)ret * 1000000;
            cur->schedule    = start + cur->ticks_needs;
        } else {
            /*
                Same interval : from the time it should have been called, so
                the delays of the loop don't add up (a late call is followed
                by a shorter wait). When more than one interval late, the
                missed calls are skipped.
            */
            cur->schedule += cur->ticks_needs;

            if (cur->schedule + cur->ticks_needs <= end) {
                cur->schedule = start + cur->ticks_needs;
            }
        }

        duration = end - start;

        if (cur->stats.max < duration / 1000000) {
            cur->stats.max = duration / 1000000;
        }
        if (cur->stats.min == 0 || duration / 1000000 < cur->stats.min) {
            cur->stats.min = duration / 1000000;
        }
        cur->stats.nexec++;
        cur->stats.totaltime += duration / 1000000;
    }

    timers->processing--;

    pending_flush(timers);

    process_async(timers);

    /* The asyncs could have cleared timers */
    if (timers->pending != NULL) {
        pending_flush(timers);
    }

    if (timers->heap_len == 0) {
        return (int64_t)APE_TIMER_RESOLUTION * 1000000;
    }

    now = monotonic_time_ns();
    cur = timers->heap[0];

    // APE_DEBUG("libapenetwork", "[Timers] Next timer in : %lld\n", cur->schedule - now);

    if (timers->run_in_low_resolution) {
        return ape_max((int64_t)100 * 1000000,
                       (int64_t)(cur->schedule - now));
    }

    /* Already late */
    if (cur->schedule <= now) {
        return 0;
    }

    return (int64_t)(cur->schedule - now);
}

/* In milliseconds, at least 1 */
int ape_timers_process(ape_global *ape_ctx)
{
    int64_t ns = ape_timers_process_ns(ape_ctx);

    return ape_max(1, (int)((ns + 500000) / 1000000));
}

int APE_timer_getflags(ape_timer_t *timer)
{
    return timer->flags;
}

void APE_timer_setflags(ape_timer_t *timer, int flags)
{
    timer->flags = flags;
}

void APE_timer_unprotect(ape_timer_t *timer)
{
    timer->flags &= ~APE_TIMER_IS_PROTECTED;
}

void APE_timer_setclearfunc(ape_timer_t *timer, APE_timer_callback_t cb)
{
    timer->clearfunc = cb;
}

void APE_async_setclearfunc(ape_timer_async_t *async, APE_timer_callback_t cb)
{
    async->clearfunc = cb;
}

static void process_async(ape_timers *timers)
{
    ape_timer_async_t *cur = timers->head_async;

    /*
        Don't put this after the loop in the
        case new async are created within the loop
    */
    timers->head_async = NULL;

    while (cur != NULL) {
        ape_timer_async_t *ctmp = cur->next;

        cur->callback(cur->arg);
        if (cur->clearfunc) {
            cur->clearfunc(cur->arg);
        }

        free(cur);
        cur = ctmp;
    }
}

ape_timer_t *APE_timer_getbyid(ape_global *ape_ctx, uint64_t identifier)
{
    ape_timer_t *cur;
    ape_timers *timers = &ape_ctx->timersng;
    size_t i;

    for (i = 0; i < timers->heap_len; i++) {
        if (timers->heap[i]->identifier == identifier) {
            return timers->heap[i];
        }
    }

    for (cur = timers->pending; cur != NULL; cur = cur->next) {
        if (cur->identifier == identifier) {
            return cur;
        }
    }

    return NULL;
}

void *APE_timer_getarg(ape_timer_t *timer)
{
    return timer->arg;
}

uint64_t APE_timer_getid(ape_timer_t *timer)
{
    return timer->identifier;
}

/*
    The timer isn't executed anymore. It's destroyed (and its clear function
    called) by the next ape_timers_process(), not here : this can be called
    by its own callback.
*/
void APE_timer_clearbyid(ape_global *ape_ctx, uint64_t identifier, int force)
{
    ape_timers *timers = &ape_ctx->timersng;
    ape_timer_t *cur   = APE_timer_getbyid(ape_ctx, identifier);

    if (cur == NULL) {
        return;
    }

    if (!(cur->flags & APE_TIMER_IS_PROTECTED) || force) {
        cur->flags |= APE_TIMER_IS_CLEARED;

        timer_set_pending(timers, cur);
    }
}

static void timers_destroy(ape_timers *timers, int unprotected_only)
{
    ape_timer_t *cur, *next;
    size_t i = 0;

    while (i < timers->heap_len) {
        cur = timers->heap[i];

        if (unprotected_only && (cur->flags & APE_TIMER_IS_PROTECTED)) {
            i++;
            continue;
        }

        /*
            Another timer takes its place in the heap, or the place of one before it, which was seen already :
            from the start again (the timers that stay are few)
        */
        ape_timer_destroy(timers, cur);
        i = 0;
    }

    for (cur = timers->pending; cur != NULL; cur = next) {
        next = cur->next;

        if (unprotected_only && (cur->flags & APE_TIMER_IS_PROTECTED)) {
            continue;
        }

        ape_timer_destroy(timers, cur);
    }

    del_async_all(timers);
}

void APE_timers_destroy_unprotected(ape_global *ape_ctx)
{
    timers_destroy(&ape_ctx->timersng, 1);
}

void APE_timers_destroy_all(ape_global *ape_ctx)
{
    ape_timers *timers = &ape_ctx->timersng;

    timers_destroy(timers, 0);

    if (timers->heap_len == 0) {
        free(timers->heap);

        timers->heap      = NULL;
        timers->heap_size = 0;
    }
}

static void del_async_all(ape_timers *timers)
{
    ape_timer_async_t *async = timers->head_async;

    timers->head_async = NULL;

    while (async != NULL) {
        ape_timer_async_t *tmp = async->next;
        if (async->clearfunc) {
            async->clearfunc(async->arg);
        }
        free(async);

        async = tmp;
    }
}

/*
    A timer can't be freed while its callback runs : it's then cleared, and
    destroyed when the callback returns.
*/
static void ape_timer_destroy(ape_timers *timers, ape_timer_t *timer)
{
    if (timer->executing) {
        timer->flags |= APE_TIMER_IS_CLEARED;
        return;
    }

    if (timer->heap_index != TIMER_NOT_IN_HEAP) {
        heap_remove(timers, timer);
    } else {
        pending_remove(timers, timer);
    }

    if (timer->clearfunc) {
        timer->clearfunc(timer->arg);
    }

    free(timer);
}

void APE_timer_destroy(ape_global *ape_ctx, ape_timer_t *timer)
{
    ape_timers *timers = &ape_ctx->timersng;

    ape_timer_destroy(timers, timer);
}

void ape_timer_stats_print(ape_timer_t *timer)
{
    APE_DEBUG("libapenetwork", "[Timers] %zd\t\t%d\t\t%d\t\t%d\t\t%d\t\t%d\n", timer->identifier,
           timer->stats.nexec, timer->stats.totaltime, timer->stats.max,
           timer->stats.min,
           (timer->stats.nexec == 0
                ? timer->stats.totaltime
                : timer->stats.totaltime / timer->stats.nexec));
}

void ape_timers_stats_print(ape_global *ape_ctx)
{
    ape_timer_t *cur;
    ape_timers *timers = &ape_ctx->timersng;
    size_t i;

    APE_DEBUG("libapenetwork", "[Timers] Id\t\ttimes\texec\t\tmax\t\tmin\t\tavg\n");
    for (i = 0; i < timers->heap_len; i++) {
        ape_timer_stats_print(timers->heap[i]);
    }
    for (cur = timers->pending; cur != NULL; cur = cur->next) {
        ape_timer_stats_print(cur);
    }
}

ape_timer_async_t *APE_async(ape_global *ape_ctx, APE_timer_callback_t cb,
                             void *arg)
{
    ape_timer_async_t *async
        = (ape_timer_async_t *)malloc(sizeof(ape_timer_async_t));
    ape_timers *timers = &ape_ctx->timersng;

    async->callback  = cb;
    async->clearfunc = NULL;
    async->next      = timers->head_async;
    async->arg       = arg;

    timers->head_async = async;

    return async;
}

/* Cancel an async that has not been executed yet */
void APE_async_destroy(ape_global *ape_ctx, ape_timer_async_t *async)
{
    ape_timers *timers      = &ape_ctx->timersng;
    ape_timer_async_t *cur  = timers->head_async;
    ape_timer_async_t *prev = NULL;

    if (async == NULL) {
        return;
    }

    while (cur != NULL) {
        if (cur == async) {
            if (prev == NULL) {
                timers->head_async = cur->next;
            } else {
                prev->next = cur->next;
            }

            if (cur->clearfunc) {
                cur->clearfunc(cur->arg);
            }

            free(cur);
            return;
        }
        prev = cur;
        cur  = cur->next;
    }
}

ape_timer_t *APE_timer_create(ape_global *ape_ctx, int ms,
                              APE_timer_callback_t cb, void *arg)
{
    ape_timers *timers = &ape_ctx->timersng;

    if (cb == NULL || timers == NULL) {
        return NULL;
    }
    ape_timer_t *timer = (ape_timer_t *)malloc(sizeof(ape_timer_t));
    timers->last_identifier++;
    timer->callback    = cb;
    timer->ticks_needs = (uint64_t)ape_max(ms, 0) * 1000000LL;
    timer->schedule    = monotonic_time_ns() + timer->ticks_needs;
    timer->arg         = arg;
    timer->flags       = APE_TIMER_IS_PROTECTED;
    timer->executing   = 0;
    timer->prev        = NULL;
    timer->next        = NULL;
    timer->identifier  = timers->last_identifier;
    timer->clearfunc   = NULL;
    timer->heap_index  = TIMER_NOT_IN_HEAP;

    timer->last_process = 0;

    timer->stats.nexec     = 0;
    timer->stats.totaltime = 0;
    timer->stats.max       = 0;
    timer->stats.min       = 0;

    if (timers->processing) {
        /* Not before the next ape_timers_process() */
        pending_add(timers, timer);
    } else {
        heap_push(timers, timer);
    }

    APE_DEBUG("libapenetwork", "[Timers] Timer added %d %p\n", ms, timer);
    return timer;
}

void APE_timer_setlowresolution(ape_global *ape_ctx, int low)
{
    ape_timers *timers = &ape_ctx->timersng;

    timers->run_in_low_resolution = low;
}

