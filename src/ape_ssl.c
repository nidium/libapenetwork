#include "ape_ssl.h"
#include "ape_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#pragma comment(lib, "crypt32.lib")
#endif

/*
    aNULL : ciphers without authentication. The server doesn't need a certificate with
    them, so there would be nothing to verify.
*/
#define CIPHER_LIST "HIGH:!aNULL:!MD5"

/*
    Certificates of the authorities trusted by the system. The default paths of OpenSSL
    are the ones of its own installation, which doesn't exist when it's linked statically.
*/
static const char *ca_files[] = {
    "/etc/ssl/cert.pem",                                 /* macOS, Alpine, BSD */
    "/etc/ssl/certs/ca-certificates.crt",                /* Debian, Ubuntu, Arch */
    "/etc/pki/tls/certs/ca-bundle.crt",                  /* Fedora, RHEL */
    "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem", /* CentOS, RHEL */
    "/etc/ssl/ca-bundle.pem",                            /* openSUSE */
    NULL
};

void ape_ssl_library_init()
{
    /* The default settings load the error strings, the ciphers and digests */
    OPENSSL_init_ssl(0, NULL);
}

void ape_ssl_library_destroy()
{
    /* Since 1.1.0 OpenSSL frees its resources when the process exits */
}

static void ape_ssl_info_callback(const SSL *s, int where, int ret)
{
}

ape_ssl_t *ape_ssl_init_ctx(const char *cert, const char *key)
{
    ape_ssl_t *ssl = NULL;
    SSL_CTX *ctx   = SSL_CTX_new(TLS_server_method());

    if (ctx == NULL) {
        APE_ERROR("libapenetwork", "[SSL] Failed to init SSL ctx\n");
        return NULL;
    }

    ssl      = malloc(sizeof(*ssl));
    ssl->ctx = ctx;
    ssl->con = NULL;
    SSL_CTX_set_info_callback(ssl->ctx, ape_ssl_info_callback);
    SSL_CTX_set_options(ssl->ctx, SSL_OP_ALL);
    SSL_CTX_set_read_ahead(ssl->ctx, 1);

    /* see APE_socket_write() ape_socket.c */
    SSL_CTX_set_mode(ssl->ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);

    /* TODO: what for? */
    // SSL_CTX_set_read_ahead(ssl->ctx, 1);

    if (SSL_CTX_set_cipher_list(ssl->ctx, CIPHER_LIST) <= 0) {
        APE_ERROR("libapenetwork", "[SSL] Failed to set cipher\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }

    if (SSL_CTX_use_certificate_chain_file(ssl->ctx, cert) == 0) {
        APE_ERROR("libapenetwork", "[SSL] Failed to load cert\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }
    if (SSL_CTX_use_PrivateKey_file(ssl->ctx, (key != NULL ? key : cert),
                                    SSL_FILETYPE_PEM)
        == 0) {
        APE_ERROR("libapenetwork", "[SSL] Failed to load private key\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }

    if (SSL_CTX_check_private_key(ssl->ctx) == 0) {
        APE_ERROR("libapenetwork", "[SSL] Private key does not match the certificate public key\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }

    APE_ERROR("libapenetwork", "[SSL] New context\n");

    return ssl;
}

/*
    As usual with OpenSSL, the SSL_CERT_FILE and SSL_CERT_DIR environment variables
    replace the authorities of the system.
*/
#ifdef _WIN32
static int ape_ssl_load_windows_root_store(SSL_CTX *ctx)
{
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    X509_STORE *xstore = SSL_CTX_get_cert_store(ctx);
    PCCERT_CONTEXT cert = NULL;
    int loaded = 0;

    if (store == NULL || xstore == NULL) {
        if (store != NULL) {
            CertCloseStore(store, 0);
        }
        return 0;
    }

    while ((cert = CertEnumCertificatesInStore(store, cert)) != NULL) {
        const unsigned char *der = cert->pbCertEncoded;
        X509 *x509 = d2i_X509(NULL, &der, cert->cbCertEncoded);
        if (x509 != NULL) {
            if (X509_STORE_add_cert(xstore, x509) == 1) {
                loaded++;
            }
            X509_free(x509);
        }
    }

    CertCloseStore(store, 0);
    ERR_clear_error();
    return loaded;
}
#endif

static void ape_ssl_load_authorities(SSL_CTX *ctx)
{
    int i;
    const char *file = getenv(X509_get_default_cert_file_env());
    const char *dir  = getenv(X509_get_default_cert_dir_env());

    if (file != NULL || dir != NULL) {
        if (SSL_CTX_load_verify_locations(ctx, file, dir) != 1) {
            fprintf(stderr, "[SSL] Failed to load the certificates of %s\n",
                    file != NULL ? file : dir);
        }
    } else {
        int loaded = 0;
#ifdef _WIN32
        loaded = ape_ssl_load_windows_root_store(ctx) > 0;
#endif
        if (!loaded) {
            for (i = 0; ca_files[i] != NULL; i++) {
                if (SSL_CTX_load_verify_locations(ctx, ca_files[i], NULL) == 1) {
                    loaded = 1;
                    break;
                }
            }
        }

        if (!loaded) {
            fprintf(stderr, "[SSL] The certificates of the system haven't been found, "
                            "set SSL_CERT_FILE\n");
        }
    }

    /* Without any authority, every certificate is refused */
    ERR_clear_error();
}

ape_ssl_t *ape_ssl_init_global_client_ctx()
{
    ape_ssl_t *ssl = NULL;
    SSL_CTX *ctx   = SSL_CTX_new(TLS_client_method());

    ssl      = malloc(sizeof(*ssl));
    ssl->ctx = ctx;
    ssl->con = NULL;

    SSL_CTX_set_options(ssl->ctx, SSL_OP_ALL);
    SSL_CTX_set_read_ahead(ssl->ctx, 1);

    /* see APE_socket_write() ape_socket.c */
    SSL_CTX_set_mode(ssl->ctx, SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    // SSL_MODE_AUTO_RETRY

    SSL_CTX_set_min_proto_version(ssl->ctx, TLS1_2_VERSION);
    SSL_CTX_set_verify(ssl->ctx, SSL_VERIFY_PEER, NULL);

    if (SSL_CTX_set_cipher_list(ssl->ctx, CIPHER_LIST) <= 0) {
        APE_ERROR("libapenetwork", "[SSL] Failed to set cipher\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }

    return ssl;
}

ape_ssl_t *ape_ssl_init_con(ape_ssl_t *parent, int fd, int accept)
{
    if (parent == NULL) {
        return NULL;
    }
    ape_ssl_t *ssl = NULL;
    SSL_CTX *ctx   = parent->ctx;

    SSL *con = SSL_new(ctx);

    if (con == NULL) {
        return NULL;
    }

    if (accept) {
        SSL_set_accept_state(con);
    } else {
        SSL_set_connect_state(con);
    }

    if (SSL_set_fd(con, fd) != 1) {
        APE_ERROR("libapenetwork", "[SSL] Failed to set fd on ssl\n");
        SSL_free(con);
        return NULL;
    }

    // SSL_accept(con);

    ssl      = malloc(sizeof(*ssl));
    ssl->ctx = NULL;
    ssl->con = con;

    return ssl;
}

/*
    Must be called before the handshake. Tell which server is expected :
        - Its name is sent (SNI), most of the servers hosting several domains need it
        - Its certificate must be valid for this name, or this IP address, and be signed
          by a trusted authority. Unless |verify| is 0.

    Returns 0 on failure, the connection must not be used.
*/
int ape_ssl_setup_client(ape_ssl_t *ssl, const char *hostname, int verify)
{
    ASN1_OCTET_STRING *ip;
    X509_VERIFY_PARAM *param;
    char name[256];
    size_t len;
    int isip, ret;

    if (ssl == NULL || ssl->con == NULL || hostname == NULL) {
        return 0;
    }

    /* "example.com." is the same host, but it's not written like this in certificates */
    len = strlen(hostname);
    if (len > 1 && hostname[len - 1] == '.') {
        len--;
    }

    /* An empty name would disable the verification of the host */
    if (len == 0 || len >= sizeof(name)) {
        return 0;
    }

    memcpy(name, hostname, len);
    name[len] = '\0';

    ip   = a2i_IPADDRESS(name);
    isip = (ip != NULL);
    ASN1_OCTET_STRING_free(ip);

    /* IP addresses are not allowed (RFC 6066) */
    if (!isip && SSL_set_tlsext_host_name(ssl->con, name) != 1) {
        return 0;
    }

    if (!verify) {
        SSL_set_verify(ssl->con, SSL_VERIFY_NONE, NULL);
        return 1;
    }

    /* Only loaded if needed : it takes a few milliseconds */
    if (SSL_CTX_get_app_data(SSL_get_SSL_CTX(ssl->con)) == NULL) {
        SSL_CTX *ctx = SSL_get_SSL_CTX(ssl->con);

        ape_ssl_load_authorities(ctx);
        SSL_CTX_set_app_data(ctx, ctx);
    }

    param = SSL_get0_param(ssl->con);

    if (isip) {
        ret = X509_VERIFY_PARAM_set1_ip_asc(param, name);
    } else {
        X509_VERIFY_PARAM_set_hostflags(param, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        ret = X509_VERIFY_PARAM_set1_host(param, name, 0);
    }

    SSL_set_verify(ssl->con, SSL_VERIFY_PEER, NULL);

    return ret == 1;
}

/*
    Returns why the certificate of the server has been refused, NULL if it wasn't
*/
const char *ape_ssl_get_verify_error(ape_ssl_t *ssl)
{
    long err;

    if (ssl == NULL || ssl->con == NULL
        || SSL_get_verify_mode(ssl->con) == SSL_VERIFY_NONE
        || (err = SSL_get_verify_result(ssl->con)) == X509_V_OK) {
        return NULL;
    }

    return X509_verify_cert_error_string(err);
}

int ape_ssl_read(ape_ssl_t *ssl, void *buf, int num)
{
    if (ssl == NULL || ssl->con == NULL) {
        return 0;
    }
    return SSL_read(ssl->con, buf, num);
}

int ape_ssl_write(ape_ssl_t *ssl, void *buf, int num)
{
    if (ssl == NULL || ssl->con == NULL) {
        APE_ERROR("libapenetwork", "[SSL] Can not write : no ssl ctx\n");
        return 0;
    }
    return SSL_write(ssl->con, buf, num);
}

void ape_ssl_shutdown(ape_ssl_t *ssl)
{
    if (ssl == NULL || ssl->con == NULL) {
        APE_ERROR("libapenetwork", "[SSL] Can not read : no ssl ctx\n");
        return;
    }
    SSL_shutdown(ssl->con);
}

void ape_ssl_destroy(ape_ssl_t *ssl)
{
    if (ssl == NULL) return;

    if (ssl->ctx != NULL) SSL_CTX_free(ssl->ctx);
    if (ssl->con != NULL) SSL_free(ssl->con);

    free(ssl);
}
