// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-web: HTTPS (issue #112, docs/web.md#https). The TLS side of a connection,
 * the server's certificate and key from the folder (opt.https), and putting a
 * new pair there, uploaded or from the ACME CA (acme.c). OpenSSL, linked in
 * statically as it is into baresip.
 *
 * TLS 1.3 only. Key exchange: X25519MLKEM768, then SecP384r1MLKEM1024, then
 * secp384r1 for a browser with no hybrid; no 256-bit curve on its own
 * (docs/sip.md#quantum-safe has why). The certificate is whatever is
 * installed: ML-DSA from the phone's own ACME requests, anything uploaded.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include "web.h"
#include "webcert.h"

/* the listener's groups: the order is ours, and a client with a share for none of them is asked for the first it has */
#define SERVER_GROUPS "X25519MLKEM768:SecP384r1MLKEM1024:secp384r1"

static SSL_CTX *server;
static struct { long long mtime, size, ino; } seen[2];   /* chain.pem, key.pem as last loaded or tried */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* OpenSSL's last error, as one short line */
const char *tls_error(void)
{
    static char b[160];
    unsigned long e = ERR_peek_last_error();
    const char *r = e ? ERR_reason_error_string(e) : NULL;
    snprintf(b, sizeof b, "%s", r ? r : "unknown error");
    ERR_clear_error();
    return b;
}

/* ---------- the server's certificate ---------- */

static int file_changed(const char *path, int i)
{
    struct stat st;
    long long m = 0, s = -1, n = 0;
    if (stat(path, &st) == 0) { m = (long long)st.st_mtime; s = (long long)st.st_size; n = (long long)st.st_ino; }
    if (seen[i].mtime == m && seen[i].size == s && seen[i].ino == n) return 0;
    seen[i].mtime = m;
    seen[i].size = s;
    seen[i].ino = n;
    return 1;
}

int tls_load(const char *dir)
{
    char chain[400], key[400];
    snprintf(chain, sizeof chain, "%s/%s", dir, WEBCERT_CHAIN);
    snprintf(key, sizeof key, "%s/%s", dir, WEBCERT_KEY);
    int changed = file_changed(chain, 0);
    changed |= file_changed(key, 1);
    if (!changed) return server != NULL;
    if (server) { SSL_CTX_free(server); server = NULL; }
    if (seen[0].size < 0 || seen[1].size < 0) return 0;   /* nothing installed: plain HTTP, as before */

    SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
    if (!ctx) { logmsg("https: %s", tls_error()); return 0; }
    SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION);
    SSL_CTX_set_options(ctx, SSL_OP_CIPHER_SERVER_PREFERENCE | SSL_OP_NO_RENEGOTIATION);
    if (SSL_CTX_set1_groups_list(ctx, SERVER_GROUPS) != 1 || SSL_CTX_use_certificate_chain_file(ctx, chain) != 1 ||
        SSL_CTX_use_PrivateKey_file(ctx, key, SSL_FILETYPE_PEM) != 1 || SSL_CTX_check_private_key(ctx) != 1) {
        logmsg("https: certificate not used: %s", tls_error());
        SSL_CTX_free(ctx);
        return 0;
    }
    server = ctx;
    logmsg("https: certificate loaded");
    return 1;
}

int tls_ready(void) { return server != NULL; }

/* ---------- a connection ---------- */

/* wait for the socket to be ready for what OpenSSL (or plain recv) wants; 0, or -1 at the deadline */
static int wait_for(int fd, int events, long long deadline)
{
    for (;;) {
        long long left = deadline - now_ms();
        if (left <= 0) return -1;
        struct pollfd pf = {fd, (short)events, 0};
        int k = poll(&pf, 1, left > 1000 ? 1000 : (int)left);
        if (k > 0) return 0;
        if (k < 0 && errno != EINTR) return -1;
    }
}

static int ssl_wait(SSL *ssl, int fd, int ret, long long deadline)
{
    int e = SSL_get_error(ssl, ret);
    if (e == SSL_ERROR_WANT_READ) return wait_for(fd, POLLIN, deadline);
    if (e == SSL_ERROR_WANT_WRITE) return wait_for(fd, POLLOUT, deadline);
    return -1;
}

int tls_accept(struct conn *c, long long deadline)
{
    SSL *ssl = server ? SSL_new(server) : NULL;
    if (!ssl || SSL_set_fd(ssl, c->fd) != 1) { SSL_free(ssl); return -1; }
    for (;;) {
        int k = SSL_accept(ssl);
        if (k == 1) break;
        if (ssl_wait(ssl, c->fd, k, deadline) < 0) { ERR_clear_error(); SSL_free(ssl); return -1; }
    }
    c->ssl = ssl;
    return 0;
}

void tls_close(struct conn *c)
{
    if (!c->ssl) return;
    SSL_shutdown(c->ssl);   /* close_notify, once; the socket closes next whatever came back */
    SSL_free(c->ssl);
    c->ssl = NULL;
    ERR_clear_error();
}

ssize_t conn_recv(struct conn *c, void *buf, size_t n, long long deadline)
{
    for (;;) {
        if (!c->ssl) {
            if (wait_for(c->fd, POLLIN, deadline) < 0) return -1;
            ssize_t k = recv(c->fd, buf, n, 0);
            if (k < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            return k;
        }
        int k = SSL_read(c->ssl, buf, n > 1 << 30 ? 1 << 30 : (int)n);
        if (k > 0) return k;
        if (SSL_get_error(c->ssl, k) == SSL_ERROR_ZERO_RETURN) return 0;
        if (ssl_wait(c->ssl, c->fd, k, deadline) < 0) { ERR_clear_error(); return -1; }
    }
}

int conn_send(struct conn *c, const void *data, size_t n, long long deadline)
{
    const char *p = data;
    while (n) {
        if (!c->ssl) {
            if (wait_for(c->fd, POLLOUT, deadline) < 0) return -1;
            ssize_t k = send(c->fd, p, n, MSG_NOSIGNAL);
            if (k < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (k <= 0) return -1;
            p += k;
            n -= (size_t)k;
            continue;
        }
        int k = SSL_write(c->ssl, p, n > 1 << 20 ? 1 << 20 : (int)n);
        if (k > 0) { p += k; n -= (size_t)k; continue; }
        if (ssl_wait(c->ssl, c->fd, k, deadline) < 0) { ERR_clear_error(); return -1; }
    }
    return 0;
}

/* ---------- putting a certificate and key in the folder ---------- */

static int write_new(const char *path, BIO *b, int mode)
{
    char *data;
    long n = BIO_get_mem_data(b, &data);
    char tmp[420];
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    if (fchmod(fd, (mode_t)mode) < 0 || write(fd, data, (size_t)n) != (ssize_t)n || fsync(fd) < 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    return close(fd);
}

int tls_store(const char *dir, STACK_OF(X509) *chain, EVP_PKEY *key, const char *source, const char *directory, long long tried,
              const char **why)
{
    char kp[400], cp[400], tmp[420];
    BIO *kb = BIO_new(BIO_s_mem()), *cb = BIO_new(BIO_s_mem());
    int ok = kb && cb;
    *why = "out of memory";
    /* the key as PKCS#8, unencrypted: only root can read the folder, and the phone must start without a person */
    ok = ok && PEM_write_bio_PrivateKey(kb, key, NULL, NULL, 0, NULL, NULL) == 1;
    for (int i = 0; ok && i < sk_X509_num(chain); i++) ok = PEM_write_bio_X509(cb, sk_X509_value(chain, i)) == 1;
    mkdir(dir, 0700);
    chmod(dir, 0700);
    snprintf(kp, sizeof kp, "%s/%s", dir, WEBCERT_KEY);
    snprintf(cp, sizeof cp, "%s/%s", dir, WEBCERT_CHAIN);
    if (ok && (write_new(kp, kb, 0600) < 0 || write_new(cp, cb, 0600) < 0)) { *why = strerror(errno); ok = 0; }
    /* both are written before either is renamed; the server checks they match before using them */
    if (ok) {
        snprintf(tmp, sizeof tmp, "%s.new", kp);
        if (rename(tmp, kp) < 0) { *why = strerror(errno); ok = 0; }
        snprintf(tmp, sizeof tmp, "%s.new", cp);
        if (ok && rename(tmp, cp) < 0) { *why = strerror(errno); ok = 0; }
    }
    BIO_free(kb);
    BIO_free(cb);
    if (!ok) return -1;
    struct webcert w;
    webcert_load(dir, &w);
    snprintf(w.source, sizeof w.source, "%s", source);
    snprintf(w.directory, sizeof w.directory, "%s", directory ? directory : "");
    if (tried) w.last_try = tried;
    w.fails = 0;
    w.error[0] = 0;
    webcert_state_save(dir, &w);
    return 0;
}

/* no passphrase is asked for: an encrypted key is refused */
static int no_password(char *buf, int size, int rw, void *u)
{
    (void)buf; (void)size; (void)rw; (void)u;
    return -1;
}

int tls_upload(const char *dir, const char *chain_pem, size_t clen, const char *key_pem, size_t klen, const char **why)
{
    static char reason[160];
    STACK_OF(X509) *chain = sk_X509_new_null();
    EVP_PKEY *key = NULL;
    BIO *b;
    X509 *x;
    int r = -1;
    if (!chain || !clen || !klen || clen > WEBCERT_FILE_MAX || klen > WEBCERT_FILE_MAX) {
        *why = !clen ? "no certificate" : !klen ? "no key" : "file too large";
        goto out;
    }
    b = BIO_new_mem_buf(chain_pem, (int)clen);
    while (b && sk_X509_num(chain) < 8 && (x = PEM_read_bio_X509(b, NULL, no_password, NULL))) sk_X509_push(chain, x);
    BIO_free(b);
    ERR_clear_error();
    if (!sk_X509_num(chain)) { *why = "no PEM certificate in the file"; goto out; }
    if (memmem(key_pem, klen, "ENCRYPTED", 9)) { *why = "the key has a passphrase: upload it without one"; goto out; }
    b = BIO_new_mem_buf(key_pem, (int)klen);
    key = b ? PEM_read_bio_PrivateKey(b, NULL, no_password, NULL) : NULL;
    BIO_free(b);
    if (!key) { ERR_clear_error(); *why = "no PEM private key in the key file"; goto out; }
    x = sk_X509_value(chain, 0);
    if (X509_check_private_key(x, key) != 1) { ERR_clear_error(); *why = "the key does not match the certificate"; goto out; }
    if (ASN1_TIME_cmp_time_t(X509_get0_notAfter(x), time(NULL)) <= 0) { *why = "the certificate has expired"; goto out; }
    if (tls_store(dir, chain, key, "upload", NULL, 0, why) < 0) {
        snprintf(reason, sizeof reason, "not saved: %s", *why);
        *why = reason;
        goto out;
    }
    r = 0;
out:
    EVP_PKEY_free(key);
    sk_X509_pop_free(chain, X509_free);
    return r;
}
