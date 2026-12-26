/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef _WIN32
#include <netdb.h>
#include <unistd.h>
#include <arpa/inet.h>
#endif

#include <stdlib.h>
#include <string.h>
#include "ape_common.h"
#include "ape_dns.h"
#include "ape_events.h"
#include "ape_events_loop.h"

#include <stdio.h>

#include <fcntl.h>
#include <sys/stat.h>

struct _ape_dns_fd
{
    _APE_FD_DELEGATE_TPL
};

#ifdef __APPLE__

/*
    On Apple's systems, names are resolved by the system (mDNSResponder), as
    the other applications do : with the servers it chose for each name (a
    VPN, encrypted DNS, Private Relay, a profile), /etc/hosts and .local. An
    application that sends queries to the server of the network itself is
    using the local network for iOS, which asks the user first.

    One connection to mDNSResponder is shared by the queries. It is a Unix
    socket, in the event loop : its answers are read when it's readable, by
    DNSServiceProcessResult(), which calls the callback of their query.
*/
#include <dns_sd.h>

struct _ape_dns
{
    /* NULL until the first query, and once mDNSResponder went away */
    DNSServiceRef connection;
    struct _ape_dns_fd io;
    ape_dns_state *pending;
};

static void dns_unlink(ape_dns_state *state)
{
    struct _ape_dns *dns = state->ape->dns;

    if (state->prev) {
        state->prev->next = state->next;
    } else if (dns->pending == state) {
        dns->pending = state->next;
    }
    if (state->next) {
        state->next->prev = state->prev;
    }

    state->prev = state->next = NULL;
}

/*
    The connection is gone (mDNSResponder was restarted) : the queries it had
    are ended with an error, the next one makes another connection.
*/
static void dns_connection_close(ape_global *ape, int status, int notify)
{
    struct _ape_dns *dns = ape->dns;
    ape_dns_state *state;

    if (dns->connection == NULL) {
        return;
    }

    events_del(&dns->io.s, ape);
    /* Deallocates the queries that share it too */
    DNSServiceRefDeallocate(dns->connection);
    dns->connection = NULL;

    for (state = dns->pending; state != NULL; state = state->next) {
        state->query = NULL;
    }

    /*
        One at a time, from the list : a callback can cancel another of these
        queries (ape_dns_invalidate(), which frees it), or make a new one,
        which has the new connection.
    */
    for (;;) {
        for (state = dns->pending; state != NULL && state->query != NULL;
             state = state->next) {
        }

        if (state == NULL) {
            break;
        }

        dns_unlink(state);
        state->done = 1;
        if (notify) {
            state->callback(NULL, state->arg, status);
        }
        free(state);
    }
}

static void dns_io(int fd, int ev, void *data, ape_global *ape)
{
    DNSServiceErrorType err;

    if (ape->dns->connection == NULL) {
        return;
    }

    if ((err = DNSServiceProcessResult(ape->dns->connection))
        != kDNSServiceErr_NoError) {
        dns_connection_close(ape, err, 1);
    }
}

static int dns_connection_open(ape_global *ape)
{
    struct _ape_dns *dns = ape->dns;
    int fd;

    if (dns->connection != NULL) {
        return 0;
    }

    if (DNSServiceCreateConnection(&dns->connection)
        != kDNSServiceErr_NoError) {
        dns->connection = NULL;
        return -1;
    }

    if ((fd = DNSServiceRefSockFD(dns->connection)) < 0) {
        DNSServiceRefDeallocate(dns->connection);
        dns->connection = NULL;
        return -1;
    }

    dns->io.s.fd   = fd;
    dns->io.s.type = APE_EVENT_DELEGATE;
    dns->io.on_io  = dns_io;
    dns->io.data   = NULL;

    events_add((ape_event_descriptor *)&dns->io, EVENT_READ | EVENT_LEVEL, ape);

    return 0;
}

static void DNSSD_API dns_answer(DNSServiceRef query,
                                 DNSServiceFlags flags,
                                 uint32_t interface,
                                 DNSServiceErrorType err,
                                 const char *name,
                                 const struct sockaddr *address,
                                 uint32_t ttl,
                                 void *arg)
{
    ape_dns_state *state = arg;
    char ret[INET_ADDRSTRLEN];
    int found;

    /* Another address of a name already given */
    if (state->done) {
        return;
    }

    found = err == kDNSServiceErr_NoError && (flags & kDNSServiceFlagsAdd)
            && address != NULL && address->sa_family == AF_INET
            && inet_ntop(AF_INET, &((struct sockaddr_in *)address)->sin_addr,
                         ret, sizeof(ret))
                   != NULL;

    /* The first answer is the one : an address, no such name, the timeout */
    state->done = 1;
    dns_unlink(state);
    DNSServiceRefDeallocate(state->query);
    state->query = NULL;

    if (!state->invalidate) {
        if (found) {
            state->callback(ret, state->arg, APE_DNS_SUCCESS);
        } else {
            state->callback(NULL, state->arg,
                            err != kDNSServiceErr_NoError
                                ? err
                                : kDNSServiceErr_NoSuchRecord);
        }
    }

    free(state);
}

static int dns_query(ape_dns_state *state, const char *host)
{
    struct _ape_dns *dns = state->ape->dns;
    DNSServiceRef query;
    DNSServiceErrorType err;

    if (dns_connection_open(state->ape) != 0) {
        return kDNSServiceErr_ServiceNotRunning;
    }

    /* A copy of the shared one, see kDNSServiceFlagsShareConnection */
    query = dns->connection;

    /*
        IPv4 : the sockets only handle it. Intermediates : a name that doesn't
        exist is said at once (not after the timeout of the system).
    */
    err = DNSServiceGetAddrInfo(
        &query,
        kDNSServiceFlagsShareConnection | kDNSServiceFlagsTimeout
            | kDNSServiceFlagsReturnIntermediates,
        kDNSServiceInterfaceIndexAny, kDNSServiceProtocol_IPv4, host,
        dns_answer, state);

    if (err != kDNSServiceErr_NoError) {
        return err;
    }

    state->query = query;
    state->prev  = NULL;
    state->next  = dns->pending;
    if (dns->pending) {
        dns->pending->prev = state;
    }
    dns->pending = state;

    return kDNSServiceErr_NoError;
}

int ape_dns_init(ape_global *ape)
{
    if ((ape->dns = calloc(1, sizeof(struct _ape_dns))) == NULL) {
        return -1;
    }

    return 0;
}

void ape_dns_destroy(ape_global *ape)
{
    if (ape->dns == NULL) {
        return;
    }

    dns_connection_close(ape, kDNSServiceErr_ServiceNotRunning, 0);
    free(ape->dns);
    ape->dns = NULL;
}

static int dns_start(ape_dns_state *state, const char *host)
{
    int err = dns_query(state, host);

    if (err == kDNSServiceErr_ServiceNotRunning
        || err == kDNSServiceErr_BadReference) {
        /* A connection that broke before it said so : once more */
        dns_connection_close(state->ape, err, 1);
        err = dns_query(state, host);
    }

    return err;
}

void ape_dns_invalidate(ape_dns_state *state)
{
    if (state == NULL || state->done) {
        return;
    }

    /* Nothing more is read for it : it's forgotten now */
    dns_unlink(state);
    if (state->query) {
        DNSServiceRefDeallocate(state->query);
    }
    free(state);
}

#elif defined(_WIN32)

/*
    On Windows, the resolver of the system too (GetAddrInfoEx()) : its cache,
    the file hosts, the servers of each network and of the VPNs, encrypted DNS.
    A query is answered on a thread of the system, which leaves it in the list
    of the done ones and wakes the loop up.
*/
struct _ape_dns
{
    SRWLOCK lock;
    /* With the lock held : NULL once the loop is gone, the answers are lost */
    ape_global *ape;
    /* Who may use this : the loop, and the queries that have no answer */
    int refs;
    ape_dns_state *pending;
    ape_dns_state *answered;
};

struct dns_win_query
{
    OVERLAPPED overlapped; /* First */
    struct _ape_dns *dns;
    ape_dns_state *state; /* Only for the loop */
    ape_dns_state **list;
    ADDRINFOEXW *result;
    HANDLE cancel;
    int status;
};

static void dns_link(ape_dns_state **list, ape_dns_state *state)
{
    state->prev = NULL;
    state->next = *list;
    if (*list) {
        (*list)->prev = state;
    }
    *list                                         = state;
    ((struct dns_win_query *)state->query)->list = list;
}

static void dns_unlink(ape_dns_state *state)
{
    struct dns_win_query *query = state->query;

    if (state->prev) {
        state->prev->next = state->next;
    } else {
        *query->list = state->next;
    }
    if (state->next) {
        state->next->prev = state->prev;
    }
    state->prev = state->next = NULL;
}

static void dns_query_free(ape_dns_state *state)
{
    struct dns_win_query *query = state->query;

    if (query->result) {
        FreeAddrInfoExW(query->result);
    }
    free(query);
    free(state);
}

/* Any thread, without the lock */
static void dns_unref(struct _ape_dns *dns)
{
    int refs;

    AcquireSRWLockExclusive(&dns->lock);
    refs = --dns->refs;
    ReleaseSRWLockExclusive(&dns->lock);

    if (refs == 0) {
        free(dns);
    }
}

/* A thread of the system */
static void CALLBACK dns_answer(DWORD err, DWORD bytes, OVERLAPPED *overlapped)
{
    struct dns_win_query *query = (struct dns_win_query *)overlapped;
    struct _ape_dns *dns        = query->dns;
    ape_dns_state *state        = query->state;

    (void)bytes;

    AcquireSRWLockExclusive(&dns->lock);
    query->status = (int)err;
    dns_unlink(state);

    if (dns->ape != NULL) {
        dns_link(&dns->answered, state);
        /* With the lock held : the loop can't go away meanwhile */
        APE_loop_wakeup(dns->ape);
    } else {
        dns_query_free(state);
    }
    ReleaseSRWLockExclusive(&dns->lock);

    dns_unref(dns);
}

/* The loop : calls back for a query that has its answer, and frees it */
static void dns_finish(ape_dns_state *state)
{
    struct dns_win_query *query = state->query;
    char ip[INET_ADDRSTRLEN];
    const char *found = NULL;
    ADDRINFOEXW *info;

    for (info = query->status == 0 ? query->result : NULL;
         info != NULL && found == NULL; info = info->ai_next) {
        if (info->ai_family == AF_INET) {
            found = inet_ntop(AF_INET,
                              &((struct sockaddr_in *)info->ai_addr)->sin_addr,
                              ip, sizeof(ip));
        }
    }

    if (!state->invalidate) {
        state->callback(found, state->arg,
                        found != NULL
                            ? APE_DNS_SUCCESS
                            : (query->status ? query->status : WSANO_DATA));
    }

    dns_query_free(state);
}

void ape_dns_answers(ape_global *ape)
{
    while (ape->dns != NULL) {
        struct _ape_dns *dns = ape->dns;
        ape_dns_state *state;

        AcquireSRWLockExclusive(&dns->lock);
        if ((state = dns->answered) != NULL) {
            dns_unlink(state);
        }
        ReleaseSRWLockExclusive(&dns->lock);

        if (state == NULL) {
            return;
        }

        dns_finish(state);
    }
}

int ape_dns_init(ape_global *ape)
{
    struct _ape_dns *dns = calloc(1, sizeof(*dns));

    if ((ape->dns = dns) == NULL) {
        return -1;
    }

    InitializeSRWLock(&dns->lock);
    dns->ape  = ape;
    dns->refs = 1;

    return 0;
}

void ape_dns_destroy(ape_global *ape)
{
    struct _ape_dns *dns = ape->dns;
    ape_dns_state *state;

    if (dns == NULL) {
        return;
    }

    ape->dns = NULL;

    AcquireSRWLockExclusive(&dns->lock);
    dns->ape = NULL;
    while ((state = dns->answered) != NULL) {
        dns_unlink(state);
        dns_query_free(state);
    }
    ReleaseSRWLockExclusive(&dns->lock);

    /* The queries without an answer end by themselves, and free the rest */
    dns_unref(dns);
}

static int dns_start(ape_dns_state *state, const char *host)
{
    struct _ape_dns *dns = state->ape->dns;
    struct dns_win_query *query;
    ADDRINFOEXW hints;
    wchar_t name[256];
    int err;

    if (dns == NULL
        || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, host, -1, name,
                               256)
               == 0) {
        return WSAHOST_NOT_FOUND;
    }

    if ((query = calloc(1, sizeof(*query))) == NULL) {
        return WSA_NOT_ENOUGH_MEMORY;
    }

    query->dns   = dns;
    query->state = state;
    state->query = query;

    /* The sockets only handle IPv4 */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    AcquireSRWLockExclusive(&dns->lock);
    dns_link(&dns->pending, state);
    dns->refs++;
    ReleaseSRWLockExclusive(&dns->lock);

    /* From here the answer may come, but only this thread frees the query */
    err = GetAddrInfoExW(name, NULL, NS_ALL, NULL, &hints, &query->result, NULL,
                         &query->overlapped, dns_answer, &query->cancel);

    if (err == WSA_IO_PENDING) {
        return APE_DNS_SUCCESS;
    }

    /* Answered at once : dns_answer() isn't called. Told by the loop, as the others */
    dns_answer((DWORD)err, 0, &query->overlapped);

    return APE_DNS_SUCCESS;
}

void ape_dns_invalidate(ape_dns_state *state)
{
    if (state != NULL) {
        state->invalidate = 1;
    }
}

#else

/*
    Elsewhere, c-ares : its sockets and its timers are in the event loop.
*/
#include "ares.h"

struct _ape_dns
{
    ares_channel_t *channel;
    struct
    {
        struct _ape_dns_fd *list;
        size_t size;
        size_t used;
    } sockets;
    /* Runs while queries are pending, to handle their timeouts */
    void *timer;
    /* The file that names the servers, as it was when they were read */
    struct
    {
        int64_t inode;
        int64_t size;
        int64_t seconds;
        int64_t nanoseconds;
    } config;
};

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

    ares_process_fds(ape->dns->channel, &event, 1, ARES_PROCESS_FLAG_NONE);
}

static void ares_socket_cb(void *data, ares_socket_t s, int read, int write)
{
    ape_global *ape = data;
    struct _ape_dns_fd *slot = NULL;
    size_t i;

    int listenfor = (read ? EVENT_READ : 0) | (write ? EVENT_WRITE : 0);

    for (i = 0; i < ape->dns->sockets.size; i++) {
        struct _ape_dns_fd *cur = &ape->dns->sockets.list[i];

        if (cur->s.fd == s) {
            /* Modify or delete the object (+ return) */
            if (!listenfor) {
                events_del(&cur->s, ape);
                cur->s.fd = 0;
                ape->dns->sockets.used--;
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
                  (int)ape->dns->sockets.size);
        return;
    }

    slot->s.fd   = s;
    slot->s.type = APE_EVENT_DELEGATE;
    slot->on_io  = ares_io;
    slot->data   = NULL;
    ape->dns->sockets.used++;

    events_add((ape_event_descriptor *)slot, listenfor | EVENT_LEVEL, ape);
}

/*
    Timeouts and retries : c-ares has to be called even when nothing happens
    on its sockets. This timer runs as long as there are pending queries.
*/
static int ares_timer_cleared(void *arg)
{
    ape_global *ape = arg;

    /* APE_destroy() ends the resolver before the timers */
    if (ape->dns != NULL) {
        ape->dns->timer = NULL;
    }

    return 0;
}

static int ares_timer(void *arg)
{
    ape_global *ape = arg;
    struct timeval tv, *ptv;

    if (ape->dns == NULL) {
        return 0;
    }

    ares_process_fds(ape->dns->channel, NULL, 0, ARES_PROCESS_FLAG_NONE);

    if (ares_queue_active_queries(ape->dns->channel) == 0) {
        /* Returning 0 destroys the timer, see ares_timer_cleared() */
        return 0;
    }

    ptv = ares_timeout(ape->dns->channel, NULL, &tv);
    if (ptv == NULL) {
        return 250;
    }

    return ape_max(10, ape_min(1000, (int)(ptv->tv_sec * 1000
                                           + ptv->tv_usec / 1000 + 1)));
}

static void ares_timer_start(ape_global *ape)
{
    ape_timer_t *timer;

    if (ape->dns->timer != NULL
        || ares_queue_active_queries(ape->dns->channel) == 0) {
        return;
    }

    if ((timer = APE_timer_create(ape, 50, ares_timer, ape)) == NULL) {
        return;
    }

    APE_timer_setclearfunc(timer, ares_timer_cleared);
    ape->dns->timer = timer;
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
        inode       = (int64_t)st.st_ino;
        size        = (int64_t)st.st_size;
        seconds     = (int64_t)st.st_mtime;
        nanoseconds = (int64_t)st.st_mtim.tv_nsec;
    }

    if (ape->dns->config.inode == inode && ape->dns->config.size == size
        && ape->dns->config.seconds == seconds
        && ape->dns->config.nanoseconds == nanoseconds) {
        return 0;
    }

    ape->dns->config.inode       = inode;
    ape->dns->config.size        = size;
    ape->dns->config.seconds     = seconds;
    ape->dns->config.nanoseconds = nanoseconds;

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
        ares_set_servers_ports_csv(ape->dns->channel, servers);
        ares_free_string(servers);
    }

    ares_destroy(fresh);
}

int ape_dns_init(ape_global *ape)
{
    struct ares_options opt;
    struct _ape_dns *dns;

    if (ares_library_init(ARES_LIB_INIT_ALL) != 0) {
        return -1;
    }

    if ((dns = calloc(1, sizeof(struct _ape_dns))) == NULL) {
        return -1;
    }

    dns->sockets.list = calloc(32, sizeof(struct _ape_dns_fd));
    dns->sockets.size = 32;
    dns->sockets.used = 0;
    dns->timer        = NULL;

    memset(&opt, 0, sizeof(opt));
    opt.sock_state_cb      = ares_socket_cb;
    opt.sock_state_cb_data = ape;

    /* At the moment we only use one dns channel */
    if (ares_init_options(&dns->channel, &opt, ARES_OPT_SOCK_STATE_CB)
        != ARES_SUCCESS) {
        free(dns->sockets.list);
        free(dns);
        return -1;
    }

    ape->dns = dns;
    ares_config_changed(ape);

    return 0;
}

void ape_dns_destroy(ape_global *ape)
{
    struct _ape_dns *dns = ape->dns;

    if (dns == NULL) {
        return;
    }

    ares_cancel(dns->channel);

    /* Closes its sockets, and tells so : they're in the list until then */
    ares_destroy(dns->channel);
    free(dns->sockets.list);
    ares_library_cleanup();

    free(dns);
    ape->dns = NULL;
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
    /* Used by timer_dispatch_async() */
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
        params->callback(ret, params->arg, APE_DNS_SUCCESS);
    } else {
        params->callback(NULL, params->arg,
                         status == ARES_SUCCESS ? ARES_ENOTFOUND : status);
    }

    if (res) {
        ares_freeaddrinfo(res);
    }

    /* ape_gethostbyname() reads it after a callback called at once */
    timer_dispatch_async(params_free, params);
}

static int dns_start(ape_dns_state *state, const char *host)
{
    struct ares_addrinfo_hints hints;
    ape_global *ape = state->ape;

    /* The sockets only handle IPv4 */
    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags    = ARES_AI_NOSORT;

    if (ares_config_changed(ape)) {
        ares_servers_reload(ape);
    }

    ares_getaddrinfo(ape->dns->channel, host, NULL, &hints, ares_getaddrinfo_cb,
                     state);

    ares_timer_start(ape);

    return APE_DNS_SUCCESS;
}

void ape_dns_invalidate(ape_dns_state *state)
{
    if (state != NULL) {
        state->invalidate = 1;
    }
}

#endif

ape_dns_state *ape_gethostbyname(const char *host,
                                 ape_gethostbyname_callback callback, void *arg,
                                 ape_global *ape)
{
    struct in_addr addr4;
    ape_dns_state *state;
    int err;

    if (inet_pton(AF_INET, host, &addr4) == 1) {
        callback(host, arg, APE_DNS_SUCCESS);

        return NULL;
    }

    if ((state = calloc(1, sizeof(*state))) == NULL) {
        callback(NULL, arg, -1);

        return NULL;
    }

    state->ape      = ape;
    state->callback = callback;
    state->origin   = host;
    state->arg      = arg;

    if ((err = dns_start(state, host)) != APE_DNS_SUCCESS) {
        free(state);
        callback(NULL, arg, err);

        return NULL;
    }

    /* c-ares : already answered (an error, a name of /etc/hosts) */
    if (state->done) {
        return NULL;
    }

    return state;
}
