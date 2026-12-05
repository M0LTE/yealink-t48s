/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Which TLS key exchange counts as quantum-safe (docs/sip.md#quantum-safe),
 * shared by t48pq and t48ctrl: a hybrid with ML-KEM (X25519MLKEM768,
 * SecP256r1MLKEM768, SecP384r1MLKEM1024) or ML-KEM alone (MLKEM512, 768,
 * 1024), by OpenSSL's names. Hybrids exist only in TLS 1.3, so a TLS 1.2
 * connection never counts.
 */
#ifndef T48PQ_H
#define T48PQ_H

#include <stdbool.h>
#include <ctype.h>
#include <stddef.h>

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

#endif
