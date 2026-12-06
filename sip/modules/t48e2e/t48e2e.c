/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48e2e: end-to-end post-quantum calls (docs/e2e.md). DTLS-SRTP, chosen
 * per account with mediaenc=t48e2e (srtp=dtls in the settings), in place of
 * baresip's dtls_srtp, which it is modelled on. On top of DTLS-SRTP:
 *
 *  - DTLS 1.3 with an ML-KEM hybrid key exchange (X25519MLKEM768 first,
 *    sip/patches/re-0005) when the far end has it; DTLS 1.2 otherwise,
 *    preferring P-384 to the 256-bit curves.
 *  - The phone's own ML-DSA-65 certificate, kept across restarts (keys.c),
 *    named in the SDP as a=t48e2e-fingerprint and shown only to a far end
 *    whose SDP names one too: a phone like this one. Anyone else sees a
 *    P-384 certificate made at each start, the only one in a=fingerprint,
 *    so DTLS-SRTP peers that read one fingerprint, or would take ML-DSA
 *    they cannot match, are not confused.
 *  - A short code both people read out (sas.c), made after a commitment so
 *    a man in the middle cannot choose its keys to make the two codes match.
 *    It travels as DTLS application data on the audio's own path.
 *  - Remembered keys: once a code is confirmed (e2e_confirm), the far end's
 *    ML-DSA certificate is remembered for its SIP address, and later calls
 *    are verified by it alone. A different key is a warning.
 *  - Per account, in its extra parameter (written by t48-sip): "e2e" takes
 *    no call that is not end to end and ends one whose code fails; and
 *    "e2e-verified" also ends a call not verified within
 *    t48e2e_verify_seconds (60) of being answered.
 *
 * Fail closed: no RTP or RTCP goes out or is played on a socket until its
 * keys are in, the audio is secure only once its RTP connection (and RTCP's,
 * without rtcp-mux) has passed every check, and if the identity key cannot
 * be read every call on a t48e2e account is refused.
 *
 * What happens is told as MODULE events, "t48e2e,<what>,<detail>":
 *   e2e,<group>            DTLS 1.3, post-quantum: end to end
 *   classic,<proto>        DTLS-SRTP, but not post-quantum
 *   key_changed            this person's key is not the one remembered
 *   verified,remembered    the key is the one remembered (ML-DSA)
 *   sas,<code>             the code to read out
 *   verified,confirmed     the code was confirmed (and the key remembered,
 *                          if it is an ML-DSA one)
 *   sas_failed,<why>       mismatch, withheld or unacknowledged (someone may
 *                          be in the middle), none (the far end has no
 *                          codes), or no random seed
 *   refused,<why>          the call is ended or not taken
 * Commands: e2e_confirm [call-id], e2e_status [call-id]; the call id may be
 * left out only while there is one call. For the screens, and only through
 * this module (the peers file has one writer): e2e_keys [offset [limit]],
 * the people remembered newest first as "total=N;" and then "contact
 * shortfp when;", 100 at most; e2e_identity, "made <fingerprint>", "none"
 * or "broken"; and e2e_forget <aor>|all.
 */
#include <errno.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/random.h>
#include <openssl/ssl.h>
#include <openssl/rand.h>
#include <openssl/x509.h>
#include <re.h>
#include <baresip.h>
#include "keys.h"
#include "sas.h"
#include "t48e2e.h"

#define SAS_LABEL "EXPERIMENTAL t48 e2e sas"
#define ATTR_PQ "t48e2e-fingerprint"

enum {
	LAYER_SRTP = 20,            /* as baresip's dtls_srtp: above zero */
	LAYER_DTLS = 20,
	SAS_INTERVAL_MS = 500,
	SAS_SECONDS = 20,           /* then the far end has no codes */
	VERIFY_SECONDS = 60,
	EARLY_MAX = 8,              /* DTLS datagrams held until the answer */
	EARLY_BYTES = 16384,
};

enum keystate { KEY_NONE, KEY_NEW, KEY_SAME, KEY_CHANGED, KEY_CLASSIC };

/* misbehaviour, for sip/test/e2e-test.sh only: t48e2e_test_attack */
enum attack { ATT_NONE, ATT_WITHHOLD, ATT_RECOMMIT, ATT_RTCPCERT,
	      ATT_REHANDSHAKE, ATT_SHOWEC, ATT_NOSEED, ATT_PASSIVE };

struct menc_sess {
	struct sdp_session *sdp;
	menc_event_h *eventh;
	menc_error_h *errorh;
	void *arg;
};

struct e2e_media;

struct comp {
	struct e2e_media *m;
	struct udp_sock *app_sock;
	struct dtls_sock *dtls_sock;
	struct tls_conn *tc;
	struct udp_helper *uh_srtp;   /* from the start: drops until keyed */
	struct srtp *tx, *rx;
	bool is_rtp;
	bool negotiated;              /* keys in */
	bool reported;                /* MENC_EVENT_SECURE sent */
	struct mbuf *early[EARLY_MAX];  /* DTLS before the answer, held */
	struct sa early_src[EARLY_MAX];
	unsigned n_early;
	size_t early_bytes;
	unsigned early_over;          /* not held: past the limits */
	struct sa raddr;              /* the answer's address for it */
	bool stray_told;
	uint32_t hello_seqs;          /* ClientHello message_seqs seen */
	unsigned hello_resends;       /* the same ClientHello again */
};

/* one media line of a call; the end-to-end state is the audio's */
struct e2e_media {
	struct le le;
	struct comp compv[2];
	const struct menc_sess *sess;
	struct sdp_media *sdpm;
	const struct stream *strm;
	bool started, active, mux;
	bool ours;                  /* the far end named an ML-DSA identity */
	bool failed;                /* ended: nothing more to do */
	int fail_err;
	struct tmr tmr_fail;
	bool classic_conn;          /* a connection that is not post-quantum */

	uint64_t t0;                /* DTLS started, for the log */
	bool estab;                 /* RTP connection checked */
	char callid[128];
	char contact[256];          /* "" for a far end that is not sip: */
	const char *peer;           /* contact, or the URI for the log */
	char peer_uri[256];
	const char *proto;          /* "DTLSv1.3" */
	char group[48];
	bool pq;
	uint8_t peer_fp[32];        /* SHA-256 of the far end's certificate */
	bool have_fp, peer_mldsa;
	enum keystate key;
	bool verified;
	bool sas_on, sas_failed;
	const char *sas_why;        /* why it failed */
	struct sas sas;
	unsigned sas_tries;
	bool sas_shown;             /* "sas" told: both sides have the code */
	unsigned sas_sends;
	struct tmr tmr_sas;
	struct tmr tmr_attack;
};

/* the verified deadline of a call on an e2e-verified account, from its
 * answer */
struct deadline {
	struct le le;
	struct tmr tmr;
	char callid[128];
};

static struct {
	struct tls *tls_ec;         /* P-384, for everyone else */
	struct tls *tls_pq;         /* ML-DSA identity, for phones like us */
	struct tls *tls_pq2;        /* the rtcpcert test's second identity */
	uint8_t fp_ec[32], fp_pq[32], fp_pq2[32];
	EVP_PKEY *kec;              /* the P-384 key, in every context */
	X509 *xec;
	bool broken;                /* identity unusable: refuse every call */
	char dir[256];
	uint32_t verify_s, sas_s;
	enum attack attack;
	struct list medial;
	struct list deadlines;
} e2e;

static const char *srtp_profiles =
	"SRTP_AES128_CM_SHA1_80:"
	"SRTP_AES128_CM_SHA1_32:"
	"SRTP_AEAD_AES_128_GCM:"
	"SRTP_AEAD_AES_256_GCM";


/* ---------- randomness ---------- */

/* Keys and nonces need a seeded generator. Linux 3.17 and later say so
 * through getrandom; Linux 3.6 has no getrandom, and OpenSSL reads
 * /dev/urandom, seeded at boot only from a seed saved by an earlier boot:
 * rcS leaves /run/t48-seeded when it fed one in. */
static bool rng_ready(void)
{
	unsigned char b;

	if (e2e.attack == ATT_NOSEED)
		return false;           /* the test of Linux 3.6 unseeded */
	if (getrandom(&b, 1, GRND_NONBLOCK) == 1)
		return true;
	if (errno == EAGAIN)
		return false;
	return access("/run/t48-seeded", F_OK) == 0;
}


/* ---------- certificates ---------- */

/* a DTLS context with a certificate, and the P-384 one too: OpenSSL picks
 * by the far end's signature algorithms in DTLS 1.3, so ML-DSA for a peer
 * that takes it, and a DTLS 1.2 client sends the one set last, P-384 */
static int tls_new(struct tls **tlsp, EVP_PKEY *k, X509 *x)
{
	int err = tls_alloc(tlsp, TLS_METHOD_DTLS, NULL, NULL);

	if (err)
		return err;
	err = tls_set_certificate_openssl(*tlsp, x, k, true);
	if (!err && x != e2e.xec)
		err = tls_set_certificate_openssl(*tlsp, e2e.xec, e2e.kec,
						  true);
	if (!err)
		err = tls_set_srtp(*tlsp, srtp_profiles);
	if (err) {
		*tlsp = mem_deref(*tlsp);
		return err;
	}
	tls_set_verify_client_trust_all(*tlsp);
	(void)tls_set_resumption(*tlsp, TLS_RESUMPTION_NONE);
	return 0;
}


/* the identity context, from identity.pem; made the first time, once the
 * random number generator is seeded */
static int identity_load(void)
{
	EVP_PKEY *k = NULL;
	X509 *x = NULL;
	int err;

	if (e2e.tls_pq || e2e.broken)
		return e2e.broken ? EBADMSG : 0;
	err = keys_identity_load(e2e.dir, &k, &x);
	if (err == ENOENT) {
		if (!rng_ready())
			return EAGAIN;
		err = keys_identity_make(e2e.dir, &k, &x);
		if (!err)
			info("t48e2e: made identity key %s/identity.pem\n",
			     e2e.dir);
	}
	if (err) {
		if (err != ENOMEM) {
			e2e.broken = true;
			warning("t48e2e: identity key %s/identity.pem"
				" unusable (%m); DTLS-SRTP calls refused;"
				" move it away to make a new one\n",
				e2e.dir, err);
		}
		return err;
	}
	keys_fingerprint(x, e2e.fp_pq);
	err = tls_new(&e2e.tls_pq, k, x);
	EVP_PKEY_free(k);
	X509_free(x);
	if (!err)
		info("t48e2e: identity %w\n", e2e.fp_pq, sizeof(e2e.fp_pq));
	return err;
}


/* ---------- the call and its account ---------- */

static struct call *media_call(const struct e2e_media *m)
{
	struct le *le, *lc;

	for (le = list_head(uag_list()); le; le = le->next) {
		for (lc = list_head(ua_calls(le->data)); lc; lc = lc->next) {
			struct call *call = lc->data;

			if (audio_strm(call_audio(call)) == m->strm)
				return call;
		}
	}
	return NULL;
}


static struct e2e_media *call_media(const struct call *call)
{
	struct le *le;

	for (le = list_head(&e2e.medial); le; le = le->next) {
		struct e2e_media *m = le->data;

		if (call && m->strm == audio_strm(call_audio(call)))
			return m;
	}
	return NULL;
}


/* the account's level: 0 any, 1 end to end, 2 end to end and verified */
static int required(const struct call *call)
{
	const char *x = call ? account_extra(ua_account(call_get_ua(call)))
		: NULL;
	int level = 0;

	while (x && *x) {
		size_t n = strcspn(x, ",");

		if (n == 3 && !strncmp(x, "e2e", 3) && level < 1)
			level = 1;
		else if (n == 12 && !strncmp(x, "e2e-verified", 12))
			level = 2;
		x += n;
		if (*x == ',')
			x++;
	}
	return level;
}


static void emit(struct e2e_media *m, const char *what, const char *detail)
{
	struct call *call = media_call(m);

	module_event("t48e2e", what, call ? call_get_ua(call) : NULL, call,
		     "%s", detail ? detail : "");
}


static void fail_later(void *arg)
{
	struct e2e_media *m = arg;

	/* the call, its streams and m may all be gone after this */
	if (m->sess->errorh)
		m->sess->errorh(m->fail_err, m->sess->arg);
}


/* end the call: at once nothing more is keyed or sent, and baresip is told
 * from a timer, never from inside one of its own callbacks (media_alloc,
 * or DTLS called from them), which would go on with a freed call */
static void fail_call(struct e2e_media *m, int err)
{
	if (m->failed)
		return;
	m->failed = true;
	m->fail_err = err;
	tmr_cancel(&m->tmr_sas);
	tmr_cancel(&m->tmr_attack);
	tmr_start(&m->tmr_fail, 0, fail_later, m);
}


static void refuse(struct e2e_media *m, const char *why)
{
	struct call *call = media_call(m);

	warning("t48e2e: %s: call %s refused: %s\n",
		call ? account_aor(ua_account(call_get_ua(call))) : "?",
		m->peer ? m->peer : "?", why);
	emit(m, "refused", why);
	fail_call(m, EPROTO);
}


static void set_verified(struct e2e_media *m, const char *how)
{
	m->verified = true;
	info("t48e2e: %s: verified (%s)\n", m->peer, how);
	emit(m, "verified", how);
}


static void report_secure(struct e2e_media *m);

/* ---------- the verified deadline, from the call's answer ---------- */

static void deadline_destructor(void *arg)
{
	struct deadline *d = arg;

	tmr_cancel(&d->tmr);
	list_unlink(&d->le);
}


static void deadline_expired(void *arg)
{
	struct deadline *d = arg;
	struct call *call = uag_call_find(d->callid);
	struct e2e_media *m = call_media(call);

	mem_deref(d);
	if (call && !(m && m->verified)) {
		warning("t48e2e: %s: call %s ended: not verified in %u s\n",
			account_aor(ua_account(call_get_ua(call))),
			call_peeruri(call), e2e.verify_s);
		module_event("t48e2e", "refused", call_get_ua(call), call,
			     "%s", "not verified");
		ua_hangup(call_get_ua(call), call, 0, NULL);
	}
}


static struct deadline *deadline_find(const char *callid)
{
	struct le *le;

	for (le = list_head(&e2e.deadlines); le; le = le->next) {
		struct deadline *d = le->data;

		if (!strcmp(d->callid, callid))
			return d;
	}
	return NULL;
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	struct call *call = bevent_get_call(event);
	struct deadline *d;
	(void)arg;

	if (!call)
		return;
	/* a verified account's audio waits for the answer: early media comes
	   from whoever the server likes and can never be verified */
	if (ev == BEVENT_CALL_ESTABLISHED && call_media(call))
		report_secure(call_media(call));
	/* the deadline runs from the answer */
	if (ev == BEVENT_CALL_ESTABLISHED && required(call) == 2 &&
	    !deadline_find(call_id(call))) {
		d = mem_zalloc(sizeof(*d), deadline_destructor);
		if (!d)
			return;
		str_ncpy(d->callid, call_id(call), sizeof(d->callid));
		list_append(&e2e.deadlines, &d->le, d);
		tmr_start(&d->tmr, e2e.verify_s * 1000, deadline_expired, d);
	}
	else if (ev == BEVENT_CALL_CLOSED) {
		mem_deref(deadline_find(call_id(call)));
	}
}


/* ---------- the code ---------- */

static void sas_send(struct e2e_media *m)
{
	uint8_t buf[SAS_MSG_MAX];
	struct mbuf mb;
	size_t n = sas_msg(&m->sas, buf);

	if (e2e.attack == ATT_WITHHOLD) {
		n = 38;                 /* the commitment, never the nonce */
		buf[5] = 0;
	}
	else if (e2e.attack == ATT_RECOMMIT && m->sas_sends > 0) {
		buf[6] ^= 1;            /* another commitment after the first */
	}
	m->sas_sends++;
	mb.buf = buf;
	mb.size = mb.end = n;
	mb.pos = 0;
	(void)dtls_send(m->compv[0].tc, &mb);
}


static void sas_fail(struct e2e_media *m, const char *why, bool suspicious)
{
	int need = required(media_call(m));

	m->sas_failed = true;
	m->sas_why = why;
	tmr_cancel(&m->tmr_sas);
	if (suspicious) {
		/* unacknowledged: we have the code; a remembered key stands */
		if (strcmp(why, "unacknowledged"))
			m->verified = false;
		warning("t48e2e: %s: code %s; someone may be in the middle\n",
			m->peer, why);
	}
	else {
		info("t48e2e: %s: no code: %s\n", m->peer, why);
	}
	emit(m, "sas_failed", why);
	if (suspicious && need && strcmp(why, "unacknowledged"))
		refuse(m, why[0] == 'm' ? "code mismatch" : "code withheld");
}


static void sas_timer(void *arg)
{
	struct e2e_media *m = arg;

	if (sas_finished(&m->sas))
		return;
	if (++m->sas_tries > e2e.sas_s * 1000 / SAS_INTERVAL_MS) {
		if (sas_done(&m->sas))
			sas_fail(m, "unacknowledged", true);
		else if (m->sas.have_pc || m->ours)
			/* a phone like us that sends nothing is withholding */
			sas_fail(m, "withheld", true);
		else
			sas_fail(m, "none", false);
		return;
	}
	sas_send(m);
	tmr_start(&m->tmr_sas, SAS_INTERVAL_MS, sas_timer, m);
}


static void dtls_recv(struct mbuf *mb, void *arg)
{
	struct comp *comp = arg;
	struct e2e_media *m = comp->m;
	bool was = sas_done(&m->sas), reply;
	enum sas_result r;

	if (!comp->is_rtp || !m->sas_on || m->sas_failed || m->failed)
		return;
	r = sas_recv(&m->sas, mbuf_buf(mb), mbuf_get_left(mb), &reply);
	if (r == SAS_BAD)
		return;
	if (r == SAS_MISMATCH) {
		sas_fail(m, "mismatch", true);
		return;
	}
	if (!was && sas_done(&m->sas))
		info("t48e2e: %s: code %s\n", m->peer, m->sas.code);
	if (reply)
		sas_send(m);
	/* the code is shown, and can be confirmed, once both sides have it */
	if (sas_finished(&m->sas) && !m->sas_shown) {
		m->sas_shown = true;
		tmr_cancel(&m->tmr_sas);
		emit(m, "sas", m->sas.code);
	}
}


static void sas_start(struct e2e_media *m, const uint8_t own_fp[32])
{
	SSL *ssl = tls_openssl_ssl(m->compv[0].tc);
	uint8_t e[32], nonce[32];

	if (!rng_ready()) {
		sas_fail(m, "no random seed", false);
		return;
	}
	if (!ssl || SSL_export_keying_material(ssl, e, sizeof(e), SAS_LABEL,
					       strlen(SAS_LABEL), NULL, 0,
					       0) != 1 ||
	    RAND_bytes(nonce, sizeof(nonce)) != 1) {
		sas_fail(m, "exporter failed", false);
		return;
	}
	sas_init(&m->sas, e, m->active ? own_fp : m->peer_fp,
		 m->active ? m->peer_fp : own_fp, m->active, nonce);
	mem_secclean(e, sizeof(e));
	mem_secclean(nonce, sizeof(nonce));
	m->sas_on = true;
	m->sas_tries = 0;
	sas_send(m);
	tmr_start(&m->tmr_sas, SAS_INTERVAL_MS, sas_timer, m);
}


/* ---------- SRTP: nothing in or out until the keys are ---------- */

static bool is_rtp_or_rtcp(const struct mbuf *mb)
{
	uint8_t b;

	if (mbuf_get_left(mb) < 1)
		return false;
	b = mbuf_buf(mb)[0];
	return 127 < b && b < 192;
}


static bool srtp_send(int *err, struct sa *dst, struct mbuf *mb, void *arg)
{
	struct comp *comp = arg;
	(void)dst;

	if (!is_rtp_or_rtcp(mb))
		return false;
	if (!comp->tx) {
		*err = 0;
		return true;            /* not keyed: dropped */
	}
	*err = rtp_is_rtcp_packet(mb) ? srtcp_encrypt(comp->tx, mb)
		: srtp_encrypt(comp->tx, mb);
	return *err != 0;
}


/* a ClientHello's first fragment seen again is the far end resending it:
   its first was lost, or not answered in time (for the log, and the test) */
static void hello_count(struct comp *comp, const struct mbuf *mb)
{
	const uint8_t *b = mbuf_buf(mb);
	unsigned seq;

	/* record header (13), handshake type 1, message_seq, offset 0 */
	if (mbuf_get_left(mb) < 25 || b[0] != 22 || b[13] != 1 ||
	    b[19] || b[20] || b[21])
		return;
	seq = (unsigned)b[17] << 8 | b[18];
	if (seq >= 32)
		return;
	if (comp->hello_seqs & (1u << seq))
		++comp->hello_resends;
	comp->hello_seqs |= 1u << seq;
}


static bool is_dtls(const struct mbuf *mb)
{
	return mbuf_get_left(mb) && mbuf_buf(mb)[0] >= 20 &&
		mbuf_buf(mb)[0] <= 63;
}


/* The offerer learns its DTLS role only from the answer, and the answerer,
   the client, sends its ClientHello as it answers: over the media path,
   which is faster than the answer's over the SIP server. So DTLS that comes
   before the answer is held, not dropped, and handed to the DTLS socket
   once the answer is in, if it came from the address the answer names;
   otherwise the handshake waits a second for the ClientHello to be sent
   again. Only its first byte is looked at until then: its certificate,
   fingerprint and every other check are as for any other. */
static void early_hold(struct comp *comp, const struct sa *src,
		       const struct mbuf *mb)
{
	size_t n = mbuf_get_left(mb);
	struct mbuf *c;

	if (comp->n_early >= EARLY_MAX || comp->early_bytes + n > EARLY_BYTES) {
		++comp->early_over;     /* dropped, as before */
		return;
	}
	c = mbuf_alloc(n);
	if (!c)
		return;
	(void)mbuf_write_mem(c, mbuf_buf(mb), n);
	c->pos = 0;
	if (!comp->n_early)
		info("t48e2e: DTLS from %J before the answer: held\n", src);
	comp->early_src[comp->n_early] = *src;
	comp->early[comp->n_early++] = c;
	comp->early_bytes += n;
}


static void early_drop(struct comp *comp)
{
	unsigned i;

	for (i = 0; i < comp->n_early; i++)
		comp->early[i] = mem_deref(comp->early[i]);
	comp->n_early = 0;
	comp->early_bytes = 0;
}


/* the answer is in and the DTLS socket listens: what came before from the
   answer's address, in the order it came, to the DTLS socket (the helpers
   after this guard). Only to a DTLS server: a client takes no ClientHello.
   A far end behind NAT that sends from another address gets the resend */
static void early_replay(struct comp *comp)
{
	unsigned i, n = comp->n_early, taken = 0, other = 0;
	struct mbuf *v[EARLY_MAX];
	struct sa srcv[EARLY_MAX];

	if (!n && !comp->early_over)
		return;
	memcpy(v, comp->early, sizeof(v));
	memcpy(srcv, comp->early_src, sizeof(srcv));
	comp->n_early = 0;
	comp->early_bytes = 0;
	for (i = 0; i < n; i++) {
		if (comp->m->active || comp->m->failed || !comp->dtls_sock)
			;
		else if (!sa_cmp(&srcv[i], &comp->raddr, SA_ALL))
			++other;
		else {
			hello_count(comp, v[i]);
			udp_recv_helper(comp->app_sock, &srcv[i], v[i],
					comp->uh_srtp);
			++taken;
		}
		mem_deref(v[i]);
	}
	if (comp->m->active)
		info("t48e2e: early DTLS: %u dropped, this side is the DTLS"
		     " client\n", n);
	else
		info("t48e2e: early DTLS: %u taken, %u from elsewhere dropped,"
		     " %u over the limit dropped\n", taken, other,
		     comp->early_over);
}


static bool srtp_recv(struct sa *src, struct mbuf *mb, void *arg)
{
	struct comp *comp = arg;
	int err;

	if (is_dtls(mb) && !comp->m->failed) {
		if (!comp->m->started) {
			early_hold(comp, src, mb);
			return true;
		}
		/* until keyed, DTLS only from the address in the answer: a
		   stranger's ClientHello would take the one connection */
		if (!comp->negotiated && sa_isset(&comp->raddr, SA_ALL) &&
		    !sa_cmp(src, &comp->raddr, SA_ALL)) {
			if (!comp->stray_told)
				info("t48e2e: DTLS from %J, not the answer's"
				     " address %J: dropped\n", src,
				     &comp->raddr);
			comp->stray_told = true;
			return true;
		}
		hello_count(comp, mb);
	}
	if (!is_rtp_or_rtcp(mb))
		return false;
	if (!comp->rx)
		return true;            /* not keyed: dropped */
	err = rtp_is_rtcp_packet(mb) ? srtcp_decrypt(comp->rx, mb)
		: srtp_decrypt(comp->rx, mb);
	return err != 0;   /* a packet that does not decrypt is dropped */
}


static size_t master_keylen(enum srtp_suite suite)
{
	switch (suite) {
	case SRTP_AES_CM_128_HMAC_SHA1_32: return 16 + 14;
	case SRTP_AES_CM_128_HMAC_SHA1_80: return 16 + 14;
	case SRTP_AES_128_GCM:             return 16 + 12;
	case SRTP_AES_256_GCM:             return 32 + 12;
	default:                           return 0;
	}
}


static int srtp_start(struct comp *comp)
{
	uint8_t cli[32 + 12], srv[32 + 12];
	struct srtp *tx = NULL, *rx = NULL;
	enum srtp_suite suite;
	size_t keylen;
	int err;

	if (comp->tx || comp->rx || !comp->uh_srtp)
		return EALREADY;
	err = tls_srtp_keyinfo(comp->tc, &suite, cli, sizeof(cli),
			       srv, sizeof(srv));
	if (err)
		return err;
	keylen = master_keylen(suite);
	err  = srtp_alloc(&tx, suite, comp->m->active ? cli : srv, keylen, 0);
	err |= srtp_alloc(&rx, suite, comp->m->active ? srv : cli, keylen, 0);
	mem_secclean(cli, sizeof(cli));
	mem_secclean(srv, sizeof(srv));
	if (err) {
		mem_deref(tx);
		mem_deref(rx);
		return err ? err : ENOMEM;
	}
	comp->tx = tx;
	comp->rx = rx;
	info("t48e2e: %s %s: SRTP %s\n", sdp_media_name(comp->m->sdpm),
	     comp->is_rtp ? "RTP" : "RTCP", srtp_suite_name(suite));
	return 0;
}


/* the stream is secure once every component it uses is keyed and
 * checked, RTP first: baresip starts the audio on the first report */
static void report_secure(struct e2e_media *m)
{
	struct comp *rtp = &m->compv[0], *rtcp = &m->compv[1];
	char buf[32];
	int i;

	struct call *call = media_call(m);

	if (!rtp->negotiated || (!m->mux && rtcp->app_sock && !rtcp->negotiated))
		return;
	/* no early media on a verified account (see event_handler) */
	if (required(call) == 2 && call_state(call) != CALL_STATE_ESTABLISHED)
		return;
	for (i = 0; i < 2; i++) {
		struct comp *c = &m->compv[i];

		if (c->reported || !c->negotiated || !m->sess->eventh)
			continue;
		c->reported = true;
		re_snprintf(buf, sizeof(buf), "%s,%s", sdp_media_name(m->sdpm),
			    c->is_rtp ? "RTP" : "RTCP");
		m->sess->eventh(MENC_EVENT_SECURE, buf, (struct stream *)m->strm,
				m->sess->arg);
	}
}


/* ---------- DTLS ---------- */

/* the far end's certificate must be one its SDP named, by SHA-256, 384 or
 * 512: an ML-DSA identity in a=t48e2e-fingerprint, anything else in
 * a=fingerprint */
struct fpmatch {
	const X509 *cert;
	bool ok;
};

static bool fp_check(const char *name, const char *value, void *arg)
{
	struct fpmatch *f = arg;
	uint8_t md[64], want[64];
	size_t sz = sizeof(want);
	unsigned int n = sizeof(md);
	const EVP_MD *h = NULL;
	struct pl hash;
	(void)name;

	if (sdp_fingerprint_decode(value, &hash, want, &sz))
		return false;
	if (!pl_strcasecmp(&hash, "sha-256"))
		h = EVP_sha256();
	else if (!pl_strcasecmp(&hash, "sha-384"))
		h = EVP_sha384();
	else if (!pl_strcasecmp(&hash, "sha-512"))
		h = EVP_sha512();
	if (h && X509_digest(f->cert, h, md, &n) == 1 && n == sz &&
	    !memcmp(md, want, n))
		f->ok = true;
	return f->ok;
}


static bool fingerprint_ok(const struct e2e_media *m, const X509 *cert,
			   bool mldsa)
{
	const char *attr = mldsa ? ATTR_PQ : "fingerprint";
	struct fpmatch f = { cert, false };

	sdp_media_rattr_apply(m->sdpm, attr, fp_check, &f);
	if (!f.ok)
		sdp_session_rattr_apply(m->sess->sdp, attr, fp_check, &f);
	return f.ok;
}


/* the protocol and key exchange of a connection; true if post-quantum */
static bool conn_pq(SSL *ssl, const char **proto, const char **group)
{
	const char *g = SSL_get0_group_name(ssl);

	*proto = SSL_get_version(ssl);
	*group = g ? g : "none";
	return SSL_version(ssl) == DTLS1_3_VERSION && g &&
		(strstr(g, "MLKEM") || strstr(g, "mlkem"));
}


static void attack_rehandshake(void *arg);

/* the audio's end-to-end state, once its RTP connection is up; on failure
 * the call is ended and false returned */
/* the DTLS server's count of ClientHellos sent again */
static int print_resends(struct re_printf *pf, void *arg)
{
	const struct e2e_media *m = arg;

	if (m->active)
		return 0;
	return re_hprintf(pf, ", %u ClientHello resends",
			  m->compv[0].hello_resends);
}


static bool e2e_estab(struct e2e_media *m, SSL *ssl)
{
	struct call *call = media_call(m);
	uint8_t own_fp[32], known[32];
	const char *group;
	bool have_known;

	if (!call || keys_fingerprint(SSL_get_certificate(ssl), own_fp)) {
		refuse(m, "internal error");
		return false;
	}
	str_ncpy(m->callid, call_id(call), sizeof(m->callid));
	/* unseeded, nothing is claimed for it: shown as classic */
	m->pq = conn_pq(ssl, &m->proto, &group) && !m->classic_conn &&
		rng_ready();
	str_ncpy(m->group, group, sizeof(m->group));

	if (!m->pq) {
		info("t48e2e: %s: %s, %s: not post-quantum (handshake %llu"
		     " ms%H)\n", m->peer, m->proto, m->group,
		     (unsigned long long)(tmr_jiffies() - m->t0),
		     print_resends, m);
		emit(m, "classic", m->proto);
		return true;            /* refused per connection if need */
	}

	info("t48e2e: %s: %s, %s, %s: end to end (handshake %llu ms%H)\n",
	     m->peer, m->proto, m->group,
	     m->peer_mldsa ? "ML-DSA-65" : "classic certificate",
	     (unsigned long long)(tmr_jiffies() - m->t0), print_resends, m);
	emit(m, "e2e", m->group);

	/* only an ML-DSA identity is remembered; a phone known by one that
	   now shows something else has changed key as far as we can tell */
	have_known = m->contact[0] && !keys_lookup(e2e.dir, m->contact,
						   known);
	if (have_known && m->peer_mldsa && !memcmp(known, m->peer_fp, 32))
		m->key = KEY_SAME;
	else if (have_known)
		m->key = KEY_CHANGED;
	else
		m->key = m->peer_mldsa ? KEY_NEW : KEY_CLASSIC;
	if (m->key == KEY_CHANGED) {
		warning("t48e2e: %s: key changed since the code was"
			" confirmed (was %w, now %w%s)\n", m->peer,
			known, (size_t)8, m->peer_fp, (size_t)8,
			m->peer_mldsa ? "" : ", not ML-DSA");
		emit(m, "key_changed", NULL);
	}
	if (m->key == KEY_SAME)
		set_verified(m, "remembered");

	sas_start(m, own_fp);
	if (!m->failed && e2e.attack == ATT_REHANDSHAKE && m->active)
		tmr_start(&m->tmr_attack, 1500, attack_rehandshake, m);
	return !m->failed;
}


static void dtls_estab(void *arg)
{
	struct comp *comp = arg;
	struct e2e_media *m = comp->m;
	SSL *ssl = tls_openssl_ssl(comp->tc);
	const X509 *cert = ssl ? SSL_get0_peer_certificate(ssl) : NULL;
	const char *proto, *group;
	uint8_t fp[32];
	bool pq, mldsa;
	int err;

	if (m->failed)
		return;
	if (!cert || keys_fingerprint(cert, fp)) {
		warning("t48e2e: the far end sent no certificate\n");
		refuse(m, "no certificate");
		return;
	}
	{
		EVP_PKEY *pk = X509_get0_pubkey(cert);

		mldsa = pk && EVP_PKEY_is_a(pk, "ML-DSA-65");
	}
	if (!fingerprint_ok(m, cert, mldsa)) {
		warning("t48e2e: the far end's certificate is not one its"
			" SDP named (%w)\n", fp, sizeof(fp));
		refuse(m, "certificate not in SDP");
		return;
	}
	pq = conn_pq(ssl, &proto, &group);
	SSL_set_options(ssl, SSL_OP_NO_RENEGOTIATION);

	/* a far end that named an ML-DSA identity must show it */
	if (m->ours && !mldsa) {
		refuse(m, "not its identity");
		return;
	}

	/* every connection of the audio: the same certificate (an SDP may
	   name several, and the code covers the RTP connection's), and in an
	   e2e account post-quantum, RTCP's as much as RTP's */
	if (!strcmp(sdp_media_name(m->sdpm), "audio")) {
		if (m->have_fp && memcmp(fp, m->peer_fp, 32)) {
			refuse(m, "certificate changed");
			return;
		}
		if (!pq && m->estab && m->pq) {
			/* RTP was post-quantum, this one is not */
			m->pq = false;
			m->verified = false;
			emit(m, "classic", proto);
		}
		if (!pq)
			m->classic_conn = true;
		if (!pq && required(media_call(m))) {
			info("t48e2e: %s: %s, %s: not post-quantum\n",
			     m->peer, proto, group);
			emit(m, "classic", proto);
			refuse(m, proto);
			return;
		}
		memcpy(m->peer_fp, fp, 32);
		m->have_fp = true;
		m->peer_mldsa = mldsa;
		if (comp->is_rtp && !m->estab) {
			m->estab = true;
			if (!e2e_estab(m, ssl))
				return;
		}
	}

	err = srtp_start(comp);
	if (err) {
		warning("t48e2e: SRTP: %m\n", err);
		refuse(m, "SRTP");
		return;
	}
	comp->negotiated = true;
	report_secure(m);
}


static void dtls_close(int err, void *arg)
{
	struct comp *comp = arg;

	info("t48e2e: DTLS closed (%m)\n", err);
	comp->tc = mem_deref(comp->tc);
	if (comp->is_rtp)
		tmr_cancel(&comp->m->tmr_sas);
	if (!comp->negotiated && !comp->m->failed)
		fail_call(comp->m, err ? err : ECONNRESET);
}


static struct tls *conn_tls(const struct comp *comp)
{
	if (!comp->m->ours || e2e.attack == ATT_SHOWEC)
		return e2e.tls_ec;
	if (e2e.attack == ATT_RTCPCERT && !comp->is_rtp && e2e.tls_pq2)
		return e2e.tls_pq2;
	return e2e.tls_pq;
}


static void dtls_conn(const struct sa *peer, void *arg)
{
	struct comp *comp = arg;
	int err;

	/* one connection per component, ever: a second one after the keys
	   are in would replace them without the checks */
	if (comp->m->active || comp->tc || comp->negotiated ||
	    comp->m->failed) {
		warning("t48e2e: DTLS from %J refused: %s\n", peer,
			comp->negotiated ? "already keyed" : "not expected");
		return;
	}
	if (comp->is_rtp)
		comp->m->t0 = tmr_jiffies();
	err = dtls_accept(&comp->tc, conn_tls(comp), comp->dtls_sock,
			  dtls_estab, dtls_recv, dtls_close, comp);
	if (err)
		warning("t48e2e: dtls_accept: %m\n", err);
}


static int comp_start(struct comp *comp, const struct sa *raddr)
{
	int err;

	if (!comp->app_sock || comp->negotiated || comp->dtls_sock)
		return 0;
	err = dtls_listen(&comp->dtls_sock, NULL, comp->app_sock, 2,
			  LAYER_DTLS, dtls_conn, comp);
	if (err)
		return err;
	dtls_set_single(comp->dtls_sock, true);
	if (sa_isset(raddr, SA_ALL) && comp->m->active && !comp->tc) {
		if (comp->is_rtp)
			comp->m->t0 = tmr_jiffies();
		err = dtls_connect(&comp->tc, conn_tls(comp), comp->dtls_sock,
				   raddr, dtls_estab, dtls_recv, dtls_close,
				   comp);
	}
	return err;
}


/* the rehandshake test: a second DTLS connection on a keyed component */
static void attack_rehandshake(void *arg)
{
	struct e2e_media *m = arg;
	struct comp *c = &m->compv[0];
	struct sa peer;

	if (!c->tc)
		return;
	peer = *dtls_peer(c->tc);
	info("t48e2e: test: a second DTLS connection to %J\n", &peer);
	dtls_set_handlers(c->tc, NULL, NULL, NULL, NULL);
	c->tc = mem_deref(c->tc);
	(void)dtls_connect(&c->tc, conn_tls(c), c->dtls_sock, &peer, NULL,
			   NULL, NULL, c);
}


/* ---------- baresip's media encryption interface ---------- */

static void sess_destructor(void *arg)
{
	struct menc_sess *sess = arg;

	mem_deref(sess->sdp);
}


static int print_fp(struct re_printf *pf, const uint8_t *fp)
{
	int i, err = 0;

	for (i = 0; i < 32; i++)
		err |= re_hprintf(pf, "%s%02X", i ? ":" : "", fp[i]);
	return err;
}


static int session_alloc(struct menc_sess **sessp, struct sdp_session *sdp,
			 bool offerer, menc_event_h *eventh,
			 menc_error_h *errorh, void *arg)
{
	struct menc_sess *sess;
	int err;

	if (!sessp || !sdp)
		return EINVAL;
	/* fail closed: no call at all on a DTLS-SRTP account while the
	   identity key is there but unusable */
	if (e2e.broken || !e2e.tls_ec) {
		if (e2e.broken)
			warning("t48e2e: call refused: identity key"
				" %s/identity.pem unusable; move it away to"
				" make a new one\n", e2e.dir);
		else
			warning("t48e2e: call refused: no DTLS context\n");
		return EACCES;
	}
	(void)identity_load();      /* made now if it was waiting for seed */
	/* arg is the call (baresip's call.c); an account that is quantum-safe
	   only takes no call without the identity and a seeded generator */
	if (required(arg) && (!e2e.tls_pq || !rng_ready())) {
		warning("t48e2e: %s: call refused: random seed not saved"
			" yet\n", account_aor(ua_account(call_get_ua(arg))));
		module_event("t48e2e", "refused", call_get_ua(arg), NULL,
			     "%s", "random seed not saved yet");
		return EACCES;
	}
	sess = mem_zalloc(sizeof(*sess), sess_destructor);
	if (!sess)
		return ENOMEM;
	sess->sdp = mem_ref(sdp);
	sess->eventh = eventh;
	sess->errorh = errorh;
	sess->arg = arg;

	/* RFC 4145; RFC 8122's fingerprint, the P-384 certificate's only, for
	   anyone; and the identity's in an attribute of our own, which tells
	   a phone like this one to use it */
	err  = sdp_session_set_lattr(sdp, true, "setup",
				     offerer ? "actpass" :
				     e2e.attack == ATT_PASSIVE ? "passive" :
				     "active");
	err |= sdp_session_set_lattr(sdp, true, "fingerprint", "SHA-256 %H",
				     print_fp, e2e.fp_ec);
	if (e2e.tls_pq)
		err |= sdp_session_set_lattr(sdp, true, ATTR_PQ, "SHA-256 %H",
					     print_fp, e2e.fp_pq);
	if (e2e.tls_pq2)
		err |= sdp_session_set_lattr(sdp, false, ATTR_PQ,
					     "SHA-256 %H", print_fp,
					     e2e.fp_pq2);
	if (err)
		mem_deref(sess);
	else
		*sessp = sess;
	return err;
}


static void media_destructor(void *arg)
{
	struct e2e_media *m = arg;
	size_t i;

	list_unlink(&m->le);
	tmr_cancel(&m->tmr_sas);
	tmr_cancel(&m->tmr_attack);
	tmr_cancel(&m->tmr_fail);
	for (i = 0; i < 2; i++) {
		struct comp *c = &m->compv[i];

		early_drop(c);
		mem_deref(c->uh_srtp);
		mem_deref(c->tc);
		mem_deref(c->dtls_sock);
		mem_deref(c->app_sock);  /* last */
		mem_deref(c->tx);
		mem_deref(c->rx);
	}
	mem_deref(m->sdpm);
	mem_secclean(&m->sas, sizeof(m->sas));
}


static bool has_rattr(const struct e2e_media *m, const char *name)
{
	return sdp_media_rattr(m->sdpm, name) ||
		sdp_session_rattr(m->sess->sdp, name);
}


/* the drop-until-keyed helper, once on each socket the media uses */
static int guard(struct e2e_media *m)
{
	int i, err = 0;

	for (i = 0; i < 2 && !err; i++) {
		struct comp *c = &m->compv[i];

		if (!c->app_sock || c->uh_srtp ||
		    (i == 1 && c->app_sock == m->compv[0].app_sock))
			continue;
		err = udp_register_helper(&c->uh_srtp, c->app_sock,
					  LAYER_SRTP, srtp_send, srtp_recv, c);
	}
	return err;
}


static int media_alloc(struct menc_media **mp, struct menc_sess *sess,
		       struct rtp_sock *rtp, struct udp_sock *rtpsock,
		       struct udp_sock *rtcpsock, const struct sa *raddr_rtp,
		       const struct sa *raddr_rtcp, struct sdp_media *sdpm,
		       const struct stream *strm)
{
	struct e2e_media *m;
	struct call *call;
	const char *setup;
	int err = 0;
	(void)rtp;

	if (!mp || !sess)
		return EINVAL;
	m = (struct e2e_media *)*mp;
	if (!m) {
		m = mem_zalloc(sizeof(*m), media_destructor);
		if (!m)
			return ENOMEM;
		m->sess = sess;
		m->sdpm = mem_ref(sdpm);
		m->strm = strm;
		m->compv[0].app_sock = mem_ref(rtpsock);
		m->compv[1].app_sock = mem_ref(rtcpsock);
		m->compv[0].m = m->compv[1].m = m;
		m->compv[0].is_rtp = true;
		tmr_init(&m->tmr_sas);
		tmr_init(&m->tmr_attack);
		tmr_init(&m->tmr_fail);
		err  = sdp_media_set_alt_protos(m->sdpm, 4, "RTP/SAVP",
						"RTP/SAVPF", "UDP/TLS/RTP/SAVP",
						"UDP/TLS/RTP/SAVPF");
		err |= guard(m);
		if (err) {
			mem_deref(m);
			return err;
		}
		list_append(&e2e.medial, &m->le, m);
		*mp = (struct menc_media *)m;
	}
	if (m->failed)
		return 0;

	/* rtcp-mux offered but not taken: RTCP gets its own socket now, and
	   its own guard */
	if (rtcpsock && rtcpsock != rtpsock && !m->compv[1].app_sock) {
		m->compv[1].app_sock = mem_ref(rtcpsock);
		err = guard(m);
		if (err)
			return err;
	}
	m->mux = rtpsock == rtcpsock || !rtcpsock;
	/* where the far end's media comes from, once its SDP is in */
	if (raddr_rtp)
		m->compv[0].raddr = *raddr_rtp;
	if (m->mux ? raddr_rtp != NULL : raddr_rtcp != NULL)
		m->compv[1].raddr = m->mux ? *raddr_rtp : *raddr_rtcp;
	setup = sdp_media_session_rattr(m->sdpm, m->sess->sdp, "setup");
	if (!setup || m->started || !sdp_media_has_media(m->sdpm))
		return 0;

	/* the far end's SDP is in: who it is and what it can do */
	call = media_call(m);
	str_ncpy(m->peer_uri, call ? call_peeruri(call) : "?",
		 sizeof(m->peer_uri));
	if (keys_contact(m->contact, sizeof(m->contact), m->peer_uri))
		m->contact[0] = '\0';   /* not sip: nothing to remember */
	m->peer = m->contact[0] ? m->contact : m->peer_uri;
	m->ours = e2e.tls_pq && has_rattr(m, ATTR_PQ);
	if (required(call) && (!e2e.tls_pq || !rng_ready())) {
		/* a backstop to session_alloc; refuse() waits for a timer */
		refuse(m, "random seed not saved yet");
		return 0;
	}

	/* the answer's setup, or the offer's: we are the DTLS client unless
	   the far end said it is */
	m->active = str_casecmp(setup, "active") != 0;
	if (e2e.attack == ATT_PASSIVE && !str_casecmp(setup, "actpass"))
		m->active = false;      /* the test: answer as the server */
	info("t48e2e: %s: DTLS %s%s\n", sdp_media_name(m->sdpm),
	     m->active ? "client" : "server",
	     m->ours ? ", ML-DSA identity" : "");
	err = comp_start(&m->compv[0], raddr_rtp);
	if (!err && !m->mux)
		err = comp_start(&m->compv[1], raddr_rtcp);
	if (!err) {
		m->started = true;
		early_replay(&m->compv[0]);
		if (m->mux)
			early_drop(&m->compv[1]);
		else
			early_replay(&m->compv[1]);
	}
	return err;
}


static struct menc menc_e2e = {
	.id          = "t48e2e",
	.sdp_proto   = "UDP/TLS/RTP/SAVPF",
	.wait_secure = true,
	.sessh       = session_alloc,
	.mediah      = media_alloc,
};


/* ---------- for t48ctrl ---------- */

bool t48e2e_call_state(const struct call *call, struct t48e2e_state *st)
{
	const struct e2e_media *m = call_media(call);

	memset(st, 0, sizeof(*st));
	if (!m || !m->estab)
		return false;
	st->level = !m->pq ? "classic" : m->verified ? "verified" : "e2e";
	st->sas = m->sas_shown && !m->sas_failed ? m->sas.code : NULL;
	st->sas_fail = m->sas_failed ? m->sas_why : NULL;
	st->key_changed = m->key == KEY_CHANGED;
	return true;
}


/* ---------- commands ---------- */

/* by call id; without one, the only call */
static struct e2e_media *find_media(const char *callid, struct re_printf *pf)
{
	struct e2e_media *found = NULL;
	unsigned n = 0;
	struct le *le;

	for (le = list_head(&e2e.medial); le; le = le->next) {
		struct e2e_media *m = le->data;

		if (!m->estab)
			continue;
		n++;
		if (!str_isset(callid) || !strcmp(m->callid, callid))
			found = found ? found : m;
	}
	if (!str_isset(callid) && n > 1) {
		re_hprintf(pf, "more than one call: give its call id");
		return NULL;
	}
	return found;
}


static int cmd_confirm(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	struct e2e_media *m = find_media(carg->prm, pf);
	int err;

	if (!m)
		return ENOENT;
	if (!m->pq || m->sas_failed || !sas_finished(&m->sas)) {
		re_hprintf(pf, "no code to confirm");
		return ENOENT;
	}
	if (m->peer_mldsa && m->contact[0]) {
		err = keys_remember(e2e.dir, m->contact, m->peer_fp);
		if (err) {
			warning("t48e2e: cannot save %s/peers: %m\n",
				e2e.dir, err);
			re_hprintf(pf, "cannot save: %m", err);
			return err;
		}
		m->key = KEY_SAME;
	}
	else {
		info("t48e2e: %s: confirmed for this call only: %s\n",
		     m->peer, m->contact[0] ? "not an ML-DSA identity" :
		     "not a SIP address");
	}
	if (!m->verified)
		set_verified(m, "confirmed");
	return 0;
}


static const char *level(const struct e2e_media *m)
{
	if (!m->estab)
		return "none";
	if (!m->pq)
		return "classic";
	return m->verified ? "verified" : "e2e";
}


static int cmd_status(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	struct e2e_media *m;
	static const char *keys[] = { "none", "new", "same", "changed",
				      "classic" };

	if (!str_isset(carg->prm) && list_count(&e2e.medial) == 0) {
		re_hprintf(pf, "level=none");
		return 0;
	}
	m = find_media(carg->prm, pf);
	if (!m) {
		if (str_isset(carg->prm))
			re_hprintf(pf, "level=none");
		return str_isset(carg->prm) ? 0 : EINVAL;
	}
	return re_hprintf(pf, "level=%s proto=%s group=%s key=%s sas=%s"
			  " contact=%s peer=%w", level(m), m->proto, m->group,
			  keys[m->key], m->sas_failed ? "failed" :
			  sas_done(&m->sas) ? m->sas.code : "-",
			  m->contact[0] ? m->contact : "-",
			  m->peer_fp, sizeof(m->peer_fp));
}


/* the people remembered, newest first, for the screens: total=N; then
 * contact, the first 16 hex digits of the fingerprint, and when it was
 * remembered (or -). A page at a time: one answer must stay small enough
 * for t48ctrl's socket (see client_send), so 100 at most. */
static int cmd_keys(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	struct keys_peer *list;
	int i, n, total, offset = 0, limit = 100;

	if (str_isset(carg->prm))
		sscanf(carg->prm, "%d %d", &offset, &limit);
	if (offset < 0)
		offset = 0;
	if (limit < 1)
		limit = 1;
	if (limit > 100)
		limit = 100;
	list = malloc(sizeof(*list) * KEYS_MAX_PEERS);
	if (!list)
		return ENOMEM;
	total = keys_list(e2e.dir, list, KEYS_MAX_PEERS);
	if (total < 0) {
		re_hprintf(pf, "cannot read %s/peers: %m", e2e.dir, -total);
		free(list);
		return -total;
	}
	re_hprintf(pf, "total=%d;", total);
	for (i = offset; i < offset + limit && i < total; i++) {
		static const char hx[] = "0123456789abcdef";
		const struct keys_peer *p = &list[total - 1 - i];
		char fp[17];
		int j;

		for (j = 0; j < 8; j++) {
			fp[2 * j] = hx[p->fp[j] >> 4];
			fp[2 * j + 1] = hx[p->fp[j] & 15];
		}
		fp[16] = '\0';
		if (p->when > 0)
			re_hprintf(pf, "%s %s %lld;", p->contact, fp, p->when);
		else
			re_hprintf(pf, "%s %s -;", p->contact, fp);
	}
	free(list);
	return 0;
}


/* this phone's identity fingerprint, or that there is none */
static int cmd_identity(struct re_printf *pf, void *arg)
{
	EVP_PKEY *k = NULL;
	X509 *x = NULL;
	uint8_t fp[32];
	int err;

	(void)arg;
	if (e2e.broken) {
		re_hprintf(pf, "broken");
		return 0;
	}
	if (e2e.tls_pq) {
		re_hprintf(pf, "made %w", e2e.fp_pq, sizeof(e2e.fp_pq));
		return 0;
	}
	err = keys_identity_load(e2e.dir, &k, &x);
	if (err == ENOENT) {
		re_hprintf(pf, "none");
		return 0;
	}
	if (err || keys_fingerprint(x, fp)) {
		re_hprintf(pf, "broken");
		EVP_PKEY_free(k);
		X509_free(x);
		return 0;
	}
	re_hprintf(pf, "made %w", fp, sizeof(fp));
	EVP_PKEY_free(k);
	X509_free(x);
	return 0;
}


/* forget one person, or everyone: the next call to them is a first call */
static int cmd_forget(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	char contact[256];
	int err;

	if (!str_isset(carg->prm)) {
		re_hprintf(pf, "usage: e2e_forget <aor>|all");
		return EINVAL;
	}
	if (!strcmp(carg->prm, "all"))
		err = keys_forget_all(e2e.dir);
	else {
		if (keys_contact(contact, sizeof(contact), carg->prm))
			str_ncpy(contact, carg->prm, sizeof(contact));
		err = keys_forget(e2e.dir, contact);
	}
	if (err == ENOENT) {
		re_hprintf(pf, "no such key");
		return ENOENT;
	}
	if (err) {
		re_hprintf(pf, "cannot save %s/peers: %m", e2e.dir, err);
		return err;
	}
	return 0;
}


static const struct cmd cmdv[] = {
	{"e2e_confirm", 0, CMD_PRM, "Confirm the code of a call [call-id]",
	 cmd_confirm},
	{"e2e_status", 0, CMD_PRM, "End-to-end state of a call [call-id]",
	 cmd_status},
	{"e2e_keys", 0, 0, "The remembered keys, for the screens", cmd_keys},
	{"e2e_identity", 0, 0, "This phone's identity fingerprint", cmd_identity},
	{"e2e_forget", 0, CMD_PRM, "Forget a person's key, or all: <aor>|all",
	 cmd_forget},
};


/* ---------- the module ---------- */

static int module_init(void)
{
	EVP_PKEY *kec = NULL;
	X509 *xec = NULL;
	char attack[32] = "";
	int err;

	str_ncpy(e2e.dir, "/data/config/e2e", sizeof(e2e.dir));
	(void)conf_get_str(conf_cur(), "t48e2e_dir", e2e.dir,
			   sizeof(e2e.dir));
	e2e.verify_s = VERIFY_SECONDS;
	e2e.sas_s = SAS_SECONDS;
#ifdef T48E2E_TEST
	/* sip/test/e2e-test.sh only: built into the PC's baresip, never the
	   phone's (sip/build.sh), and t48-sip strips them from an owner's
	   config */
	(void)conf_get_u32(conf_cur(), "t48e2e_verify_seconds",
			   &e2e.verify_s);
	(void)conf_get_u32(conf_cur(), "t48e2e_sas_seconds", &e2e.sas_s);
	(void)conf_get_str(conf_cur(), "t48e2e_test_attack", attack,
			   sizeof(attack));
	e2e.attack = !strcmp(attack, "withhold") ? ATT_WITHHOLD :
		!strcmp(attack, "recommit") ? ATT_RECOMMIT :
		!strcmp(attack, "rtcpcert") ? ATT_RTCPCERT :
		!strcmp(attack, "rehandshake") ? ATT_REHANDSHAKE :
		!strcmp(attack, "showec") ? ATT_SHOWEC :
		!strcmp(attack, "noseed") ? ATT_NOSEED :
		!strcmp(attack, "passive") ? ATT_PASSIVE : ATT_NONE;
	if (e2e.attack)
		warning("t48e2e: test: misbehaving as '%s'\n", attack);
#else
	(void)attack;
#endif
	list_init(&e2e.medial);
	list_init(&e2e.deadlines);

	/* the menc is registered whatever happens below, so an account that
	   names it never falls back to plain RTP */
	menc_register(baresip_mencl(), &menc_e2e);
	err  = cmd_register(baresip_commands(), cmdv, RE_ARRAY_SIZE(cmdv));
	err |= bevent_register(event_handler, NULL);
	if (err)
		return err;

	err = keys_classic(&kec, &xec);
	if (!err) {
		e2e.kec = kec;
		e2e.xec = xec;
		keys_fingerprint(xec, e2e.fp_ec);
		err = tls_new(&e2e.tls_ec, kec, xec);
	}
	if (err) {
		warning("t48e2e: no DTLS context (%m); DTLS-SRTP calls"
			" refused\n", err);
		return 0;
	}
	err = identity_load();
	if (err == EAGAIN)
		info("t48e2e: identity key waits for a saved random seed\n");
	if (!err && e2e.attack == ATT_RTCPCERT) {
		/* a second identity, named in the SDP too, shown on RTCP */
		EVP_PKEY *k = NULL;
		X509 *x = NULL;

		if (!keys_ephemeral_mldsa(&k, &x)) {
			keys_fingerprint(x, e2e.fp_pq2);
			(void)tls_new(&e2e.tls_pq2, k, x);
		}
		EVP_PKEY_free(k);
		X509_free(x);
	}
	return 0;
}


static int module_close(void)
{
	bevent_unregister(event_handler);
	list_flush(&e2e.deadlines);
	menc_unregister(&menc_e2e);
	cmd_unregister(baresip_commands(), cmdv);
	e2e.tls_ec = mem_deref(e2e.tls_ec);
	e2e.tls_pq = mem_deref(e2e.tls_pq);
	e2e.tls_pq2 = mem_deref(e2e.tls_pq2);
	EVP_PKEY_free(e2e.kec);
	X509_free(e2e.xec);
	e2e.kec = NULL;
	e2e.xec = NULL;
	return 0;
}


const struct mod_export DECL_EXPORTS(t48e2e) = {
	"t48e2e",
	"menc",
	module_init,
	module_close
};
