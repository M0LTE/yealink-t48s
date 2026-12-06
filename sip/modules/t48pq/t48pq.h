/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Which TLS connection counts as quantum-safe (docs/sip.md#quantum-safe),
 * shared by t48pq and t48ctrl. Both of:
 *
 *  - The key exchange is post-quantum: a hybrid with ML-KEM
 *    (X25519MLKEM768, SecP256r1MLKEM768, SecP384r1MLKEM1024) or ML-KEM
 *    alone (MLKEM512, 768, 1024), by OpenSSL's names. Hybrids exist only in
 *    TLS 1.3, so a TLS 1.2 connection never counts.
 *  - The server proved who it is with ML-DSA alone: its key, its handshake
 *    signature and every key and signature up the verified chain to the
 *    root. libre describes that (tls_peer_auth, sip/patches/re-0003) as the
 *    keys' names joined by "under" and "and", with any certificate or
 *    handshake signature that is not ML-DSA after "signed" or "handshake";
 *    so it counts only when every word but the joining ones names ML-DSA.
 *    No description (no certificate, or one not verified) never counts.
 *
 * With SDES the call's SRTP keys travel inside this connection: whoever can
 * forge the server's certificate gets them, so a classical signature
 * anywhere in it leaves the call open to an attacker on today's curves.
 */
#ifndef T48PQ_H
#define T48PQ_H

#include <stdbool.h>
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static inline bool t48pq_group_safe(const char *g)
{
	static const char want[] = "mlkem";
	size_t n = 0;

	for (; g && *g; g++) {
		int c = tolower((unsigned char)*g);

		if (c == '-')
			continue;       /* "ML-KEM" */
		n = c == want[n] ? n + 1 : c == want[0] ? 1 : 0;
		if (!want[n])
			return true;
	}
	return false;
}


/* every algorithm in a tls_peer_auth description is ML-DSA */
static inline bool t48pq_auth_safe(const char *a)
{
	bool any = false;

	while (a && *a) {
		size_t n;

		while (*a == ' ')
			a++;
		n = strcspn(a, " ");
		if (!n)
			break;
		if (!((n == 5 && !strncmp(a, "under", 5)) ||
		      (n == 3 && !strncmp(a, "and", 3)))) {
			if (n <= 7 || strncmp(a, "ML-DSA-", 7))
				return false;
			any = true;
		}
		a += n;
	}
	return any;
}


static inline bool t48pq_safe(const char *group, const char *auth)
{
	return t48pq_group_safe(group) && t48pq_auth_safe(auth);
}


/* what is not quantum-safe about a TLS connection, for a refusal: its key
 * exchange ("x25519"), else how its server proved who it is ("server
 * RSA-2048 under ECDSA P-256"); never a comma, as refusals are split on
 * them */
static inline const char *t48pq_why(const char *group, const char *auth,
				    char *buf, size_t size)
{
	if (!t48pq_group_safe(group))
		return group ? group : "no key exchange";
	if (!auth)
		return "no server certificate";
	snprintf(buf, size, "server %s", auth);
	return buf;
}

#endif
