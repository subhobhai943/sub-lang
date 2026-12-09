/* ============================================================================
 * SUB Language - Runtime TLS 1.2 / 1.3 Engine (Dynamic OpenSSL Loader)
 * File: src/core/sub_tls.c
 *
 * Security defaults:
 *   - Minimum protocol version enforced to TLS 1.2 (0x0303); TLS 1.3 enabled.
 *   - Server verifies private key matches certificate chain on startup.
 *   - Client verifies peer certificate chain + SNI + hostname/IP by default.
 *   - Socket timeouts prevent slowloris hangs on accepted TLS connections.
 *   - SIGPIPE ignored / MSG_NOSIGNAL respected so abrupt peer drops never
 *     terminate the server process.
 * ============================================================================ */

#define _GNU_SOURCE
#include "sub_tls.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#else
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#endif

/* Stable OpenSSL 1.1.x / 3.x ABI constants */
#define SUB_SSL_FILETYPE_PEM              1
#define SUB_SSL_VERIFY_NONE               0
#define SUB_SSL_VERIFY_PEER               1
#define SUB_SSL_VERIFY_FAIL_IF_NO_CERT    2
#define SUB_SSL_CTRL_SET_TLSEXT_HOSTNAME  55
#define SUB_TLSEXT_NAMETYPE_HOST_NAME     0
#define SUB_SSL_CTRL_SET_MIN_PROTO        123
#define SUB_TLS1_2_VERSION                0x0303
#define SUB_SSL_ERROR_NONE                0
#define SUB_SSL_ERROR_WANT_READ           2
#define SUB_SSL_ERROR_WANT_WRITE          3
#define SUB_SSL_ERROR_SYSCALL             5
#define SUB_SSL_ERROR_ZERO_RETURN         6

#define SUB_TLS_MAX_HANDLES               1024
#define SUB_TLS_DEFAULT_TIMEOUT_MS        30000

static char g_tls_err[512] = "";

static void tls_set_err(const char *msg) {
    if (!msg) {
        g_tls_err[0] = '\0';
        return;
    }
    snprintf(g_tls_err, sizeof(g_tls_err), "%s", msg);
}

#ifndef _WIN32

typedef struct {
    int loaded;
    int tried;
    void *h_ssl;
    void *h_crypto;
    char version_str[128];

    const void *(*TLS_server_method)(void);
    const void *(*TLS_client_method)(void);
    void *(*SSL_CTX_new)(const void *meth);
    void  (*SSL_CTX_free)(void *ctx);
    int   (*SSL_CTX_use_certificate_chain_file)(void *ctx, const char *file);
    int   (*SSL_CTX_use_PrivateKey_file)(void *ctx, const char *file, int type);
    int   (*SSL_CTX_check_private_key)(void *ctx);
    int   (*SSL_CTX_set_default_verify_paths)(void *ctx);
    int   (*SSL_CTX_load_verify_locations)(void *ctx, const char *ca_file, const char *ca_path);
    void  (*SSL_CTX_set_verify)(void *ctx, int mode, void *cb);
    long  (*SSL_CTX_ctrl)(void *ctx, int cmd, long larg, void *parg);

    void *(*SSL_new)(void *ctx);
    void  (*SSL_free)(void *ssl);
    int   (*SSL_set_fd)(void *ssl, int fd);
    int   (*SSL_accept)(void *ssl);
    int   (*SSL_connect)(void *ssl);
    int   (*SSL_read)(void *ssl, void *buf, int num);
    int   (*SSL_write)(void *ssl, const void *buf, int num);
    int   (*SSL_shutdown)(void *ssl);
    int   (*SSL_get_error)(const void *ssl, int ret);
    long  (*SSL_ctrl)(void *ssl, int cmd, long larg, void *parg);
    const char *(*SSL_get_version)(const void *ssl);
    const void *(*SSL_get_current_cipher)(const void *ssl);
    const char *(*SSL_CIPHER_get_name)(const void *cipher);
    long  (*SSL_get_verify_result)(const void *ssl);
    void *(*SSL_get0_param)(void *ssl);
    int   (*SSL_set1_host)(void *ssl, const char *hostname);

    unsigned long (*ERR_get_error)(void);
    void  (*ERR_error_string_n)(unsigned long e, char *buf, size_t len);
    int   (*X509_VERIFY_PARAM_set1_host)(void *param, const char *name, size_t namelen);
    int   (*X509_VERIFY_PARAM_set1_ip_asc)(void *param, const char *ipasc);
    const char *(*OpenSSL_version)(int type);
} OpenSslApi;

static OpenSslApi g_ossl;

typedef enum {
    TLS_SLOT_FREE = 0,
    TLS_SLOT_SERVER = 1,
    TLS_SLOT_CLIENT = 2
} TlsSlotKind;

typedef struct {
    TlsSlotKind kind;
    int fd;
    void *ctx;
    void *ssl;
    int owns_ctx;
} TlsSlot;

static TlsSlot g_tls_slots[SUB_TLS_MAX_HANDLES];

static void tls_set_ossl_err(const char *prefix) {
    unsigned long code = g_ossl.ERR_get_error ? g_ossl.ERR_get_error() : 0;
    if (code != 0 && g_ossl.ERR_error_string_n) {
        char ebuf[256] = "";
        g_ossl.ERR_error_string_n(code, ebuf, sizeof(ebuf));
        snprintf(g_tls_err, sizeof(g_tls_err), "%s: %s", prefix, ebuf);
    } else {
        snprintf(g_tls_err, sizeof(g_tls_err), "%s", prefix);
    }
    /* Drain any queued errors so subsequent calls start clean. */
    if (g_ossl.ERR_get_error) {
        while (g_ossl.ERR_get_error() != 0) {}
    }
}

static void tls_ignore_sigpipe_once(void) {
    static int done = 0;
    if (!done) {
        signal(SIGPIPE, SIG_IGN);
        done = 1;
    }
}

static void *tls_dl_open(const char *name) {
    return dlopen(name, RTLD_NOW | RTLD_LOCAL);
}

static void *tls_dl_sym(void *h, const char *sym) {
    if (!h) return NULL;
    return dlsym(h, sym);
}

static void tls_dl_close(void *h) {
    if (!h) return;
    dlclose(h);
}

static int tls_load_openssl(void) {
    if (g_ossl.loaded) return 1;
    if (g_ossl.tried) return 0;
    g_ossl.tried = 1;

    static const char *const ssl_names[] = {
#if defined(__APPLE__)
        "libssl.3.dylib",
        "/opt/homebrew/opt/openssl@3/lib/libssl.3.dylib",
        "/usr/local/opt/openssl@3/lib/libssl.3.dylib",
        "libssl.1.1.dylib",
        "libssl.dylib",
#else
        "libssl.so.3", "libssl.so.1.1", "libssl.so",
#endif
        NULL
    };
    static const char *const crypto_names[] = {
#if defined(__APPLE__)
        "libcrypto.3.dylib",
        "/opt/homebrew/opt/openssl@3/lib/libcrypto.3.dylib",
        "/usr/local/opt/openssl@3/lib/libcrypto.3.dylib",
        "libcrypto.1.1.dylib",
        "libcrypto.dylib",
#else
        "libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so",
#endif
        NULL
    };

    for (int i = 0; crypto_names[i] && !g_ossl.h_crypto; i++)
        g_ossl.h_crypto = tls_dl_open(crypto_names[i]);
    for (int i = 0; ssl_names[i] && !g_ossl.h_ssl; i++)
        g_ossl.h_ssl = tls_dl_open(ssl_names[i]);

    if (!g_ossl.h_ssl) {
        tls_set_err("OpenSSL shared library (libssl) not found on this system");
        if (g_ossl.h_crypto) { tls_dl_close(g_ossl.h_crypto); g_ossl.h_crypto = NULL; }
        return 0;
    }
    if (!g_ossl.h_crypto) {
        g_ossl.h_crypto = g_ossl.h_ssl;
    }

#define LOAD_SSL(field, sym) do { \
    void *_p = tls_dl_sym(g_ossl.h_ssl, sym); \
    memcpy(&g_ossl.field, &_p, sizeof(_p)); \
} while (0)
#define LOAD_CRYPTO(field, sym) do { \
    void *_p = tls_dl_sym(g_ossl.h_crypto, sym); \
    if (!_p) _p = tls_dl_sym(g_ossl.h_ssl, sym); \
    memcpy(&g_ossl.field, &_p, sizeof(_p)); \
} while (0)

    LOAD_SSL(TLS_server_method, "TLS_server_method");
    LOAD_SSL(TLS_client_method, "TLS_client_method");
    LOAD_SSL(SSL_CTX_new, "SSL_CTX_new");
    LOAD_SSL(SSL_CTX_free, "SSL_CTX_free");
    LOAD_SSL(SSL_CTX_use_certificate_chain_file, "SSL_CTX_use_certificate_chain_file");
    LOAD_SSL(SSL_CTX_use_PrivateKey_file, "SSL_CTX_use_PrivateKey_file");
    LOAD_SSL(SSL_CTX_check_private_key, "SSL_CTX_check_private_key");
    LOAD_SSL(SSL_CTX_set_default_verify_paths, "SSL_CTX_set_default_verify_paths");
    LOAD_SSL(SSL_CTX_load_verify_locations, "SSL_CTX_load_verify_locations");
    LOAD_SSL(SSL_CTX_set_verify, "SSL_CTX_set_verify");
    LOAD_SSL(SSL_CTX_ctrl, "SSL_CTX_ctrl");

    LOAD_SSL(SSL_new, "SSL_new");
    LOAD_SSL(SSL_free, "SSL_free");
    LOAD_SSL(SSL_set_fd, "SSL_set_fd");
    LOAD_SSL(SSL_accept, "SSL_accept");
    LOAD_SSL(SSL_connect, "SSL_connect");
    LOAD_SSL(SSL_read, "SSL_read");
    LOAD_SSL(SSL_write, "SSL_write");
    LOAD_SSL(SSL_shutdown, "SSL_shutdown");
    LOAD_SSL(SSL_get_error, "SSL_get_error");
    LOAD_SSL(SSL_ctrl, "SSL_ctrl");
    LOAD_SSL(SSL_get_version, "SSL_get_version");
    LOAD_SSL(SSL_get_current_cipher, "SSL_get_current_cipher");
    LOAD_SSL(SSL_CIPHER_get_name, "SSL_CIPHER_get_name");
    LOAD_SSL(SSL_get_verify_result, "SSL_get_verify_result");
    LOAD_SSL(SSL_get0_param, "SSL_get0_param");
    LOAD_SSL(SSL_set1_host, "SSL_set1_host");

    LOAD_CRYPTO(ERR_get_error, "ERR_get_error");
    LOAD_CRYPTO(ERR_error_string_n, "ERR_error_string_n");
    LOAD_CRYPTO(X509_VERIFY_PARAM_set1_host, "X509_VERIFY_PARAM_set1_host");
    LOAD_CRYPTO(X509_VERIFY_PARAM_set1_ip_asc, "X509_VERIFY_PARAM_set1_ip_asc");
    LOAD_CRYPTO(OpenSSL_version, "OpenSSL_version");

#undef LOAD_SSL
#undef LOAD_CRYPTO

    if (!g_ossl.TLS_server_method || !g_ossl.TLS_client_method ||
        !g_ossl.SSL_CTX_new || !g_ossl.SSL_CTX_free ||
        !g_ossl.SSL_CTX_use_certificate_chain_file ||
        !g_ossl.SSL_CTX_use_PrivateKey_file ||
        !g_ossl.SSL_CTX_check_private_key ||
        !g_ossl.SSL_new || !g_ossl.SSL_free || !g_ossl.SSL_set_fd ||
        !g_ossl.SSL_accept || !g_ossl.SSL_connect ||
        !g_ossl.SSL_read || !g_ossl.SSL_write || !g_ossl.SSL_shutdown) {
        tls_set_err("Loaded libssl is missing required OpenSSL 1.1+/3.x symbols");
        return 0;
    }

    if (g_ossl.OpenSSL_version) {
        const char *v = g_ossl.OpenSSL_version(0);
        if (v) snprintf(g_ossl.version_str, sizeof(g_ossl.version_str), "%s", v);
    }
    if (!g_ossl.version_str[0]) {
        snprintf(g_ossl.version_str, sizeof(g_ossl.version_str), "OpenSSL");
    }

    g_ossl.loaded = 1;
    tls_set_err("");
    return 1;
}

static int tls_alloc_slot(void) {
    for (int i = 1; i < SUB_TLS_MAX_HANDLES; i++) {
        if (g_tls_slots[i].kind == TLS_SLOT_FREE) return i;
    }
    tls_set_err("TLS handle table full (max 1023 concurrent handles)");
    return -1;
}

static TlsSlot *tls_get_slot(int handle) {
    if (handle < 1 || handle >= SUB_TLS_MAX_HANDLES) return NULL;
    if (g_tls_slots[handle].kind == TLS_SLOT_FREE) return NULL;
    return &g_tls_slots[handle];
}

static void tls_close_fd(int fd) {
    if (fd >= 0) close(fd);
}

static int tls_apply_timeout_fd(int fd, int timeout_ms) {
    if (fd < 0 || timeout_ms <= 0) return 0;
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return 0;
}

static int tls_resolve_ipv4(const char *host, int port, struct sockaddr_in *out, int allow_any) {
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((uint16_t)port);
    if (!host || !*host || (allow_any && strcmp(host, "0.0.0.0") == 0)) {
        out->sin_addr.s_addr = htonl(INADDR_ANY);
        return 0;
    }
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1) return 0;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) return -1;
    out->sin_addr = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    freeaddrinfo(res);
    return 0;
}

static int tls_is_ip_literal(const char *host) {
    if (!host || !*host) return 0;
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, host, &a4) == 1) return 1;
    if (inet_pton(AF_INET6, host, &a6) == 1) return 1;
    return 0;
}

int sub_tls_available(void) {
    return tls_load_openssl();
}

const char *sub_tls_version(void) {
    if (!tls_load_openssl()) return "";
    return g_ossl.version_str;
}

const char *sub_tls_last_error(void) {
    return g_tls_err;
}

int sub_tls_listen(const char *host, int port,
                   const char *cert_path, const char *key_path,
                   const char *client_ca_path) {
    if (!tls_load_openssl()) return -1;
    if (port < 0 || port > 65535) {
        tls_set_err("tls_listen: invalid port (must be 0..65535)");
        return -1;
    }
    if (!cert_path || !*cert_path || !key_path || !*key_path) {
        tls_set_err("tls_listen: cert_path and key_path are required");
        return -1;
    }

    tls_ignore_sigpipe_once();

    int slot_id = tls_alloc_slot();
    if (slot_id < 0) return -1;

    void *ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_server_method());
    if (!ctx) {
        tls_set_ossl_err("tls_listen: SSL_CTX_new failed");
        return -1;
    }

    /* Enforce TLS 1.2 minimum (allows TLS 1.2 and TLS 1.3; blocks SSLv3/TLS1.0/1.1) */
    if (g_ossl.SSL_CTX_ctrl) {
        g_ossl.SSL_CTX_ctrl(ctx, SUB_SSL_CTRL_SET_MIN_PROTO, SUB_TLS1_2_VERSION, NULL);
    }

    if (g_ossl.SSL_CTX_use_certificate_chain_file(ctx, cert_path) != 1) {
        tls_set_ossl_err("tls_listen: failed to load certificate chain");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }
    if (g_ossl.SSL_CTX_use_PrivateKey_file(ctx, key_path, SUB_SSL_FILETYPE_PEM) != 1) {
        tls_set_ossl_err("tls_listen: failed to load private key");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }
    if (g_ossl.SSL_CTX_check_private_key(ctx) != 1) {
        tls_set_ossl_err("tls_listen: private key does not match certificate");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    /* Optional Mutual TLS (mTLS): verify client certificates against client_ca_path */
    if (client_ca_path && *client_ca_path) {
        if (!g_ossl.SSL_CTX_load_verify_locations ||
            g_ossl.SSL_CTX_load_verify_locations(ctx, client_ca_path, NULL) != 1) {
            tls_set_ossl_err("tls_listen: failed to load client CA bundle for mTLS");
            g_ossl.SSL_CTX_free(ctx);
            return -1;
        }
        if (g_ossl.SSL_CTX_set_verify) {
            g_ossl.SSL_CTX_set_verify(ctx, SUB_SSL_VERIFY_PEER | SUB_SSL_VERIFY_FAIL_IF_NO_CERT, NULL);
        }
    }

    struct sockaddr_in addr;
    if (tls_resolve_ipv4(host, port, &addr, 1) != 0) {
        tls_set_err("tls_listen: failed to resolve bind host");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        tls_set_err("tls_listen: socket() failed");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        tls_set_err("tls_listen: bind() failed (port may be in use)");
        tls_close_fd(fd);
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }
    if (listen(fd, 128) != 0) {
        tls_set_err("tls_listen: listen() failed");
        tls_close_fd(fd);
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    g_tls_slots[slot_id].kind = TLS_SLOT_SERVER;
    g_tls_slots[slot_id].fd = fd;
    g_tls_slots[slot_id].ctx = ctx;
    g_tls_slots[slot_id].ssl = NULL;
    g_tls_slots[slot_id].owns_ctx = 1;
    tls_set_err("");
    return slot_id;
}

int sub_tls_accept(int server_handle) {
    if (!tls_load_openssl()) return -1;
    TlsSlot *srv = tls_get_slot(server_handle);
    if (!srv || srv->kind != TLS_SLOT_SERVER || !srv->ctx) {
        tls_set_err("tls_accept: invalid server handle");
        return -1;
    }

    int cfd = -1;
    for (;;) {
        cfd = accept(srv->fd, NULL, NULL);
        if (cfd >= 0) break;
        if (errno == EINTR) continue;
        tls_set_err("tls_accept: accept() failed");
        return -1;
    }

    tls_apply_timeout_fd(cfd, SUB_TLS_DEFAULT_TIMEOUT_MS);

    int slot_id = tls_alloc_slot();
    if (slot_id < 0) {
        tls_close_fd(cfd);
        return -1;
    }

    void *ssl = g_ossl.SSL_new(srv->ctx);
    if (!ssl) {
        tls_set_ossl_err("tls_accept: SSL_new failed");
        tls_close_fd(cfd);
        return -1;
    }
    if (g_ossl.SSL_set_fd(ssl, cfd) != 1) {
        tls_set_ossl_err("tls_accept: SSL_set_fd failed");
        g_ossl.SSL_free(ssl);
        tls_close_fd(cfd);
        return -1;
    }

    int rc = g_ossl.SSL_accept(ssl);
    if (rc != 1) {
        tls_set_ossl_err("tls_accept: TLS handshake failed");
        g_ossl.SSL_free(ssl);
        tls_close_fd(cfd);
        return -1;
    }

    g_tls_slots[slot_id].kind = TLS_SLOT_CLIENT;
    g_tls_slots[slot_id].fd = cfd;
    g_tls_slots[slot_id].ctx = srv->ctx;
    g_tls_slots[slot_id].ssl = ssl;
    g_tls_slots[slot_id].owns_ctx = 0;
    tls_set_err("");
    return slot_id;
}

int sub_tls_wrap_client_fd(int fd, const char *host, int verify, const char *ca_path) {
    if (!tls_load_openssl()) return -1;
    if (fd < 0) {
        tls_set_err("tls_wrap: invalid file descriptor");
        return -1;
    }

    tls_ignore_sigpipe_once();

    int slot_id = tls_alloc_slot();
    if (slot_id < 0) return -1;

    void *ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_client_method());
    if (!ctx) {
        tls_set_ossl_err("tls_connect: SSL_CTX_new failed");
        return -1;
    }

    /* Enforce TLS 1.2+ minimum on client connections as well */
    if (g_ossl.SSL_CTX_ctrl) {
        g_ossl.SSL_CTX_ctrl(ctx, SUB_SSL_CTRL_SET_MIN_PROTO, SUB_TLS1_2_VERSION, NULL);
    }

    if (verify) {
        if (ca_path && *ca_path) {
            if (!g_ossl.SSL_CTX_load_verify_locations ||
                g_ossl.SSL_CTX_load_verify_locations(ctx, ca_path, NULL) != 1) {
                tls_set_ossl_err("tls_connect: failed to load CA bundle");
                g_ossl.SSL_CTX_free(ctx);
                return -1;
            }
        } else if (g_ossl.SSL_CTX_set_default_verify_paths) {
            g_ossl.SSL_CTX_set_default_verify_paths(ctx);
        }
        if (g_ossl.SSL_CTX_set_verify) {
            g_ossl.SSL_CTX_set_verify(ctx, SUB_SSL_VERIFY_PEER, NULL);
        }
    } else if (g_ossl.SSL_CTX_set_verify) {
        g_ossl.SSL_CTX_set_verify(ctx, SUB_SSL_VERIFY_NONE, NULL);
    }

    void *ssl = g_ossl.SSL_new(ctx);
    if (!ssl) {
        tls_set_ossl_err("tls_connect: SSL_new failed");
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    /* Set SNI for DNS hostnames (not IP literals per RFC 6066) */
    int is_ip = (host && *host) ? tls_is_ip_literal(host) : 1;
    if (host && *host && !is_ip && g_ossl.SSL_ctrl) {
        g_ossl.SSL_ctrl(ssl, SUB_SSL_CTRL_SET_TLSEXT_HOSTNAME,
                        SUB_TLSEXT_NAMETYPE_HOST_NAME, (void *)host);
    }

    /* Enforce hostname / IP verification against peer certificate SAN/CN */
    if (verify && host && *host) {
        if (is_ip && g_ossl.SSL_get0_param && g_ossl.X509_VERIFY_PARAM_set1_ip_asc) {
            void *param = g_ossl.SSL_get0_param(ssl);
            if (param) g_ossl.X509_VERIFY_PARAM_set1_ip_asc(param, host);
        } else if (!is_ip && g_ossl.SSL_set1_host) {
            g_ossl.SSL_set1_host(ssl, host);
        } else if (!is_ip && g_ossl.SSL_get0_param && g_ossl.X509_VERIFY_PARAM_set1_host) {
            void *param = g_ossl.SSL_get0_param(ssl);
            if (param) g_ossl.X509_VERIFY_PARAM_set1_host(param, host, strlen(host));
        }
    }

    if (g_ossl.SSL_set_fd(ssl, fd) != 1) {
        tls_set_ossl_err("tls_connect: SSL_set_fd failed");
        g_ossl.SSL_free(ssl);
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    int rc = g_ossl.SSL_connect(ssl);
    if (rc != 1) {
        tls_set_ossl_err("tls_connect: TLS handshake/verification failed");
        g_ossl.SSL_free(ssl);
        g_ossl.SSL_CTX_free(ctx);
        return -1;
    }

    if (verify && g_ossl.SSL_get_verify_result) {
        long vr = g_ossl.SSL_get_verify_result(ssl);
        if (vr != 0) {
            snprintf(g_tls_err, sizeof(g_tls_err),
                     "tls_connect: peer certificate verification failed (code %ld)", vr);
            g_ossl.SSL_shutdown(ssl);
            g_ossl.SSL_free(ssl);
            g_ossl.SSL_CTX_free(ctx);
            return -1;
        }
    }

    g_tls_slots[slot_id].kind = TLS_SLOT_CLIENT;
    g_tls_slots[slot_id].fd = fd;
    g_tls_slots[slot_id].ctx = ctx;
    g_tls_slots[slot_id].ssl = ssl;
    g_tls_slots[slot_id].owns_ctx = 1;
    tls_set_err("");
    return slot_id;
}

int sub_tls_connect(const char *host, int port, int verify, const char *ca_path) {
    if (!tls_load_openssl()) return -1;
    if (!host || !*host || port <= 0 || port > 65535) {
        tls_set_err("tls_connect: valid host and port (1..65535) required");
        return -1;
    }

    tls_ignore_sigpipe_once();

    struct sockaddr_in addr;
    if (tls_resolve_ipv4(host, port, &addr, 0) != 0) {
        tls_set_err("tls_connect: failed to resolve host");
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        tls_set_err("tls_connect: socket() failed");
        return -1;
    }
    tls_apply_timeout_fd(fd, SUB_TLS_DEFAULT_TIMEOUT_MS);

    for (;;) {
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) break;
        if (errno == EINTR) continue;
        tls_set_err("tls_connect: TCP connect() failed");
        tls_close_fd(fd);
        return -1;
    }

    int slot_id = sub_tls_wrap_client_fd(fd, host, verify, ca_path);
    if (slot_id < 0) {
        tls_close_fd(fd);
        return -1;
    }
    return slot_id;
}

long long sub_tls_read(int handle, char *buf, size_t max_bytes) {
    if (!buf || max_bytes == 0) return 0;
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->kind != TLS_SLOT_CLIENT || !s->ssl) {
        tls_set_err("tls_read: invalid TLS connection handle");
        return -1;
    }
    int to_read = (max_bytes > 0x7fffffffULL) ? 0x7fffffff : (int)max_bytes;
    for (;;) {
        int n = g_ossl.SSL_read(s->ssl, buf, to_read);
        if (n > 0) return (long long)n;
        int err = g_ossl.SSL_get_error ? g_ossl.SSL_get_error(s->ssl, n) : SUB_SSL_ERROR_SYSCALL;
        if (err == SUB_SSL_ERROR_WANT_READ || err == SUB_SSL_ERROR_WANT_WRITE) continue;
        if (err == SUB_SSL_ERROR_SYSCALL && errno == EINTR) continue;
        if (err == SUB_SSL_ERROR_ZERO_RETURN || n == 0) return 0;
        tls_set_ossl_err("tls_read failed");
        return -1;
    }
}

long long sub_tls_write(int handle, const char *data, size_t len) {
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->kind != TLS_SLOT_CLIENT || !s->ssl) {
        tls_set_err("tls_write: invalid TLS connection handle");
        return -1;
    }
    if (!data || len == 0) return 0;
    tls_ignore_sigpipe_once();
    size_t sent = 0;
    while (sent < len) {
        size_t rem = len - sent;
        int chunk = (rem > 16384) ? 16384 : (int)rem;
        int n = g_ossl.SSL_write(s->ssl, data + sent, chunk);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        int err = g_ossl.SSL_get_error ? g_ossl.SSL_get_error(s->ssl, n) : SUB_SSL_ERROR_SYSCALL;
        if (err == SUB_SSL_ERROR_WANT_WRITE || err == SUB_SSL_ERROR_WANT_READ) continue;
        if (err == SUB_SSL_ERROR_SYSCALL && errno == EINTR) continue;
        tls_set_ossl_err("tls_write failed");
        return -1;
    }
    return (long long)sent;
}

int sub_tls_close(int handle) {
    TlsSlot *s = tls_get_slot(handle);
    if (!s) return 0;
    if (s->ssl) {
        g_ossl.SSL_shutdown(s->ssl);
        g_ossl.SSL_free(s->ssl);
        s->ssl = NULL;
    }
    if (s->owns_ctx && s->ctx) {
        g_ossl.SSL_CTX_free(s->ctx);
        s->ctx = NULL;
    }
    if (s->fd >= 0) {
        tls_close_fd(s->fd);
        s->fd = -1;
    }
    s->kind = TLS_SLOT_FREE;
    s->owns_ctx = 0;
    return 1;
}

int sub_tls_port(int handle) {
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->fd < 0) return -1;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    if (getsockname(s->fd, (struct sockaddr *)&addr, &alen) != 0) return -1;
    return (int)ntohs(addr.sin_port);
}

int sub_tls_peer(int handle, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return -1;
    out[0] = '\0';
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->fd < 0) return -1;
    struct sockaddr_in addr;
    socklen_t alen = sizeof(addr);
    if (getpeername(s->fd, (struct sockaddr *)&addr, &alen) != 0) return -1;
    char ip[64] = "";
    if (!inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof(ip))) return -1;
    snprintf(out, out_cap, "%s:%d", ip, (int)ntohs(addr.sin_port));
    return 0;
}

int sub_tls_info(int handle, char *proto_out, size_t proto_cap,
                 char *cipher_out, size_t cipher_cap) {
    if (proto_out && proto_cap > 0) proto_out[0] = '\0';
    if (cipher_out && cipher_cap > 0) cipher_out[0] = '\0';
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->kind != TLS_SLOT_CLIENT || !s->ssl) return -1;
    if (proto_out && proto_cap > 0 && g_ossl.SSL_get_version) {
        const char *p = g_ossl.SSL_get_version(s->ssl);
        if (p) snprintf(proto_out, proto_cap, "%s", p);
    }
    if (cipher_out && cipher_cap > 0 && g_ossl.SSL_get_current_cipher && g_ossl.SSL_CIPHER_get_name) {
        const void *c = g_ossl.SSL_get_current_cipher(s->ssl);
        if (c) {
            const char *cn = g_ossl.SSL_CIPHER_get_name(c);
            if (cn) snprintf(cipher_out, cipher_cap, "%s", cn);
        }
    }
    return 0;
}

int sub_tls_set_timeout(int handle, int timeout_ms) {
    TlsSlot *s = tls_get_slot(handle);
    if (!s || s->fd < 0) return -1;
    return tls_apply_timeout_fd(s->fd, timeout_ms);
}

#else /* _WIN32 clean stubs matching tcp_* stubs */

int sub_tls_available(void) { return 0; }
const char *sub_tls_version(void) { return ""; }
const char *sub_tls_last_error(void) { return g_tls_err[0] ? g_tls_err : "TLS sockets not supported on this Windows build"; }
int sub_tls_listen(const char *host, int port, const char *cert_path, const char *key_path, const char *client_ca_path) {
    (void)host; (void)port; (void)cert_path; (void)key_path; (void)client_ca_path;
    tls_set_err("tls_listen is not supported on this Windows build");
    return -1;
}
int sub_tls_accept(int server_handle) { (void)server_handle; tls_set_err("tls_accept is not supported on this Windows build"); return -1; }
int sub_tls_wrap_client_fd(int fd, const char *host, int verify, const char *ca_path) {
    (void)fd; (void)host; (void)verify; (void)ca_path;
    tls_set_err("tls_wrap_client_fd is not supported on this Windows build");
    return -1;
}
int sub_tls_connect(const char *host, int port, int verify, const char *ca_path) {
    (void)host; (void)port; (void)verify; (void)ca_path;
    tls_set_err("tls_connect is not supported on this Windows build");
    return -1;
}
long long sub_tls_read(int handle, char *buf, size_t max_bytes) { (void)handle; (void)buf; (void)max_bytes; return -1; }
long long sub_tls_write(int handle, const char *data, size_t len) { (void)handle; (void)data; (void)len; return -1; }
int sub_tls_close(int handle) { (void)handle; return 0; }
int sub_tls_port(int handle) { (void)handle; return -1; }
int sub_tls_peer(int handle, char *out, size_t out_cap) { (void)handle; if (out && out_cap) out[0] = '\0'; return -1; }
int sub_tls_info(int handle, char *proto_out, size_t proto_cap, char *cipher_out, size_t cipher_cap) {
    (void)handle;
    if (proto_out && proto_cap) proto_out[0] = '\0';
    if (cipher_out && cipher_cap) cipher_out[0] = '\0';
    return -1;
}
int sub_tls_set_timeout(int handle, int timeout_ms) { (void)handle; (void)timeout_ms; return -1; }

#endif

size_t sub_tls_sanitize_header_str(const char *src, char *dst, size_t dst_cap) {
    if (!dst || dst_cap == 0) return 0;
    if (!src) {
        dst[0] = '\0';
        return 0;
    }
    size_t j = 0;
    for (size_t i = 0; src[i] && j + 1 < dst_cap; i++) {
        unsigned char c = (unsigned char)src[i];
        /* Strip CR, LF, and NUL/control bytes except HTAB to block HTTP header injection */
        if (c == '\r' || c == '\n' || (c < 0x20 && c != '\t') || c == 0x7f) continue;
        dst[j++] = (char)c;
    }
    dst[j] = '\0';
    return j;
}
