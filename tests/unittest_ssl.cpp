/*
   Copyright 2016 Nidium Inc. All rights reserved.
   Use of this source code is governed by a MIT license
   that can be found in the LICENSE file.
*/

#include <stdlib.h>
#include <string.h>

#include "unittest.h"

#include <ape_ssl.h>

TEST(SSL, Simple)
{
    ape_ssl_t *ssl;

    ape_ssl_library_init();

    ssl = NULL;
    ssl = ape_ssl_init_global_client_ctx();

    EXPECT_TRUE(ssl != NULL);
    EXPECT_TRUE(ssl->ctx != NULL);
    EXPECT_TRUE(ssl->con == NULL);

    ape_ssl_destroy(ssl);
}

/*
@TODO: ape_ssl_init_ctx
@TODO: ape_ssl_shutdown(sslCtx);
@TODO: ape_ssl_read
@TODO: ape_ssl_write
*/

#include <chrono>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include <ape_netlib.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#define raw_close(fd) closesocket(fd)
#define set_env(name, value) _putenv_s(name, value)
#else
#include <unistd.h>
#define raw_close(fd) close(fd)
#define set_env(name, value) setenv(name, value, 1)
#endif

/* A server with OpenSSL alone, on a thread, whose certificate is for "localhost" */
class tls_server
{
public:
    explicit tls_server(uint16_t port, int maxversion) : m_Port(port)
    {
        m_Key  = EVP_EC_gen("P-256");
        m_Cert = X509_new();
        X509_set_version(m_Cert, X509_VERSION_3);
        ASN1_INTEGER_set(X509_get_serialNumber(m_Cert), 1);
        X509_gmtime_adj(X509_getm_notBefore(m_Cert), -3600);
        X509_gmtime_adj(X509_getm_notAfter(m_Cert), 3600);
        X509_set_pubkey(m_Cert, m_Key);

        X509_NAME *name = X509_NAME_new();
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   (const unsigned char *)"localhost", -1, -1, 0);
        X509_set_subject_name(m_Cert, name);
        X509_set_issuer_name(m_Cert, name);
        X509_NAME_free(name);
        extension(NID_subject_alt_name, "DNS:localhost");
        extension(NID_basic_constraints, "critical,CA:TRUE");
        X509_sign(m_Cert, m_Key, EVP_sha256());

        /* What the client trusts */
        std::string file = (std::filesystem::temp_directory_path() / "nidium-tls-test.pem").string();
        BIO *bio         = BIO_new_file(file.c_str(), "w");
        PEM_write_bio_X509(bio, m_Cert);
        BIO_free(bio);
        set_env("SSL_CERT_FILE", file.c_str());

        m_Ctx = SSL_CTX_new(TLS_server_method());
        SSL_CTX_use_certificate(m_Ctx, m_Cert);
        SSL_CTX_use_PrivateKey(m_Ctx, m_Key);
        SSL_CTX_set_max_proto_version(m_Ctx, maxversion);
        /* The next connection has nothing else to resume */
        SSL_CTX_set_num_tickets(m_Ctx, 1);

        struct sockaddr_in addr;
        int one = 1;

        m_Listen = (int)socket(AF_INET, SOCK_STREAM, 0);
        setsockopt(m_Listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        memset(&addr, 0, sizeof(addr));
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        EXPECT_EQ(bind(m_Listen, (struct sockaddr *)&addr, sizeof(addr)), 0);
        EXPECT_EQ(listen(m_Listen, 5), 0);
    }

    ~tls_server()
    {
        raw_close(m_Listen);
        SSL_CTX_free(m_Ctx);
        X509_free(m_Cert);
        EVP_PKEY_free(m_Key);
    }

    /*
        Says "hello" to |count| clients, one after the other, before they say anything.
        |first| : closes, or waits for the client to close.
    */
    void serve(int count, bool first)
    {
        for (int i = 0; i < count; i++) {
            int fd   = (int)accept(m_Listen, NULL, NULL);
            SSL *ssl = SSL_new(m_Ctx);
            char data[16];

            SSL_set_fd(ssl, fd);
            if (SSL_accept(ssl) == 1) {
                resumed += SSL_session_reused(ssl);
                SSL_write(ssl, "hello", 5);
                if (!first) {
                    SSL_read(ssl, data, sizeof(data));
                }
                SSL_shutdown(ssl);
            }
            SSL_free(ssl);
            raw_close(fd);
        }
    }

    /* Says "hello" to one client, then takes what it sends until it closes */
    void receive()
    {
        int fd   = (int)accept(m_Listen, NULL, NULL);
        SSL *ssl = SSL_new(m_Ctx);
        std::vector<uint8_t> data(65536);
        int len;

        SSL_set_fd(ssl, fd);
        if (SSL_accept(ssl) == 1) {
            SSL_write(ssl, "hello", 5);
            /* The client finds its socket full */
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            while ((len = SSL_read(ssl, data.data(), (int)data.size())) > 0) {
                for (int i = 0; i < len; i++) {
                    ordered = ordered && data[i] == (uint8_t)((received + i) % 251);
                }
                received += len;
            }
        }
        SSL_free(ssl);
        raw_close(fd);
    }

    /* Sends |size| bytes to one client, then closes */
    void send(size_t size)
    {
        int fd   = (int)accept(m_Listen, NULL, NULL);
        SSL *ssl = SSL_new(m_Ctx);
        std::vector<uint8_t> data(251 * 16);
        size_t sent = 0;

        for (size_t i = 0; i < data.size(); i++) {
            data[i] = (uint8_t)(i % 251);
        }

        SSL_set_fd(ssl, fd);
        if (SSL_accept(ssl) == 1) {
            while (sent < size && SSL_write(ssl, data.data(), (int)data.size()) > 0) {
                sent += data.size();
            }
            SSL_shutdown(ssl);
        }
        SSL_free(ssl);
        raw_close(fd);
    }

    int resumed     = 0;
    size_t received = 0;
    bool ordered    = true;

private:
    void extension(int nid, const char *value)
    {
        X509V3_CTX ctx;
        X509V3_set_ctx(&ctx, m_Cert, m_Cert, NULL, NULL, 0);
        X509_EXTENSION *ext = X509V3_EXT_nconf_nid(NULL, &ctx, nid, value);
        X509_add_ext(m_Cert, ext, -1);
        X509_EXTENSION_free(ext);
    }

    uint16_t m_Port;
    int m_Listen;
    EVP_PKEY *m_Key;
    X509 *m_Cert;
    SSL_CTX *m_Ctx;
};

struct tls_test {
    ape_global *ape;
    uint16_t port;
    int left;
    bool closes;
    std::string received;
    std::string error;
};

static void tls_connect(struct tls_test *t);

static int tls_next(void *arg)
{
    tls_connect((struct tls_test *)arg);

    return 0;
}

static int tls_timeout(void *arg)
{
    ((struct tls_test *)arg)->error += " timeout";
    APE_loop_stop();

    return 0;
}

static void tls_read(ape_socket *s, const uint8_t *data, size_t len,
                     ape_global *ape, void *arg)
{
    struct tls_test *t = (struct tls_test *)arg;

    t->received.append((const char *)data, len);
    if (t->closes) {
        APE_socket_shutdown(s);
    }
}

static void tls_closed(ape_socket *s, ape_global *ape, void *arg)
{
    struct tls_test *t = (struct tls_test *)arg;
    const char *error  = APE_socket_get_verify_error(s);

    if (error) {
        t->error += error;
    }

    if (--t->left > 0) {
        /* Once this connection is freed */
        APE_timer_create(ape, 10, tls_next, t);
    } else {
        APE_loop_stop();
    }
}

static void tls_connect(struct tls_test *t)
{
    ape_socket *s = APE_socket_new(APE_SOCKET_PT_SSL, 0, t->ape);

    s->callbacks.on_read       = tls_read;
    s->callbacks.on_disconnect = tls_closed;
    s->callbacks.arg           = t;
    EXPECT_NE(APE_socket_connect(s, t->port, "localhost", 0), -1);
}

/*
    Connections one after the other to a server that speaks first : each has its
    greeting (nothing else starts the handshake), and all but the first one
    resume the session of the one before, whoever closes.
*/
static void tls_run(uint16_t port, int version, bool serverfirst)
{
    const int count = 4;
    tls_server server(port, version);
    struct tls_test t;

    t.ape    = APE_init();
    t.port   = port;
    t.left   = count;
    t.closes = !serverfirst;

    std::thread thread([&] { server.serve(count, serverfirst); });

    tls_connect(&t);
    APE_timer_create(t.ape, 5000, tls_timeout, &t);
    ape_running = 1;
    APE_loop_run(t.ape);

    EXPECT_EQ(t.error, "");
    if (t.error.empty()) {
        thread.join();
    } else {
        thread.detach();
        FAIL();
    }

    EXPECT_EQ(t.received, "hellohellohellohello");
    EXPECT_EQ(server.resumed, count - 1);

    APE_destroy(t.ape);
}

TEST(SSL, ResumedWhenTheServerCloses)
{
    tls_run(27351, TLS1_2_VERSION, true);
    tls_run(27352, TLS1_3_VERSION, true);
}

TEST(SSL, ResumedWhenTheClientCloses)
{
    tls_run(27353, TLS1_2_VERSION, false);
    tls_run(27354, TLS1_3_VERSION, false);
}

static const size_t tls_upload_size = 16 * 1024 * 1024;

static void tls_upload(ape_socket *s, const uint8_t *data, size_t len,
                       ape_global *ape, void *arg)
{
    std::vector<uint8_t> chunk(65536);
    size_t sent = 0;

    while (sent < tls_upload_size) {
        for (size_t i = 0; i < chunk.size(); i++) {
            chunk[i] = (uint8_t)((sent + i) % 251);
        }
        APE_socket_write(s, chunk.data(), chunk.size(), APE_DATA_COPY);
        sent += chunk.size();
    }

    APE_socket_shutdown(s);
}

// More than the socket takes : the rest leaves as it has room again
TEST(SSL, Upload)
{
    tls_server server(27357, TLS1_3_VERSION);
    struct tls_test t;

    t.ape  = APE_init();
    t.port = 27357;
    t.left = 1;

    std::thread thread([&] { server.receive(); });

    ape_socket *s              = APE_socket_new(APE_SOCKET_PT_SSL, 0, t.ape);
    s->callbacks.on_read       = tls_upload;
    s->callbacks.on_disconnect = tls_closed;
    s->callbacks.arg           = &t;
    ASSERT_NE(APE_socket_connect(s, t.port, "localhost", 0), -1);

    APE_timer_create(t.ape, 5000, tls_timeout, &t);
    ape_running = 1;
    APE_loop_run(t.ape);
    /* Closes what is left, or the thread would wait for it */
    APE_timers_destroy_all(t.ape);

    EXPECT_EQ(t.error, "");
    thread.join();

    EXPECT_EQ(server.received, tls_upload_size);
    EXPECT_TRUE(server.ordered);

    APE_destroy(t.ape);
}

struct tls_pause {
    ape_socket *socket;
    size_t received;
    bool ordered;
    bool paused;
    int late;
    bool closed;
};

static int tls_resume(void *arg)
{
    struct tls_pause *t = (struct tls_pause *)arg;

    t->paused = false;
    APE_socket_resume_read(t->socket);

    return 0;
}

static void tls_pause_read(ape_socket *s, const uint8_t *data, size_t len,
                           ape_global *ape, void *arg)
{
    struct tls_pause *t = (struct tls_pause *)arg;

    t->late += t->paused;
    for (size_t i = 0; i < len; i++) {
        t->ordered = t->ordered && data[i] == (uint8_t)((t->received + i) % 251);
    }
    t->received += len;
    t->paused = true;
    APE_socket_pause_read(s);
    APE_timer_create(ape, 2, tls_resume, t);
}

static void tls_pause_closed(ape_socket *s, ape_global *ape, void *arg)
{
    struct tls_pause *t = (struct tls_pause *)arg;

    t->late += t->paused;
    t->closed = true;
    APE_loop_stop();
}

static int tls_pause_timeout(void *arg)
{
    APE_loop_stop();

    return 0;
}

// What OpenSSL decrypted before the pause has no event of its own
TEST(SSL, PauseRead)
{
    const size_t size = 251 * 16 * 2000;
    tls_server server(27361, TLS1_3_VERSION);
    struct tls_pause t = { NULL, 0, true, false, 0, false };
    ape_global *ape    = APE_init();

    std::thread thread([&] { server.send(size); });

    ape_socket *s              = APE_socket_new(APE_SOCKET_PT_SSL, 0, ape);
    s->callbacks.on_read       = tls_pause_read;
    s->callbacks.on_disconnect = tls_pause_closed;
    s->callbacks.arg           = &t;
    t.socket                   = s;
    ASSERT_NE(APE_socket_connect(s, 27361, "localhost", 0), -1);

    APE_timer_create(ape, 10000, tls_pause_timeout, NULL);
    ape_running = 1;
    APE_loop_run(ape);

    EXPECT_TRUE(t.closed);
    if (!t.closed) {
        thread.detach();
        FAIL();
    }
    thread.join();

    EXPECT_EQ(t.received, size);
    EXPECT_TRUE(t.ordered);
    EXPECT_EQ(t.late, 0);

    APE_destroy(ape);
}
