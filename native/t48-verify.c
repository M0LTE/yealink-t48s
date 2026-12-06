// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-verify: check a release's ML-DSA-65 signature (issue #108, docs/install.md).
 *
 *   t48-verify -k KEYS                 status 0: KEYS holds a usable key; 1: no
 *                                      key (or no file); 2: a key that does not read
 *   t48-verify KEYS KIND SIG FILE      status 0: a signature in SIG verifies FILE
 *                                      under a key in KEYS; 1: none does, or SIG or
 *                                      FILE is not the size of one; 2: KEYS holds
 *                                      no usable key, or a file cannot be read
 *
 * This is the one rule for whether an image checks signatures: t48-update and CI
 * both ask "-k". A key is a PEM block "-----BEGIN PUBLIC KEY-----", as "openssl
 * pkey -pubout" writes it, anywhere in KEYS; text outside the blocks is ignored,
 * so the file can carry comments. Every block must be an ML-DSA-65 public key.
 * Two keys are enough to change keys one release at a time (docs/releasing.md);
 * a few more are allowed.
 *
 * KIND is what was signed, and picks the ML-DSA context string, so that a
 * signature made for one kind of file is no signature for the other:
 *   channel   a channel's SHA256SUMS            context "t48 channel v1"
 *   stick     a stick's install/SHA256SUMS      context "t48 stick v1"
 * SIG is one or more raw ML-DSA-65 signatures of 3309 bytes each, end to end,
 * as "openssl pkeyutl -sign -rawin -pkeyopt context-string:..." writes them
 * (tools/t48-sign).
 *
 * The ML-DSA code is mldsa-native's portable C, verify only
 * (third_party/mldsa-native), built with the prefix t48_mldsa. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mldsa_native.h"

#define PK_BYTES 1952
#define SIG_BYTES 3309
#define MAX_KEYS 4
#define MAX_SIGS 4
#define MAX_FILE (64 * 1024)

/* SubjectPublicKeyInfo for ML-DSA-65 (OID 2.16.840.1.101.3.4.3.18) up to the key */
static const unsigned char spki[22] = {
    0x30, 0x82, 0x07, 0xb2, 0x30, 0x0b, 0x06, 0x09, 0x60, 0x86, 0x48,
    0x01, 0x65, 0x03, 0x04, 0x03, 0x12, 0x03, 0x82, 0x07, 0xa1, 0x00,
};

static unsigned char keys[MAX_KEYS][PK_BYTES];
static int nkeys;

static int b64(int c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* the base64 of one PEM block into a key; 0 when it is one */
static int add_key(const char *text, size_t len)
{
    unsigned char der[sizeof spki + PK_BYTES];
    size_t n = 0, i;
    unsigned long acc = 0;
    int bits = 0, pad = 0;
    for (i = 0; i < len; i++) {
        int c = (unsigned char)text[i], v;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') { pad++; continue; }
        if (pad || (v = b64(c)) < 0) return -1;
        acc = (acc << 6) | (unsigned long)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (n == sizeof der) return -1;
            der[n++] = (unsigned char)(acc >> bits);
        }
    }
    if (n != sizeof der || memcmp(der, spki, sizeof spki)) return -1;
    if (nkeys == MAX_KEYS) return -1;
    memcpy(keys[nkeys++], der + sizeof spki, PK_BYTES);
    return 0;
}

/* a whole file into buf: its length, max + 1 when longer than max, -1 when unreadable */
static long slurp(const char *path, unsigned char *buf, long max)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return -1;
    n = (long)fread(buf, 1, (size_t)max + 1, f);
    if (ferror(f)) n = -1;
    fclose(f);
    return n;
}

/* 0: keys read; 1: no key at all; 2: a block that is not a key, or a file too long */
static int read_keys(const char *path)
{
    static const char begin[] = "-----BEGIN PUBLIC KEY-----", end[] = "-----END PUBLIC KEY-----";
    static char text[64 * 1024 + 1];
    long n = slurp(path, (unsigned char *)text, (long)sizeof text - 1);
    char *p, *e;
    if (n < 0) return 1;
    if (n > (long)sizeof text - 1 || memchr(text, 0, (size_t)n)) return 2;
    text[n] = 0;
    for (p = text; (p = strstr(p, begin)); p = e + sizeof end - 1) {
        p += sizeof begin - 1;
        if (!(e = strstr(p, end)) || add_key(p, (size_t)(e - p))) return 2;
    }
    return nkeys ? 0 : 1;
}

int main(int argc, char **argv)
{
    static unsigned char sig[MAX_SIGS * SIG_BYTES + 1], msg[MAX_FILE + 1];
    const char *ctx;
    long ns = 0, nm;
    int s, k;
    if (argc == 3 && !strcmp(argv[1], "-k")) return read_keys(argv[2]);
    if (argc != 5 || (strcmp(argv[2], "channel") && strcmp(argv[2], "stick"))) {
        fprintf(stderr, "usage: t48-verify -k KEYS | KEYS channel|stick SIG FILE\n");
        return 2;
    }
    ctx = !strcmp(argv[2], "channel") ? "t48 channel v1" : "t48 stick v1";
    if (read_keys(argv[1])) {
        fprintf(stderr, "t48-verify: no usable key in %s\n", argv[1]);
        return 2;
    }
    if ((nm = slurp(argv[4], msg, MAX_FILE)) < 0 || (ns = slurp(argv[3], sig, MAX_SIGS * SIG_BYTES)) < 0) {
        fprintf(stderr, "t48-verify: cannot read %s\n", nm < 0 ? argv[4] : argv[3]);
        return 2;
    }
    /* far longer than any checksum list or signature file: not what was signed */
    if (nm > MAX_FILE || ns > MAX_SIGS * SIG_BYTES || ns == 0 || ns % SIG_BYTES) return 1;
    for (s = 0; s < ns / SIG_BYTES; s++)
        for (k = 0; k < nkeys; k++)
            if (t48_mldsa_verify(sig + s * SIG_BYTES, msg, (size_t)nm,
                                 (const unsigned char *)ctx, strlen(ctx), keys[k]) == 0)
                return 0;
    return 1;
}
