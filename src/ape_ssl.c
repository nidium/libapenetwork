#include "ape_common.h"
#include "ape_ssl.h"
#include "ape_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <strings.h>
#endif
#include <time.h>

#ifdef _WIN32
/* Before OpenSSL, which removes the macros they share (X509_NAME) */
#include <windows.h>
#include <wincrypt.h>
#endif

#include <openssl/ssl.h>
#include <openssl/err.h>
#include <openssl/x509v3.h>

#ifdef __APPLE__
#include <Security/Security.h>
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

/* {{{ Sessions, to be resumed */
/*
    What a server gives at the end of a handshake to make the next one shorter : the keys are
    agreed on again, but its certificates aren't sent nor verified again, which is most of what a
    handshake costs (10 ms of a Raspberry Pi 4, of the thread that runs the loop : twenty
    pictures asked at once to the same server were a fifth of a second during which nothing else
    ran, and are a fifth of that with their sessions).

    They are kept by the context of the clients, under the name of the server, and only for
    connections whose certificate was verified for that name : a session that is resumed isn't
    verified again, so one that was made without verifying says nothing about who answers.
    A session of TLS 1.2 is used as long as the server takes it. One of TLS 1.3 should be used
    once (RFC 8446, C.4 : a second use tells who watches the network that it's the same client),
    and a server gives one or two at each connection : each is used once, but the last one of a
    server, which is kept until another one comes. Twenty connections opened at once would
    otherwise find two sessions and make eighteen handshakes; what watches them sees the same
    address ask the same server anyway. curl uses its sessions the same way.
*/
#define APE_SSL_SESSION_HOSTS 16
#define APE_SSL_SESSIONS_PER_HOST 8

typedef struct {
    char name[256];
    /* The last one given is the last one */
    SSL_SESSION *sessions[APE_SSL_SESSIONS_PER_HOST];
    int count;
    /* When it was last used, for the one that leaves its place to a new host */
    unsigned long used;
} ape_ssl_host_t;

typedef struct {
    ape_ssl_host_t hosts[APE_SSL_SESSION_HOSTS];
    unsigned long clock;
} ape_ssl_sessions_t;

static CRYPTO_ONCE ape_ssl_sessions_once = CRYPTO_ONCE_STATIC_INIT;
static int ape_ssl_sessions_index        = -1;

static void ape_ssl_host_clear(ape_ssl_host_t *host)
{
    for (int i = 0; i < host->count; i++) {
        SSL_SESSION_free(host->sessions[i]);
    }

    host->count   = 0;
    host->name[0] = '\0';
}

/* With the context they belong to */
static void ape_ssl_sessions_free(void *parent, void *ptr, CRYPTO_EX_DATA *ad, int idx, long argl, void *argp)
{
    ape_ssl_sessions_t *kept = ptr;

    if (kept == NULL) {
        return;
    }

    for (int i = 0; i < APE_SSL_SESSION_HOSTS; i++) {
        ape_ssl_host_clear(&kept->hosts[i]);
    }

    free(kept);
}

static void ape_ssl_sessions_make_index(void)
{
    ape_ssl_sessions_index = SSL_CTX_get_ex_new_index(0, NULL, NULL, NULL, ape_ssl_sessions_free);
}

static ape_ssl_sessions_t *ape_ssl_sessions_of(SSL *con)
{
    return ape_ssl_sessions_index < 0 ? NULL : SSL_CTX_get_ex_data(SSL_get_SSL_CTX(con), ape_ssl_sessions_index);
}

/* The sessions of a server. |make| : a place is made for it, an empty one or the one of the server that wasn't used for the longest */
static ape_ssl_host_t *ape_ssl_sessions_host(ape_ssl_sessions_t *kept, const char *name, int make)
{
    ape_ssl_host_t *place = NULL;

    for (int i = 0; i < APE_SSL_SESSION_HOSTS; i++) {
        ape_ssl_host_t *host = &kept->hosts[i];

        if (host->name[0] == '\0') {
            if (place == NULL || place->name[0] != '\0') {
                place = host;
            }
        } else if (strcasecmp(host->name, name) == 0) {
            host->used = ++kept->clock;
            return host;
        } else if (place == NULL || (place->name[0] != '\0' && host->used < place->used)) {
            place = host;
        }
    }

    if (!make || strlen(name) >= sizeof(place->name)) {
        return NULL;
    }

    ape_ssl_host_clear(place);
    strcpy(place->name, name);
    place->used = ++kept->clock;

    return place;
}

/* OpenSSL has a new session : 1 if it's kept (its reference is then ours) */
static int ape_ssl_session_new(SSL *con, SSL_SESSION *session)
{
    ape_ssl_sessions_t *kept = ape_ssl_sessions_of(con);
    const char *name         = SSL_get_servername(con, TLSEXT_NAMETYPE_host_name);
    ape_ssl_host_t *host;

    if (kept == NULL || name == NULL || (SSL_get_verify_mode(con) & SSL_VERIFY_PEER) == 0
        || SSL_get_verify_result(con) != X509_V_OK || !SSL_SESSION_is_resumable(session)
        || (host = ape_ssl_sessions_host(kept, name, 1)) == NULL) {
        return 0;
    }

    if (host->count == APE_SSL_SESSIONS_PER_HOST) {
        SSL_SESSION_free(host->sessions[0]);
        memmove(&host->sessions[0], &host->sessions[1], sizeof(host->sessions[0]) * --host->count);
    }

    host->sessions[host->count++] = session;

    return 1;
}

/* A connection to |name|, whose certificate is verified, resumes a session if there is one */
static void ape_ssl_session_resume(SSL *con, const char *name)
{
    ape_ssl_sessions_t *kept = ape_ssl_sessions_of(con);
    ape_ssl_host_t *host     = kept != NULL ? ape_ssl_sessions_host(kept, name, 0) : NULL;
    time_t now               = time(NULL);

    while (host != NULL && host->count > 0) {
        SSL_SESSION *session = host->sessions[host->count - 1];
        int once             = SSL_SESSION_get_protocol_version(session) >= TLS1_3_VERSION;
        int usable           = SSL_SESSION_is_resumable(session)
                               && SSL_SESSION_get_time_ex(session) + (time_t)SSL_SESSION_get_timeout(session) > now;

        if (usable) {
            /* The connection takes a reference of its own */
            SSL_set_session(con, session);
        }

        if (!usable || (once && host->count > 1)) {
            SSL_SESSION_free(session);
            host->count--;
        }

        if (usable) {
            return;
        }
    }
}
/* }}} */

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

#if defined(__APPLE__) || defined(_WIN32)
/* SSL_CERT_FILE or SSL_CERT_DIR is set : OpenSSL checks the certificates against them, as elsewhere */
static int ape_ssl_authorities_given(void)
{
    return getenv(X509_get_default_cert_file_env()) != NULL || getenv(X509_get_default_cert_dir_env()) != NULL;
}
#endif

#ifdef __APPLE__
/*
    On Apple's systems (macOS, iOS) the certificate of a server is checked by the system, not by OpenSSL
    against a file : its trust store, with the authorities the user added (iOS has no file of them), and what
    it knows to be revoked. The chain the server sent and the name it was asked for go to SecTrust ; a
    refusal is told as the error of OpenSSL that says it (ape_ssl_get_verify_error()).

    SecTrustEvaluateWithError() waits for its answer, which may need the network (an intermediate authority
    the server didn't send) : the loop waits too, as it does for the handshake's computations.
*/
static int ape_ssl_error_of(CFIndex code, CFIndex count, X509 *leaf)
{
    switch (code) {
        case errSecCertificateExpired:
            return X509_V_ERR_CERT_HAS_EXPIRED;
        case errSecCertificateNotValidYet:
            return X509_V_ERR_CERT_NOT_YET_VALID;
        case errSecHostNameMismatch:
            return X509_V_ERR_HOSTNAME_MISMATCH;
        case errSecCertificateRevoked:
            return X509_V_ERR_CERT_REVOKED;
        default:
            /* Alone and signed by itself : "self-signed certificate", as OpenSSL says */
            if (count == 1 && X509_check_issued(leaf, leaf) == X509_V_OK) {
                return X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT;
            }

            return X509_V_ERR_CERT_UNTRUSTED;
    }
}

static int ape_ssl_system_verify(X509_STORE_CTX *store, void *arg)
{
    SSL *con              = X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx());
    X509 *leaf            = X509_STORE_CTX_get0_cert(store);
    STACK_OF(X509) *chain = X509_STORE_CTX_get0_untrusted(store);
    CFMutableArrayRef certificates;
    CFStringRef name   = NULL;
    SecPolicyRef policy;
    SecTrustRef trust  = NULL;
    CFErrorRef error   = NULL;
    char *ip           = NULL;
    const char *host;
    int trusted = 0, i;

    (void)arg;

    /* Not checked (verify off) : nothing to ask */
    if (con == NULL || leaf == NULL || SSL_get_verify_mode(con) == SSL_VERIFY_NONE) {
        return 1;
    }

    certificates = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);

    /* The certificate of the server first, then the others it sent */
    for (i = -1; certificates != NULL && i < (chain != NULL ? sk_X509_num(chain) : 0); i++) {
        X509 *one = i < 0 ? leaf : sk_X509_value(chain, i);
        unsigned char *der = NULL;
        int length;

        if (i >= 0 && X509_cmp(one, leaf) == 0) {
            continue;
        }

        if ((length = i2d_X509(one, &der)) > 0) {
            CFDataRef data             = CFDataCreate(NULL, der, length);
            SecCertificateRef converted = data != NULL ? SecCertificateCreateWithData(NULL, data) : NULL;

            if (converted != NULL) {
                CFArrayAppendValue(certificates, converted);
                CFRelease(converted);
            }

            if (data != NULL) {
                CFRelease(data);
            }
        }

        OPENSSL_free(der);
    }

    /* The name (or address) it was asked for : ape_ssl_set_hostname() */
    host = X509_VERIFY_PARAM_get0_host(SSL_get0_param(con), 0);

    if (host == NULL) {
        host = ip = X509_VERIFY_PARAM_get1_ip_asc(SSL_get0_param(con));
    }

    if (host != NULL) {
        name = CFStringCreateWithCString(NULL, host, kCFStringEncodingUTF8);
    }

    policy = SecPolicyCreateSSL(true, name);

    if (certificates != NULL && CFArrayGetCount(certificates) > 0 && policy != NULL
        && SecTrustCreateWithCertificates(certificates, policy, &trust) == errSecSuccess) {
        trusted = SecTrustEvaluateWithError(trust, &error);
    }

    X509_STORE_CTX_set_error(store, trusted ? X509_V_OK
                                            : ape_ssl_error_of(error != NULL ? CFErrorGetCode(error) : 0,
                                                               certificates != NULL ? CFArrayGetCount(certificates) : 0,
                                                               leaf));

    if (error != NULL) CFRelease(error);
    if (trust != NULL) CFRelease(trust);
    if (policy != NULL) CFRelease(policy);
    if (name != NULL) CFRelease(name);
    if (certificates != NULL) CFRelease(certificates);
    OPENSSL_free(ip);

    return trusted;
}
#endif

#ifdef _WIN32
/*
    On Windows, the system says if the authorities are trusted : its store only has the ones that were
    already met, the others are fetched from Microsoft when a certificate needs them, by
    CertGetCertificateChain(). A copy of the store given to OpenSSL would refuse them. The revocations aren't looked at, as on Linux : each new server
    would wait for the one of its authority.

    It waits for its answer, as SecTrust does on Apple's systems.
*/
static int ape_ssl_error_of(DWORD status, X509 *leaf)
{
    if (status & CERT_TRUST_IS_REVOKED) {
        return X509_V_ERR_CERT_REVOKED;
    }

    if (status & CERT_TRUST_IS_NOT_TIME_VALID) {
        int error = X509_V_OK;

        /* (valid itself : it's an authority that isn't) */
        return X509_check_certificate_times(NULL, leaf, &error) == 1 || error == X509_V_OK
                   ? X509_V_ERR_CERT_HAS_EXPIRED
                   : error;
    }

    if (X509_check_issued(leaf, leaf) == X509_V_OK) {
        return X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT;
    }

    return X509_V_ERR_CERT_UNTRUSTED;
}

static PCCERT_CONTEXT ape_ssl_store_add(HCERTSTORE store, X509 *certificate)
{
    unsigned char *der    = NULL;
    int length            = i2d_X509(certificate, &der);
    PCCERT_CONTEXT added = NULL;

    if (length > 0) {
        CertAddEncodedCertificateToStore(store, X509_ASN_ENCODING, der, (DWORD)length, CERT_STORE_ADD_ALWAYS,
                                         &added);
    }

    OPENSSL_free(der);

    return added;
}

static int ape_ssl_system_verify(X509_STORE_CTX *store, void *arg)
{
    SSL *con              = X509_STORE_CTX_get_ex_data(store, SSL_get_ex_data_X509_STORE_CTX_idx());
    X509 *leaf            = X509_STORE_CTX_get0_cert(store);
    STACK_OF(X509) *chain = X509_STORE_CTX_get0_untrusted(store);
    char usage[]          = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[]        = { usage };
    int error             = X509_V_ERR_CERT_UNTRUSTED;
    HCERTSTORE sent;
    PCCERT_CONTEXT context;
    PCCERT_CHAIN_CONTEXT built = NULL;
    CERT_CHAIN_PARA para;
    wchar_t name[256];
    char *ip = NULL;
    const char *host;
    int i;

    (void)arg;

    /* Not checked (verify off) : nothing to ask */
    if (con == NULL || leaf == NULL || SSL_get_verify_mode(con) == SSL_VERIFY_NONE) {
        return 1;
    }

    if ((sent = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, 0, NULL)) == NULL) {
        X509_STORE_CTX_set_error(store, X509_V_ERR_OUT_OF_MEM);
        return 0;
    }

    /* The certificate of the server, and the others it sent */
    context = ape_ssl_store_add(sent, leaf);

    for (i = 0; i < (chain != NULL ? sk_X509_num(chain) : 0); i++) {
        PCCERT_CONTEXT other = ape_ssl_store_add(sent, sk_X509_value(chain, i));

        if (other != NULL) {
            CertFreeCertificateContext(other);
        }
    }

    /* The name (or address) it was asked for : ape_ssl_set_hostname() */
    host = X509_VERIFY_PARAM_get0_host(SSL_get0_param(con), 0);

    if (host == NULL) {
        host = ip = X509_VERIFY_PARAM_get1_ip_asc(SSL_get0_param(con));
    }

    memset(&para, 0, sizeof(para));
    para.cbSize                                         = sizeof(para);
    para.RequestedUsage.dwType                          = USAGE_MATCH_TYPE_OR;
    para.RequestedUsage.Usage.cUsageIdentifier          = 1;
    para.RequestedUsage.Usage.rgpszUsageIdentifier      = usages;

    /* (a name that can't be converted isn't one a certificate has) */
    if (context != NULL && (host == NULL || MultiByteToWideChar(CP_UTF8, 0, host, -1, name, 256) > 0)
        && CertGetCertificateChain(NULL, context, NULL, sent, &para, 0, NULL, &built)) {
        CERT_CHAIN_POLICY_PARA policy;
        CERT_CHAIN_POLICY_STATUS status;
        SSL_EXTRA_CERT_CHAIN_POLICY_PARA ssl;

        memset(&ssl, 0, sizeof(ssl));
        ssl.cbSize         = sizeof(ssl);
        ssl.dwAuthType     = AUTHTYPE_SERVER;
        ssl.pwszServerName = host != NULL ? name : NULL;

        memset(&policy, 0, sizeof(policy));
        policy.cbSize            = sizeof(policy);
        policy.pvExtraPolicyPara = &ssl;

        memset(&status, 0, sizeof(status));
        status.cbSize = sizeof(status);

        if (built->TrustStatus.dwErrorStatus != CERT_TRUST_NO_ERROR) {
            error = ape_ssl_error_of(built->TrustStatus.dwErrorStatus, leaf);
        } else if (CertVerifyCertificateChainPolicy(CERT_CHAIN_POLICY_SSL, built, &policy, &status)) {
            if (status.dwError == 0) {
                error = X509_V_OK;
            } else if (status.dwError == (DWORD)CERT_E_CN_NO_MATCH) {
                error = X509_V_ERR_HOSTNAME_MISMATCH;
            }
        }
    }

    OPENSSL_free(ip);
    if (built != NULL) CertFreeCertificateChain(built);
    if (context != NULL) CertFreeCertificateContext(context);
    CertCloseStore(sent, 0);

    X509_STORE_CTX_set_error(store, error);

    return error == X509_V_OK;
}
#endif

/*
    As usual with OpenSSL, the SSL_CERT_FILE and SSL_CERT_DIR environment variables
    replace the authorities of the system.
*/
static void ape_ssl_load_authorities(SSL_CTX *ctx)
{
    int i;
    const char *file = getenv(X509_get_default_cert_file_env());
    const char *dir  = getenv(X509_get_default_cert_dir_env());

#if defined(__APPLE__) || defined(_WIN32)
    /* The system checks them (ape_ssl_system_verify()) */
    if (file == NULL && dir == NULL) {
        return;
    }
#endif

    if (file != NULL || dir != NULL) {
        if (SSL_CTX_load_verify_locations(ctx, file, dir) != 1) {
            fprintf(stderr, "[SSL] Failed to load the certificates of %s\n",
                    file != NULL ? file : dir);
        }
    } else {
        int loaded = 0;
        for (i = 0; ca_files[i] != NULL; i++) {
            if (SSL_CTX_load_verify_locations(ctx, ca_files[i], NULL) == 1) {
                loaded = 1;
                break;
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

#if defined(__APPLE__) || defined(_WIN32)
    if (!ape_ssl_authorities_given()) {
        SSL_CTX_set_cert_verify_callback(ssl->ctx, ape_ssl_system_verify, NULL);
    }
#endif

    if (SSL_CTX_set_cipher_list(ssl->ctx, CIPHER_LIST) <= 0) {
        APE_ERROR("libapenetwork", "[SSL] Failed to set cipher\n");
        SSL_CTX_free(ctx);
        free(ssl);
        return NULL;
    }

    /* The sessions are kept here (by the name of their server), and not by OpenSSL */
    CRYPTO_THREAD_run_once(&ape_ssl_sessions_once, ape_ssl_sessions_make_index);

    if (ape_ssl_sessions_index >= 0) {
        ape_ssl_sessions_t *kept = calloc(1, sizeof(*kept));

        if (kept != NULL && SSL_CTX_set_ex_data(ctx, ape_ssl_sessions_index, kept) == 1) {
            SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
            SSL_CTX_sess_set_new_cb(ctx, ape_ssl_session_new);
        } else {
            free(kept);
        }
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

    /* An address has no name to keep its sessions under (none is sent to the server) */
    if (ret == 1 && !isip) {
        ape_ssl_session_resume(ssl->con, name);
    }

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
