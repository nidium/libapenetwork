/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include "ape_socket.h"
#include "ape_dns.h"
#include "ape_timers_next.h"
#include "ape_ssl.h"
#include <stdint.h>
#include <stdio.h>
#ifndef _WIN32
#include <sys/time.h>
#include <unistd.h>
#include <sys/uio.h>
#endif
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <stdlib.h>


#ifdef __linux__
#include <sys/sendfile.h>
#endif
#include <limits.h>
#include <string.h>

static int ape_socket_free(void *arg);
static int ape_shutdown(ape_socket *socket, int rw);
static int ape_socket_destroy_async(ape_socket *socket);


/*
Use only one syscall (ioctl) if FIONBIO is defined
It behaves the same for socket file descriptor to use
either ioctl(...FIONBIO...) or fcntl(...O_NONBLOCK...)
*/
#ifdef FIONBIO
static __inline int setnonblocking(int fd)
{
    int ret = 1;

    return ioctl(fd, FIONBIO, &ret);
}
#else
#define setnonblocking(fd) fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK)
#endif

#ifdef _WIN32
/* The programs it runs inherit nothing */
#define setcloseonexec(fd) (void)(fd)
#define O_CLOEXEC O_NOINHERIT
#else
#define setcloseonexec(fd) fcntl((fd), F_SETFD, FD_CLOEXEC)
#endif

#ifndef SHUT_RDWR
#define SHUT_RDWR 2
#endif

#ifndef O_BINARY
#define O_BINARY 0
#endif

#ifdef _WIN32
#define writev(fd, iov, iovcnt) ape_writev((fd), (iov), (iovcnt))
#endif

static ape_socket_jobs_t *ape_socket_job_get_slot(ape_socket *socket, int type);
static ape_pool_list_t *ape_socket_new_packet_queue(size_t n);
static int ape_socket_queue_data(ape_socket *socket, unsigned char *data,
                                 size_t len, size_t offset,
                                 ape_socket_data_autorelease data_type);
static void ape_init_job_list(ape_pool_list_t *list, size_t n);
static void ape_socket_cork_flush(ape_socket *socket);

__inline static void
ape_socket_release_data(unsigned char *data,
                        ape_socket_data_autorelease data_type)
{
    switch (data_type) {
        case APE_DATA_AUTORELEASE:
        case APE_DATA_COPY:
            free(data);
            break;
        case APE_DATA_STATIC:
        case APE_DATA_GLOBAL_STATIC:
        case APE_DATA_OWN:
        default:
            break;
    }
}

/*
    The descriptors aren't for the programs this process runs : a child that
    kept one would keep the connection open.
*/
static int ape_socket_open(int family, int type)
{
#ifdef SOCK_CLOEXEC
    return socket(family, type | SOCK_CLOEXEC, 0);
#else
    int fd = (int)socket(family, type, 0);

    if (fd != -1) {
        setcloseonexec(fd);
    }

    return fd;
#endif
}

ape_socket *APE_socket_new(uint8_t pt, int from, ape_global *ape)
{
    int sock  = from,
        proto = (pt == APE_SOCKET_PT_UDP ? SOCK_DGRAM : SOCK_STREAM);
    ape_socket *ret;

    if (sock == 0) {
        sock = ape_socket_open(
            pt == APE_SOCKET_PT_UNIX ? AF_UNIX : AF_INET /* TODO AF_INET6 */,
            proto);
    }

    if (sock == -1 || setnonblocking(sock) == -1) {

        APE_ERROR("libapenetwork", "[Socket] Can not create socket(%d) : %s\n", SOCKERRNO,
               strerror(SOCKERRNO));
        return NULL;
    }

    if (pt == APE_SOCKET_PT_TCP || pt == APE_SOCKET_PT_SSL) {
        /*
            No Nagle algorithm : it delays a small write until the previous
            one is acknowledged, which the peer can itself delay by 40ms.
            What has to go together is gathered by APE_socket_cork().
        */
        int nodelay = 1;

        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
    }

    ret = malloc(sizeof(*ret));
    memset(ret, 0, sizeof(*ret));
    ret->ape = ape;

    ret->s.fd   = sock;
    ret->s.slot = -1;
    ret->s.type = APE_EVENT_SOCKET;

    ret->states.flags = 0;
    ret->states.proto = pt;
    ret->states.type  = APE_SOCKET_TP_UNKNOWN;
    ret->states.state = APE_SOCKET_ST_PENDING;

    ret->SSL.issecure   = (pt == APE_SOCKET_PT_SSL);
    ret->SSL.need_write = 0;
    ret->SSL.hostname   = NULL;
    ret->SSL.verify     = 1;

    buffer_init(&ret->data_in);
    ape_init_job_list(&ret->jobs, 2);

    return ret;
}

int APE_socket_setTimeout(ape_socket *socket, sockopt_t secs)
{
    if (socket->states.proto == APE_SOCKET_PT_UDP) {
        return 0;
    }

#ifdef TCP_KEEPALIVE /* BSD, Darwin */
#define KEEPALIVE_OPT TCP_KEEPALIVE
#elif defined(TCP_KEEPIDLE) /* Linux */
#define KEEPALIVE_OPT TCP_KEEPIDLE
#else
#error "TCP KeepAlive not supported"
#endif

#ifndef SO_KEEPALIVE
#error "TCP KeepAlive not supported"
#endif
    sockopt_t enable = 1;

    if (setsockopt(socket->s.fd, SOL_SOCKET, SO_KEEPALIVE, &enable,
                   sizeof(enable))
        == -1) {
        APE_ERROR("libapenetwork",
                "[Socket] Failed to set socket timeout (SO_KEEPALIVE) : error %d %s\n",
                errno, strerror(errno));
        return 0;
    }

    if (setsockopt(socket->s.fd, IPPROTO_TCP, KEEPALIVE_OPT, &secs,
                   sizeof(secs))
        == -1) {
        APE_ERROR("libapenetwork",
                "[Socket] Failed to set socket timeout (TCP_KEEPALIVE) : error %d %s\n",
                errno, strerror(errno));
        return 0;
    }
#ifdef TCP_KEEPINTVL
    sockopt_t keepintvl = 5;
    if (setsockopt(socket->s.fd, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl,
                   sizeof(keepintvl))
        == -1) {
        APE_ERROR("libapenetwork",
                "[Socket] Failed to set socket timeout (TCP_KEEPINTVL) : error %d %s\n",
                errno, strerror(errno));
        return 0;
    }
#endif
#ifdef TCP_KEEPCNT
    sockopt_t kepcnt = 3;
    if (setsockopt(socket->s.fd, IPPROTO_TCP, TCP_KEEPCNT, &kepcnt,
                   sizeof(kepcnt))
        == -1) {
        APE_ERROR("libapenetwork",
                "[Socket] Failed to set socket timeout (TCP_KEEPCNT) : error %d %s\n",
                errno, strerror(errno));
        return 0;
    }
#endif

#ifdef TCP_USER_TIMEOUT
    size_t mstimeout = secs * 1000ULL;

    if (setsockopt(socket->s.fd, IPPROTO_TCP, TCP_USER_TIMEOUT, &mstimeout,
                   sizeof(mstimeout))
        == -1) {
        APE_ERROR("libapenetwork",
            "[Socket] Failed to set socket timeout (TCP_USER_TIMEOUT) : error %d %s\n",
            errno, strerror(errno));
        return 0;
    }
#endif

    return 1;
}

int APE_socket_listen(ape_socket *socket, uint16_t port, const char *local_ip,
                      int defer_accept, int reuse_port)
{
    struct sockaddr_in addr;
    sockopt_t reuse_addr = 1;

#ifdef TCP_DEFER_ACCEPT
    int timeout = 2;
#endif
    if (port == 0) {
        return -1;
    }

    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = inet_addr(local_ip);
    memset(&(addr.sin_zero), '\0', 8);

#ifdef _WIN32
    /*
        SO_REUSEADDR of Windows lets a second socket listen on the same port
        (it isn't the one of POSIX, which only allows TIME_WAIT) : two servers
        would share a port without any error. SO_EXCLUSIVEADDRUSE refuses it.
    */
    setsockopt(socket->s.fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, &reuse_addr,
               sizeof(int));
#else
    setsockopt(socket->s.fd, SOL_SOCKET, SO_REUSEADDR, &reuse_addr,
               sizeof(int));
#endif
#ifdef SO_REUSEPORT
    if (reuse_port
        && setsockopt(socket->s.fd, SOL_SOCKET, SO_REUSEPORT, &reuse_port,
                      sizeof(int))
               != 0) {

        APE_WARN("libapenetwork", "[Socket] setsockopt (SO_REUSEPORT) (%s:%u) warning : %s\n",
               local_ip, port, strerror(errno));
    }
#else
    if (reuse_port) {
        APE_WARN("libapenetwork",
            "[Socket] SO_REUSEPORT is requested but compiled on an unsuported "
            "target\n");
    }
#endif

    if (bind(socket->s.fd, (struct sockaddr *)&addr, sizeof(struct sockaddr))
            == -1
        ||
        /* only listen for STREAM socket */
        ((socket->states.proto == APE_SOCKET_PT_TCP
          || socket->states.proto == APE_SOCKET_PT_SSL)
         && listen(socket->s.fd, APE_SOCKET_BACKLOG) == -1)) {

        APE_ERROR("libapenetwork", "[Socket] bind(%s:%u) error : %s\n", local_ip, port,
               strerror(SOCKERRNO));

        /*
            The socket is still to destroy by who made it, and has no
            descriptor anymore : closing that number again would close
            whatever the process opened since, which the system gives the
            lowest free number (ape_socket_close()).
        */
        sclose(socket->s.fd);
        socket->s.fd = -1;

        return -1;
    }
    if (defer_accept) {
#ifdef TCP_DEFER_ACCEPT
        setsockopt(socket->s.fd, IPPROTO_TCP, TCP_DEFER_ACCEPT, &timeout,
                   sizeof(int));
#else
#ifdef SO_ACCEPTFILTER
        {
            accept_filter_arg afa = { "dataready", "" };
            setsockopt(socket->s.fd, SOL_SOCKET, SO_ACCEPTFILTER, &afa,
                       sizeof(afa));
        }
#endif
#endif
    }
    socket->states.type  = APE_SOCKET_TP_SERVER;
    socket->states.state = APE_SOCKET_ST_ONLINE;
    socket->local_port   = port;

    events_add((ape_event_descriptor *)socket, EVENT_READ, socket->ape);

    return 0;
}

static int ape_socket_connect_ready_to_connect(const char *remote_ip, void *arg,
                                               int status)
{
    ape_socket *socket = arg;
    union {
        struct sockaddr addr;
        struct sockaddr_in in;
        struct sockaddr_un un;
    } remote;
    socklen_t len;

    memset(&remote, 0, sizeof(remote));
    socket->dns_state = NULL;

#ifdef _HAS_DNS_SUPPORT
    if (status != APE_DNS_SUCCESS) {
        ape_socket_destroy(socket);
        return -1;
    }
#endif

    if (socket->states.proto == APE_SOCKET_PT_UNIX) {
        size_t pathlen = strlen(remote_ip);

        /* A path that is cut would be the one of something else */
        if (pathlen >= sizeof(remote.un.sun_path)) {
            APE_ERROR("libapenetwork", "[Socket] the path of a socket is too long\n");
            ape_socket_destroy(socket);
            return -1;
        }

        remote.un.sun_family = AF_UNIX;
        memcpy(remote.un.sun_path, remote_ip, pathlen);

        len = sizeof(remote.un);
    } else {
        remote.in.sin_family      = AF_INET;
        remote.in.sin_port        = htons(socket->remote_port);
        remote.in.sin_addr.s_addr = inet_addr(remote_ip);

        len = sizeof(remote.in);
    }

    if (socket->local_port != 0 && socket->states.proto != APE_SOCKET_PT_UNIX) {
        struct sockaddr_in addr_loc;
        addr_loc.sin_family      = AF_INET;
        addr_loc.sin_port        = htons(socket->local_port);
        addr_loc.sin_addr.s_addr = inet_addr("0.0.0.0");
        memset(&(addr_loc.sin_zero), '\0', 8);

        if (bind(socket->s.fd, (struct sockaddr *)&addr_loc, sizeof(addr_loc))
            == -1) {
            APE_ERROR("libapenetwork", "[Socket] bind() error(%d) on %d : %s\n", SOCKERRNO,
                   socket->s.fd, strerror(SOCKERRNO));
            ape_socket_destroy(socket);
            return -1;
        }
    }

    if (connect(socket->s.fd, &remote.addr, len) == -1
        && (SOCKERRNO != EWOULDBLOCK && SOCKERRNO != EAGAIN
            && SOCKERRNO != EINPROGRESS)) {
        APE_ERROR("libapenetwork", "[Socket] connect() error(%d) on %d : %s\n",
               SOCKERRNO, socket->s.fd, strerror(SOCKERRNO));

        ape_socket_destroy(socket);
        return -1;
    }
    socket->states.type = APE_SOCKET_TP_CLIENT;

    /* UDP is "always connected" */
    socket->states.state
        = (socket->states.proto == APE_SOCKET_PT_UDP ? APE_SOCKET_ST_ONLINE
                                                     : APE_SOCKET_ST_PROGRESS);

    events_add((ape_event_descriptor *)socket, EVENT_READ | EVENT_WRITE,
               socket->ape);

    if (socket->states.proto == APE_SOCKET_PT_UDP) {
        ape_global *ape = socket->ape;
        timer_dispatch_async(ape_socket_connected, socket);
    }

    return 0;
}

int APE_socket_connect(ape_socket *socket, uint16_t port,
                       const char *remote_ip_host, uint16_t localport)
{
    if (!socket) {
        return -1;
    }
    if (port == 0 && socket->states.proto != APE_SOCKET_PT_UNIX) {
        ape_socket_destroy(socket);
        return -1;
    }

    socket->remote_port = port;
    socket->local_port  = localport;

    if (APE_SOCKET_ISSECURE(socket)) {
        free(socket->SSL.hostname);
        socket->SSL.hostname = strdup(remote_ip_host);
    }

    if (socket->states.proto == APE_SOCKET_PT_UNIX) {
        socket->dns_state = NULL;
        return ape_socket_connect_ready_to_connect(remote_ip_host, socket, 0);
    }

#ifdef _HAS_DNS_SUPPORT
    socket->dns_state
        = ape_gethostbyname(remote_ip_host, ape_socket_connect_ready_to_connect,
                            socket, socket->ape);

    /*
        The callback can be executed right away (IP address, name in
        /etc/hosts...) and fail : the socket is then closed, and freed later.
    */
    if (socket->states.state == APE_SOCKET_ST_OFFLINE) {
        return -1;
    }

#else
    return ape_socket_connect_ready_to_connect(remote_ip_host, socket, 0);
#endif
    return 0;
}

/*
    Queue a shutdown
*/
void APE_socket_shutdown(ape_socket *socket)
{
    if (!socket) {
        return;
    }

    if (socket->states.state == APE_SOCKET_ST_SHUTDOWN) {
        return;
    }
    if (socket->states.state == APE_SOCKET_ST_PROGRESS
        || socket->states.state == APE_SOCKET_ST_PENDING) {

        ape_socket_destroy(socket);

        return;
    }

    if (socket->states.state != APE_SOCKET_ST_ONLINE) {
        return;
    }

    /* What was written before the shutdown is sent before it */
    ape_socket_cork_flush(socket);

    if (socket->states.state != APE_SOCKET_ST_ONLINE) {
        return;
    }

    if ((socket->states.flags & APE_SOCKET_WOULD_BLOCK)
        || (socket->jobs.head->flags & APE_SOCKET_JOB_ACTIVE)) {
        ape_socket_job_get_slot(socket, APE_SOCKET_JOB_SHUTDOWN);
        // APE_DEBUG("libapenetwork", "[Socket] Shutdown pushed to queue\n");
        return;
    }

    ape_shutdown(socket, SHUT_RDWR);
}

int ape_socket_shutdown_delay_cb(void *socket)
{
    APE_socket_shutdown((ape_socket *)socket);

    ((ape_socket *)socket)->delay_timer = NULL;

    return 0;
}

void APE_socket_shutdown_delay(ape_socket *socket, int ms)
{
    if (!socket || socket->delay_timer) {
        return;
    }

    socket->delay_timer =
        APE_timer_create(socket->ape, ms, ape_socket_shutdown_delay_cb, socket);
}


/*
    Shutdown the socket without pushing the action to the job list
*/
void APE_socket_shutdown_now(ape_socket *socket)
{
    if (!socket) {
        return;
    }
    if (socket->states.state == APE_SOCKET_ST_SHUTDOWN) {
        return;
    }
    if (socket->states.state == APE_SOCKET_ST_PROGRESS
        || socket->states.state == APE_SOCKET_ST_PENDING) {

        ape_socket_destroy(socket);
        return;
    }
    if (socket->states.state != APE_SOCKET_ST_ONLINE) {
        return;
    }

    ape_shutdown(socket, SHUT_RDWR);
}

void APE_socket_remove_callbacks(ape_socket *socket)
{
    socket->callbacks.on_connect    = NULL;
    socket->callbacks.on_connected  = NULL;
    socket->callbacks.on_disconnect = NULL;
    socket->callbacks.on_drain      = NULL;
    socket->callbacks.on_message    = NULL;
    socket->callbacks.arg           = NULL;
}

static int ape_socket_close(ape_socket *socket)
{
    ape_global *ape;

    if (socket == NULL || socket->states.state == APE_SOCKET_ST_OFFLINE)
        return 0;

    ape = socket->ape;
    ape_dns_invalidate(socket->dns_state);
    socket->dns_state    = NULL;
    socket->states.state = APE_SOCKET_ST_OFFLINE;

    if (socket->callbacks.on_disconnect != NULL) {
        socket->callbacks.on_disconnect(socket, ape, socket->callbacks.arg);
    }

    /* A socket whose listen failed has no descriptor, and was never added */
    if (APE_SOCKET_FD(socket) != -1) {
        events_del(&socket->s, ape);

        sclose(APE_SOCKET_FD(socket));
    }

    return 1;
}

static void ape_socket_packet_pool_cleaner(ape_pool_t *pool, void *ctx)
{
    ape_socket_packet_t *packet = (ape_socket_packet_t *)pool;

    if (packet->pool.ptr.data != NULL) {
        ape_socket_release_data(packet->pool.ptr.data, packet->data_type);
    }
}

static void ape_socket_job_pool_cleaner(ape_pool_t *pool, void *ctx)
{
    switch (pool->flags & ~(APE_POOL_ALL_FLAGS | APE_SOCKET_JOB_ACTIVE)) {
        case APE_SOCKET_JOB_WRITEV:
            /* A slot that wrote keeps its list of packets, empty once done */
            if (pool->ptr.data != NULL) {
                ape_destroy_pool_list_with_cleaner(
                    (ape_pool_list_t *)pool->ptr.data,
                    ape_socket_packet_pool_cleaner, ctx);
            }
            break;
        case APE_SOCKET_JOB_SENDFILE:
            if (pool->flags & APE_SOCKET_JOB_ACTIVE) {
                close(pool->ptr.fd);
            }
            break;
        default:
            break;
    }
}

static int ape_socket_free(void *arg)
{
    ape_socket *socket = arg;

    if (socket->SSL.issecure) {
        ape_ssl_destroy(socket->SSL.ssl);
    }
    free(socket->SSL.hostname);

    buffer_delete(&socket->data_in);
    ape_destroy_pool_with_cleaner(socket->jobs.head,
                                  ape_socket_job_pool_cleaner, socket);

    free(socket->cork.data);

    if (socket->delay_timer) {
        APE_timer_destroy(socket->ape, socket->delay_timer);
    }
    if (socket->read_timer) {
        APE_timer_destroy(socket->ape, socket->read_timer);
    }

    free(socket);

    return 0;
}

static int _ape_socket_destroy(void *arg)
{
    ape_socket *socket = arg;

    if (ape_socket_close(socket)) {
        ape_socket_free(socket);
    }

    return 0;
}

static int ape_socket_destroy_async(ape_socket *socket)
{
    ape_global *ape;

    if (socket == NULL || socket->states.state == APE_SOCKET_ST_OFFLINE)
        return -1;

    ape = socket->ape;

    timer_dispatch_async(_ape_socket_destroy, socket);

    return 0;
}

int ape_socket_destroy(ape_socket *socket)
{
    ape_global *ape;

    if (!ape_socket_close(socket)) {
        return -1;
    }

    ape = socket->ape;
    timer_dispatch_async(ape_socket_free, socket);

    return 0;
}

#define APE_SENDFILE_CHUNK_SIZE 65536

/*
    The file from |*offset| to its end, or until the socket takes no more :
    0 once it's all sent, -1 otherwise (errno says why : EAGAIN to go on
    later, from |*offset|). As much as the socket takes at each call : with
    4096 bytes at a time it was 9 times slower.
*/
static int ape_socket_send_file(ape_socket *socket, int fd, off_t *offset)
{
#if defined(APE_NO_SENDFILE)
    /* Not reached, see APE_sendfile() */
    errno = ENOSYS;
    return -1;
#elif (defined(__APPLE__) || defined(__FREEBSD__))
    for (;;) {
        /* 0 : to the end of the file */
        off_t sent = 0;
        int ret    = sendfile(fd, socket->s.fd, *offset, &sent, NULL, 0);

        /* What it sent is said also when it fails */
        *offset += sent;

        if (ret == 0) {
            return 0;
        }
        if (errno != EINTR) {
            return -1;
        }
    }
#else
    for (;;) {
        /* The most Linux sends in a call */
        ssize_t sent = sendfile(socket->s.fd, fd, offset, 0x7ffff000);

        if (sent == 0) {
            return 0;
        }
        if (sent == -1 && errno != EINTR) {
            return -1;
        }
    }
#endif
}

/* The system has no room for more of what is written : what follows waits */
static void ape_socket_full(ape_socket *socket)
{
    socket->states.flags |= APE_SOCKET_WOULD_BLOCK;
    events_want_write(&socket->s, socket->ape);
}

int APE_sendfile(ape_socket *socket, const char *file)
{
    int fd;
    ape_socket_jobs_t *job;
    off_t offset_file = 0;

    if (socket->states.state != APE_SOCKET_ST_ONLINE) {
        return 0;
    }

    /* The file goes after what was written before it */
    ape_socket_cork_flush(socket);

    if ((fd = open(file, O_RDONLY | O_BINARY | O_CLOEXEC)) == -1) {
        APE_ERROR("libapenetwork", "[Socket] Failed to open %s - %s\n", file, strerror(errno));
        return 0;
    }

#ifdef APE_NO_SENDFILE
    /* No sendfile() (Windows) : always sent as data */
    if (1) {
#else
    if (APE_SOCKET_ISSECURE(socket)) {
#endif
        /*
            sendfile() writes on the descriptor : the file would be sent in
            clear in the middle of the TLS stream. Send its
            content like any other data.
        */
        for (;;) {
            unsigned char *chunk = malloc(APE_SENDFILE_CHUNK_SIZE);
            ssize_t nread;

            if (chunk == NULL) {
                break;
            }

            do {
                nread = read(fd, chunk, APE_SENDFILE_CHUNK_SIZE);
            } while (nread == -1 && errno == EINTR);

            if (nread <= 0) {
                free(chunk);
                break;
            }

            /* The socket releases |chunk|, even when it fails */
            if (APE_socket_write(socket, chunk, nread, APE_DATA_AUTORELEASE)
                == -1) {
                break;
            }
        }

        close(fd);

        return 1;
    }

    if ((socket->states.flags & APE_SOCKET_WOULD_BLOCK)
        || (socket->jobs.head->flags & APE_SOCKET_JOB_ACTIVE)) {

        job              = ape_socket_job_get_slot(socket, APE_SOCKET_JOB_SENDFILE);
        job->pool.ptr.fd = fd;
        /* From its start, whatever the slot was used for */
        job->offset = 0;

        return 1;
    }
    if (ape_socket_send_file(socket, fd, &offset_file) == -1
        && errno == EAGAIN) {
        ape_socket_full(socket);
        job              = ape_socket_job_get_slot(socket, APE_SOCKET_JOB_SENDFILE);
        job->pool.ptr.fd = fd;
        job->offset      = offset_file;
    } else {
        // APE_DEBUG("libapenetwork", "[Socket] File sent...\n");
        close(fd);
    }

    return 1;
}

/* Send what was written while the socket was corked */
static void ape_socket_cork_flush(ape_socket *socket)
{
    size_t used = socket->cork.used;
    int depth   = socket->cork.depth;

    if (used == 0) {
        return;
    }

    socket->cork.used  = 0;
    socket->cork.depth = 0;

    /* Copied if it can't be written right now : the buffer is used again */
    APE_socket_write(socket, socket->cork.data, used, APE_DATA_COPY);

    socket->cork.depth = depth;
}

void APE_socket_cork(ape_socket *socket)
{
    /* A datagram is what was given to one write */
    if (socket && socket->states.proto != APE_SOCKET_PT_UDP) {
        socket->cork.depth++;
    }
}

void APE_socket_uncork(ape_socket *socket)
{
    if (!socket || socket->cork.depth == 0) {
        return;
    }

    if (--socket->cork.depth == 0) {
        ape_socket_cork_flush(socket);
    }
}

int APE_socket_write(ape_socket *socket, void *data, size_t len,
                     ape_socket_data_autorelease data_type)
{
    size_t t_bytes = 0, r_bytes = len;
    ssize_t n    = 0;
    int io_error = 0, rerrno = 0;

    if (!socket || socket->states.state != APE_SOCKET_ST_ONLINE || len == 0) {

        ape_socket_release_data(
            data, (data_type == APE_DATA_COPY ? APE_DATA_OWN : data_type));
        return -1;
    }

    if (socket->cork.depth > 0) {
        if (socket->cork.used + len > APE_SOCKET_CORK_MAX_SIZE) {
            /* Too much to gather : in order, what waits first */
            ape_socket_cork_flush(socket);

            if (socket->states.state != APE_SOCKET_ST_ONLINE) {
                ape_socket_release_data(
                    data,
                    (data_type == APE_DATA_COPY ? APE_DATA_OWN : data_type));
                return -1;
            }
        }

        if (len <= APE_SOCKET_CORK_MAX_SIZE) {
            if (socket->cork.used + len > socket->cork.size) {
                socket->cork.size
                    = ape_max(socket->cork.used + len,
                              ape_min(socket->cork.size * 2 + 1024,
                                      APE_SOCKET_CORK_MAX_SIZE));
                socket->cork.data
                    = realloc(socket->cork.data, socket->cork.size);
            }

            memcpy(socket->cork.data + socket->cork.used, data, len);
            socket->cork.used += len;

            ape_socket_release_data(
                data, (data_type == APE_DATA_COPY ? APE_DATA_OWN : data_type));

            return 0;
        }
    }

    if ((socket->states.flags & APE_SOCKET_WOULD_BLOCK)
        || (socket->jobs.head->flags & APE_SOCKET_JOB_ACTIVE)) {
        ape_socket_queue_data(socket, data, len, 0, data_type);
        return len;
    }

    if (APE_SOCKET_ISSECURE(socket)) {
        int w;
        // APE_DEBUG("libapenetwork", "[Socket] Want write on a secure connection\n");

        ERR_clear_error();

        if ((w = ape_ssl_write(socket->SSL.ssl, data, len)) <= 0) {
            unsigned long err = SSL_get_error(socket->SSL.ssl->con, w);
            switch (err) {
                case SSL_ERROR_ZERO_RETURN:
                    break;
                case SSL_ERROR_WANT_WRITE:
                case SSL_ERROR_WANT_READ:
                    /*
                        Flag that indicates that we need to recall
                        the same ape_ssl_write() in the next socket read event.
                        We will call ape_socket_do_jobs() to retry.
                    */
                    socket->SSL.need_write = 1;

                    /*  In the case where OpenSSL didn't manage to write
                        the whole buffer we need to recall ape_ssl_write()
                        with the same buffer content and len.

                        SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER is set in order
                        to give a chance to a APE_DATA_STATIC
                        to be wired with zero-copy.

                        TODO: check SSL_MODE_ENABLE_PARTIAL_WRITE for
                        more granulated buffer.
                    */
                    if (err == SSL_ERROR_WANT_WRITE) {
                        ape_socket_full(socket);
                    } else {
                        /* A read goes on with it, see ape_socket_read() */
                        socket->states.flags |= APE_SOCKET_WOULD_BLOCK;
                    }

                    ape_socket_queue_data(socket, data, len, 0, data_type);
                    return len;
                default:
                    io_error = 1;
                    break;
            }
        }

    } else {
        while (t_bytes < len) {

            if ((n = swrite(socket->s.fd, data + t_bytes, r_bytes)) < 0) {
                if (SOCKERRNO == EAGAIN && r_bytes != 0) {
                    ape_socket_full(socket);
                    ape_socket_queue_data(socket, data, len, t_bytes,
                                          data_type);
                    return r_bytes;
                } else {
                    io_error = 1;
                    rerrno   = SOCKERRNO;
                    break;
                }
            }

            t_bytes += n;
            r_bytes -= n;
        }

    }


    ape_socket_release_data(
        data, (data_type == APE_DATA_COPY ? APE_DATA_OWN : data_type));

    if (io_error) {
        APE_ERROR("libapenetwork", "[Socket] IO error (%d) : %s\n", APE_SOCKET_FD(socket), strerror(rerrno));
        socket->states.flags |= APE_SOCKET_BROKEN;
        APE_socket_shutdown_now(socket);
        return -1;
    }

    return 0;
}

uint16_t APE_socket_port(ape_socket *socket)
{
    if (!socket) {
        return 0;
    }


    return ntohs(socket->sockaddr.sin_port);

}

char *APE_socket_ipv4(ape_socket *socket)
{
    if (!socket) {
        return NULL;
    }

    /*
        /!\ this is not reentrant
    */
    char *ip = inet_ntoa(socket->sockaddr.sin_addr);

    return ip;
}

int APE_socket_is_online(ape_socket *socket)
{
    return (socket && socket->states.state == APE_SOCKET_ST_ONLINE);
}

int APE_socket_is_broken(ape_socket *socket)
{
    return (socket->states.flags & APE_SOCKET_BROKEN) != 0;
}

static int ape_socket_do_jobs(ape_socket *socket)
{
    int njobsdone = 0;

#if defined(IOV_MAX)
    const size_t max_chunks = IOV_MAX;
#elif defined(MAX_IOVEC)
    const size_t max_chunks = MAX_IOVEC;
#elif defined(UIO_MAXIOV)
    const size_t max_chunks = UIO_MAXIOV;
#elif(defined(__FreeBSD__) && __FreeBSD_version < 500000) \
    || defined(__DragonFly__) || defined(__APPLE__)
    const size_t max_chunks = 1024;
#elif defined(_SC_IOV_MAX)
    const size_t max_chunks = sysconf(_SC_IOV_MAX);
#else
    const unsigned int max_chunks = 1024;
#endif
    ape_socket_jobs_t *job;
    struct iovec chunks[max_chunks];
    /* A datagram is what was given to one write */
    const size_t nchunks = socket->states.proto == APE_SOCKET_PT_UDP ? 1 : max_chunks;
    job = (ape_socket_jobs_t *)socket->jobs.head;

    while (job != NULL && (job->pool.flags & APE_SOCKET_JOB_ACTIVE)) {
        switch (job->pool.flags
                & ~(APE_POOL_ALL_FLAGS | APE_SOCKET_JOB_ACTIVE)) {
            case APE_SOCKET_JOB_WRITEV: {
                unsigned i;
                ssize_t n;
                ape_pool_list_t *plist = (ape_pool_list_t *)job->pool.ptr.data;
                ape_socket_packet_t *packet
                    = (ape_socket_packet_t *)plist->head;

                if (APE_SOCKET_ISSECURE(socket)) {
                    ERR_clear_error();

                    while (packet != NULL && packet->pool.ptr.data != NULL) {

                        if ((n = ape_ssl_write(socket->SSL.ssl,
                                               packet->pool.ptr.data,
                                               packet->len))
                            <= 0) {

                            unsigned long err
                                = SSL_get_error(socket->SSL.ssl->con, n);
                            switch (err) {
                                case SSL_ERROR_ZERO_RETURN:
                                    break;
                                case SSL_ERROR_WANT_WRITE:
                                case SSL_ERROR_WANT_READ:
                                    socket->SSL.need_write = 1;
                                    if (err == SSL_ERROR_WANT_WRITE) {
                                        ape_socket_full(socket);
                                    } else {
                                        socket->states.flags |= APE_SOCKET_WOULD_BLOCK;
                                    }
                                    return 0;
                                default:
                                    socket->states.flags |= APE_SOCKET_BROKEN;
                                    APE_socket_shutdown_now(socket);
                                    return 0;
                            }
                        }
                        /* What HTTPServer waits for before it asks for more */
                        socket->current_buffer_memory_bytes -= packet->len;

                        ape_socket_release_data(packet->pool.ptr.data,
                                                packet->data_type);
                        packet->pool.ptr.data = NULL;
                        packet = (ape_socket_packet_t *)ape_pool_head_to_queue(
                            plist);
                    }
                } else {

                chunk:
                    for (i = 0; packet != NULL && i < nchunks; i++) {
                        if (packet->pool.ptr.data == NULL) {
                            break;
                        }

                        chunks[i].iov_base
                            = (char *)packet->pool.ptr.data + packet->offset;
                        chunks[i].iov_len = packet->len - packet->offset;

                        packet = (ape_socket_packet_t *)packet->pool.next;
                    }

                rewrite:
                    if ((n = writev(socket->s.fd, chunks, i)) == -1) {
                        if (errno == EAGAIN) {
                            ape_socket_full(socket);
                            return 0;
                        } else if (errno == EINTR) {
                            goto rewrite;
                        } else {
                            APE_ERROR("libapenetwork", "[Socket] writev() IO error: disconnect\n");
                            socket->states.flags |= APE_SOCKET_BROKEN;
                            APE_socket_shutdown_now(socket);
                            return -1;
                        }
                    }
                    socket->current_buffer_memory_bytes -= n;

                    packet = (ape_socket_packet_t *)plist->head;

                    while (packet != NULL && packet->pool.ptr.data != NULL) {
                        n -= packet->len - packet->offset;

                        /* packet not finished */
                        if (n < 0) {
                            packet->offset = packet->len + n;
                            break;
                        }
                        ape_socket_release_data(packet->pool.ptr.data,
                                                packet->data_type);
                        packet->pool.ptr.data = NULL;

                        packet = (ape_socket_packet_t *)ape_pool_head_to_queue(
                            plist);

                        if (n == 0) {
                            break;
                        }
                    }

                    /* job not finished */
                    if (packet->pool.ptr.data != NULL) {
                        goto chunk;
                    }

                }

                break;
            }
            case APE_SOCKET_JOB_SENDFILE: {
                /* Job not finished */
                if (ape_socket_send_file(socket, job->pool.ptr.fd, &job->offset)
                        == -1
                    && errno == EAGAIN) {
                    ape_socket_full(socket);
                    return 0;
                }
                close(job->pool.ptr.fd);
                job->offset        = 0;
                job->pool.ptr.data = NULL;

                break;
            }

            case APE_SOCKET_JOB_SHUTDOWN:

                ape_shutdown(socket, SHUT_RDWR);

                return -1;
            default:
                break;
        }

        job->pool.flags &= ~APE_SOCKET_JOB_ACTIVE;
        njobsdone++;

        /*
            The jobs that wait are the ones from the head to the current
            slot. Once the last one is done the head is the current slot,
            which the next job takes. Otherwise the slot done goes after
            the spare ones, and the next job is the head. (Until 2026-12-20
            the slot done became the current one: the next write that had
            to wait went in a slot this loop never reached.)
        */
        if (job == (ape_socket_jobs_t *)socket->jobs.current) {
            break;
        }

        job = (ape_socket_jobs_t *)ape_pool_head_to_queue(&socket->jobs);
    }

    return njobsdone;
}

void ape_socket_drain(ape_socket *socket)
{
    if (!(socket->jobs.head->flags & APE_SOCKET_JOB_ACTIVE)) {
        return;
    }

    ape_socket_do_jobs(socket);

    /* The last job can be to close it */
    if (socket->states.state == APE_SOCKET_ST_ONLINE
        && !(socket->jobs.head->flags & APE_SOCKET_JOB_ACTIVE)
        && socket->callbacks.on_drain != NULL) {
        socket->callbacks.on_drain(socket, socket->ape, socket->callbacks.arg);
    }
}

static int ape_socket_queue_data(ape_socket *socket, unsigned char *data,
                                 size_t len, size_t offset,
                                 ape_socket_data_autorelease data_type)
{
    ape_socket_jobs_t *job;
    ape_socket_packet_t *packets;
    ape_pool_list_t *list;

    /* if the data is a local scoped data, copy it */
    data_type = (data_type == APE_DATA_STATIC ? APE_DATA_COPY : data_type);

    if (data_type == APE_DATA_COPY) {
        unsigned char *data_copy = malloc(len);
        memcpy(data_copy, data, len);
        data = data_copy;
    }

    job  = ape_socket_job_get_slot(socket, APE_SOCKET_JOB_WRITEV);
    list = job->pool.ptr.data;

    if (list == NULL) {
        list               = ape_socket_new_packet_queue(8);
        job->pool.ptr.data = list;
    }
    packets = (ape_socket_packet_t *)list->current;

    packets->pool.ptr.data = data;
    packets->len           = len;
    packets->offset        = offset;
    packets->data_type     = data_type;

    /* Always have spare slots */
    if (packets->pool.next == NULL) {
        ape_grow_pool(list, 8);
    }

    list->current = packets->pool.next;

    socket->current_buffer_memory_bytes += len - offset;

    return 0;
}


void APE_socket_set_verify(ape_socket *socket, int verify)
{
    socket->SSL.verify = (verify != 0);
}

const char *APE_socket_get_verify_error(ape_socket *socket)
{
    return APE_SOCKET_ISSECURE(socket)
               ? ape_ssl_get_verify_error(socket->SSL.ssl) : NULL;
}

int ape_socket_connected(void *arg)
{
    ape_socket *socket = (ape_socket *)arg;

    if (APE_SOCKET_ISSECURE(socket)) {
        socket->SSL.ssl
            = ape_ssl_init_con(socket->ape->ssl_global_ctx, socket->s.fd, 0);

        if (!ape_ssl_setup_client(socket->SSL.ssl, socket->SSL.hostname,
                                  socket->SSL.verify)) {
            ape_socket_destroy(socket);
            return 0;
        }
    }

    if (socket->callbacks.on_connected != NULL) {
        socket->callbacks.on_connected(socket, socket->ape,
                                       socket->callbacks.arg);
    }

    return 0;
}

int ape_socket_accept(ape_socket *socket)
{
    int fd;
    socklen_t sin_size = sizeof(struct sockaddr_in);
    struct sockaddr_in their_addr;
    ape_socket *client;

    while (1) { /* walk through backlog */
#ifdef __linux__
        fd = accept4(socket->s.fd, (struct sockaddr *)&their_addr, &sin_size,
                     SOCK_CLOEXEC);
#else
        fd = (int)accept(socket->s.fd, (struct sockaddr *)&their_addr,
                         &sin_size);
#endif

        if (fd == -1) {
            int err = SOCKERRNO;

            /* A client that left before it was accepted : the others wait
               behind it, and nothing would tell them again */
            if (err == EINTR || err == ECONNABORTED || err == ECONNRESET) {
                continue;
            }
            break;
        }

#ifndef __linux__
        setcloseonexec(fd);
#endif

        if ((client = APE_socket_new(socket->states.proto, fd, socket->ape))
            == NULL) {
            sclose(fd);
            continue;
        }

        memcpy(&client->sockaddr, &their_addr, sizeof(struct sockaddr_in));

        /* clients inherits server callbacks */
        client->callbacks = socket->callbacks;

        client->states.state = APE_SOCKET_ST_ONLINE;
        client->states.type  = APE_SOCKET_TP_CLIENT;

        if (APE_SOCKET_ISSECURE(socket)) {
            client->SSL.ssl
                = ape_ssl_init_con(socket->SSL.ssl, client->s.fd, 1);

            if (client->SSL.ssl == NULL) {
                APE_socket_remove_callbacks(client);
                ape_socket_destroy(client);
                continue;
            }
        }

        events_add((ape_event_descriptor *)client, EVENT_READ | EVENT_WRITE,
                   socket->ape);

        if (socket->callbacks.on_connect != NULL) {
            socket->callbacks.on_connect(socket, client, socket->ape,
                                         socket->callbacks.arg);
        }

        /* Closed by its callback */
        if (socket->states.state != APE_SOCKET_ST_ONLINE) {
            break;
        }
    }

    return 0;
}

int ape_socket_read_udp(ape_socket *server)
{
/* UDP packet can't exceed this size */
#define MAX_PACKET_SIZE_UDP 65535
    struct sockaddr_in address;
    socklen_t address_len = sizeof(struct sockaddr_in);

    /* And the final 0 */
    char buff[MAX_PACKET_SIZE_UDP + 1];
    int rlen = 0;

    /* A datagram can be empty, and the callback can close the socket */
    while (server->states.state == APE_SOCKET_ST_ONLINE
           && (rlen = recvfrom(server->s.fd, buff, MAX_PACKET_SIZE_UDP, 0,
                               (struct sockaddr *)&address, &address_len))
                  >= 0) {

        buff[rlen] = '\0';

        if (server->callbacks.on_message != NULL) {
            server->callbacks.on_message(server, server->ape,
                                         (unsigned char *)buff, rlen, &address,
                                         server->callbacks.arg);
        }
    }
#undef MAX_PACKET_SIZE_UDP

    return 1;
}

int ape_socket_write_udp(ape_socket *from, const char *data, size_t len,
                         const char *ip, uint16_t port)
{
    if (from->states.proto != APE_SOCKET_PT_UDP) {
        APE_WARN("libapenetwork",
            "[Socket] Trying to call sendto from a non UDP socket\n");
        return -1;
    }

    struct sockaddr_in addr;

    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = inet_addr(ip);
    memset(&(addr.sin_zero), '\0', 8);

    int ret = sendto(from->s.fd, data, len, 0, (struct sockaddr *)&addr,
                     sizeof(addr));

    if (ret == -1) {
        int err = SOCKERRNO;

        APE_WARN("libapenetwork", "[Socket] UDP I/O Error (%d): %s\n", err,
               strerror(err));

        if (err == EAGAIN) {
            APE_DEBUG("libapenetwork", "[Socket] EAGAIN on UDP sendto()\n");
        }
    }

    return ret;
}

static int ape_shutdown(ape_socket *socket, int rw)
{
    if (socket->states.state != APE_SOCKET_ST_ONLINE) {
        return 1;
    }

    if (APE_SOCKET_ISSECURE(socket)) {
        ape_ssl_shutdown(socket->SSL.ssl);
    }

    if (socket->states.proto != APE_SOCKET_PT_UDP) {
        shutdown(socket->s.fd, rw);
    }

    socket->states.state = APE_SOCKET_ST_SHUTDOWN;

    if (socket->states.type == APE_SOCKET_TP_SERVER) {
        ape_socket_destroy(socket);
    } else {
        ape_socket_destroy_async(socket);
    }
    return 1;
}

/* What a read gives at once to |on_read|, about */
#define APE_SOCKET_READ_PIECE (256 * 1024)
/* What is read from a socket before the others (and the timers) have their turn */
#define APE_SOCKET_READ_TURN_MAX (1024 * 1024)

static int ape_socket_read_more(void *arg)
{
    ape_socket *socket = (ape_socket *)arg;

    socket->read_timer = NULL;

    ape_socket_read(socket);

    return 0;
}

/*
    Fills |data_in| until there is a piece to give, or nothing left to read.
    Returns 1 if there can be more, 0 for the end of the stream, -1 when
    there is nothing for now, and -2 when the connection is lost.
*/
static int ape_socket_read_piece(ape_socket *socket)
{
    while (socket->data_in.used < APE_SOCKET_READ_PIECE) {
        ssize_t nread;

        buffer_prepare(&socket->data_in, 2048);

        if (APE_SOCKET_ISSECURE(socket)) {
            ERR_clear_error();

            nread = ape_ssl_read(socket->SSL.ssl,
                                 socket->data_in.data + socket->data_in.used,
                                 socket->data_in.size - socket->data_in.used);

            if (nread < 0) {
                switch (SSL_get_error(socket->SSL.ssl->con, nread)) {
                    case SSL_ERROR_ZERO_RETURN:
                        return 0;
                    case SSL_ERROR_WANT_WRITE:
                    case SSL_ERROR_WANT_READ:
                        return -1;
                    default:
                        if (ERR_GET_REASON(ERR_peek_error())
                            != SSL_R_UNEXPECTED_EOF_WHILE_READING) {
                            socket->states.flags |= APE_SOCKET_BROKEN;
                        }
                        return -2;
                }
            }
        } else {
            nread = sread(socket->s.fd,
                          socket->data_in.data + socket->data_in.used,
                          socket->data_in.size - socket->data_in.used);

            if (nread == -1) {
                int err = SOCKERRNO;

                if (err == EINTR) {
                    continue;
                }

                if (err == EAGAIN) {
                    return -1;
                }

                socket->states.flags |= APE_SOCKET_BROKEN;
                return -2;
            }
        }

        if (nread == 0) {
            return 0;
        }

        socket->data_in.used += nread;
    }

    return 1;
}

/*
    With TLS, a write can wait for something to be read (the handshake), and
    not for the socket to be writable : no event would say it is. Set again
    by the write that would still block.
*/
static void ape_socket_retry_write(ape_socket *socket)
{
    if (!socket->SSL.need_write
        || socket->states.state != APE_SOCKET_ST_ONLINE) {
        return;
    }

    socket->SSL.need_write = 0;
    socket->states.flags &= ~APE_SOCKET_WOULD_BLOCK;

    ape_socket_drain(socket);
}

void APE_socket_pause_read(ape_socket *socket)
{
    if (socket && socket->states.type != APE_SOCKET_TP_SERVER
        && socket->states.proto != APE_SOCKET_PT_UDP) {
        socket->states.flags |= APE_SOCKET_READ_PAUSED;
    }
}

void APE_socket_resume_read(ape_socket *socket)
{
    if (!socket || !(socket->states.flags & APE_SOCKET_READ_PAUSED)) {
        return;
    }

    socket->states.flags &= ~APE_SOCKET_READ_PAUSED;

    /*
        What came meanwhile was told already, and won't be again (or OpenSSL
        has it) : it's read without waiting for an event
    */
    if (socket->states.state == APE_SOCKET_ST_ONLINE
        && socket->read_timer == NULL) {
        socket->read_timer = APE_timer_create(socket->ape, 0,
                                              ape_socket_read_more, socket);
    }
}

/*
    Gives what came to |on_read|, by pieces : all of it at once made a buffer
    as big as what a fast peer sends while it's read, and the other sockets
    waited for its end.
*/
int ape_socket_read(ape_socket *socket)
{
    size_t total = 0;
    int more;

    ape_socket_retry_write(socket);

    if (socket->states.state != APE_SOCKET_ST_ONLINE
        || (socket->states.flags & APE_SOCKET_READ_PAUSED)) {
        return 0;
    }

    do {
        more = ape_socket_read_piece(socket);

        if (socket->data_in.used != 0) {
            size_t len = socket->data_in.used;

            total += len;

            if (socket->callbacks.on_read != NULL) {
                socket->callbacks.on_read(socket, socket->data_in.data, len,
                                          socket->ape, socket->callbacks.arg);
            }

            socket->data_in.used = 0;
        }

        /* Closed by its callback */
        if (socket->states.state != APE_SOCKET_ST_ONLINE) {
            return 0;
        }
    } while (more == 1 && total < APE_SOCKET_READ_TURN_MAX
             && !(socket->states.flags & APE_SOCKET_READ_PAUSED));

    if (more != -1 && (socket->states.flags & APE_SOCKET_READ_PAUSED)) {
        /* The rest, or the end, is found again by the read that resumes */
        return 0;
    }

    if (more == 1) {
        /* What is left was told already, and won't be again */
        if (socket->read_timer == NULL) {
            socket->read_timer = APE_timer_create(socket->ape, 0,
                                                  ape_socket_read_more, socket);
        }

        return 0;
    }

    if (more == -1) {
        /* The handshake can have ended in this read */
        ape_socket_retry_write(socket);
        return 0;
    }

    if (more == -2) {
        if (APE_SOCKET_ISSECURE(socket)) {
            APE_socket_shutdown_now(socket);
            return 0;
        }

        APE_ERROR("libapenetwork", "[Socket] Socket %d disconnected because of IO error\n",
                  socket->s.fd);
    } else if (APE_SOCKET_ISSECURE(socket)) {
        /*
            The server said it was done : so do we. OpenSSL forgets the
            session of a connection that ended without it, and the next one
            to this server would make a whole handshake
            (ape_ssl_session_new()).
        */
        ape_ssl_shutdown(socket->SSL.ssl);
    }

    ape_socket_destroy(socket);

    return -1;
}


static ape_socket_jobs_t *ape_socket_job_get_slot(ape_socket *socket, int type)
{
    ape_socket_jobs_t *jobs = (ape_socket_jobs_t *)socket->jobs.current;

    /* If we request a write job we can push the data to the iov list */
    if (type == APE_SOCKET_JOB_WRITEV
        && (jobs->pool.flags & APE_SOCKET_JOB_ACTIVE)
        && (jobs->pool.flags & APE_SOCKET_JOB_WRITEV)) {

        return jobs;
    }

    if (jobs->pool.flags & APE_SOCKET_JOB_ACTIVE) {
        jobs = (ape_socket_jobs_t *)(jobs == (ape_socket_jobs_t *)socket->jobs.queue
                                         ? ape_grow_pool(&socket->jobs, 2)
                                         : jobs->pool.next);

        socket->jobs.current = (ape_pool_t *)jobs;
    }

    /*
        A slot gets the type of its new job only (until 2026-12-20 it kept the
        one before too: a slot that sent a file then had to write was neither,
        and what it had to write was dropped). A slot that wrote keeps its
        list of packets, empty, which is only of use to another write.
    */
    if ((jobs->pool.flags & APE_SOCKET_JOB_WRITEV) && jobs->pool.ptr.data != NULL
        && type != APE_SOCKET_JOB_WRITEV) {

        ape_destroy_pool_list_with_cleaner((ape_pool_list_t *)jobs->pool.ptr.data,
                                           ape_socket_packet_pool_cleaner, socket);
    }

    if (!(jobs->pool.flags & APE_SOCKET_JOB_WRITEV)
        || type != APE_SOCKET_JOB_WRITEV) {
        jobs->pool.ptr.data = NULL;
    }

    jobs->pool.flags = (jobs->pool.flags & APE_POOL_ALL_FLAGS)
                       | APE_SOCKET_JOB_ACTIVE | type;

    return jobs;
}

static void ape_init_job_list(ape_pool_list_t *list, size_t n)
{
    ape_init_pool_list(list, sizeof(ape_socket_jobs_t), n);
}

static ape_pool_list_t *ape_socket_new_packet_queue(size_t n)
{
    return ape_new_pool_list(sizeof(ape_socket_packet_t), n);
}

