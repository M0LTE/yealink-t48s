/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The short authentication string (SAS) of an end-to-end call: a hash
 * commitment, then the reveal, then four characters both people read out
 * (docs/e2e.md#the-code). Plain functions on a state, with no I/O, so the
 * protocol is tested on its own (sip/test/e2e-unit.c).
 *
 * Both sides hold E, 32 bytes exported from the DTLS 1.3 connection, and
 * the SHA-256 fingerprints of the DTLS client's and server's certificates
 * as each saw them. Each picks a 32-byte nonce N and sends
 *   C = SHA-256("t48e2e commit\0" | role | E | fp_client | fp_server | N)
 * and sends N only once it holds the other's C. The code is the first 20
 * bits of
 *   SHA-256("t48e2e sas\0" | E | fp_client | fp_server | N_client | N_server)
 * in z-base-32 (the labels' zero bytes included; role is 'C' or 'S').
 * A message is
 *   "T48E" | version 1 | flags | C [| N]
 * with flag 1 when N follows, 2 when the sender holds the other's N, and 4
 * when it also knows the other holds its own. Each side repeats its
 * message until it has both, and answers every message but one with 4.
 */
#ifndef T48E2E_SAS_H
#define T48E2E_SAS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
	SAS_KEY_LEN = 32,
	SAS_MSG_MAX = 4 + 1 + 1 + 32 + 32,
	SAS_CHARS = 4,
};

struct sas {
	uint8_t e[32];          /* exported from the DTLS connection */
	uint8_t fpc[32];        /* DTLS client's certificate */
	uint8_t fps[32];        /* DTLS server's certificate */
	bool client;            /* we are the DTLS client */
	uint8_t n[32], c[32];   /* ours */
	uint8_t pn[32], pc[32]; /* theirs */
	bool have_pc, have_pn;  /* their C, their N (checked) */
	bool peer_done;         /* they said they hold our N */
	char code[SAS_CHARS + 1];
};

enum sas_result {
	SAS_OK,                 /* taken (or a repeat) */
	SAS_BAD,                /* not one of ours, or malformed: ignored */
	SAS_MISMATCH,           /* their N does not open their C, or their C
	                           changed: someone is in the middle */
};

void sas_init(struct sas *s, const uint8_t e[32], const uint8_t fpc[32],
	      const uint8_t fps[32], bool client, const uint8_t nonce[32]);
size_t sas_msg(const struct sas *s, uint8_t *buf);
enum sas_result sas_recv(struct sas *s, const uint8_t *buf, size_t len,
			 bool *reply);
bool sas_done(const struct sas *s);
bool sas_finished(const struct sas *s);

#endif
