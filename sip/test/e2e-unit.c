/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The code and the key store of t48e2e on their own, for
 * sip/test/e2e-test.sh (docs/e2e.md): two sides that see the same keys get
 * the same code, whatever is lost or repeated on the way; a nonce that does
 * not open its commitment, or a commitment that changes, is caught; nobody
 * sends its nonce before it holds the other's commitment; and a man in the
 * middle running the protocol on both legs gets two different codes.
 * Then the identity key, the P-384 key for other far ends, contacts and
 * remembered keys.
 *
 *   e2e-unit DIR      DIR is made and used for the key files
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/rand.h>
#include <openssl/pem.h>
#include "sas.h"
#include "keys.h"

static int fails;

#define CHECK(c, what) do { \
	if (c) printf("  ok   %s\n", what); \
	else { printf("  FAIL %s\n", what); fails++; } \
} while (0)


static void rnd(uint8_t *b, size_t n)
{
	if (RAND_bytes(b, (int)n) != 1)
		abort();
}


/* run a and b to the end, dropping every message for which drop() says so;
 * returns the number of messages sent */
static int run(struct sas *a, struct sas *b, int (*drop)(int n), int max)
{
	uint8_t buf[SAS_MSG_MAX];
	int n = 0, round;
	bool reply;
	size_t len;

	/* each side's timer sends; each answer is sent at once */
	for (round = 0; round < max && !(sas_finished(a) &&
					 sas_finished(b)); round++) {
		struct sas *from = round % 2 ? b : a, *to = round % 2 ? a : b;

		if (sas_finished(from))
			continue;
		len = sas_msg(from, buf);
		for (;;) {
			n++;
			if (drop && drop(n))
				break;
			if (sas_recv(to, buf, len, &reply) != SAS_OK || !reply)
				break;
			len = sas_msg(to, buf);
			struct sas *t = to;
			to = from;
			from = t;
		}
	}
	return n;
}


static int drop_odd(int n)
{
	return n % 2;
}


static uint32_t lcg;

/* half of all messages lost, at random */
static int drop_half(int n)
{
	(void)n;
	lcg = lcg * 1103515245u + 12345u;
	return (lcg >> 16) & 1;
}


/* a fingerprint one bit off */
static const uint8_t *fpm_dummy(const uint8_t *fp)
{
	static uint8_t x[32];

	memcpy(x, fp, 32);
	x[31] ^= 1;
	return x;
}


static void pair(struct sas *a, struct sas *b, const uint8_t e[32],
		 const uint8_t fpc[32], const uint8_t fps[32])
{
	uint8_t na[32], nb[32];

	rnd(na, 32);
	rnd(nb, 32);
	sas_init(a, e, fpc, fps, true, na);
	sas_init(b, e, fpc, fps, false, nb);
}


static void test_sas(void)
{
	struct sas a, b, m1, m2;
	uint8_t e[32], e2[32], fpc[32], fps[32], fpm[32], buf[SAS_MSG_MAX];
	bool reply;
	size_t len;
	int i, n, same;

	printf("the code\n");
	rnd(e, 32);
	rnd(fpc, 32);
	rnd(fps, 32);

	pair(&a, &b, e, fpc, fps);
	n = run(&a, &b, NULL, 20);
	CHECK(sas_finished(&a) && sas_finished(&b), "both finish");
	CHECK(!strcmp(a.code, b.code), "the same code");
	CHECK(strlen(a.code) == 4 && strspn(a.code,
		"ybndrfg8ejkmcpqxot1uwisza345h769") == 4,
	      "four characters of z-base-32");
	printf("       code %s, %d messages\n", a.code, n);

	/* every answer lost: only the repeats get through. Both get the
	   code; one cannot know the other has it, and stops repeating when
	   its tries run out */
	pair(&a, &b, e, fpc, fps);
	run(&a, &b, drop_odd, 200);
	CHECK(sas_done(&a) && sas_done(&b) && !strcmp(a.code, b.code),
	      "the same code with every answer lost");

	/* half of everything lost, 1000 calls: all finish within the 40
	   tries a side has */
	same = 0;
	for (i = 0; i < 1000; i++) {
		lcg = (uint32_t)i;
		pair(&a, &b, e, fpc, fps);
		run(&a, &b, drop_half, 2 * 40);
		same += sas_finished(&a) && sas_finished(&b) &&
			!strcmp(a.code, b.code);
	}
	printf("       %d of 1000 finished with half the messages lost\n",
	       same);
	CHECK(same == 1000, "the same code, both finished, with half the"
	      " messages lost (1000 calls)");

	/* no nonce before the other's commitment */
	pair(&a, &b, e, fpc, fps);
	len = sas_msg(&a, buf);
	CHECK(len == 38, "the first message is the commitment alone");
	CHECK(sas_recv(&b, buf, len, &reply) == SAS_OK &&
	      sas_msg(&b, buf) == 70, "the nonce follows once the other's"
	      " commitment is in");

	/* a nonce that does not open the commitment */
	pair(&a, &b, e, fpc, fps);
	len = sas_msg(&a, buf);
	sas_recv(&b, buf, len, &reply);
	len = sas_msg(&b, buf);
	sas_recv(&a, buf, len, &reply);   /* a has b's C and N */
	len = sas_msg(&a, buf);           /* C and N */
	buf[len - 1] ^= 1;
	CHECK(sas_recv(&b, buf, len, &reply) == SAS_MISMATCH && !sas_done(&b),
	      "a nonce that does not open its commitment is caught");

	/* a commitment that changes */
	pair(&a, &b, e, fpc, fps);
	len = sas_msg(&a, buf);
	sas_recv(&b, buf, len, &reply);
	buf[10] ^= 1;
	CHECK(sas_recv(&b, buf, len, &reply) == SAS_MISMATCH,
	      "a commitment that changes is caught");

	/* not ours */
	memcpy(buf, "XXXX", 4);
	CHECK(sas_recv(&b, buf, 38, &reply) == SAS_BAD, "other data ignored");
	CHECK(sas_recv(&b, buf, 5, &reply) == SAS_BAD, "short data ignored");

	/* two sides that see different keys, each committing honestly to
	   what it sees: the commitments do not open, so never a code */
	{
		uint8_t e1[32], na[32], nb[32];

		memcpy(e1, e, 32);
		e1[0] ^= 1;
		rnd(na, 32);
		rnd(nb, 32);
		sas_init(&a, e1, fpc, fps, true, na);
		sas_init(&b, e, fpc, fps, false, nb);
		run(&a, &b, NULL, 20);
		CHECK(!sas_done(&a) && !sas_done(&b),
		      "two sides that see different keys never get a code");
		sas_init(&a, e, fpc, fps, true, na);
		sas_init(&b, e, fpc, fpm_dummy(fps), false, nb);
		run(&a, &b, NULL, 20);
		CHECK(!sas_done(&a) && !sas_done(&b),
		      "nor do two that see different certificates");
	}

	/* mallory runs it honestly on both legs: alice-mallory with E,
	   mallory-bob with E2. 2000 calls: the codes agree only as often as
	   chance, 2^-20 a call; one match in 2000 happens in 0.2% of runs,
	   two in 2 in a million */
	rnd(e2, 32);
	rnd(fpm, 32);
	same = 0;
	for (i = 0; i < 2000; i++) {
		rnd(e, 32);
		rnd(e2, 32);
		pair(&a, &m1, e, fpc, fpm);
		pair(&m2, &b, e2, fpm, fps);
		run(&a, &m1, NULL, 20);
		run(&m2, &b, NULL, 20);
		same += !strcmp(a.code, b.code);
	}
	printf("       %d of 2000 matched\n", same);
	CHECK(same <= 1, "a man in the middle: the two codes differ, but by"
	      " chance (2000 calls)");

	/* mallory relays alice's commitment to bob and bob's to alice, then
	   the nonces: the codes still differ, as E differs on each leg */
	pair(&a, &m1, e, fpc, fpm);
	pair(&m2, &b, e2, fpm, fps);
	len = sas_msg(&a, buf);
	sas_recv(&b, buf, len, &reply);   /* alice's C to bob */
	len = sas_msg(&b, buf);
	sas_recv(&a, buf, len, &reply);   /* bob's C and N to alice */
	CHECK(!sas_done(&a), "relayed: bob's nonce does not open for alice");
}


static void test_keys(const char *dir)
{
	EVP_PKEY *k1, *k2;
	X509 *x1, *x2;
	uint8_t f1[32], f2[32], got[32];
	char c[300], file[600];
	FILE *f;
	int i, err;

	printf("the keys\n");
	(void)i;
	mkdir(dir, 0700);
	CHECK(keys_identity_load(dir, &k1, &x1) == ENOENT, "no identity yet");
	err = keys_identity_make(dir, &k1, &x1);
	CHECK(!err && EVP_PKEY_is_a(k1, "ML-DSA-65"),
	      "identity made: ML-DSA-65");
	CHECK(!err && X509_verify(x1, k1) == 1,
	      "its certificate is signed by it");
	err = keys_identity_load(dir, &k2, &x2);
	keys_fingerprint(x1, f1);
	if (!err)
		keys_fingerprint(x2, f2);
	CHECK(!err && !memcmp(f1, f2, 32), "read back the same");
	snprintf(file, sizeof(file), "%s/identity.pem", dir);
	struct stat st;
	CHECK(!stat(file, &st) && (st.st_mode & 077) == 0 &&
	      !stat(dir, &st) && (st.st_mode & 077) == 0,
	      "readable by its owner only, file and folder");
	EVP_PKEY_free(k2);
	X509_free(x2);
	CHECK(keys_identity_make(dir, &k2, &x2) == EEXIST,
	      "never made over one that is there");

	/* the certificate for far ends that are not phones like this one:
	   P-384, not a 256-bit curve */
	{
		EVP_PKEY *kc;
		X509 *xc;
		char g[32] = "";
		size_t gl;

		err = keys_classic(&kc, &xc);
		CHECK(!err && EVP_PKEY_is_a(kc, "EC") &&
		      EVP_PKEY_get_group_name(kc, g, sizeof(g), &gl) &&
		      !strcmp(g, "secp384r1"), "the classic key is P-384");
		CHECK(!err && X509_verify(xc, kc) == 1 &&
		      X509_get_signature_nid(xc) == NID_ecdsa_with_SHA384,
		      "its certificate: ECDSA with SHA-384, signed by it");
		if (!err) {
			EVP_PKEY_free(kc);
			X509_free(xc);
		}
	}

	/* a broken file is not replaced */
	f = fopen(file, "r+");
	fseek(f, 40, SEEK_SET);
	fputs("XXXXXXXX", f);
	fclose(f);
	CHECK(keys_identity_load(dir, &k2, &x2) == EBADMSG,
	      "a damaged identity is refused");
	chmod(file, 0);
	CHECK(getuid() == 0 || keys_identity_load(dir, &k2, &x2) == EACCES,
	      "an unreadable one is refused");
	unlink(file);

	/* an existing folder that others could read is made root's */
	chmod(dir, 0755);
	keys_remember_at(dir, "sip:x@example.com", f1, 0);
	CHECK(!stat(dir, &st) && (st.st_mode & 077) == 0,
	      "a folder others could read is closed");

	CHECK(!keys_contact(c, sizeof(c), "\"Bob\" <sip:bob@Example.COM:5061;"
			    "transport=tls>") && !strcmp(c, "sip:bob@example.com"),
	      "contact: name, port, parameters and case dropped");
	CHECK(!keys_contact(c, sizeof(c), "sips:1002@[2001:DB8::1]:5061") &&
	      !strcmp(c, "sip:1002@[2001:db8::1]"), "contact: sips, IPv6");
	CHECK(keys_contact(c, sizeof(c), "tel:+441234") == EINVAL,
	      "contact: not a SIP address");

	CHECK(keys_lookup(dir, "sip:bob@example.com", got) == ENOENT,
	      "nobody remembered yet");
	{
		char p2[600], line[200];
		FILE *pf;

		/* a line of another key type is not taken */
		snprintf(p2, sizeof(p2), "%s/peers", dir);
		pf = fopen(p2, "a");
		fprintf(pf, "sip:eve@example.com p256 ");
		for (int j = 0; j < 32; j++)
			fprintf(pf, "%02x", f1[j]);
		fputc('\n', pf);
		fclose(pf);
		CHECK(keys_lookup(dir, "sip:eve@example.com", got) == ENOENT,
		      "a remembered key that is not ML-DSA is not taken");
		(void)line;
	}
	CHECK(!keys_remember_at(dir, "sip:bob@example.com", f1, 0) &&
	      !keys_lookup(dir, "sip:bob@example.com", got) &&
	      !memcmp(got, f1, 32), "remembered and found");
	CHECK(!keys_remember_at(dir, "sip:carol@example.com", f2, 0) &&
	      !keys_remember_at(dir, "sip:bob@example.com", f2, 0) &&
	      !keys_lookup(dir, "sip:bob@example.com", got) &&
	      !memcmp(got, f2, 32), "remembered again: the new key");
	CHECK(keys_lookup(dir, "sip:bob@example.co", got) == ENOENT,
	      "a prefix of an address is not the address");

	/* when it was remembered, and a line from before dates */
	{
		struct keys_peer list[16];
		int n, at = -1;

		CHECK(!keys_remember_at(dir, "sip:dave@example.com", f1,
					1765022400),
		      "remembered with a date");
		snprintf(file, sizeof(file), "%s/peers", dir);
		f = fopen(file, "a");
		fprintf(f, "sip:old@example.com " KEYS_TYPE " ");
		for (int j = 0; j < 32; j++)
			fprintf(f, "%02x", f2[j]);
		fputc('\n', f);
		fclose(f);
		n = keys_list(dir, list, 16);
		for (int j = 0; j < n; j++)
			if (!strcmp(list[j].contact, "sip:dave@example.com"))
				at = j;
		CHECK(n >= 3 && at >= 0 && list[at].when == 1765022400,
		      "the list has the date it was remembered");
		at = -1;
		for (int j = 0; j < n; j++)
			if (!strcmp(list[j].contact, "sip:old@example.com"))
				at = j;
		CHECK(at >= 0 && list[at].when == 0,
		      "a line from before dates is read with none");
		CHECK(keys_forget(dir, "sip:dave@example.com") == 0 &&
		      keys_lookup(dir, "sip:dave@example.com", got) == ENOENT,
		      "forgotten: that person is gone");
		CHECK(keys_lookup(dir, "sip:old@example.com", got) == 0,
		      "forgotten: the others stay");
		CHECK(keys_forget(dir, "sip:dave@example.com") == ENOENT,
		      "forgotten: one that is not there is not found");
		CHECK(keys_forget_all(dir) == 0 && keys_list(dir, list, 16) == 0,
		      "forgotten: all of them");
	}
	for (i = 0; i < KEYS_MAX_PEERS + 5; i++) {
		snprintf(c, sizeof(c), "sip:p%d@example.com", i);
		keys_remember_at(dir, c, f1, 0);
	}
	CHECK(keys_lookup(dir, "sip:carol@example.com", got) == ENOENT &&
	      !keys_lookup(dir, c, got),
	      "full: the oldest goes, the newest stays");

	/* 1000 long addresses: a page at a time, and a 255-character one is
	 * listed and forgotten */
	{
		struct keys_peer *big = malloc(sizeof(*big) * KEYS_MAX_PEERS);

		CHECK(big != NULL, "room for 1000 long addresses");
		if (big) {
			keys_forget_all(dir);
			for (i = 0; i < KEYS_MAX_PEERS; i++) {
				snprintf(c, sizeof(c), "sip:%0*d%04d@example.org",
					 235, 0, i);
				keys_remember_at(dir, c, f1, 0);
			}
			i = keys_list(dir, big, KEYS_MAX_PEERS);
			CHECK(i == KEYS_MAX_PEERS &&
			      strlen(big[0].contact) == 255,
			      "1000 long addresses, the first 255 characters");
			CHECK(keys_lookup(dir, big[0].contact, got) == 0 &&
			      keys_forget(dir, big[0].contact) == 0,
			      "a 255-character address is found and forgotten");
			CHECK(keys_list(dir, big, KEYS_MAX_PEERS) ==
			      KEYS_MAX_PEERS - 1, "and the rest stay");
			free(big);
		}
	}
	EVP_PKEY_free(k1);
	X509_free(x1);
}


int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "usage: e2e-unit DIR\n");
		return 2;
	}
	test_sas();
	test_keys(argv[1]);
	printf("failures: %d\n", fails);
	return fails != 0;
}
