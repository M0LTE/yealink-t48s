// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-web: the phone's ACME client (RFC 8555; issue #112, docs/web.md#https).
 * It asks the owner's own CA for a certificate for the phone's address
 * (RFC 8738) and, when one resolves back to it, its DNS name, proved with
 * HTTP-01 on port 80, which t48-web already serves. Run in a child process
 * of t48-web (acme_run), so the server keeps answering, the CA's check
 * included, while this waits on the network.
 *
 *  - The certificate's key is ML-DSA-65, new each time, made here and never
 *    sent anywhere: only a CSR signed with it goes to the CA.
 *  - The account key is ECDSA P-384, signing as ES384. Keys made only once
 *    the random number generator is seeded (tls_rng_ready).
 *  - The CA is reached over HTTPS and checked against the phone's trusted
 *    roots: the image's list and the ones the owner added for SIP.
 *  - Nothing secret crosses: requests are signed, not encrypted, and what
 *    comes back is a public certificate, checked against the key before use.
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#include "t48.h"
#include "web.h"
#include "webcert.h"

#define HTTP_MS 30000          /* one request to the CA */
#define BODY_MAX (256 * 1024)
#define POLLS 60               /* an authorisation or an order, looked at again: a minute or two */

/* what the phone offers the CA: as baresip's connections (sip/patches/re-0005-tls-groups.patch) */
#define CLIENT_GROUPS "X25519MLKEM768:?SecP384r1MLKEM1024:?SecP256r1MLKEM768:secp384r1:?secp521r1:x25519:prime256v1"

#define B64URL "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"

static char err[160];          /* why it failed, for the screens */
static SSL_CTX *client;
static char nonce[256];

static int fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int fail(const char *fmt, ...)
{
    va_list ap;
    if (err[0]) return -1;    /* the first reason is the one that counts */
    va_start(ap, fmt);
    vsnprintf(err, sizeof err, fmt, ap);
    va_end(ap);
    for (char *p = err; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '?';
    return -1;
}

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Keys need a seeded generator. Linux 3.17 and later say so through getrandom; on Linux 3.6
 * rcS and the seed service leave /run/t48-seeded (docs/e2e.md#randomness), as for end-to-end
 * calls' keys. */
int tls_rng_ready(void)
{
    unsigned char b;
#ifdef T48_TEST
    if (getenv("T48_NOSEED")) return 0;     /* the tests' Linux 3.6 with no seed; test builds only */
#endif
    if (getrandom(&b, 1, GRND_NONBLOCK) == 1) return 1;
    if (errno == EAGAIN) return 0;
    return access("/run/t48-seeded", F_OK) == 0;
}

/* ---------- base64url ---------- */

static char *b64url(const unsigned char *p, size_t n)
{
    static const char tab[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    char *o = malloc(n / 3 * 4 + 5), *q = o;
    if (!o) return NULL;
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)p[i] << 16 | (i + 1 < n ? (unsigned)p[i + 1] << 8 : 0) | (i + 2 < n ? p[i + 2] : 0);
        *q++ = tab[v >> 18 & 63];
        *q++ = tab[v >> 12 & 63];
        if (i + 1 < n) *q++ = tab[v >> 6 & 63];
        if (i + 2 < n) *q++ = tab[v & 63];
    }
    *q = 0;
    return o;
}

static char *b64url_str(const char *s) { return b64url((const unsigned char *)s, strlen(s)); }

/* ---------- HTTPS to the CA ---------- */

struct resp {
    int status;
    char location[512], ctype[100];
    int retry;                 /* Retry-After, seconds; -1 none */
    char *body;
    size_t blen;
};

static int client_init(const char *certs)
{
    client = SSL_CTX_new(TLS_client_method());
    if (!client) return fail("TLS: %s", tls_error());
    SSL_CTX_set_min_proto_version(client, TLS1_2_VERSION);
    SSL_CTX_set1_groups_list(client, CLIENT_GROUPS);
    SSL_CTX_set_verify(client, SSL_VERIFY_PEER, NULL);
    /* the image's list, looked up by hash as baresip does, and each root the owner added */
    SSL_CTX_load_verify_locations(client, NULL, "/etc/ssl/certs");
    DIR *d = opendir(certs);
    struct dirent *e;
    while (d && (e = readdir(d))) {
        char path[512];
        size_t k = strlen(e->d_name);
        if (k < 5 || strcmp(e->d_name + k - 4, ".pem")) continue;
        snprintf(path, sizeof path, "%s/%s", certs, e->d_name);
        SSL_CTX_load_verify_locations(client, path, NULL);
    }
    if (d) closedir(d);
    ERR_clear_error();
    return 0;
}

/* https://host[:port]/path into its parts */
static int url_split(const char *url, char *host, size_t hn, char *port, size_t pn, char *path, size_t pathn)
{
    if (strncmp(url, "https://", 8)) return -1;
    const char *h = url + 8, *slash = strchr(h, '/'), *end = slash ? slash : h + strlen(h), *colon;
    if (*h == '[') {
        const char *rb = memchr(h, ']', (size_t)(end - h));
        if (!rb) return -1;
        snprintf(host, hn, "%.*s", (int)(rb - h - 1), h + 1);
        colon = rb + 1 < end && rb[1] == ':' ? rb + 1 : NULL;
    } else {
        colon = memchr(h, ':', (size_t)(end - h));
        snprintf(host, hn, "%.*s", (int)((colon ? colon : end) - h), h);
    }
    snprintf(port, pn, "%.*s", colon ? (int)(end - colon - 1) : 3, colon ? colon + 1 : "443");
    snprintf(path, pathn, "%s", slash ? slash : "/");
    return host[0] ? 0 : -1;
}

static int dial(const char *host, const char *port, long long deadline)
{
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *res, *a;
    int fd = -1;
    if (getaddrinfo(host, port, &hints, &res) != 0) return fail("cannot find %s", host);
    for (a = res; a && fd < 0; a = a->ai_next) {
        fd = socket(a->ai_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0) continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        if (errno == EINPROGRESS) {
            struct pollfd pf = {fd, POLLOUT, 0};
            int e = 0;
            socklen_t el = sizeof e;
            long long left = deadline - now_ms();
            if (left > 0 && poll(&pf, 1, (int)left) == 1 && getsockopt(fd, SOL_SOCKET, SO_ERROR, &e, &el) == 0 && !e) break;
        }
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) return fail("no answer from %s", host);
    return fd;
}

static void header_value(const char *line, const char *name, char *out, size_t n)
{
    size_t k = strlen(name);
    if (strncasecmp(line, name, k) || line[k] != ':') return;
    line += k + 1;
    while (*line == ' ' || *line == '\t') line++;
    snprintf(out, n, "%.*s", (int)strcspn(line, "\r\n"), line);
}

/* undo chunked transfer coding in place; the body's new length, or -1 */
static long unchunk(char *b, size_t n)
{
    size_t in = 0, out = 0;
    for (;;) {
        char *end;
        unsigned long size = strtoul(b + in, &end, 16);
        char *nl = strstr(b + in, "\r\n");
        if (!nl || end == b + in || size > n) return -1;
        in = (size_t)(nl - b) + 2;
        if (!size) break;
        if (in + size + 2 > n) return -1;
        memmove(b + out, b + in, size);
        out += size;
        in += size + 2;
    }
    b[out] = 0;
    return (long)out;
}

/* one request; the answer in r (r->body malloc'd, NUL terminated). 0, or -1 with err set */
static int https(const char *method, const char *url, const char *ctype, const char *body, const char *accept, struct resp *r)
{
    char host[256], port[8], path[1024], head[2048], *buf = NULL;
    size_t have = 0;
    long long deadline = now_ms() + HTTP_MS;
    struct conn c = {-1, NULL};
    int ret = -1;
    memset(r, 0, sizeof *r);
    r->retry = -1;
    if (url_split(url, host, sizeof host, port, sizeof port, path, sizeof path) < 0) return fail("not an https URL: %.60s", url);
    if ((c.fd = dial(host, port, deadline)) < 0) return -1;
    SSL *ssl = SSL_new(client);
    struct in6_addr a6;
    int literal = inet_pton(AF_INET, host, &a6) == 1 || inet_pton(AF_INET6, host, &a6) == 1;
    if (!ssl || SSL_set_fd(ssl, c.fd) != 1) { fail("TLS: %s", tls_error()); goto out; }
    if (literal) X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host);
    else { SSL_set_tlsext_host_name(ssl, host); X509_VERIFY_PARAM_set1_host(SSL_get0_param(ssl), host, 0); }
    for (;;) {
        int k = SSL_connect(ssl);
        if (k == 1) break;
        int e = SSL_get_error(ssl, k);
        struct pollfd pf = {c.fd, e == SSL_ERROR_WANT_WRITE ? POLLOUT : POLLIN, 0};
        long long left = deadline - now_ms();
        if ((e != SSL_ERROR_WANT_READ && e != SSL_ERROR_WANT_WRITE) || left <= 0 || poll(&pf, 1, (int)left) <= 0) {
            long v = SSL_get_verify_result(ssl);
            if (v != X509_V_OK) fail("CA certificate not trusted");
            else fail("TLS to %s failed: %s", host, tls_error());
            SSL_free(ssl);
            goto out;
        }
    }
    c.ssl = ssl;
    int n = snprintf(head, sizeof head,
                     "%s %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: t48-web\r\nAccept: %s\r\nConnection: close\r\n",
                     method, path, host, strcmp(port, "443") ? ":" : "", strcmp(port, "443") ? port : "", accept ? accept : "application/json");
    if (body) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Type: %s\r\nContent-Length: %zu\r\n", ctype, strlen(body));
    n += snprintf(head + n, sizeof head - (size_t)n, "\r\n");
    if (conn_send(&c, head, (size_t)n, deadline) < 0 || (body && conn_send(&c, body, strlen(body), deadline) < 0)) {
        fail("%s stopped answering", host);
        goto out;
    }
    if (!(buf = malloc(BODY_MAX + 1))) { fail("out of memory"); goto out; }
    for (;;) {
        if (have >= BODY_MAX) { fail("answer from %s too large", host); goto out; }
        ssize_t k = conn_recv(&c, buf + have, BODY_MAX - have, deadline);
        if (k < 0) {
            /* some servers close without close_notify once the answer is sent */
            if (have && strstr(buf, "\r\n\r\n")) break;
            fail("%s stopped answering", host);
            goto out;
        }
        if (k == 0) break;
        have += (size_t)k;
        buf[have] = 0;
    }
    buf[have] = 0;
    char *end = strstr(buf, "\r\n\r\n");
    if (!end || sscanf(buf, "HTTP/1.%*c %d", &r->status) != 1) { fail("not HTTP from %s", host); goto out; }
    *end = 0;
    int chunked = 0;
    long clen = -1;
    for (char *line = strstr(buf, "\r\n"); line && line < end; line = strstr(line + 2, "\r\n")) {
        char v[64] = "", nb[256] = "";
        line += 2;
        header_value(line, "Location", r->location, sizeof r->location);
        header_value(line, "Content-Type", r->ctype, sizeof r->ctype);
        header_value(line, "Replay-Nonce", nb, sizeof nb);
        if (nb[0] && strspn(nb, B64URL) == strlen(nb)) snprintf(nonce, sizeof nonce, "%s", nb);   /* it goes into the JWS header */
        header_value(line, "Retry-After", v, sizeof v);
        if (v[0] >= '0' && v[0] <= '9') r->retry = atoi(v);
        v[0] = 0;
        header_value(line, "Transfer-Encoding", v, sizeof v);
        if (strcasestr(v, "chunked")) chunked = 1;
        v[0] = 0;
        header_value(line, "Content-Length", v, sizeof v);
        if (v[0]) clen = atol(v);
    }
    size_t blen = have - (size_t)(end + 4 - buf);
    memmove(buf, end + 4, blen);
    buf[blen] = 0;
    if (chunked) {
        long u = unchunk(buf, blen);
        if (u < 0) { fail("bad answer from %s", host); goto out; }
        blen = (size_t)u;
    } else if (clen >= 0 && (size_t)clen < blen) {
        blen = (size_t)clen;
        buf[blen] = 0;
    }
    r->body = buf;
    r->blen = blen;
    buf = NULL;
    ret = 0;
out:
    free(buf);
    tls_close(&c);
    if (c.fd >= 0) close(c.fd);
    return ret;
}

/* an ACME error document's detail, else the status */
static int refused(const char *what, const struct resp *r)
{
    char d[120] = "";
    const char *e = r->body ? r->body + r->blen : NULL;
    if (r->body) t48_json_str(t48_json_get(r->body, e, "detail"), e, d, sizeof d);
    return fail("%s refused: %s", what, d[0] ? d : "HTTP error");
}

/* ---------- JWS, ES384 ---------- */

static EVP_PKEY *account;
static char jwk[300], thumb[64], kid[512];

static int jwk_make(void)
{
    BIGNUM *x = NULL, *y = NULL;
    unsigned char bx[48], by[48], md[32];
    unsigned mdn = 0;
    int ok = EVP_PKEY_get_bn_param(account, OSSL_PKEY_PARAM_EC_PUB_X, &x) && EVP_PKEY_get_bn_param(account, OSSL_PKEY_PARAM_EC_PUB_Y, &y) &&
             BN_bn2binpad(x, bx, 48) == 48 && BN_bn2binpad(y, by, 48) == 48;
    BN_free(x);
    BN_free(y);
    if (!ok) return fail("account key: %s", tls_error());
    char *sx = b64url(bx, 48), *sy = b64url(by, 48);
    /* the members in lexical order, no spaces: RFC 7638's form, which the thumbprint is of */
    snprintf(jwk, sizeof jwk, "{\"crv\":\"P-384\",\"kty\":\"EC\",\"x\":\"%s\",\"y\":\"%s\"}", sx, sy);
    free(sx);
    free(sy);
    EVP_Digest(jwk, strlen(jwk), md, &mdn, EVP_sha256(), NULL);
    char *t = b64url(md, mdn);
    snprintf(thumb, sizeof thumb, "%s", t);
    free(t);
    return 0;
}

/* The account key from the folder, or a new one. 0, or -1 */
static int account_load(const char *dir)
{
    char path[400];
    snprintf(path, sizeof path, "%s/%s", dir, WEBCERT_ACCOUNT);
    mkdir(dir, 0700);
    FILE *f = fopen(path, "r");
    if (f) {
        account = PEM_read_PrivateKey(f, NULL, NULL, NULL);
        fclose(f);
        if (account && EVP_PKEY_is_a(account, "EC") && EVP_PKEY_get_bits(account) == 384) return jwk_make();
        EVP_PKEY_free(account);
        account = NULL;
        logmsg("acme: the account key is unreadable or not P-384; making a new one");
    }
    if (!(account = EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-384"))) return fail("account key: %s", tls_error());
    BIO *b = BIO_new(BIO_s_mem());
    char *data, tmp[410];
    long n;
    int fd = -1;
    snprintf(tmp, sizeof tmp, "%s.new", path);
    if (!b || PEM_write_bio_PrivateKey(b, account, NULL, NULL, 0, NULL, NULL) != 1 || (n = BIO_get_mem_data(b, &data)) <= 0 ||
        (fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600)) < 0 || write(fd, data, (size_t)n) != n || fsync(fd) < 0 ||
        close(fd) < 0 || rename(tmp, path) < 0) {
        if (fd >= 0) close(fd);
        BIO_free(b);
        return fail("account key not saved: %s", strerror(errno));
    }
    BIO_free(b);
    return jwk_make();
}

/* a string for inside JSON quotes; what does not fit is cut */
static void json_escape(const char *in, char *out, size_t n)
{
    size_t k = 0;
    for (; *in && k + 7 < n; in++) {
        unsigned char c = (unsigned char)*in;
        if (c == '"' || c == '\\') { out[k++] = '\\'; out[k++] = (char)c; }
        else if (c < 32) k += (size_t)snprintf(out + k, n - k, "\\u%04x", c);
        else out[k++] = (char)c;
    }
    out[k] = 0;
}

/* the signed request body: {"protected", "payload", "signature"}; payload NULL is POST-as-GET */
static char *jws(const char *url_raw, const char *payload)
{
    char prot[2400], url[1100];
    json_escape(url_raw, url, sizeof url);
    unsigned char *der = NULL, raw[96];
    size_t dlen = 0;
    EVP_MD_CTX *md = EVP_MD_CTX_new();
    char *p64 = NULL, *b64 = NULL, *s64 = NULL, *out = NULL, *input = NULL;
    if (kid[0]) snprintf(prot, sizeof prot, "{\"alg\":\"ES384\",\"kid\":\"%s\",\"nonce\":\"%s\",\"url\":\"%s\"}", kid, nonce, url);
    else snprintf(prot, sizeof prot, "{\"alg\":\"ES384\",\"jwk\":%s,\"nonce\":\"%s\",\"url\":\"%s\"}", jwk, nonce, url);
    p64 = b64url_str(prot);
    b64 = b64url_str(payload ? payload : "");
    if (!md || !p64 || !b64 || !(input = malloc(strlen(p64) + strlen(b64) + 2))) goto out;
    sprintf(input, "%s.%s", p64, b64);
    if (EVP_DigestSignInit(md, NULL, EVP_sha384(), NULL, account) != 1 || EVP_DigestSign(md, NULL, &dlen, (unsigned char *)input, strlen(input)) != 1 ||
        !(der = malloc(dlen)) || EVP_DigestSign(md, der, &dlen, (unsigned char *)input, strlen(input)) != 1)
        goto out;
    /* JWS wants r and s side by side, 48 bytes each, not OpenSSL's DER */
    const unsigned char *q = der;
    ECDSA_SIG *sig = d2i_ECDSA_SIG(NULL, &q, (long)dlen);
    if (!sig) goto out;
    int ok = BN_bn2binpad(ECDSA_SIG_get0_r(sig), raw, 48) == 48 && BN_bn2binpad(ECDSA_SIG_get0_s(sig), raw + 48, 48) == 48;
    ECDSA_SIG_free(sig);
    if (!ok || !(s64 = b64url(raw, 96))) goto out;
    size_t n = strlen(p64) + strlen(b64) + strlen(s64) + 64;
    if ((out = malloc(n))) snprintf(out, n, "{\"protected\":\"%s\",\"payload\":\"%s\",\"signature\":\"%s\"}", p64, b64, s64);
out:
    if (!out) fail("signing: %s", tls_error());
    EVP_MD_CTX_free(md);
    free(der);
    free(p64);
    free(b64);
    free(s64);
    free(input);
    return out;
}

/* a signed POST, again once with a fresh nonce if the CA says the old one was bad */
static int post(const char *what, const char *url, const char *payload, const char *accept, struct resp *r)
{
    for (int tries = 0; tries < 2; tries++) {
        char *body = jws(url, payload);
        if (!body) return -1;
        int k = https("POST", url, "application/jose+json", body, accept, r);
        free(body);
        if (k < 0) return -1;
        if (r->status < 400) return 0;
        if (r->status == 400 && r->body && strstr(r->body, "urn:ietf:params:acme:error:badNonce") && tries == 0) { free(r->body); continue; }
        refused(what, r);
        free(r->body);
        r->body = NULL;
        return -1;
    }
    return -1;
}

static void wait_s(int s)
{
    if (s < 0) s = 1;
    if (s > 10) s = 10;
    if (s) sleep((unsigned)s);
}

/* ---------- the certificate's key and request ---------- */

/* the CSR, as base64url DER: the names in subjectAltName alone, the subject empty (RFC 8555 allows it,
 * and a common name is capped at 64 characters where a DNS name is not). The names were
 * checked before they got here: an address from the interface, a DNS name of letters, digits, - and . */
static char *csr_make(EVP_PKEY *key, const char *ip, const char *dns)
{
    X509_REQ *req = X509_REQ_new();
    X509_NAME *nm = X509_NAME_new();
    STACK_OF(X509_EXTENSION) *exts = sk_X509_EXTENSION_new_null();
    X509_EXTENSION *san = NULL;
    unsigned char *der = NULL;
    char *out = NULL, names[400];
    int len;
    snprintf(names, sizeof names, "IP:%s%s%s", ip, dns[0] ? ",DNS:" : "", dns);
    if (!req || !nm || !exts || !(san = X509V3_EXT_conf_nid(NULL, NULL, NID_subject_alt_name, names)) || !sk_X509_EXTENSION_push(exts, san))
        goto out;
    san = NULL;
    if (!X509_REQ_set_subject_name(req, nm) || !X509_REQ_set_pubkey(req, key) || !X509_REQ_add_extensions(req, exts) ||
        X509_REQ_sign(req, key, NULL) <= 0 || (len = i2d_X509_REQ(req, &der)) <= 0)
        goto out;
    out = b64url(der, (size_t)len);
out:
    if (!out) fail("request: %s", tls_error());
    OPENSSL_free(der);
    X509_EXTENSION_free(san);
    sk_X509_EXTENSION_pop_free(exts, X509_EXTENSION_free);
    X509_NAME_free(nm);
    X509_REQ_free(req);
    return out;
}

/* ---------- names ---------- */

/* The phone's DNS name: the one its address resolves back to, if that name resolves to the
 * address again. Local names (localhost) do not count. "" for none. */
void acme_dns_name(const char *ip, char *out, size_t n)
{
    struct sockaddr_in sa = {.sin_family = AF_INET};
    char name[256];
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res, *a;
    int given = 0;
    out[0] = 0;
#ifdef T48_TEST
    /* the tests: a name without DNS, checked as a looked-up one is; test builds only */
    if (getenv("T48_DNS_NAME")) { snprintf(name, sizeof name, "%s", getenv("T48_DNS_NAME")); given = 1; }
#endif
    if (!given && (inet_pton(AF_INET, ip, &sa.sin_addr) != 1 ||
                   getnameinfo((struct sockaddr *)&sa, sizeof sa, name, sizeof name, NULL, 0, NI_NAMEREQD)))
        return;
    size_t k = strlen(name);
    if (k && name[k - 1] == '.') name[--k] = 0;
    if (!k || !strcasecmp(name, "localhost") || (k > 10 && !strcasecmp(name + k - 10, ".localhost"))) return;
    for (const char *p = name; *p; p++)
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '.')) return;
    if (given) { snprintf(out, n, "%s", name); return; }
    if (getaddrinfo(name, NULL, &hints, &res)) return;
    for (a = res; a; a = a->ai_next)
        if (((struct sockaddr_in *)a->ai_addr)->sin_addr.s_addr == sa.sin_addr.s_addr) { snprintf(out, n, "%s", name); break; }
    freeaddrinfo(res);
}

/* ---------- the order ---------- */

static int json_url(const struct resp *r, const char *key, char *out, size_t n)
{
    return t48_json_str(t48_json_get(r->body, r->body + r->blen, key), r->body + r->blen, out, n) && !strncmp(out, "https://", 8);
}

static int json_status(const struct resp *r, char *out, size_t n)
{
    out[0] = 0;
    return t48_json_str(t48_json_get(r->body, r->body + r->blen, "status"), r->body + r->blen, out, n);
}

static int token_ok(const char *t)
{
    if (!t[0] || strlen(t) > 128) return 0;
    for (; *t; t++)
        if (!((*t >= 'a' && *t <= 'z') || (*t >= 'A' && *t <= 'Z') || (*t >= '0' && *t <= '9') || *t == '-' || *t == '_')) return 0;
    return 1;
}

/* one authorisation: done already, or HTTP-01 answered and waited for */
static int authorize(const char *url, const char *chal_dir)
{
    struct resp r;
    char status[32], curl[512] = "", token[160] = "", path[600], what[64] = "the address";
    if (post("Authorization", url, NULL, NULL, &r) < 0) return -1;
    const char *e = r.body + r.blen, *id = t48_json_get(r.body, e, "identifier");
    t48_json_str(t48_json_get(id, e, "value"), e, what, sizeof what);
    json_status(&r, status, sizeof status);
    if (!strcmp(status, "valid")) { free(r.body); return 0; }
    for (const char *c = t48_json_first(t48_json_get(r.body, e, "challenges"), e); c; c = t48_json_next(c, e)) {
        char type[32] = "";
        t48_json_str(t48_json_get(c, e, "type"), e, type, sizeof type);
        if (strcmp(type, "http-01")) continue;
        t48_json_str(t48_json_get(c, e, "url"), e, curl, sizeof curl);
        t48_json_str(t48_json_get(c, e, "token"), e, token, sizeof token);
    }
    free(r.body);
    if (strncmp(curl, "https://", 8) || !token_ok(token)) return fail("the CA offers no HTTP-01 check for %s", what);

    /* the answer, where t48-web serves it at /.well-known/acme-challenge/TOKEN */
    char keyauth[300];
    snprintf(keyauth, sizeof keyauth, "%s.%s", token, thumb);
    mkdir(chal_dir, 0700);
    snprintf(path, sizeof path, "%s/%s", chal_dir, token);
    if (save_file(path, keyauth, 0600) < 0) return fail("cannot write the check: %s", strerror(errno));
    int ret = -1;
    if (post("Challenge", curl, "{}", NULL, &r) < 0) goto out;
    free(r.body);
    for (int i = 0; i < POLLS; i++) {
        if (post("Authorization", url, NULL, NULL, &r) < 0) goto out;
        json_status(&r, status, sizeof status);
        if (!strcmp(status, "valid")) { free(r.body); ret = 0; goto out; }
        if (strcmp(status, "pending") && strcmp(status, "processing")) {
            char d[120] = "";
            const char *re = r.body + r.blen;
            for (const char *c = t48_json_first(t48_json_get(r.body, re, "challenges"), re); c && !d[0]; c = t48_json_next(c, re))
                t48_json_str(t48_json_get(t48_json_get(c, re, "error"), re, "detail"), re, d, sizeof d);
            free(r.body);
            fail("the CA could not check %s: %s", what, d[0] ? d : status);
            goto out;
        }
        int wait = r.retry;
        free(r.body);
        wait_s(wait);
    }
    fail("the CA did not check %s in time", what);
out:
    unlink(path);
    return ret;
}

/* one order, from asking to installing: 0, or -1 with err set */
static int order(const char *dir, const char *directory, const char *new_order, const char *ip, const char *dns, const char *chal_dir,
                 long long started)
{
    struct resp r = {0};
    char order_url[512] = "", finalize[512] = "", cert_url[512] = "", status[32], payload[700], date[16];
    EVP_PKEY *key = NULL;
    STACK_OF(X509) *chain = NULL;
    int ok = -1;

    if (dns[0]) snprintf(payload, sizeof payload, "{\"identifiers\":[{\"type\":\"ip\",\"value\":\"%s\"},{\"type\":\"dns\",\"value\":\"%s\"}]}", ip, dns);
    else snprintf(payload, sizeof payload, "{\"identifiers\":[{\"type\":\"ip\",\"value\":\"%s\"}]}", ip);
    if (post("Order", new_order, payload, NULL, &r) < 0) goto out;
    snprintf(order_url, sizeof order_url, "%s", r.location);
    if (!json_url(&r, "finalize", finalize, sizeof finalize) || strncmp(order_url, "https://", 8)) { fail("the CA's order has no finalize URL"); goto out; }
    {
        /* the URLs first: authorize() makes more requests, which reuse r */
        char authz[4][512];
        int na = 0;
        const char *e = r.body + r.blen;
        for (const char *a = t48_json_first(t48_json_get(r.body, e, "authorizations"), e); a && na < 4; a = t48_json_next(a, e))
            if (t48_json_str(a, e, authz[na], sizeof authz[0]) && !strncmp(authz[na], "https://", 8)) na++;
        free(r.body);
        r.body = NULL;
        for (int i = 0; i < na; i++)
            if (authorize(authz[i], chal_dir) < 0) goto out;
    }

    if (!(key = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65"))) { fail("ML-DSA key: %s", tls_error()); goto out; }
    char *csr = csr_make(key, ip, dns);
    if (!csr) goto out;
    char *fin = malloc(strlen(csr) + 32);
    if (!fin) { free(csr); fail("out of memory"); goto out; }
    sprintf(fin, "{\"csr\":\"%s\"}", csr);
    free(csr);
    int k = post("Finalize", finalize, fin, NULL, &r);
    free(fin);
    if (k < 0) goto out;
    for (int i = 0;; i++) {
        json_status(&r, status, sizeof status);
        if (!strcmp(status, "valid") && json_url(&r, "certificate", cert_url, sizeof cert_url)) break;
        if ((strcmp(status, "processing") && strcmp(status, "valid")) || i == POLLS) {
            fail("the CA did not issue the certificate (%s)", status[0] ? status : "no status");
            goto out;
        }
        int wait = r.retry;
        free(r.body);
        r.body = NULL;
        wait_s(wait);
        if (post("Order", order_url, NULL, NULL, &r) < 0) goto out;
    }
    free(r.body);
    r.body = NULL;
    if (post("Certificate", cert_url, NULL, "application/pem-certificate-chain", &r) < 0) goto out;

    /* what came back must be for this key before it goes anywhere near the server */
    chain = sk_X509_new_null();
    BIO *b = BIO_new_mem_buf(r.body, (int)r.blen);
    X509 *x;
    while (chain && b && sk_X509_num(chain) < 8 && (x = PEM_read_bio_X509(b, NULL, NULL, NULL))) sk_X509_push(chain, x);
    BIO_free(b);
    ERR_clear_error();
    if (!chain || !sk_X509_num(chain)) { fail("the CA sent no certificate"); goto out; }
    if (X509_check_private_key(sk_X509_value(chain, 0), key) != 1) { ERR_clear_error(); fail("the CA's certificate is not for this key"); goto out; }
    const char *why;
    if (tls_store(dir, chain, key, "acme", directory, started, &why) < 0) { fail("not saved: %s", why); goto out; }
    struct webcert w;
    webcert_load(dir, &w);
    cert_date(w.leaf.not_after, date, sizeof date);
    logmsg("acme: certificate installed: %s, %s, expires %s", w.leaf.names, w.key_text, date);
    ok = 0;
out:
    free(r.body);
    sk_X509_pop_free(chain, X509_free);
    EVP_PKEY_free(key);
    return ok;
}

int acme_run(const char *dir, const char *directory, const char *ip, const char *chal_dir, const char *certs)
{
    struct resp r = {0};
    char new_nonce[512] = "", new_account[512] = "", new_order[512] = "", dns[256];
    long long started = webcert_now();
    int ok = -1;

    err[0] = kid[0] = nonce[0] = 0;
    acme_dns_name(ip, dns, sizeof dns);
    logmsg("acme: asking %s for %s%s%s", directory, ip, dns[0] ? ", " : "", dns);
    if (!tls_rng_ready()) { fail("random seed not saved yet"); goto out; }
    if (client_init(certs) < 0 || account_load(dir) < 0) goto out;

    if (https("GET", directory, NULL, NULL, NULL, &r) < 0) goto out;
    if (r.status != 200 || !json_url(&r, "newNonce", new_nonce, sizeof new_nonce) || !json_url(&r, "newAccount", new_account, sizeof new_account) ||
        !json_url(&r, "newOrder", new_order, sizeof new_order)) {
        fail("not an ACME directory");
        goto out;
    }
    free(r.body);
    r.body = NULL;
    if (https("HEAD", new_nonce, NULL, NULL, NULL, &r) < 0) goto out;
    free(r.body);
    r.body = NULL;
    if (!nonce[0]) { fail("the CA sent no nonce"); goto out; }

    /* the account: made the first time, found again by its key after that */
    if (post("Account", new_account, "{\"termsOfServiceAgreed\":true}", NULL, &r) < 0) goto out;
    free(r.body);
    r.body = NULL;
    if (strncmp(r.location, "https://", 8) || strpbrk(r.location, "\"\\")) { fail("the CA gave no account URL"); goto out; }
    snprintf(kid, sizeof kid, "%s", r.location);

    ok = order(dir, directory, new_order, ip, dns, chal_dir, started);
    /* the name comes from reverse DNS, which others on the network may be able to steer: the address alone is enough */
    if (ok < 0 && dns[0]) {
        logmsg("acme: with %s: %s; again for %s alone", dns, err, ip);
        err[0] = 0;
        ok = order(dir, directory, new_order, ip, "", chal_dir, started);
    }
out:
    free(r.body);
    EVP_PKEY_free(account);
    account = NULL;
    if (client) { SSL_CTX_free(client); client = NULL; }
    if (ok < 0) {
        struct webcert w;
        webcert_load(dir, &w);
        w.last_try = started;
        w.fails++;
        snprintf(w.error, sizeof w.error, "%s", err[0] ? err : "failed");
        webcert_state_save(dir, &w);
        logmsg("acme: failed: %s", w.error);
    }
    return ok;
}
