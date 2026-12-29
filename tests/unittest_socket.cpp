/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_netlib.h>
#include <ape_socket.h>


TEST(Socket, Simple)
{
    ape_global *g_ape;
    ape_socket *socket;
    int ret;
    int proto;

    proto       = APE_SOCKET_PT_TCP;
    g_ape       = APE_init();
    ape_running = g_ape->is_running = 0;
    socket = NULL;

    socket = APE_socket_new(proto, 0, g_ape);
    EXPECT_TRUE(socket != NULL);
    EXPECT_EQ(socket->ape, g_ape);
    EXPECT_TRUE(socket->s.fd != 0);
    EXPECT_EQ(socket->s.type, APE_EVENT_SOCKET);
    EXPECT_EQ(socket->states.type, APE_SOCKET_TP_UNKNOWN);
    EXPECT_EQ(socket->states.state, APE_SOCKET_ST_PENDING);
    EXPECT_EQ(socket->states.proto, proto);
    EXPECT_TRUE(socket->ctx == NULL);
    EXPECT_TRUE(socket->dns_state == NULL);
    EXPECT_TRUE(socket->callbacks.on_read == NULL);
    EXPECT_TRUE(socket->callbacks.on_disconnect == NULL);
    EXPECT_TRUE(socket->callbacks.on_connect == NULL);
    EXPECT_TRUE(socket->callbacks.on_connected == NULL);
    EXPECT_TRUE(socket->callbacks.on_message == NULL);
    EXPECT_TRUE(socket->callbacks.on_drain == NULL);
    EXPECT_TRUE(socket->callbacks.arg == NULL);
    EXPECT_EQ(socket->remote_port, 0);
    EXPECT_EQ(socket->local_port, 0);

    ret = ape_socket_destroy(socket);
    EXPECT_EQ(ret, 0);

    APE_destroy(g_ape);
}


#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <thread>
#include <string>
#include <vector>
#ifndef _WIN32
#include <netinet/tcp.h>
#endif
#include <ape_events_loop.h>

struct cork_test {
    // What the server got at each read
    std::vector<std::string> reads;
    std::string all;
    size_t expected;
    int mode;
    int nodelay;
};

static int cork_stop(void *arg)
{
    APE_loop_stop();

    return 0;
}

static void cork_server_read(ape_socket *client, const uint8_t *data, size_t len,
                             ape_global *ape, void *arg)
{
    struct cork_test *t = (struct cork_test *)arg;

    t->reads.push_back(std::string((const char *)data, len));
    t->all.append((const char *)data, len);

    if (t->all.size() >= t->expected) {
        APE_loop_stop();
    }
}

static void cork_client_connected(ape_socket *s, ape_global *ape, void *arg)
{
    struct cork_test *t = (struct cork_test *)arg;
    socklen_t optlen    = sizeof(t->nodelay);

    getsockopt(s->s.fd, IPPROTO_TCP, TCP_NODELAY, &t->nodelay, &optlen);

    if (t->mode == 0) {
        // Three writes, one packet
        APE_socket_cork(s);
        APE_socket_write(s, (void *)"5\r\n", 3, APE_DATA_STATIC);
        APE_socket_write(s, strdup("hello"), 5, APE_DATA_AUTORELEASE);

        // Nothing is sent before the uncork
        EXPECT_EQ(s->cork.used, 8u);

        APE_socket_cork(s);
        APE_socket_write(s, (void *)"\r\n", 2, APE_DATA_COPY);
        APE_socket_uncork(s);

        EXPECT_EQ(s->cork.used, 10u);

        APE_socket_uncork(s);

        EXPECT_EQ(s->cork.used, 0u);
    } else {
        // More than what is gathered : everything arrives, in order
        std::string big(300000, 'x');

        for (size_t i = 0; i < big.size(); i++) {
            big[i] = 'a' + (i % 26);
        }

        APE_socket_cork(s);
        APE_socket_write(s, (void *)"<", 1, APE_DATA_STATIC);
        APE_socket_write(s, (void *)big.data(), 40000, APE_DATA_COPY);
        APE_socket_write(s, (void *)(big.data() + 40000), 40000, APE_DATA_COPY);
        APE_socket_write(s, (void *)(big.data() + 80000), 220000,
                         APE_DATA_COPY);
        APE_socket_write(s, (void *)">", 1, APE_DATA_STATIC);
        APE_socket_uncork(s);
    }
}

static void cork_run(struct cork_test *t, uint16_t port)
{
    ape_global *g_ape = APE_init();
    ape_socket *server, *client;

    server = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    server->callbacks.on_read = cork_server_read;
    server->callbacks.arg     = t;

    ASSERT_NE(APE_socket_listen(server, port, "127.0.0.1", 0, 1), -1);

    client = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    client->callbacks.on_connected = cork_client_connected;
    client->callbacks.arg          = t;

    ASSERT_NE(APE_socket_connect(client, port, "127.0.0.1", 0), -1);

    APE_timer_create(g_ape, 3000, cork_stop, NULL);

    ape_running = 1;
    APE_loop_run(g_ape);

    APE_destroy(g_ape);
}

// The parts of a message written while the socket is corked are sent as one packet
TEST(Socket, Cork)
{
    struct cork_test t;

    t.mode     = 0;
    t.expected = 10;
    t.nodelay  = 0;

    cork_run(&t, 27311);

    EXPECT_NE(t.nodelay, 0);
    EXPECT_EQ(t.all, "5\r\nhello\r\n");
    EXPECT_EQ(t.reads.size(), 1u);
}

TEST(Socket, CorkBigData)
{
    struct cork_test t;

    t.mode     = 1;
    t.expected = 300002;
    t.nodelay  = 0;

    cork_run(&t, 27312);

    ASSERT_EQ(t.all.size(), 300002u);
    EXPECT_EQ(t.all[0], '<');
    EXPECT_EQ(t.all[300001], '>');

    bool ordered = true;

    for (size_t i = 0; i < 300000; i++) {
        if (t.all[i + 1] != (char)('a' + (i % 26))) {
            ordered = false;
            break;
        }
    }

    EXPECT_TRUE(ordered);
}

struct listen_test
{
    int accepted;
    int disconnected;
};

static void listen_accepted(ape_socket *server,
                            ape_socket *client,
                            ape_global *ape,
                            void *arg)
{
    ((struct listen_test *)arg)->accepted++;
    APE_loop_stop();
}

static void listen_disconnected(ape_socket *s, ape_global *ape, void *arg)
{
    ((struct listen_test *)arg)->disconnected++;
    APE_loop_stop();
}

/*
    A listen that fails (its port is taken) closes the descriptor of the
    socket, which is still to destroy by who made it. Destroying it must not
    close that number again : the system gave it to the next descriptor the
    process opened, here the socket of a server that then never hears of its
    clients.
*/
TEST(Socket, ListenThatFailsClosesItsDescriptorOnce)
{
    struct listen_test t = { 0, 0 };
    ape_global *g_ape    = APE_init();

    ape_socket *first = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    ASSERT_NE(APE_socket_listen(first, 27341, "127.0.0.1", 0, 0), -1);

    ape_socket *failed = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    ASSERT_EQ(APE_socket_listen(failed, 27341, "127.0.0.1", 0, 0), -1);

    ape_socket *server            = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    server->callbacks.on_connect = listen_accepted;
    server->callbacks.arg        = &t;
    ASSERT_NE(APE_socket_listen(server, 27342, "127.0.0.1", 0, 0), -1);

    APE_socket_shutdown_now(failed);

    ape_socket *client               = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    client->callbacks.on_disconnect = listen_disconnected;
    client->callbacks.arg           = &t;
    ASSERT_NE(APE_socket_connect(client, 27342, "127.0.0.1", 0), -1);

    APE_timer_create(g_ape, 5000, cork_stop, NULL);

    ape_running = 1;
    APE_loop_run(g_ape);

    EXPECT_EQ(t.accepted, 1);
    EXPECT_EQ(t.disconnected, 0);

    APE_destroy(g_ape);
}

struct run_sockets_test
{
    ape_socket *accepted;
    int connected;
    int other_connected;
    int timer_ran;
    std::string received;
};

static void run_sockets_accept(ape_socket *server,
                               ape_socket *client,
                               ape_global *ape,
                               void *arg)
{
    ((struct run_sockets_test *)arg)->accepted = client;
}

static void run_sockets_read(ape_socket *client,
                             const uint8_t *data,
                             size_t len,
                             ape_global *ape,
                             void *arg)
{
    ((struct run_sockets_test *)arg)->received.append((const char *)data, len);
}

static void run_sockets_connected(ape_socket *s, ape_global *ape, void *arg)
{
    ((struct run_sockets_test *)arg)->connected = 1;
    APE_socket_write(s, (void *)"ping", 4, APE_DATA_STATIC);
}

static void run_sockets_other_connected(ape_socket *s,
                                        ape_global *ape,
                                        void *arg)
{
    ((struct run_sockets_test *)arg)->other_connected = 1;
}

static int run_sockets_timer(void *arg)
{
    ((struct run_sockets_test *)arg)->timer_ran = 1;

    return 0;
}

// Only the sockets given are handled : neither the timers nor the other sockets
TEST(Socket, RunSockets)
{
    struct run_sockets_test t;
    ape_global *g_ape = APE_init();
    ape_socket *server, *client, *other, *otherclient;

    t.accepted        = NULL;
    t.connected       = 0;
    t.other_connected = 0;
    t.timer_ran       = 0;

    server                       = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    server->callbacks.on_connect = run_sockets_accept;
    server->callbacks.on_read    = run_sockets_read;
    server->callbacks.arg        = &t;
    ASSERT_NE(APE_socket_listen(server, 27321, "127.0.0.1", 0, 1), -1);

    other = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    ASSERT_NE(APE_socket_listen(other, 27322, "127.0.0.1", 0, 1), -1);

    client = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    client->callbacks.on_connected = run_sockets_connected;
    client->callbacks.arg          = &t;
    ASSERT_NE(APE_socket_connect(client, 27321, "127.0.0.1", 0), -1);

    otherclient = APE_socket_new(APE_SOCKET_PT_TCP, 0, g_ape);
    otherclient->callbacks.on_connected = run_sockets_other_connected;
    otherclient->callbacks.arg          = &t;
    ASSERT_NE(APE_socket_connect(otherclient, 27322, "127.0.0.1", 0), -1);

    APE_timer_create(g_ape, 1, run_sockets_timer, &t);

    for (int i = 0; i < 100 && t.received.size() < 4; i++) {
        ape_socket *sockets[3] = { server, client, t.accepted };

        EXPECT_GE(APE_loop_run_sockets(g_ape, sockets, t.accepted ? 3 : 2, 50),
                  0);
    }

    EXPECT_EQ(t.connected, 1);
    EXPECT_TRUE(t.accepted != NULL);
    EXPECT_EQ(t.received, "ping");

    // The rest waited
    EXPECT_EQ(t.timer_ran, 0);
    EXPECT_EQ(t.other_connected, 0);

    // Nothing to do : the time runs out
    {
        ape_socket *sockets[2] = { server, client };
        auto start             = std::chrono::steady_clock::now();

        EXPECT_EQ(APE_loop_run_sockets(g_ape, sockets, 2, 60), 0);
        EXPECT_GE(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - start)
                      .count(),
                  40);
    }

    // No socket : nothing to wait for
    EXPECT_EQ(APE_loop_run_sockets(g_ape, NULL, 0, 1000), 0);

    // The loop then handles what waited
    APE_timer_create(g_ape, 300, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(g_ape);

    EXPECT_EQ(t.timer_ran, 1);
    EXPECT_EQ(t.other_connected, 1);

    APE_destroy(g_ape);
}

struct churn_test
{
    ape_socket *server;
    int toConnect;
    int toClose;
    int accepted;
    int closed;
    int echoed;
    std::string received;
};

static void churn_accept(ape_socket *server,
                         ape_socket *client,
                         ape_global *ape,
                         void *arg)
{
    ((struct churn_test *)arg)->accepted++;
}

static void churn_server_read(ape_socket *client,
                              const uint8_t *data,
                              size_t len,
                              ape_global *ape,
                              void *arg)
{
    APE_socket_write(client, (void *)data, len, APE_DATA_COPY);
}

static void churn_connect(struct churn_test *t, ape_global *ape);

static void churn_connected(ape_socket *s, ape_global *ape, void *arg)
{
    APE_socket_write(s, (void *)"ping", 4, APE_DATA_STATIC);
}

/* Closed in the callback of its own event */
static void churn_client_read(ape_socket *s,
                              const uint8_t *data,
                              size_t len,
                              ape_global *ape,
                              void *arg)
{
    struct churn_test *t = (struct churn_test *)arg;

    t->received.append((const char *)data, len);
    t->echoed++;
    APE_socket_shutdown_now(s);
}

static void churn_client_closed(ape_socket *s, ape_global *ape, void *arg)
{
    struct churn_test *t = (struct churn_test *)arg;

    t->closed++;

    if (t->toConnect > 0) {
        churn_connect(t, ape);
    } else if (t->closed == t->toClose) {
        APE_loop_stop();
    }
}

static void churn_connect(struct churn_test *t, ape_global *ape)
{
    ape_socket *client = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);

    t->toConnect--;
    client->callbacks.on_connected  = churn_connected;
    client->callbacks.on_read       = churn_client_read;
    client->callbacks.on_disconnect = churn_client_closed;
    client->callbacks.arg           = t;
    ASSERT_NE(APE_socket_connect(client, 27343, "127.0.0.1", 0), -1);
}

/*
    Connections that come and go, several at once : the descriptors (and what the
    events are told with) are used again while events of the ones before are pending
*/
TEST(Socket, ConnectionsThatComeAndGo)
{
    const int count  = 400;
    ape_global *ape  = APE_init();
    struct churn_test t;

    t.toConnect = t.toClose = count;
    t.accepted = t.closed = t.echoed = 0;

    t.server                       = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    t.server->callbacks.on_connect = churn_accept;
    t.server->callbacks.on_read    = churn_server_read;
    t.server->callbacks.arg        = &t;
    ASSERT_NE(APE_socket_listen(t.server, 27343, "127.0.0.1", 0, 0), -1);

    for (int i = 0; i < 20; i++) {
        churn_connect(&t, ape);
    }

    APE_timer_create(ape, 10000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(t.accepted, count);
    EXPECT_EQ(t.echoed, count);
    EXPECT_EQ(t.closed, count);
    EXPECT_EQ(t.received.size(), 4u * count);

    APE_destroy(ape);
}

static void refused_connected(ape_socket *s, ape_global *ape, void *arg)
{
    *(int *)arg = 1;
}

static void refused_closed(ape_socket *s, ape_global *ape, void *arg)
{
    *(int *)arg = 2;
    APE_loop_stop();
}

// A server that isn't there : told, and never as a connection
TEST(Socket, RefusedConnection)
{
    ape_global *ape = APE_init();
    int state       = 0;

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_connected  = refused_connected;
    client->callbacks.on_disconnect = refused_closed;
    client->callbacks.arg           = &state;
    ASSERT_NE(APE_socket_connect(client, 27344, "127.0.0.1", 0), -1);

    APE_timer_create(ape, 5000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(state, 2);

    APE_destroy(ape);
}

static void early_read(ape_socket *client,
                       const uint8_t *data,
                       size_t len,
                       ape_global *ape,
                       void *arg)
{
    ((std::string *)arg)->append((const char *)data, len);
    APE_loop_stop();
}

// What a client sent before it was accepted is read : no event says it came after
TEST(Socket, DataBeforeAccept)
{
    ape_global *ape = APE_init();
    std::string received;

    ape_socket *server        = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    server->callbacks.on_read = early_read;
    server->callbacks.arg     = &received;
    ASSERT_NE(APE_socket_listen(server, 27345, "127.0.0.1", 0, 0), -1);

    // The loop doesn't run : the system accepts the connection and keeps the data
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(27345);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    auto fd              = socket(AF_INET, SOCK_STREAM, 0);
    ASSERT_EQ(connect(fd, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(send(fd, "early", 5, 0), 5);

    APE_timer_create(ape, 3000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(received, "early");

#ifdef _WIN32
    closesocket(fd);
#else
    close(fd);
#endif
    APE_destroy(ape);
}

#ifdef _WIN32
#define raw_close(fd) closesocket(fd)
#else
#include <unistd.h>
#define raw_close(fd) close(fd)
#endif

// A socket of the system bound to 127.0.0.1, that the loop doesn't know
static auto raw_socket(int type, uint16_t port)
{
    auto fd = socket(AF_INET, type, 0);
    struct sockaddr_in addr;
    int one = 1;

#ifndef _WIN32
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif
    memset(&addr, 0, sizeof(addr));
    addr.sin_family      = AF_INET;
    addr.sin_port        = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bool bound = bind(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0;
    EXPECT_TRUE(bound);

    // Listening without a port, accept() would wait for ever
    if (bound && type == SOCK_STREAM) {
        EXPECT_EQ(listen(fd, 5), 0);
    }

    return fd;
}

// The server speaks first, before the loop knows that the connection is made
TEST(Socket, ServerThatSpeaksFirst)
{
    ape_global *ape = APE_init();
    std::string received;
    auto server = raw_socket(SOCK_STREAM, 27346);

    ape_socket *client        = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_read = early_read;
    client->callbacks.arg     = &received;
    ASSERT_NE(APE_socket_connect(client, 27346, "127.0.0.1", 0), -1);

    auto accepted = accept(server, NULL, NULL);
    ASSERT_EQ(send(accepted, "hello", 5, 0), 5);
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    APE_timer_create(ape, 1000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(received, "hello");

    raw_close(accepted);
    raw_close(server);
    APE_destroy(ape);
}

#ifndef _WIN32 /* Where it can be taken on all the addresses when it's only taken on one */
// A local port that is taken : an error, and not a connection that never ends
TEST(Socket, LocalPortTaken)
{
    ape_global *ape = APE_init();
    int state       = 0;
    auto server     = raw_socket(SOCK_STREAM, 27347);

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_disconnect = refused_closed;
    client->callbacks.arg           = &state;
    EXPECT_EQ(APE_socket_connect(client, 27347, "127.0.0.1", 27347), -1);
    EXPECT_EQ(state, 2);

    raw_close(server);
    APE_destroy(ape);
}
#endif

static void udp_connected(ape_socket *s, ape_global *ape, void *arg)
{
    APE_socket_cork(s);
    APE_socket_write(s, (void *)"first", 5, APE_DATA_STATIC);
    APE_socket_write(s, (void *)"second", 6, APE_DATA_STATIC);
    APE_socket_uncork(s);
    APE_loop_stop();
}

// What is gathered for a stream stays apart for datagrams
TEST(Socket, CorkedDatagrams)
{
    ape_global *ape = APE_init();
    auto receiver   = raw_socket(SOCK_DGRAM, 27348);
    char data[64];

    ape_socket *client             = APE_socket_new(APE_SOCKET_PT_UDP, 0, ape);
    client->callbacks.on_connected = udp_connected;
    ASSERT_NE(APE_socket_connect(client, 27348, "127.0.0.1", 0), -1);

    APE_timer_create(ape, 1000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    ASSERT_EQ(recv(receiver, data, sizeof(data), 0), 5);
    ASSERT_EQ(recv(receiver, data, sizeof(data), 0), 6);

    raw_close(receiver);
    APE_destroy(ape);
}

#ifndef _WIN32
// The path is longer than what fits in the address of an IP socket
TEST(Socket, UnixSocket)
{
    ape_global *ape  = APE_init();
    std::string path = (std::filesystem::temp_directory_path() / "nidium-a-long-name.sock").string();
    std::string received;
    struct sockaddr_un addr;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    ASSERT_LT(path.size(), sizeof(addr.sun_path));
    strcpy(addr.sun_path, path.c_str());
    unlink(path.c_str());

    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    ASSERT_EQ(bind(server, (struct sockaddr *)&addr, sizeof(addr)), 0);
    ASSERT_EQ(listen(server, 1), 0);

    ape_socket *client        = APE_socket_new(APE_SOCKET_PT_UNIX, 0, ape);
    client->callbacks.on_read = early_read;
    client->callbacks.arg     = &received;
    // No port
    ASSERT_NE(APE_socket_connect(client, 0, path.c_str(), 0), -1);

    int accepted = accept(server, NULL, NULL);
    ASSERT_EQ(send(accepted, "unix", 4, 0), 4);

    APE_timer_create(ape, 1000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(received, "unix");

    close(accepted);
    close(server);

    // One that doesn't fit is refused, not cut
    client = APE_socket_new(APE_SOCKET_PT_UNIX, 0, ape);
    EXPECT_EQ(APE_socket_connect(client, 0, std::string(200, 'a').c_str(), 0), -1);

    unlink(path.c_str());
    APE_destroy(ape);
}
#endif

struct turns_test {
    int turns;
    int writes;
    ape_socket *socket;
};

static void turns_begin(ape_global *ape, void *arg)
{
    ((struct turns_test *)arg)->turns++;
}

static void turns_connected(ape_socket *s, ape_global *ape, void *arg)
{
    ((struct turns_test *)arg)->socket = s;
}

static int turns_write(void *arg)
{
    struct turns_test *t = (struct turns_test *)arg;

    if (t->socket) {
        APE_socket_write(t->socket, (void *)"0123456789", 10, APE_DATA_STATIC);
        t->writes++;
    }
    if (t->writes == 50) {
        APE_loop_stop();
        return 0;
    }

    return 2;
}

// A write that the system took whole wakes the loop up for nothing (it did with kqueue)
TEST(Socket, WritesDontWakeTheLoop)
{
    ape_global *ape     = APE_init();
    struct turns_test t = { 0, 0, NULL };
    auto server         = raw_socket(SOCK_STREAM, 27355);

    ape_socket *client             = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_connected = turns_connected;
    client->callbacks.arg          = &t;
    ASSERT_NE(APE_socket_connect(client, 27355, "127.0.0.1", 0), -1);

    ape->turn.begin = turns_begin;
    ape->turn.arg   = &t;
    APE_timer_create(ape, 2, turns_write, &t);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(t.writes, 50);
    EXPECT_LT(t.turns, 75);

    raw_close(server);
    APE_destroy(ape);
}

struct flood_test {
    size_t received;
    size_t biggest;
    size_t in_turn;
    size_t most_in_turn;
    bool ordered;
};

static void flood_turn(ape_global *ape, void *arg)
{
    ((struct flood_test *)arg)->in_turn = 0;
}

static void flood_read(ape_socket *s, const uint8_t *data, size_t len,
                       ape_global *ape, void *arg)
{
    struct flood_test *t = (struct flood_test *)arg;

    for (size_t i = 0; i < len; i++) {
        t->ordered = t->ordered && data[i] == (uint8_t)((t->received + i) % 251);
    }
    t->received += len;
    t->in_turn += len;
    t->biggest      = std::max(t->biggest, len);
    t->most_in_turn = std::max(t->most_in_turn, t->in_turn);
}

static void flood_closed(ape_socket *s, ape_global *ape, void *arg)
{
    APE_loop_stop();
}

// A peer that sends faster than it's read : by pieces, a turn at a time, and all of it
TEST(Socket, ReadByPieces)
{
    const size_t total  = 40 * 1024 * 1024 + 7;
    ape_global *ape     = APE_init();
    struct flood_test t = { 0, 0, 0, 0, true };
    auto server         = raw_socket(SOCK_STREAM, 27356);

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_read       = flood_read;
    client->callbacks.on_disconnect = flood_closed;
    client->callbacks.arg           = &t;
    ASSERT_NE(APE_socket_connect(client, 27356, "127.0.0.1", 0), -1);

    std::thread sender([&] {
        auto fd = accept(server, NULL, NULL);
        std::vector<char> data(251 * 4096);
        size_t sent = 0;

        for (size_t i = 0; i < data.size(); i++) {
            data[i] = (char)(i % 251);
        }
        while (sent < total) {
            size_t from = sent % 251;
            auto n = send(fd, data.data() + from,
                          (int)std::min(data.size() - from, total - sent), 0);
            if (n <= 0) {
                break;
            }
            sent += n;
        }
        raw_close(fd);
    });

    ape->turn.begin = flood_turn;
    ape->turn.arg   = &t;
    APE_timer_create(ape, 10000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    sender.join();

    EXPECT_EQ(t.received, total);
    EXPECT_TRUE(t.ordered);
    EXPECT_LE(t.biggest, 512u * 1024);
    // An event and the timer that goes on can be in the same turn
    EXPECT_LE(t.most_in_turn, 3u * 1024 * 1024);

    raw_close(server);
    APE_destroy(ape);
}

struct pause_test {
    ape_socket *socket;
    std::string received;
    int reads;
    /* Told something while it was paused */
    int late;
    bool paused;
    bool closed;
};

static int pause_resume(void *arg)
{
    struct pause_test *t = (struct pause_test *)arg;

    t->paused = false;
    APE_socket_resume_read(t->socket);

    return 0;
}

/* Takes a piece, then nothing for some time */
static void pause_read(ape_socket *s, const uint8_t *data, size_t len,
                       ape_global *ape, void *arg)
{
    struct pause_test *t = (struct pause_test *)arg;

    t->late += t->paused;
    t->received.append((const char *)data, len);
    t->paused = true;
    APE_socket_pause_read(s);
    /* Long enough the first time for the peer to fill what the system keeps */
    APE_timer_create(ape, t->reads++ == 0 ? 200 : 1, pause_resume, t);
}

static void pause_closed(ape_socket *s, ape_global *ape, void *arg)
{
    struct pause_test *t = (struct pause_test *)arg;

    t->late += t->paused;
    t->closed = true;
    APE_loop_stop();
}

// Nothing is told to who paused, the peer has to wait, and all of it comes, then the end
TEST(Socket, PauseRead)
{
    const size_t total  = 32 * 1024 * 1024 + 7;
    ape_global *ape     = APE_init();
    struct pause_test t = { NULL, "", 0, 0, false, false };
    auto server         = raw_socket(SOCK_STREAM, 27358);
    std::atomic<size_t> sent(0);
    std::string data(total, 0);

    for (size_t i = 0; i < total; i++) {
        data[i] = (char)(i % 251);
    }

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_read       = pause_read;
    client->callbacks.on_disconnect = pause_closed;
    client->callbacks.arg           = &t;
    t.socket                        = client;
    ASSERT_NE(APE_socket_connect(client, 27358, "127.0.0.1", 0), -1);

    size_t sentPaused = 0;
    std::thread sender([&] {
        auto fd = accept(server, NULL, NULL);

        while (sent < total) {
            auto n = send(fd, data.data() + sent,
                          (int)std::min<size_t>(65536, total - sent), 0);
            if (n <= 0) {
                break;
            }
            sent += n;
        }
        raw_close(fd);
    });
    std::thread watcher([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        sentPaused = sent;
    });

    APE_timer_create(ape, 20000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    watcher.join();
    EXPECT_TRUE(t.closed);
    if (!t.closed) {
        sender.detach();
        FAIL();
    }
    sender.join();

    EXPECT_EQ(t.late, 0);
    EXPECT_LT(sentPaused, total);
    EXPECT_TRUE(t.received == data);

    raw_close(server);
    APE_destroy(ape);
}

// What was sent, and the end, wait for who paused before they came
TEST(Socket, PausedBeforeTheEnd)
{
    ape_global *ape     = APE_init();
    struct pause_test t = { NULL, "", 0, 0, true, false };
    auto server         = raw_socket(SOCK_STREAM, 27359);

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_read       = pause_read;
    client->callbacks.on_disconnect = pause_closed;
    client->callbacks.arg           = &t;
    t.socket                        = client;
    ASSERT_NE(APE_socket_connect(client, 27359, "127.0.0.1", 0), -1);
    APE_socket_pause_read(client);

    auto accepted = accept(server, NULL, NULL);
    ASSERT_EQ(send(accepted, "bye", 3, 0), 3);
    raw_close(accepted);

    APE_timer_create(ape, 50, pause_resume, &t);
    APE_timer_create(ape, 2000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_EQ(t.late, 0);
    EXPECT_EQ(t.received, "bye");
    EXPECT_TRUE(t.closed);

    raw_close(server);
    APE_destroy(ape);
}

struct drain_test {
    std::string file;
    size_t written;
    int drained;
    size_t waiting;
};

static void drain_connected(ape_socket *s, ape_global *ape, void *arg)
{
    struct drain_test *t = (struct drain_test *)arg;
    std::string data(1024 * 1024, 'a');

    /* Data, then a file and data that end in the same turn as it : three jobs */
    while (s->current_buffer_memory_bytes == 0) {
        APE_socket_write(s, (void *)data.data(), data.size(), APE_DATA_COPY);
        t->written += data.size();
    }
    APE_sendfile(s, t->file.c_str());
    APE_socket_write(s, (void *)"end", 3, APE_DATA_COPY);
    t->written += 4 + 3;
}

static void drain_done(ape_socket *s, ape_global *ape, void *arg)
{
    struct drain_test *t = (struct drain_test *)arg;

    t->drained++;
    t->waiting = s->current_buffer_memory_bytes;
    APE_socket_shutdown(s);
}

// Told once nothing waits, also when it was several jobs
TEST(Socket, Drain)
{
    ape_global *ape     = APE_init();
    struct drain_test t = { "", 0, 0, 1 };
    auto server         = raw_socket(SOCK_STREAM, 27360);

    t.file = (std::filesystem::temp_directory_path() / "ape_drain_test").string();
    FILE *f = fopen(t.file.c_str(), "wb");
    ASSERT_TRUE(f != NULL);
    fwrite("file", 1, 4, f);
    fclose(f);

    ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    client->callbacks.on_connected  = drain_connected;
    client->callbacks.on_drain      = drain_done;
    client->callbacks.on_disconnect = flood_closed;
    client->callbacks.arg           = &t;
    ASSERT_NE(APE_socket_connect(client, 27360, "127.0.0.1", 0), -1);

    size_t received = 0;
    std::thread reader([&] {
        auto fd = accept(server, NULL, NULL);
        std::vector<char> data(65536);

        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        for (;;) {
            auto n = recv(fd, data.data(), (int)data.size(), 0);
            if (n <= 0) {
                break;
            }
            received += n;
        }
        raw_close(fd);
    });

    APE_timer_create(ape, 5000, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);
    /* Closes what is left, or the thread would wait for it */
    APE_timers_destroy_all(ape);
    if (t.drained == 0) {
        reader.detach();
        FAIL();
    }
    reader.join();

    EXPECT_EQ(t.drained, 1);
    EXPECT_EQ(t.waiting, 0u);
    EXPECT_EQ(received, t.written);

    std::filesystem::remove(t.file);
    raw_close(server);
    APE_destroy(ape);
}

static void broken_closed(ape_socket *s, ape_global *ape, void *arg)
{
    *(int *)arg = APE_socket_is_broken(s);
    APE_loop_stop();
}

// A connection that was lost isn't an end the peer chose
TEST(Socket, Broken)
{
    auto server = raw_socket(SOCK_STREAM, 27362);

    for (int reset = 0; reset < 2; reset++) {
        ape_global *ape = APE_init();
        int broken      = -1;

        ape_socket *client              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
        client->callbacks.on_disconnect = broken_closed;
        client->callbacks.arg           = &broken;
        ASSERT_NE(APE_socket_connect(client, 27362, "127.0.0.1", 0), -1);

        auto accepted = accept(server, NULL, NULL);

        if (reset) {
            /* Closed with a reset */
            struct linger linger = { 1, 0 };

            setsockopt(accepted, SOL_SOCKET, SO_LINGER, (const char *)&linger,
                       sizeof(linger));
        }

        std::thread closer([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            raw_close(accepted);
        });

        APE_timer_create(ape, 2000, cork_stop, NULL);
        ape_running = 1;
        APE_loop_run(ape);
        closer.join();

        EXPECT_EQ(broken, reset);
        APE_destroy(ape);
    }

    raw_close(server);
}

static void listen_closed(ape_socket *s, ape_global *ape, void *arg)
{
    *(bool *)arg = true;
}

// Nothing to read : resumed, it was taken for a connection that ended
TEST(Socket, PauseAListeningSocket)
{
    ape_global *ape = APE_init();
    bool closed     = false;

    ape_socket *server              = APE_socket_new(APE_SOCKET_PT_TCP, 0, ape);
    server->callbacks.on_disconnect = listen_closed;
    server->callbacks.arg           = &closed;
    ASSERT_NE(APE_socket_listen(server, 27363, "127.0.0.1", 0, 0), -1);

    APE_socket_pause_read(server);
    APE_socket_resume_read(server);

    APE_timer_create(ape, 50, cork_stop, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_FALSE(closed);
    EXPECT_TRUE(APE_socket_is_online(server));

    server->callbacks.on_disconnect = NULL;
    APE_socket_shutdown_now(server);
    APE_destroy(ape);
}
