/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_netlib.h"
#include "ape_common.h"
#include "ape_dns.h"
#include "ape_ssl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <ares.h>

#ifndef _WIN32
#include <unistd.h>
#endif

int ape_running = 1;

/* The instance of the current thread */
static _Thread_local ape_global *g_APEThreadContext = NULL;

ape_global *APE_init()
{
    ape_global *ape;
    struct _fdevent *fdev;

#ifdef _WIN32
    ape_winsock_init();
#else
    signal(SIGPIPE, SIG_IGN);
#endif

    if ((ape = malloc(sizeof(*ape))) == NULL) return NULL;
    fdev          = &ape->events;
    fdev->handler = EVENT_UNKNOWN;
#ifdef USE_EPOLL_HANDLER
    fdev->handler = EVENT_EPOLL;
#endif
#ifdef USE_KQUEUE_HANDLER
    fdev->handler = EVENT_KQUEUE;
#endif
#ifdef USE_WEPOLL_HANDLER
    fdev->handler = EVENT_WEPOLL;
#endif

    ape->is_running = 1;

    ape->timersng.run_in_low_resolution = 0;
    ape->timersng.heap                  = NULL;
    ape->timersng.heap_len              = 0;
    ape->timersng.heap_size             = 0;
    ape->timersng.pending               = NULL;
    ape->timersng.processing            = 0;
    ape->timersng.head_async            = NULL;
    ape->timersng.last_identifier       = 0;

    ape->ctx          = NULL;
    ape->kill_handler = NULL;

    memset(&ape->wakeup, 0, sizeof(ape->wakeup));

    ape_dns_init(ape);

    ape_ssl_library_init();
    if ((ape->ssl_global_ctx = ape_ssl_init_global_client_ctx()) == NULL) {
        printf("[Error] SSL: failed to init global CTX\n");
    }

    events_init(ape);

    ape->failed_write_count    = 0;
    ape->total_memory_buffered = 0;

#ifdef _WIN32
    /* ape_random_bytes() */
    ape->urandom_fd = -1;
#else
    ape->urandom_fd = open("/dev/urandom", O_RDONLY);

    if (ape->urandom_fd == -1) {
        printf("Can not open /dev/urandom\n");
        return NULL;
    }
#endif
    memset(&ape->logger, 0, sizeof(ape->logger));

    /* Store ape in a Thread local storage */
    if (g_APEThreadContext != NULL) {
        printf("[Error] An instance of APE already exists in the current thread\n");
        return NULL;
    }

    g_APEThreadContext = ape;

    return ape;
}

ape_global *APE_get()
{
    return g_APEThreadContext;
}

void APE_destroy(ape_global *ape)
{
    //  destroying dns
    struct _ares_sockets *as;
    size_t i;

    ares_cancel(ape->dns.channel);
    as = ape->dns.sockets.list;

    for (i = 0; i < ape->dns.sockets.size; i++) {
        events_del(as->s.fd, ape);
        as++;
    }

    free(ape->dns.sockets.list);
    ape->dns.sockets.size = 0;
    ape->dns.sockets.used = 0;
    ares_destroy(ape->dns.channel);
    ares_library_cleanup();

    //  destroying events
    events_destroy(&ape->events);
    // destroying timers
    APE_timers_destroy_all(ape);

    if (ape->ssl_global_ctx) {
        ape_ssl_shutdown(ape->ssl_global_ctx);
        ape_ssl_destroy(ape->ssl_global_ctx);
    }
    ape_ssl_library_destroy();

#ifndef _WIN32
    close(ape->urandom_fd);
#endif
    if (ape->logger.cleanup) {
        ape->logger.cleanup(ape->logger.ctx, ape->logger.cb_args);
    }
    //  destroying rest
    free(ape);

    g_APEThreadContext = NULL;
}

