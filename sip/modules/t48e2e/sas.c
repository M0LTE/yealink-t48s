/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The short authentication string of an end-to-end call: commitment,
 * reveal and the code (sas.h, docs/e2e.md#the-code).
 */
#include <string.h>
#include <openssl/evp.h>
#include <openssl/crypto.h>
#include "sas.h"

enum {
	F_REVEAL = 1,           /* N follows C */
	F_DONE = 2,             /* the sender holds the other's N */
	F_FIN = 4,              /* and knows the other holds its N */
};

static const char magic[4] = { 'T', '4', '8', 'E' };

/* z-base-32: no 0, l, v or 2, which are read wrongly; as ZRTP's SAS */
static const char zb32[] = "ybndrfg8ejkmcpqxot1uwisza345h769";


static void sha256(uint8_t out[32], const char *label, const uint8_t *a,
		   size_t alen, const uint8_t *b, size_t blen)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	unsigned int n = 32;

	/* the label's terminating zero is hashed too, so labels cannot run
	   into the data after them */
	if (!ctx || !EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) ||
	    !EVP_DigestUpdate(ctx, label, strlen(label) + 1) ||
	    !EVP_DigestUpdate(ctx, a, alen) ||
	    (blen && !EVP_DigestUpdate(ctx, b, blen)) ||
	    !EVP_DigestFinal_ex(ctx, out, &n))
		memset(out, 0, 32); /* never matches a real commit */
	EVP_MD_CTX_free(ctx);
}


/* C for a role ('C' client, 'S' server) and a nonce */
static void commit(const struct sas *s, char role, const uint8_t n[32],
		   uint8_t out[32])
{
	uint8_t in[1 + 32 * 3];

	in[0] = (uint8_t)role;
	memcpy(in + 1, s->e, 32);
	memcpy(in + 33, s->fpc, 32);
	memcpy(in + 65, s->fps, 32);
	sha256(out, "t48e2e commit", in, sizeof(in), n, 32);
}


static void make_code(struct sas *s)
{
	uint8_t in[32 * 5], h[32];
	uint32_t v;
	int i;

	memcpy(in, s->e, 32);
	memcpy(in + 32, s->fpc, 32);
	memcpy(in + 64, s->fps, 32);
	memcpy(in + 96, s->client ? s->n : s->pn, 32);
	memcpy(in + 128, s->client ? s->pn : s->n, 32);
	sha256(h, "t48e2e sas", in, sizeof(in), NULL, 0);

	/* the first 20 bits, five at a time */
	v = (uint32_t)h[0] << 12 | (uint32_t)h[1] << 4 | h[2] >> 4;
	for (i = SAS_CHARS - 1; i >= 0; i--, v >>= 5)
		s->code[i] = zb32[v & 31];
	s->code[SAS_CHARS] = '\0';
}


void sas_init(struct sas *s, const uint8_t e[32], const uint8_t fpc[32],
	      const uint8_t fps[32], bool client, const uint8_t nonce[32])
{
	memset(s, 0, sizeof(*s));
	memcpy(s->e, e, 32);
	memcpy(s->fpc, fpc, 32);
	memcpy(s->fps, fps, 32);
	s->client = client;
	memcpy(s->n, nonce, 32);
	commit(s, client ? 'C' : 'S', s->n, s->c);
}


/* our message as it stands; N only once we hold their C */
size_t sas_msg(const struct sas *s, uint8_t *buf)
{
	size_t len;

	memcpy(buf, magic, 4);
	buf[4] = 1;
	buf[5] = (s->have_pc ? F_REVEAL : 0) | (s->have_pn ? F_DONE : 0) |
		 (sas_finished(s) ? F_FIN : 0);
	memcpy(buf + 6, s->c, 32);
	len = 38;
	if (s->have_pc) {
		memcpy(buf + 38, s->n, 32);
		len += 32;
	}
	return len;
}


enum sas_result sas_recv(struct sas *s, const uint8_t *buf, size_t len,
			 bool *reply)
{
	uint8_t want[32];
	uint8_t flags;

	*reply = false;
	if (len < 38 || memcmp(buf, magic, 4) || buf[4] != 1)
		return SAS_BAD;
	flags = buf[5];
	if (len != ((flags & F_REVEAL) ? 70u : 38u))
		return SAS_BAD;

	/* their commitment may not change once made */
	if (s->have_pc && CRYPTO_memcmp(s->pc, buf + 6, 32))
		return SAS_MISMATCH;
	if (!s->have_pc) {
		memcpy(s->pc, buf + 6, 32);
		s->have_pc = true;
	}

	if ((flags & F_REVEAL) && !s->have_pn) {
		commit(s, s->client ? 'S' : 'C', buf + 38, want);
		if (CRYPTO_memcmp(want, s->pc, 32))
			return SAS_MISMATCH;
		memcpy(s->pn, buf + 38, 32);
		s->have_pn = true;
		make_code(s);
	}
	else if ((flags & F_REVEAL) && CRYPTO_memcmp(s->pn, buf + 38, 32)) {
		return SAS_MISMATCH;
	}

	/* "done" counts only from a peer that could have our N, which it
	   gets only after we hold its C */
	if ((flags & (F_DONE | F_FIN)) && s->have_pc)
		s->peer_done = true;
	/* answer anything but a last word, so a lost message costs one
	   round trip rather than a retry interval */
	*reply = !(flags & F_FIN);
	return SAS_OK;
}


/* the code is known */
bool sas_done(const struct sas *s)
{
	return s->have_pn;
}


/* nothing more to send: both sides have the code */
bool sas_finished(const struct sas *s)
{
	return s->have_pn && s->peer_done;
}
