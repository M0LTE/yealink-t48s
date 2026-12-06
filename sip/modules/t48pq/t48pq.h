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
 *    root. libre decides that by object identifier and says so beside its
 *    description of the chain (tls_peer_auth, sip/patches/re-0003); the
 *    description is for the log and refusals only, never parsed here. No
 *    verified certificate (a connection the far end opened, or one not
 *    checked against the server's name) never counts.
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


static inline bool t48pq_safe(const char *group, bool auth_pq)
{
	return t48pq_group_safe(group) && auth_pq;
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
