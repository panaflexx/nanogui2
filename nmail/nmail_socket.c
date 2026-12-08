/*
 * nmail_socket.c — blocking client sockets built on socket_server.h.
 *
 * socket_server.h is a server-oriented header, but it also provides the
 * connection bookkeeping (conn_add/conn_del) and socket_write() used here.
 * It must be compiled as C (it uses compound literals and `#ifdef linux`).
 */
#include "nmail_socket.h"
#define STRINGBUF_IMPLEMENTATION  /* one TU must provide stringbuf's impl */
#include "socket_server.h"
#include <pthread.h>
#include <poll.h>
#include <sys/time.h>
#include <sys/socket.h>
#ifdef HAVE_OPENSSL
#include <openssl/x509v3.h>
#endif

static pthread_once_t g_sock_init_once = PTHREAD_ONCE_INIT;

int nmail_sock_connect(const char *host, int port, char *errbuf, int errlen) {
    pthread_once(&g_sock_init_once, socket_server_init_hash);

    char portstr[16];
    snprintf(portstr, sizeof(portstr), "%d", port);

    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    struct addrinfo *res = NULL;
    int e = getaddrinfo(host, portstr, &hints, &res);
    if (e != 0) {
        snprintf(errbuf, (size_t)errlen, "DNS lookup failed for '%s': %s",
                 host, gai_strerror(e));
        return -1;
    }

    int fd = -1;
    int saved_errno = 0;
    for (struct addrinfo *p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0)
            continue;
        if (connect(fd, p->ai_addr, p->ai_addrlen) == 0)
            break;
        saved_errno = errno;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);

    if (fd < 0) {
        snprintf(errbuf, (size_t)errlen, "could not connect to %s:%d: %s",
                 host, port,
                 saved_errno ? strerror(saved_errno) : "no address found");
        return -1;
    }

    {   int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)); }

    /* Safety net so a hung server cannot block the worker forever.
     * Send too: a peer that vanished overnight still accepts the local
     * write until TCP retransmits give up. */
    {   struct timeval tv;
        tv.tv_sec = 60;
        tv.tv_usec = 0;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)); }

    /* Register in socket_server.h's connection table so socket_write()
     * and conn_del() work on this fd.  loopfd is unused bookkeeping. */
    if (conn_add(0, fd, false) < 0) {
        snprintf(errbuf, (size_t)errlen, "connection table full");
        close(fd);
        return -1;
    }
    return fd;
}

int nmail_sock_send(int fd, const char *buf, int len) {
    int total = 0;
    while (total < len) {
        int n = socket_write(fd, buf + total, (size_t)(len - total));
        if (n <= 0)
            return -1;
        total += n;
    }
    return total;
}

int nmail_sock_recv(int fd, char *buf, int maxlen) {
#ifdef HAVE_OPENSSL
    int idx = get_conn(fd);
    if (idx >= 0 && clients[idx].ssl) {
        errno = 0;
        int n = SSL_read(clients[idx].ssl, buf, maxlen);
        if (n > 0)
            return n;
        int saved = errno;
        int e = SSL_get_error(clients[idx].ssl, n);
        if (e == SSL_ERROR_ZERO_RETURN)
            return 0;   /* orderly TLS close */
        if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE)
            return -2;  /* timeout */
        /* Some OpenSSL builds surface an SO_RCVTIMEO expiry as SYSCALL. */
        if (e == SSL_ERROR_SYSCALL && (saved == EAGAIN || saved == EWOULDBLOCK))
            return -2;
        return -1;
    }
#endif
    ssize_t n = recv(fd, buf, (size_t)maxlen, 0);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return -2; /* receive timeout */
        return -1;
    }
    return (int)n;
}

#ifdef HAVE_OPENSSL
/* Process-wide client context, built exactly once (concurrent fetch
 * threads raced the previous lazy init).  Peers are verified against the
 * system CA store and (in nmail_sock_starttls_host) the expected hostname.
 * NMAIL_TLS_INSECURE=1 in the environment disables verification for
 * servers with self-signed certificates. */
static SSL_CTX *g_tls_ctx = NULL;
static int g_tls_insecure = 0;
static pthread_once_t g_tls_ctx_once = PTHREAD_ONCE_INIT;
static void tls_ctx_init(void) {
    OPENSSL_init_ssl(OPENSSL_INIT_LOAD_SSL_STRINGS |
                     OPENSSL_INIT_LOAD_CRYPTO_STRINGS, NULL);
    g_tls_ctx = SSL_CTX_new(TLS_client_method());
    if (!g_tls_ctx)
        return;
    SSL_CTX_set_min_proto_version(g_tls_ctx, TLS1_2_VERSION);
    const char *ins = getenv("NMAIL_TLS_INSECURE");
    g_tls_insecure = ins && ins[0] && strcmp(ins, "0") != 0;
    if (g_tls_insecure) {
        fprintf(stderr, "nmail: NMAIL_TLS_INSECURE set — TLS certificates "
                        "are NOT verified\n");
        SSL_CTX_set_verify(g_tls_ctx, SSL_VERIFY_NONE, NULL);
    } else {
        SSL_CTX_set_default_verify_paths(g_tls_ctx);
        SSL_CTX_set_verify(g_tls_ctx, SSL_VERIFY_PEER, NULL);
    }
}

/* Bind the expected peer identity (SNI + certificate name check). */
static int tls_set_peer_name(SSL *ssl, const char *hostname) {
    if (!hostname || !hostname[0])
        return g_tls_insecure ? 0 : -1;
    unsigned char tmp[sizeof(struct in6_addr)];
    int is_ip = inet_pton(AF_INET, hostname, tmp) == 1 ||
                inet_pton(AF_INET6, hostname, tmp) == 1;
    if (!is_ip)
        SSL_set_tlsext_host_name(ssl, hostname);
    if (g_tls_insecure)
        return 0;
    X509_VERIFY_PARAM *vp = SSL_get0_param(ssl);
    if (is_ip)
        return X509_VERIFY_PARAM_set1_ip_asc(vp, hostname) == 1 ? 0 : -1;
    X509_VERIFY_PARAM_set_hostflags(vp, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
    return SSL_set1_host(ssl, hostname) == 1 ? 0 : -1;
}
#endif

int nmail_sock_starttls(int fd, char *errbuf, int errlen) {
    return nmail_sock_starttls_host(fd, NULL, errbuf, errlen);
}

int nmail_sock_starttls_host(int fd, const char *hostname,
                             char *errbuf, int errlen) {
#ifdef HAVE_OPENSSL
    pthread_once(&g_tls_ctx_once, tls_ctx_init);
    if (!g_tls_ctx) {
        snprintf(errbuf, (size_t)errlen, "SSL_CTX_new failed");
        return -1;
    }
    int idx = get_conn(fd);
    if (idx < 0) {
        snprintf(errbuf, (size_t)errlen, "unknown socket");
        return -1;
    }
    SSL *ssl = SSL_new(g_tls_ctx);
    if (!ssl || SSL_set_fd(ssl, fd) <= 0) {
        snprintf(errbuf, (size_t)errlen, "SSL setup failed");
        if (ssl) SSL_free(ssl);
        return -1;
    }
    if (tls_set_peer_name(ssl, hostname) < 0) {
        snprintf(errbuf, (size_t)errlen,
                 "TLS: no valid hostname to verify the certificate against");
        SSL_free(ssl);
        return -1;
    }
    SSL_set_connect_state(ssl);
    int rc = SSL_connect(ssl);
    if (rc != 1) {
        int e = SSL_get_error(ssl, rc);
        long vr = SSL_get_verify_result(ssl);
        if (vr != X509_V_OK)
            snprintf(errbuf, (size_t)errlen,
                     "TLS certificate verification failed for %s: %s "
                     "(set NMAIL_TLS_INSECURE=1 to bypass)",
                     hostname ? hostname : "?",
                     X509_verify_cert_error_string(vr));
        else
            snprintf(errbuf, (size_t)errlen,
                     "TLS handshake failed (SSL error %d)", e);
        SSL_free(ssl);
        return -1;
    }
    /* socket_write() and nmail_sock_recv() pick up ->ssl automatically;
     * conn_del() shuts it down and frees it. */
    clients[idx].ssl = ssl;
    return 0;
#else
    (void)fd;
    (void)hostname;
    snprintf(errbuf, (size_t)errlen, "this build has no TLS support");
    return -1;
#endif
}

int nmail_sock_wait_readable(int fd, int timeout_ms) {
    if (fd < 0)
        return -1;
#ifdef HAVE_OPENSSL
    /* Decrypted bytes sitting in OpenSSL's buffer do not show up in poll(). */
    int idx = get_conn(fd);
    if (idx >= 0 && clients[idx].ssl && SSL_pending(clients[idx].ssl) > 0)
        return 1;
#endif
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r;
    do {
        r = poll(&pfd, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0)
        return -1;
    if (r == 0)
        return 0;
    if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
        return -1;
    return 1;
}

void nmail_sock_abort(int fd) {
    if (fd < 0)
        return;
    /* Collapse the 60s SO_RCVTIMEO so a blocking SSL_read/recv in the
     * worker returns immediately when the GUI cancels a folder switch.
     * shutdown() alone does not reliably wake OpenSSL on all platforms. */
    struct timeval tv;
    tv.tv_sec = 0;
    tv.tv_usec = 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    shutdown(fd, SHUT_RDWR);
}

void nmail_sock_close(int fd) {
    if (fd < 0)
        return;
#ifdef HAVE_OPENSSL
    /* Quiet shutdown: do not wait for the peer close_notify. After a
     * folder-switch abort() the TCP socket is already dead and a full
     * SSL_shutdown() blocks indefinitely — that's "Opening Trash..." forever. */
    int idx = get_conn(fd);
    if (idx >= 0 && clients[idx].ssl)
        SSL_set_quiet_shutdown(clients[idx].ssl, 1);
#endif
    shutdown(fd, SHUT_RDWR); /* wakes a recv() blocked in another thread */
    conn_del(fd);            /* closes fd and frees bookkeeping */
}
