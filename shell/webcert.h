// SPDX-License-Identifier: AGPL-3.0-or-later
/* The web setup page's own certificate (issue #112, docs/web.md#https): the folder it is kept
 * in, what the screens say about it, and when the phone asks its ACME CA for a new one. Plain C
 * with no crypto library, so the shell and t48-web share it: t48-web's OpenSSL makes keys,
 * talks to the CA and serves TLS (webconfig/tls.c, webconfig/acme.c). */
#ifndef WEBCERT_H
#define WEBCERT_H
#include <stddef.h>
#include "certs.h"

/* in the folder (opt.https, /data/https: root only, kept over updates, never in a backup). The
 * key and chain are written into a new folder and "current" is a link swapped to it with one
 * rename, so a reader sees the old pair or the new one, never one of each. */
#define WEBCERT_CURRENT "current"
#define WEBCERT_KEY "current/key.pem"    /* the private key, PKCS#8 PEM, mode 600 */
#define WEBCERT_CHAIN "current/chain.pem"   /* the certificate, then its intermediates */
#define WEBCERT_STATE "state"            /* where it came from, and how the last ACME try went */
#define WEBCERT_ACCOUNT "acme-account.pem"   /* the ACME account's P-384 key, mode 600 */

#define WEBCERT_URL_MAX 200
#define WEBCERT_FILE_MAX 65536           /* a chain or a key, uploaded or from the CA */

struct webcert {
    int have;                     /* a certificate is installed and could be read */
    struct cert leaf;
    int mldsa;                    /* its key and every signature in the chain are ML-DSA: quantum-safe */
    char key_text[64];            /* "ML-DSA-65"; "ECDSA P-256, not ML-DSA"; "ML-DSA-65, issuer not ML-DSA" */
    /* from the state file */
    char source[8];               /* "acme", "upload", or "" */
    char directory[WEBCERT_URL_MAX + 1];   /* the ACME directory that issued it */
    long long last_try;           /* the last ACME try, good or bad; 0 for none */
    int fails;                    /* ACME tries that failed since the last good one */
    char error[160];              /* why the last one failed */
};

/* Read the folder. Always fills w (w->have says whether there is a certificate). */
void webcert_load(const char *dir, struct webcert *w);

/* The state file, written whole: source, directory, last_try, fails, error. 0 or -1. */
int webcert_state_save(const char *dir, const struct webcert *w);

/* Take the certificate and its key out (the ACME account stays). 0, or -1 if nothing was there. */
int webcert_remove(const char *dir);

/* An ACME directory URL as the owner may give one: https://, printable ASCII, no spaces. 1 or 0 */
int webcert_url_ok(const char *url);

/* When the phone should next ask its ACME CA (acme: the directory URL, "" off; ip: the phone's
 * address now, "" if it has none): a time at or before now means at once, -1 never. Due when
 * there is no certificate, when it was uploaded or came from another directory, when it does not
 * name the address, and once two thirds of its life have gone. After failed tries it waits:
 * 5 minutes, then 15, 45 and so on, at most 6 hours. */
long long webcert_due(const struct webcert *w, const char *acme, const char *ip, long long now);

/* Is the certificate one to send browsers to: in date now. 1 or 0 */
int webcert_in_date(const struct webcert *w, long long now);

/* In date, with less than a sixth of its life left (14 days at most): the screens say so */
int webcert_soon(const struct webcert *w, long long now);

/* Beside "Expires" on the screens: "None", "2027-03-06", "In 5 days, 2027-03-06", "Expired 2027-03-06",
 * "Not valid yet" */
void webcert_expiry_text(const struct webcert *w, long long now, char *out, size_t n);

/* Wall-clock time: in a test build (-DT48_TEST, make check) T48_NOW, seconds since 1970, when set; else the clock */
long long webcert_now(void);

#endif
