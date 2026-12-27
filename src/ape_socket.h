/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#ifndef __APE_SOCKET_H
#define __APE_SOCKET_H

#include "ape_common.h"
#include "ape_buffer.h"
#include "ape_pool.h"

#ifndef _WIN32
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <netdb.h>
#endif

#define APE_SOCKET_BACKLOG 511

/* get a ape_socket pointer from event returns */
#define APE_EVENT_SOCKET_PTR(attach) ((ape_socket *)attach)


#define APE_SOCKET_ISSECURE(socket) socket->SSL.issecure



/*
    The writes done while a socket is corked are gathered and sent at once
    (one packet, one TLS record) by APE_socket_uncork(). What is bigger than
    this is sent directly.
*/
#define APE_SOCKET_CORK_MAX_SIZE (64 * 1024)


enum ape_socket_flags
{
    APE_SOCKET_WOULD_BLOCK = (1 << 0),
    /* See APE_socket_pause_read() */
    APE_SOCKET_READ_PAUSED = (1 << 1),
    /* See APE_socket_is_broken() */
    APE_SOCKET_BROKEN = (1 << 2)
};

enum ape_socket_proto
{
    APE_SOCKET_PT_TCP,
    APE_SOCKET_PT_UDP,
    APE_SOCKET_PT_SSL,
    APE_SOCKET_PT_UNIX
};

enum ape_socket_type
{
    APE_SOCKET_TP_UNKNOWN,
    APE_SOCKET_TP_SERVER,
    APE_SOCKET_TP_CLIENT
};

enum ape_socket_state
{
    APE_SOCKET_ST_ONLINE,
    APE_SOCKET_ST_PROGRESS,
    APE_SOCKET_ST_PENDING,
    APE_SOCKET_ST_OFFLINE,
    APE_SOCKET_ST_SHUTDOWN
};

typedef enum _ape_socket_data_autorelease {
    APE_DATA_STATIC,
    APE_DATA_GLOBAL_STATIC,
    APE_DATA_AUTORELEASE,
    APE_DATA_OWN,
    APE_DATA_COPY
} ape_socket_data_autorelease;

typedef struct _ape_socket ape_socket;

typedef struct
{
    void (*on_read)(
        ape_socket *, const uint8_t *data, size_t len, ape_global *, void *arg);
    void (*on_disconnect)(ape_socket *, ape_global *, void *arg);
    void (*on_connect)(ape_socket *, ape_socket *, ape_global *, void *arg);
    void (*on_connected)(ape_socket *, ape_global *, void *arg);
    void (*on_message)(ape_socket *,
                       ape_global *,
                       const unsigned char *packet,
                       size_t len,
                       struct sockaddr_in *addr,
                       void *arg);
    /* What had to wait to be written was all given to the system : each time
       nothing waits anymore, however many writes and files it was */
    void (*on_drain)(ape_socket *, ape_global *, void *arg);
    void *arg;
} ape_socket_callbacks;

/* Jobs pool */
/* (1 << 0) is reserved */
#define APE_SOCKET_JOB_WRITEV (1 << 1)
#define APE_SOCKET_JOB_SENDFILE (1 << 2)
#define APE_SOCKET_JOB_SHUTDOWN (1 << 3)
#define APE_SOCKET_JOB_ACTIVE (1 << 4)

typedef struct _ape_socket_jobs_t
{
    ape_pool_t pool;
    off_t offset;
} ape_socket_jobs_t;


struct _ape_socket
{
    ape_event_descriptor s;
    buffer data_in;

    ape_pool_list_t jobs;

    struct sockaddr_in sockaddr;
    ape_socket_callbacks callbacks;

    void *ctx;  /* public pointer */
    ape_global *ape;

    ape_timer_t *delay_timer;
    /* Goes on reading what one turn left, see ape_socket_read() */
    ape_timer_t *read_timer;

    struct _ape_dns_cb_argv *dns_state;

    struct
    {
        uint8_t flags;
        uint8_t proto;
        uint8_t type;
        uint8_t state;
    } states;

    struct
    {
        struct _ape_ssl *ssl;
        char *hostname; /* client only, see ape_ssl_setup_client() */
        int need_write;
        uint8_t issecure;
        uint8_t verify; /* client only, 1 by default */
    } SSL;

    struct
    {
        unsigned char *data;
        size_t used;
        size_t size;
        /* APE_socket_cork() calls without their APE_socket_uncork() yet */
        int depth;
    } cork;

    uint16_t remote_port;
    uint16_t local_port;
    /* Written, and not taken by the system yet */
    size_t current_buffer_memory_bytes;
};

#define APE_SOCKET_FD(socket) socket->s.fd

typedef struct _ape_socket_packet
{
    /* inherit from ape_pool_t (same first sizeof(ape_pool_t) bytes
     * memory-print) */
    ape_pool_t pool;
    size_t len;
    size_t offset;
    ape_socket_data_autorelease data_type;
} ape_socket_packet_t;

#ifdef __cplusplus
extern "C" {
#endif

/*
    Verify the certificate of the server, for the secure sockets of clients. Enabled by
    default. Must be called before APE_socket_connect()
*/
void APE_socket_set_verify(ape_socket *socket, int verify);

/*
    Why the certificate of the server has been refused, or NULL. Can be used until the
    end of the on_disconnect callback
*/
const char *APE_socket_get_verify_error(ape_socket *socket);


ape_socket *APE_socket_new(uint8_t pt, int from, ape_global *ape);

void APE_socket_shutdown_delay(ape_socket *socket, int ms);
void APE_socket_shutdown(ape_socket *socket);
void APE_socket_shutdown_now(ape_socket *socket);
void APE_socket_remove_callbacks(ape_socket *socket);

int APE_socket_setTimeout(ape_socket *socket, sockopt_t secs);
int APE_socket_listen(ape_socket *socket,
                      uint16_t port,
                      const char *local_ip,
                      int defer_accept,
                      int reuse_port);
int APE_socket_connect(ape_socket *socket,
                       uint16_t port,
                       const char *remote_ip_host,
                       uint16_t localport);
int APE_socket_write(ape_socket *socket,
                     void *data,
                     size_t len,
                     ape_socket_data_autorelease data_type);
/*
    Gather the next writes, until APE_socket_uncork() : a message written in
    several parts (headers then body, a frame then its payload) is sent as
    one. Calls can be nested, the data is sent by the last uncork.
    The socket has TCP_NODELAY : without this, each write is a packet.
*/
void APE_socket_cork(ape_socket *socket);
void APE_socket_uncork(ape_socket *socket);
/*
    Stop reading (TCP, TLS and Unix sockets), for who can't take more for now :
    what comes waits in the system, whose buffer once full makes the peer wait.
    Can be called from |on_read|, which isn't called again until
    APE_socket_resume_read(). Neither is |on_disconnect| when the peer closes :
    the end comes after what was sent before it. It's still called when this
    side closes, or can't write. Writing isn't changed. Does nothing for the
    sockets that listen.
*/
void APE_socket_pause_read(ape_socket *socket);
/* What waits is read from the loop, never from this call */
void APE_socket_resume_read(ape_socket *socket);
int APE_sendfile(ape_socket *socket, const char *file);
int APE_socket_is_online(ape_socket *socket);
/*
    For |on_disconnect| : the connection was lost (a reset, a write that
    failed), it isn't an end the peer chose. What it sent may be cut. TLS that
    ends without its closing alert isn't told as one : some servers never send it.
*/
int APE_socket_is_broken(ape_socket *socket);

uint16_t APE_socket_port(ape_socket *socket);
char *APE_socket_ipv4(ape_socket *socket);

int ape_socket_destroy(ape_socket *socket);
/* Writes what waits, then |on_drain| if there was some and none is left */
void ape_socket_drain(ape_socket *socket);
int ape_socket_accept(ape_socket *socket);
int ape_socket_read(ape_socket *socket);
int ape_socket_read_udp(ape_socket *socket);
int ape_socket_connected(void *arf);
int ape_socket_write_udp(ape_socket *from,
                         const char *data,
                         size_t len,
                         const char *ip,
                         uint16_t port);

#ifdef __cplusplus
}
#endif

#endif

