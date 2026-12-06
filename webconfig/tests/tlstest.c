// SPDX-License-Identifier: AGPL-3.0-or-later
/*
 * t48-tlstest: the HTTPS tests' helper (issue #112, docs/web.md#https), on the
 * same OpenSSL as t48-web, so the tests need nothing newer on the PC.
 *
 *   t48-tlstest get HOST PORT PATH ROOT [GROUPS]
 *       one GET over TLS, the root trusted; prints version=, group=, sigalg=,
 *       peer_key=, verify=, then "--" and the answer as it came
 *   t48-tlstest mkca DIR mldsa|classic
 *       a test CA: root.pem and int.pem with their keys (ML-DSA-87 and -65,
 *       or P-384 for both)
 *   t48-tlstest issue CADIR OUTDIR mldsa|p384|rsa FROM DAYS NAME...
 *       a leaf key (OUTDIR/key.pem) and OUTDIR/chain.pem (leaf, intermediate),
 *       valid from FROM seconds from now for DAYS days; NAME ip:ADDR or dns:NAME
 *   t48-tlstest sign CADIR CSRFILE DAYS
 *       a certificate for a DER CSR's key and names, leaf and intermediate as
 *       PEM on standard output: the fake ACME CA's issuing
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

static int die(const char *what)
{
    fprintf(stderr, "t48-tlstest: %s\n", what);
    ERR_print_errors_fp(stderr);
    return 1;
}

static int get(const char *host, const char *port, const char *path, const char *root, const char *groups)
{
    struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_STREAM}, *res;
    char req[512], buf[65536];
    if (getaddrinfo(host, port, &hints, &res)) return die("no such host");
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, res->ai_addr, res->ai_addrlen) < 0) return die("cannot connect");
    freeaddrinfo(res);
    SSL_CTX *ctx = SSL_CTX_new(TLS_client_method());
    SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
    if (groups && SSL_CTX_set1_groups_list(ctx, groups) != 1) return die("groups");
    if (SSL_CTX_load_verify_locations(ctx, root, NULL) != 1) return die("root");
    SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);   /* the result is printed, not acted on */
    SSL *ssl = SSL_new(ctx);
    SSL_set_fd(ssl, fd);
    X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(ssl), host);
    if (SSL_connect(ssl) != 1) {
        printf("handshake=failed\n");
        ERR_print_errors_fp(stdout);
        return 0;
    }
    const char *g = SSL_group_to_name(ssl, SSL_get_negotiated_group(ssl)), *sig = NULL;
    SSL_get0_peer_signature_name(ssl, &sig);
    EVP_PKEY *pk = SSL_get0_peer_certificate(ssl) ? X509_get0_pubkey(SSL_get0_peer_certificate(ssl)) : NULL;
    long v = SSL_get_verify_result(ssl);
    printf("version=%s\ngroup=%s\nsigalg=%s\npeer_key=%s\nverify=%s\n--\n", SSL_get_version(ssl), g ? g : "?", sig ? sig : "?",
           pk ? EVP_PKEY_get0_type_name(pk) : "?", v == X509_V_OK ? "ok" : X509_verify_cert_error_string(v));
    snprintf(req, sizeof req, "GET %s HTTP/1.1\r\nHost: %s:%s\r\nConnection: close\r\n\r\n", path, host, port);
    SSL_write(ssl, req, (int)strlen(req));
    int k;
    while ((k = SSL_read(ssl, buf, sizeof buf)) > 0) fwrite(buf, 1, (size_t)k, stdout);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);
    return 0;
}

static EVP_PKEY *keygen(const char *type)
{
    if (!strcmp(type, "mldsa") || !strcmp(type, "ML-DSA-65")) return EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
    if (!strcmp(type, "ML-DSA-87")) return EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-87");
    if (!strcmp(type, "p384") || !strcmp(type, "classic")) return EVP_PKEY_Q_keygen(NULL, NULL, "EC", "P-384");
    if (!strcmp(type, "rsa")) return EVP_PKEY_Q_keygen(NULL, NULL, "RSA", (size_t)2048);
    return NULL;
}

static int save_key(const char *path, EVP_PKEY *k)
{
    FILE *f = fopen(path, "w");
    int ok = f && PEM_write_PrivateKey(f, k, NULL, NULL, 0, NULL, NULL) == 1;
    if (f) fclose(f);
    return ok ? 0 : -1;
}

static int save_certs(const char *path, X509 *a, X509 *b)
{
    FILE *f = fopen(path, "w");
    int ok = f && PEM_write_X509(f, a) == 1 && (!b || PEM_write_X509(f, b) == 1);
    if (f) fclose(f);
    return ok ? 0 : -1;
}

static X509 *load_cert(const char *dir, const char *name)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "r");
    X509 *x = f ? PEM_read_X509(f, NULL, NULL, NULL) : NULL;
    if (f) fclose(f);
    return x;
}

static EVP_PKEY *load_key(const char *dir, const char *name)
{
    char p[600];
    snprintf(p, sizeof p, "%s/%s", dir, name);
    FILE *f = fopen(p, "r");
    EVP_PKEY *k = f ? PEM_read_PrivateKey(f, NULL, NULL, NULL) : NULL;
    if (f) fclose(f);
    return k;
}

static void ext(X509 *x, X509 *issuer, int nid, const char *value)
{
    X509V3_CTX c;
    X509V3_set_ctx(&c, issuer ? issuer : x, x, NULL, NULL, 0);
    X509_EXTENSION *e = X509V3_EXT_conf_nid(NULL, &c, nid, value);
    if (e) { X509_add_ext(x, e, -1); X509_EXTENSION_free(e); }
}

/* a certificate for key, named cn, issued by issuer (NULL: itself) with ikey */
static X509 *make(EVP_PKEY *key, const char *cn, X509 *issuer, EVP_PKEY *ikey, long from, long days, int ca)
{
    static long serial = 1;
    X509 *x = X509_new();
    X509_set_version(x, 2);
    ASN1_INTEGER_set(X509_get_serialNumber(x), (long)time(NULL) * 100 + serial++);
    X509_gmtime_adj(X509_getm_notBefore(x), from);
    X509_gmtime_adj(X509_getm_notAfter(x), from + days * 86400);
    X509_NAME *n = (X509_NAME *)X509_get_subject_name(x);
    X509_NAME_add_entry_by_txt(n, "O", MBSTRING_ASC, (const unsigned char *)"t48 test only", -1, -1, 0);
    X509_NAME_add_entry_by_txt(n, "CN", MBSTRING_ASC, (const unsigned char *)cn, -1, -1, 0);
    X509_set_issuer_name(x, issuer ? X509_get_subject_name(issuer) : n);
    X509_set_pubkey(x, key);
    if (ca) ext(x, issuer, NID_basic_constraints, "critical,CA:TRUE");
    if (ca) ext(x, issuer, NID_key_usage, "critical,keyCertSign,cRLSign");
    ext(x, issuer, NID_subject_key_identifier, "hash");
    if (issuer) ext(x, issuer, NID_authority_key_identifier, "keyid:always");
    (void)ikey;
    return x;
}

static int sign(X509 *x, EVP_PKEY *ikey)
{
    const EVP_MD *md = EVP_PKEY_is_a(ikey, "EC") || EVP_PKEY_is_a(ikey, "RSA") ? EVP_sha384() : NULL;
    return X509_sign(x, ikey, md) > 0 ? 0 : -1;
}

static int mkca(const char *dir, const char *kind)
{
    int pq = !strcmp(kind, "mldsa");
    EVP_PKEY *rk = keygen(pq ? "ML-DSA-87" : "classic"), *ik = keygen(pq ? "ML-DSA-65" : "classic");
    if (!rk || !ik) return die("keys");
    X509 *root = make(rk, pq ? "T48 Test PQ Root" : "T48 Test Classic Root", NULL, rk, -86400, 3650, 1);
    if (sign(root, rk) < 0) return die("root");
    X509 *in = make(ik, pq ? "T48 Test PQ Intermediate" : "T48 Test Classic Intermediate", root, rk, -86400, 3650, 1);
    if (sign(in, rk) < 0) return die("intermediate");
    char p[600];
    snprintf(p, sizeof p, "%s/root.key", dir);
    if (save_key(p, rk) < 0) return die("save");
    snprintf(p, sizeof p, "%s/int.key", dir);
    if (save_key(p, ik) < 0) return die("save");
    snprintf(p, sizeof p, "%s/root.pem", dir);
    if (save_certs(p, root, NULL) < 0) return die("save");
    snprintf(p, sizeof p, "%s/int.pem", dir);
    if (save_certs(p, in, NULL) < 0) return die("save");
    return 0;
}

static int issue(const char *cadir, const char *out, const char *type, long from, long days, char **names, int nn)
{
    X509 *in = load_cert(cadir, "int.pem");
    EVP_PKEY *ik = load_key(cadir, "int.key"), *k = keygen(type);
    char san[1000] = "", p[600], cn[200] = "";
    if (!in || !ik || !k) return die("CA or key");
    for (int i = 0; i < nn; i++) {
        const char *v = strchr(names[i], ':') + 1;
        size_t at = strlen(san);
        snprintf(san + at, sizeof san - at, "%s%s:%s", at ? "," : "", !strncmp(names[i], "ip:", 3) ? "IP" : "DNS", v);
        if (!cn[0]) snprintf(cn, sizeof cn, "%s", v);
    }
    X509 *x = make(k, cn[0] ? cn : "t48 test", in, ik, from, days, 0);
    if (san[0]) ext(x, in, NID_subject_alt_name, san);
    if (sign(x, ik) < 0) return die("sign");
    snprintf(p, sizeof p, "%s/key.pem", out);
    if (save_key(p, k) < 0) return die("save");
    snprintf(p, sizeof p, "%s/chain.pem", out);
    return save_certs(p, x, in) < 0 ? die("save") : 0;
}

static int sign_csr(const char *cadir, const char *csrfile, long days)
{
    X509 *in = load_cert(cadir, "int.pem");
    EVP_PKEY *ik = load_key(cadir, "int.key");
    FILE *f = fopen(csrfile, "rb");
    X509_REQ *req = f ? d2i_X509_REQ_fp(f, NULL) : NULL;
    if (f) fclose(f);
    if (!in || !ik || !req) return die("CA or CSR");
    EVP_PKEY *pk = X509_REQ_get0_pubkey(req);
    if (!pk || X509_REQ_verify(req, pk) != 1) return die("CSR signature");
    X509 *x = make(pk, "t48 acme test", in, ik, -60, days, 0);
    STACK_OF(X509_EXTENSION) *exts = X509_REQ_get_extensions(req);
    for (int i = 0; i < sk_X509_EXTENSION_num(exts); i++) X509_add_ext(x, sk_X509_EXTENSION_value(exts, i), -1);
    sk_X509_EXTENSION_pop_free(exts, X509_EXTENSION_free);
    if (sign(x, ik) < 0) return die("sign");
    PEM_write_X509(stdout, x);
    PEM_write_X509(stdout, in);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 6 && !strcmp(argv[1], "get")) return get(argv[2], argv[3], argv[4], argv[5], argc > 6 ? argv[6] : NULL);
    if (argc == 4 && !strcmp(argv[1], "mkca")) return mkca(argv[2], argv[3]);
    if (argc >= 8 && !strcmp(argv[1], "issue")) return issue(argv[2], argv[3], argv[4], atol(argv[5]), atol(argv[6]), argv + 7, argc - 7);
    if (argc == 5 && !strcmp(argv[1], "sign")) return sign_csr(argv[2], argv[3], atol(argv[4]));
    fprintf(stderr, "usage: see the top of webconfig/tests/tlstest.c\n");
    return 2;
}
