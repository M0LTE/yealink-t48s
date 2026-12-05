/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The phone's identity key and the keys of people whose code was checked
 * (docs/e2e.md#remembered-keys). Kept in a folder of their own,
 * /data/config/e2e on the phone:
 *   identity.pem  ML-DSA-65 private key and its self-signed certificate,
 *                 made the first time; the certificate is the one this
 *                 phone shows in DTLS 1.3, so its fingerprint is the key
 *   peers         one line per person: their SIP address, the key type
 *                 (mldsa65, the only one kept), the SHA-256 fingerprint of
 *                 their certificate in hex, and when it was remembered in
 *                 seconds since 1970 (a line without that field is from
 *                 before it, and is read with no date)
 */
#ifndef T48E2E_KEYS_H
#define T48E2E_KEYS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <openssl/evp.h>
#include <openssl/x509.h>

enum { KEYS_MAX_PEERS = 1000 };
#define KEYS_TYPE "mldsa65"

/* one line of the peers file, as the screens show it */
struct keys_peer {
	char contact[256];
	uint8_t fp[32];
	long long when;          /* seconds since 1970, or 0: not known */
};

int keys_identity_load(const char *dir, EVP_PKEY **key, X509 **cert);
int keys_identity_make(const char *dir, EVP_PKEY **key, X509 **cert);
int keys_classic(EVP_PKEY **key, X509 **cert);
int keys_ephemeral_mldsa(EVP_PKEY **key, X509 **cert);
int keys_fingerprint(const X509 *cert, uint8_t fp[32]);
int keys_contact(char *buf, size_t size, const char *uri);
int keys_lookup(const char *dir, const char *contact, uint8_t fp[32]);
int keys_remember(const char *dir, const char *contact, const uint8_t fp[32]);
int keys_remember_at(const char *dir, const char *contact, const uint8_t fp[32],
		     long long when);
/* the people remembered, in the file's order (the oldest first); the count,
 * or -errno */
int keys_list(const char *dir, struct keys_peer *out, int max);
int keys_forget(const char *dir, const char *contact);
int keys_forget_all(const char *dir);

#endif
