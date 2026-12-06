// SPDX-License-Identifier: AGPL-3.0-or-later
/* t48-verify: check a release's ML-DSA-65 signature (issue #108, docs/install.md).
 *
 *   t48-verify KEYS SIG FILE
 *
 * KEYS holds the release public keys as PEM ("-----BEGIN PUBLIC KEY-----", as
 * "openssl pkey -pubout" writes them); text outside the blocks is ignored, so
 * the file can carry comments. SIG is one or more raw ML-DSA-65 signatures of
 * 3309 bytes each, end to end, as "openssl pkeyutl -sign -rawin" writes them:
 * pure ML-DSA, empty context. FILE is what was signed (SHA256SUMS).
 *
 * Status 0 when any signature verifies FILE under any key; 1 when none does,
 * or SIG is not a whole number of signatures; 2 when KEYS has no key or a block
 * that is not an ML-DSA-65 public key, or a file cannot be read. Two keys are
 * enough to change keys one release at a time (docs/releasing.md); a few more
 * are allowed.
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
#define MAX_FILE (1024 * 1024)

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

static long slurp(const char *path, unsigned char *buf, long max)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f) return -1;
    n = (long)fread(buf, 1, (size_t)max + 1, f);
    if (ferror(f)) n = -1;
    fclose(f);
    return n > max ? -1 : n;
}

static int read_keys(const char *path)
{
    static const char begin[] = "-----BEGIN PUBLIC KEY-----", end[] = "-----END PUBLIC KEY-----";
    static char text[64 * 1024 + 1];
    long n = slurp(path, (unsigned char *)text, (long)sizeof text - 1);
    char *p, *e;
    if (n < 0) return -1;
    text[n] = 0;
    for (p = text; (p = strstr(p, begin)); p = e + sizeof end - 1) {
        p += sizeof begin - 1;
        if (!(e = strstr(p, end)) || add_key(p, (size_t)(e - p))) return -1;
    }
    return nkeys ? 0 : -1;
}

int main(int argc, char **argv)
{
    static unsigned char sig[MAX_SIGS * SIG_BYTES + 1], msg[MAX_FILE + 1];
    long ns, nm;
    int s, k;
    if (argc != 4) {
        fprintf(stderr, "usage: t48-verify KEYS SIG FILE\n");
        return 2;
    }
    if (read_keys(argv[1])) {
        fprintf(stderr, "t48-verify: no ML-DSA-65 public key in %s\n", argv[1]);
        return 2;
    }
    if ((nm = slurp(argv[3], msg, MAX_FILE)) < 0) {
        fprintf(stderr, "t48-verify: cannot read %s\n", argv[3]);
        return 2;
    }
    if ((ns = slurp(argv[2], sig, MAX_SIGS * SIG_BYTES)) < 0) {
        /* missing is the caller's to report; too long is not a signature */
        FILE *f = fopen(argv[2], "rb");
        if (!f) {
            fprintf(stderr, "t48-verify: cannot read %s\n", argv[2]);
            return 2;
        }
        fclose(f);
        return 1;
    }
    if (ns == 0 || ns % SIG_BYTES) return 1;
    for (s = 0; s < ns / SIG_BYTES; s++)
        for (k = 0; k < nkeys; k++)
            if (t48_mldsa_verify(sig + s * SIG_BYTES, msg, (size_t)nm, NULL, 0, keys[k]) == 0)
                return 0;
    return 1;
}
