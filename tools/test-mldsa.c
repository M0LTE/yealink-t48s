// SPDX-License-Identifier: AGPL-3.0-or-later
/* test-mldsa: throwaway ML-DSA-65 keys and signatures for tools/test-update.sh
 * (issue #108), on a PC whose OpenSSL is older than 3.5. Never for a release:
 * tools/t48-sign signs those with OpenSSL.
 *
 *   test-mldsa keygen PUB SECRET   PUB as PEM, as "openssl pkey -pubout" writes
 *                                  it; SECRET as the raw secret key
 *   test-mldsa sign SECRET KIND FILE
 *                                  a raw signature of FILE on standard output,
 *                                  as tools/t48-sign makes it: KIND channel or
 *                                  stick picks the context, as in t48-verify
 *
 * Built from the same mldsa-native code as native/t48-verify.c, with key
 * generation and signing left in. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mldsa_native.h"

#define PK_BYTES 1952
#define SK_BYTES 4032
#define SIG_BYTES 3309

int randombytes(uint8_t *out, size_t n);
int randombytes(uint8_t *out, size_t n)
{
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(out, 1, n, f) : 0;
    if (f) fclose(f);
    return got == n ? 0 : -1;
}

static const unsigned char spki[22] = {
    0x30, 0x82, 0x07, 0xb2, 0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48,
    0x01, 0x65, 0x03, 0x04, 0x03, 0x12, 0x03, 0x82, 0x07, 0xa1, 0x00,
};

static void pem(FILE *f, const unsigned char *d, size_t n)
{
    static const char a[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i;
    int col = 0;
    fputs("-----BEGIN PUBLIC KEY-----\n", f);
    for (i = 0; i < n; i += 3) {
        unsigned long v = (unsigned long)d[i] << 16;
        if (i + 1 < n) v |= (unsigned long)d[i + 1] << 8;
        if (i + 2 < n) v |= d[i + 2];
        fputc(a[v >> 18 & 63], f);
        fputc(a[v >> 12 & 63], f);
        fputc(i + 1 < n ? a[v >> 6 & 63] : '=', f);
        fputc(i + 2 < n ? a[v & 63] : '=', f);
        if ((col += 4) == 64) { fputc('\n', f); col = 0; }
    }
    if (col) fputc('\n', f);
    fputs("-----END PUBLIC KEY-----\n", f);
}

static unsigned char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    unsigned char *b = malloc(1024 * 1024);
    if (!f || !b) exit(2);
    *n = fread(b, 1, 1024 * 1024, f);
    fclose(f);
    return b;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "keygen")) {
        unsigned char der[sizeof spki + PK_BYTES], sk[SK_BYTES];
        FILE *p, *s;
        memcpy(der, spki, sizeof spki);
        if (t48_mldsa_keypair(der + sizeof spki, sk)) return 1;
        if (!(p = fopen(argv[2], "w")) || !(s = fopen(argv[3], "wb"))) return 2;
        pem(p, der, sizeof der);
        fwrite(sk, 1, sizeof sk, s);
        return fclose(p) | fclose(s) ? 2 : 0;
    }
    if (argc == 5 && !strcmp(argv[1], "sign")) {
        unsigned char sig[SIG_BYTES];
        size_t nsk, nm;
        const char *ctx = !strcmp(argv[3], "channel") ? "t48 channel v1" : !strcmp(argv[3], "stick") ? "t48 stick v1" : NULL;
        unsigned char *sk = slurp(argv[2], &nsk), *m = slurp(argv[4], &nm);
        if (!ctx || nsk != SK_BYTES ||
            t48_mldsa_signature(sig, m, nm, (const unsigned char *)ctx, strlen(ctx), sk)) return 1;
        fwrite(sig, 1, sizeof sig, stdout);
        return 0;
    }
    fprintf(stderr, "usage: test-mldsa keygen PUB SECRET | sign SECRET channel|stick FILE\n");
    return 2;
}
