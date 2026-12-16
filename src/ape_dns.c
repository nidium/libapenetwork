/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ares.h"
#include <netdb.h>
#include <unistd.h>
#include <arpa/inet.h>

#include <stdlib.h>
#include <string.h>
#include "ape_common.h"
#include "ape_dns.h"
#include "ape_events.h"

#include <stdio.h>

#include <fcntl.h>
#include <sys/stat.h>

/*
    c-ares closes its sockets itself, and tells us about it with
    ares_socket_cb(read = 0, write = 0)
*/
static void ares_io(int fd, int ev, void *data, ape_global *ape)
{
    ares_fd_events_t event;

    event.fd     = fd;
    event.events = (ev & EVENT_READ ? ARES_FD_EVENT_READ : 0)
                   | (ev & EVENT_WRITE ? ARES_FD_EVENT_WRITE : 0);

    ares_process_fds(ape->dns.channel, &event, 1, ARES_PROCESS_FLAG_NONE);
}

static void ares_socket_cb(void *data, ares_socket_t s, int read, int write)
{
    ape_global *ape = data;
    struct _ares_sockets *slot = NULL;
    size_t i;

    int listenfor = (read ? EVENT_READ : 0) | (write ? EVENT_WRITE : 0);

    for (i = 0; i < ape->dns.sockets.size; i++) {
        struct _ares_sockets *cur = &ape->dns.sockets.list[i];

        if (cur->s.fd == s) {
            /* Modify or delete the object (+ return) */
            if (!listenfor) {
                events_del(s, ape);
                cur->s.fd = 0;
                ape->dns.sockets.used--;
            } else {
                events_mod((ape_event_descriptor *)cur, listenfor | EVENT_LEVEL,
                           ape);
            }
            return;
        } else if (slot == NULL && cur->s.fd == 0) {
            slot = cur;
        }
    }

    if (!listenfor) {
        return;
    }

    if (slot == NULL) {
        /*
            The slots can't move : the event loop keeps their address.
            c-ares uses one or two sockets per name server.
        */
        APE_ERROR("libapenetwork", "[DNS] Too many sockets (%d)\n",
                  (int)ape->dns.sockets.size);
        return;
    }

    slot->s.fd   = s;
    slot->s.type = APE_EVENT_DELEGATE;
    slot->on_io  = ares_io;
    slot->data   = NULL;
    ape->dns.sockets.used++;

    events_add((ape_event_descriptor *)slot, listenfor | EVENT_LEVEL, ape);
}

/*
    Timeouts and retries : c-ares has to be called even when nothing happens
    on its sockets. This timer runs as long as there are pending queries.
*/
static int ares_timer_cleared(void *arg)
{
    ape_global *ape = arg;

    ape->dns.timer = NULL;

    return 0;
}

static int ares_timer(void *arg)
{
    ape_global *ape = arg;
    struct timeval tv, *ptv;

    ares_process_fds(ape->dns.channel, NULL, 0, ARES_PROCESS_FLAG_NONE);

    if (ares_queue_active_queries(ape->dns.channel) == 0) {
        /* Returning 0 destroys the timer, see ares_timer_cleared() */
        return 0;
    }

    ptv = ares_timeout(ape->dns.channel, NULL, &tv);
    if (ptv == NULL) {
        return 250;
    }

    return ape_max(10, ape_min(1000, (int)(ptv->tv_sec * 1000
                                           + ptv->tv_usec / 1000 + 1)));
}

static void ares_timer_start(ape_global *ape)
{
    ape_timer_t *timer;

    if (ape->dns.timer != NULL
        || ares_queue_active_queries(ape->dns.channel) == 0) {
        return;
    }

    if ((timer = APE_timer_create(ape, 50, ares_timer, ape)) == NULL) {
        return;
    }

    APE_timer_setclearfunc(timer, ares_timer_cleared);
    ape->dns.timer = timer;
}

/*
    c-ares reads the name servers of the system when the channel is created.
    It only follows them with its own event thread, which our event loop
    replaces : a process started before the network was up, or still running
    when the network changes, kept servers that don't answer. They are read
    again when the file that names them has changed.
*/
#define APE_DNS_CONFIG "/etc/resolv.conf"

static int ares_config_changed(ape_global *ape)
{
    struct stat st;
    int64_t inode = 0, size = 0, seconds = 0, nanoseconds = 0;

    /* A file that isn't there is a state like another */
    if (stat(APE_DNS_CONFIG, &st) == 0) {
        inode   = (int64_t)st.st_ino;
        size    = (int64_t)st.st_size;
        seconds = (int64_t)st.st_mtime;
#ifdef __APPLE__
        nanoseconds = (int64_t)st.st_mtimespec.tv_nsec;
#else
        nanoseconds = (int64_t)st.st_mtim.tv_nsec;
#endif
    }

    if (ape->dns.config.inode == inode && ape->dns.config.size == size
        && ape->dns.config.seconds == seconds
        && ape->dns.config.nanoseconds == nanoseconds) {
        return 0;
    }

    ape->dns.config.inode       = inode;
    ape->dns.config.size        = size;
    ape->dns.config.seconds     = seconds;
    ape->dns.config.nanoseconds = nanoseconds;

    return 1;
}

/*
    ares_reinit() reads the configuration on a thread of its own, and would
    tell us about the sockets from there. Another channel reads it here, and
    its servers are given to ours : c-ares sends the pending queries of the
    servers that are gone to the new ones.
*/
static void ares_servers_reload(ape_global *ape)
{
    ares_channel_t *fresh;
    char *servers;

    if (ares_init_options(&fresh, NULL, 0) != ARES_SUCCESS) {
        return;
    }

    if ((servers = ares_get_servers_csv(fresh)) != NULL) {
        ares_set_servers_ports_csv(ape->dns.channel, servers);
        ares_free_string(servers);
    }

    ares_destroy(fresh);
}

int ape_dns_init(ape_global *ape)
{
    struct ares_options opt;
    int ret;

    if (ares_library_init(ARES_LIB_INIT_ALL) != 0) {
        return -1;
    }

    memset(&opt, 0, sizeof(opt));

    ape->dns.sockets.list = calloc(32, sizeof(struct _ares_sockets));
    ape->dns.sockets.size = 32;
    ape->dns.sockets.used = 0;
    ape->dns.timer        = NULL;

    opt.sock_state_cb      = ares_socket_cb;
    opt.sock_state_cb_data = ape;

    /* At the moment we only use one dns channel */
    if ((ret = ares_init_options(&ape->dns.channel, &opt,
                                 ARES_OPT_SOCK_STATE_CB))
        != ARES_SUCCESS) {

        return -1;
    }

    memset(&ape->dns.config, 0, sizeof(ape->dns.config));
    ares_config_changed(ape);

    return 0;
}

static int params_free(void *arg)
{
    free(arg);
    return 0;
}

static void ares_getaddrinfo_cb(void *arg, int status, int timeouts,
                                struct ares_addrinfo *res)
{
    struct _ape_dns_cb_argv *params = arg;
    struct ares_addrinfo_node *node;
    char ret[46];
    ape_global *ape = params->ape;

    params->done = 1;

    if (params->invalidate) {
        if (res) {
            ares_freeaddrinfo(res);
        }
        free(params);
        return;
    }

    /* only return the first address */
    for (node = (status == ARES_SUCCESS && res ? res->nodes : NULL);
         node != NULL && node->ai_family != AF_INET; node = node->ai_next) {
    }

    if (node != NULL
        && inet_ntop(AF_INET, &((struct sockaddr_in *)node->ai_addr)->sin_addr,
                     ret, sizeof(ret))
               != NULL) {
        params->callback(ret, params->arg, ARES_SUCCESS);
    } else {
        params->callback(NULL, params->arg,
                         status == ARES_SUCCESS ? ARES_ENOTFOUND : status);
    }

    if (res) {
        ares_freeaddrinfo(res);
    }

    timer_dispatch_async(params_free, params);
}

ape_dns_state *ape_gethostbyname(const char *host,
                                 ape_gethostbyname_callback callback, void *arg,
                                 ape_global *ape)
{
    struct in_addr addr4;

    if (inet_pton(AF_INET, host, &addr4) == 1) {
        callback(host, arg, ARES_SUCCESS);

        return NULL;
    } else {
        struct _ape_dns_cb_argv *cb = malloc(sizeof(*cb));
        struct ares_addrinfo_hints hints;

        /* The sockets only handle IPv4 */
        memset(&hints, 0, sizeof(hints));
        hints.ai_family   = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags    = ARES_AI_NOSORT;

        cb->ape        = ape;
        cb->callback   = callback;
        cb->origin     = host;
        cb->arg        = arg;
        cb->invalidate = 0;
        cb->done       = 0;

        if (ares_config_changed(ape)) {
            ares_servers_reload(ape);
        }

        ares_getaddrinfo(ape->dns.channel, host, NULL, &hints,
                         ares_getaddrinfo_cb, cb);

        ares_timer_start(ape);

        if (cb->done) {
            return NULL;
        }

        return cb;
    }
}

void ape_dns_invalidate(ape_dns_state *state)
{
    if (state != NULL) {
        state->invalidate = 1;
    }
}

