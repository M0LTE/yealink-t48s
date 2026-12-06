/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The phone's identity key, and the remembered keys of the people it calls
 * (keys.h, docs/e2e.md#remembered-keys). Files are written as the settings
 * are: beside the old one, synced, renamed over it, the folder synced.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <openssl/bn.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include "keys.h"


static int path(char *buf, size_t size, const char *dir, const char *name)
{
	int n = snprintf(buf, size, "%s/%s", dir, name);

	return n < 0 || (size_t)n >= size ? ENAMETOOLONG : 0;
}


/* write a whole file in place of the old one, or leave the old one */
static int save(const char *dir, const char *name, const char *data,
		size_t len, bool exclusive)
{
	char tmp[512], dst[512];
	int fd, dfd, err = 0;

	if (mkdir(dir, 0700) && errno != EEXIST)
		return errno;
	/* root's alone, whoever made the folder */
	if (chmod(dir, 0700))
		return errno;
	if (path(tmp, sizeof(tmp), dir, ".new") ||
	    path(dst, sizeof(dst), dir, name))
		return ENAMETOOLONG;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd < 0)
		return errno;
	while (len) {
		ssize_t n = write(fd, data, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			err = n < 0 ? errno : EIO;
			break;
		}
		data += n;
		len -= (size_t)n;
	}
	if (!err && fsync(fd))
		err = errno;
	if (close(fd) && !err)
		err = errno;
	/* the identity is made once: never over one that appeared meanwhile */
	if (!err && exclusive) {
		if (link(tmp, dst))
			err = errno;
		unlink(tmp);
	}
	else if (!err && rename(tmp, dst))
		err = errno;
	if (err) {
		unlink(tmp);
		return err;
	}
	dfd = open(dir, O_RDONLY | O_DIRECTORY);
	if (dfd >= 0) {
		(void)fsync(dfd);
		close(dfd);
	}
	return 0;
}


/* a self-signed certificate for a key: no expiry, as nothing checks its
 * dates and the phone's clock may be wrong when it is made */
static X509 *self_signed(EVP_PKEY *key, const char *cn, bool mldsa)
{
	X509 *x = X509_new();
	X509_NAME *name = X509_NAME_new();
	unsigned char serial[8];
	BIGNUM *bn = NULL;
	ASN1_TIME *t = NULL;
	bool ok = false;

	if (!x || !name || RAND_bytes(serial, sizeof(serial)) != 1)
		goto out;
	serial[0] &= 0x7f;
	bn = BN_bin2bn(serial, sizeof(serial), NULL);
	if (!bn || !X509_set_version(x, X509_VERSION_3) ||
	    !BN_to_ASN1_INTEGER(bn, X509_get_serialNumber(x)))
		goto out;
	if (!X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
					(const unsigned char *)cn, -1, -1, 0) ||
	    !X509_set_subject_name(x, name) || !X509_set_issuer_name(x, name))
		goto out;
	t = ASN1_TIME_new();
	if (!t || !ASN1_TIME_set_string_X509(t, "20260101000000Z") ||
	    !X509_set1_notBefore(x, t) ||
	    !ASN1_TIME_set_string_X509(t, "99991231235959Z") ||
	    !X509_set1_notAfter(x, t))
		goto out;
	if (!X509_set_pubkey(x, key))
		goto out;
	/* ML-DSA signs the message itself: no digest; P-384 with SHA-384 */
	if (!X509_sign(x, key, mldsa ? NULL : EVP_sha384()))
		goto out;
	ok = true;
 out:
	ASN1_TIME_free(t);
	BN_free(bn);
	X509_NAME_free(name);
	if (!ok) {
		X509_free(x);
		x = NULL;
	}
	return x;
}


/* the identity, if there is one: 0, ENOENT when there is none yet, or an
 * error when it is there but cannot be used (never replaced: everyone who
 * remembered it would be warned) */
int keys_identity_load(const char *dir, EVP_PKEY **key, X509 **cert)
{
	char file[512];
	EVP_PKEY *k;
	X509 *x;
	BIO *bio;

	if (path(file, sizeof(file), dir, "identity.pem"))
		return ENAMETOOLONG;
	if (access(file, F_OK))
		return errno == ENOENT ? ENOENT : errno;
	bio = BIO_new_file(file, "r");
	if (!bio)
		return EACCES;
	k = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
	x = PEM_read_bio_X509(bio, NULL, NULL, NULL);
	BIO_free(bio);
	if (k && x && X509_check_private_key(x, k) == 1 &&
	    EVP_PKEY_is_a(k, "ML-DSA-65")) {
		*key = k;
		*cert = x;
		return 0;
	}
	EVP_PKEY_free(k);
	X509_free(x);
	return EBADMSG;
}


/* make the identity; only when there is none (keys_identity_load said
 * ENOENT), and only with a seeded random number generator */
int keys_identity_make(const char *dir, EVP_PKEY **key, X509 **cert)
{
	BIO *bio = NULL;
	EVP_PKEY *k;
	X509 *x = NULL;
	char *pem;
	long len;
	int err;

	k = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
	if (!k)
		return ENOMEM;
	x = self_signed(k, "t48 phone", true);
	bio = BIO_new(BIO_s_mem());
	if (!x || !bio || !PEM_write_bio_PrivateKey(bio, k, NULL, NULL, 0,
						    NULL, NULL) ||
	    !PEM_write_bio_X509(bio, x)) {
		err = ENOMEM;
		goto fail;
	}
	len = BIO_get_mem_data(bio, &pem);
	err = save(dir, "identity.pem", pem, (size_t)len, true);
	if (err)
		goto fail;
	BIO_free(bio);
	*key = k;
	*cert = x;
	return 0;
 fail:
	BIO_free(bio);
	EVP_PKEY_free(k);
	X509_free(x);
	return err;
}


/* an ML-DSA-65 key and certificate kept nowhere: for a test only */
int keys_ephemeral_mldsa(EVP_PKEY **key, X509 **cert)
{
	EVP_PKEY *k = EVP_PKEY_Q_keygen(NULL, NULL, "ML-DSA-65");
	X509 *x;

	if (!k)
		return ENOMEM;
	x = self_signed(k, "t48 phone", true);
	if (!x) {
		EVP_PKEY_free(k);
		return ENOMEM;
	}
	*key = k;
	*cert = x;
	return 0;
}


/* a P-384 key and certificate, made at each start, for far ends that are
 * not phones like this one: DTLS 1.2 has no ML-DSA, and other DTLS-SRTP
 * stacks read one fingerprint. P-384, not P-256: a stopgap if 256-bit curves
 * are weak (docs/e2e.md). baresip's dtls_srtp takes it (sip/test/e2e-test.sh);
 * by their source, Chrome's WebRTC (BoringSSL's defaults) and Firefox (NSS's
 * defaults) accept ecdsa_secp384r1_sha384, untried here */
int keys_classic(EVP_PKEY **key, X509 **cert)
{
	EVP_PKEY *k = EVP_EC_gen("P-384");
	X509 *x;

	if (!k)
		return ENOMEM;
	x = self_signed(k, "t48 phone", false);
	if (!x) {
		EVP_PKEY_free(k);
		return ENOMEM;
	}
	*key = k;
	*cert = x;
	return 0;
}


int keys_fingerprint(const X509 *cert, uint8_t fp[32])
{
	unsigned int n = 32;

	return cert && X509_digest(cert, EVP_sha256(), fp, &n) == 1 &&
		n == 32 ? 0 : EINVAL;
}


/* the person a SIP address names: sip:user@host, without display name,
 * port or parameters, the host in lower case. sips: counts as sip:. */
int keys_contact(char *buf, size_t size, const char *uri)
{
	const char *p = uri, *at, *end, *host;
	size_t n = 0, ulen, hlen, i;

	if (!uri)
		return EINVAL;
	if ((at = strchr(p, '<')))
		p = at + 1;
	if (!strncasecmp(p, "sips:", 5))
		p += 5;
	else if (!strncasecmp(p, "sip:", 4))
		p += 4;
	else
		return EINVAL;
	end = p + strcspn(p, ";?>, \t");
	at = memchr(p, '@', (size_t)(end - p));
	host = at ? at + 1 : p;
	ulen = at ? (size_t)(at - p) : 0;
	if (*host == '[') {
		const char *rb = memchr(host, ']', (size_t)(end - host));

		if (!rb)
			return EINVAL;
		hlen = (size_t)(rb - host) + 1;
	}
	else {
		const char *colon = memchr(host, ':', (size_t)(end - host));

		hlen = (size_t)((colon ? colon : end) - host);
	}
	if (!hlen || 4 + ulen + 1 + hlen + 1 > size)
		return EINVAL;
	memcpy(buf, "sip:", 4);
	n = 4;
	if (ulen) {
		memcpy(buf + n, p, ulen);
		n += ulen;
		buf[n++] = '@';
	}
	for (i = 0; i < hlen; i++)
		buf[n++] = (char)tolower((unsigned char)host[i]);
	buf[n] = '\0';
	/* the file is split on spaces and lines */
	return strpbrk(buf, " \t\r\n") ? EINVAL : 0;
}


static int unhex(const char *s, uint8_t fp[32])
{
	int i;

	for (i = 0; i < 32; i++) {
		unsigned int v;

		if (!isxdigit((unsigned char)s[2 * i]) ||
		    !isxdigit((unsigned char)s[2 * i + 1]) ||
		    sscanf(s + 2 * i, "%2x", &v) != 1)
			return EINVAL;
		fp[i] = (uint8_t)v;
	}
	return 0;
}


/* one line of the file: contact, type, 64 hex digits, and the date if the
 * line has one (a line from before dates has not) */
static int parse_line(const char *line, struct keys_peer *p)
{
	char contact[256], type[16], hex[80];
	long long when = 0;
	int n = sscanf(line, "%255s %15s %79s %lld", contact, type, hex, &when);

	if (n < 3 || strcmp(type, KEYS_TYPE) || strlen(hex) != 64 ||
	    unhex(hex, p->fp))
		return EINVAL;
	snprintf(p->contact, sizeof(p->contact), "%s", contact);
	p->when = n >= 4 && when > 0 ? when : 0;
	return 0;
}


/* the ML-DSA-65 fingerprint remembered for a person: 0, or ENOENT */
int keys_lookup(const char *dir, const char *contact, uint8_t fp[32])
{
	char file[512], line[600];
	size_t clen = strlen(contact);
	FILE *f;
	int err = ENOENT;

	if (path(file, sizeof(file), dir, "peers"))
		return ENAMETOOLONG;
	f = fopen(file, "r");
	if (!f)
		return ENOENT;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, contact, clen) || line[clen] != ' ' ||
		    strncmp(line + clen + 1, KEYS_TYPE " ", sizeof(KEYS_TYPE)))
			continue;
		if (!unhex(line + clen + 1 + sizeof(KEYS_TYPE), fp))
			err = 0;
	}
	fclose(f);
	return err;
}


/* add to a buffer that grows as the file does */
static int append(char **out, size_t *cap, size_t *len, const char *s, size_t n)
{
	if (*len + n > *cap) {
		size_t want = *cap;
		char *grown;

		while (want < *len + n)
			want *= 2;
		grown = realloc(*out, want);
		if (!grown)
			return ENOMEM;
		*out = grown;
		*cap = want;
	}
	memcpy(*out + *len, s, n);
	*len += n;
	return 0;
}


/* remember a person's ML-DSA-65 fingerprint, in place of any before; the
 * oldest line goes when the file is full. A line from before dates, which
 * has no fourth field, is read as it is. */
int keys_remember_at(const char *dir, const char *contact, const uint8_t fp[32],
		     long long when)
{
	char file[512], line[600], whenbuf[24], hex[65];
	size_t clen = strlen(contact), cap = 4096, len = 0, kept = 0;
	char *out;
	FILE *f;
	int i, err, wl = 0;

	if (path(file, sizeof(file), dir, "peers"))
		return ENAMETOOLONG;
	out = malloc(cap);
	if (!out)
		return ENOMEM;
	f = fopen(file, "r");
	while (f && fgets(line, sizeof(line), f)) {
		size_t l = strlen(line);

		if (!l || line[l - 1] != '\n')
			continue;           /* cut short: dropped */
		if (!strncmp(line, contact, clen) && line[clen] == ' ')
			continue;           /* the old one */
		if ((err = append(&out, &cap, &len, line, l)))
			goto out;
		kept++;
	}
	if (f)
		fclose(f);
	f = NULL;
	/* full: the first line is the oldest */
	while (kept >= KEYS_MAX_PEERS) {
		char *nl = memchr(out, '\n', len);
		size_t cut = (size_t)(nl - out) + 1;

		memmove(out, out + cut, len - cut);
		len -= cut;
		kept--;
	}
	for (i = 0; i < 32; i++) {
		static const char hx[] = "0123456789abcdef";

		hex[2 * i] = hx[fp[i] >> 4];
		hex[2 * i + 1] = hx[fp[i] & 15];
	}
	hex[64] = '\0';
	if (when > 0)
		wl = snprintf(whenbuf, sizeof(whenbuf), "%lld", when);
	err = append(&out, &cap, &len, contact, clen);
	if (!err)
		err = append(&out, &cap, &len, " " KEYS_TYPE " ", 1 +
			     sizeof(KEYS_TYPE) - 1 + 1);
	if (!err)
		err = append(&out, &cap, &len, hex, 64);
	if (!err && wl > 0) {
		err = append(&out, &cap, &len, " ", 1);
		if (!err)
			err = append(&out, &cap, &len, whenbuf, (size_t)wl);
	}
	if (!err)
		err = append(&out, &cap, &len, "\n", 1);
	if (!err)
		err = save(dir, "peers", out, len, false);
 out:
	if (f)
		fclose(f);
	free(out);
	return err;
}


int keys_remember(const char *dir, const char *contact, const uint8_t fp[32])
{
	return keys_remember_at(dir, contact, fp, (long long)time(NULL));
}


/* the people remembered, in the file's order (the oldest first) */
int keys_list(const char *dir, struct keys_peer *out, int max)
{
	char file[512], line[600];
	FILE *f;
	int n = 0;

	if (path(file, sizeof(file), dir, "peers"))
		return -ENAMETOOLONG;
	f = fopen(file, "r");
	if (!f)
		return errno == ENOENT ? 0 : -errno;
	while (n < max && fgets(line, sizeof(line), f))
		if (!parse_line(line, &out[n]))
			n++;
	fclose(f);
	return n;
}


/* forget one person: the rest of the file is kept as it is */
int keys_forget(const char *dir, const char *contact)
{
	char file[512], line[600];
	size_t clen = strlen(contact), cap = 4096, len = 0;
	char *out;
	FILE *f;
	int err = 0;
	bool found = false;

	if (path(file, sizeof(file), dir, "peers"))
		return ENAMETOOLONG;
	f = fopen(file, "r");
	if (!f)
		return ENOENT;
	out = malloc(cap);
	if (!out) {
		fclose(f);
		return ENOMEM;
	}
	while (fgets(line, sizeof(line), f)) {
		size_t l = strlen(line);

		if (!strncmp(line, contact, clen) && line[clen] == ' ') {
			found = true;
			continue;
		}
		if ((err = append(&out, &cap, &len, line, l)))
			break;
	}
	fclose(f);
	if (!err && found)
		err = save(dir, "peers", out, len, false);
	else if (!err)
		err = ENOENT;
	free(out);
	return err;
}


/* forget everyone: an empty file, written as the others are */
int keys_forget_all(const char *dir)
{
	return save(dir, "peers", "", 0, false);
}
