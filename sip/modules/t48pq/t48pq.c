/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48pq: quantum-safe calls (docs/sip.md#quantum-safe). Covers the phone's
 * own leg, to its server: a call counts when its SIP goes over a TLS 1.3
 * connection that is quantum-safe (t48pq.h: a post-quantum key exchange, an
 * ML-KEM hybrid, and a server that proved who it is with ML-DSA alone, up
 * its whole chain) and its audio is SDES-SRTP, whose keys travel inside
 * that connection.
 *
 * Every TLS connection's key exchange and server authentication are logged
 * once its handshake is done (sip/patches/re-0003), on one line:
 *   t48pq: TLS to sip.example.com (192.0.2.1:5061): X25519MLKEM768,
 *          server ML-DSA-65, quantum-safe
 * and when not, what is classical. An account that is quantum-safe only
 * (t48-sip writes ;extra=t48pq for quantum_safe_only=on, gives it SRTP
 * srtp-pq, which sends no audio until SRTP is up, and routes everything
 * through its server over TLS) is held to that:
 *
 *  - Every message it sends is asked about just before it goes, on any
 *    transport, over a new connection or one already open (whoever opened
 *    it, for whatever name). The account is found by the message's Call-ID
 *    (baresip's call id) when it belongs to a call, else by its From. A
 *    request that would not go over a quantum-safe TLS connection (a
 *    post-quantum key exchange, a server chain all ML-DSA) is refused and
 *    nothing of it is sent; so is a response that carries our SRTP keys
 *    (a=crypto). BYE, ACK and CANCEL with no keys always go: a
 *    call can always be hung up. So the account does not register with a
 *    classic server, and no INVITE, re-INVITE, UPDATE or answer sends its
 *    keys over a classic connection. The phone offers its usual groups,
 *    the post-quantum one first: a classic server still completes the
 *    handshake and the refusal can say why. TLS 1.3 signs the server's
 *    choice into the handshake, so nobody on the path can push it down.
 *  - A call out whose INVITE would not go to its server over TLS (no TLS
 *    outbound route) is refused before the INVITE is made.
 *  - A call in is refused with 488 before it rings unless it came over a
 *    quantum-safe connection, the account's audio is SDES-SRTP, and the
 *    offer's audio carries an SDES key the phone can use: a suite baresip's
 *    srtp takes and a key of that suite's length.
 *  - The far end's SDP (early media, an answer, a new offer in the call)
 *    with no such key ends the call before any media starts.
 *  - An established call whose audio is not SRTP a second after it was
 *    answered, or that was not set up over a quantum-safe connection, is
 *    hung up (a backstop: the checks above should leave none).
 *  - In-call requests follow the server's Record-Route. With none, libre
 *    sends them straight to the far end's Contact, on the call's transport:
 *    each is refused (above) unless that path is TLS with a post-quantum
 *    key exchange, or fails to connect. BYE goes straight too, allowed: it
 *    carries no keys. Such a call cannot be held or transferred, and a
 *    session timer's refresh (t48timer) fails and ends it: the shell is
 *    told, and says so.
 *
 * End to end (quantum_safe_only e2e or verified, ;extra=t48pq,e2e[-verified],
 * docs/e2e.md): all of the above for the SIP, and the audio is t48e2e's
 * DTLS-SRTP, which holds the call to DTLS 1.3 with ML-KEM itself; so no
 * a=crypto is asked for. Plain quantum-safe only (on) with DTLS-SRTP is not
 * started by t48-sip.
 *
 * Each refusal is logged and given to the shell as a MODULE event:
 *   t48pq,refused,<why>         a message of the account, outside a call,
 *                               refused: the connection's group, how its
 *                               server proved who it is ("server RSA-2048
 *                               under ECDSA P-256"), or its transport
 *   t48pq,call_refused,<why>    a call refused (a call event, with its id);
 *                               for a call in that never rang, an account
 *                               event, then a comma and the caller
 *   t48pq,limited,<why>         an established call that cannot be held or
 *                               transferred, or one of whose requests was
 *                               refused (a call event)
 */
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <re.h>
#include <baresip.h>
#include "t48pq.h"

#ifndef EKEYREJECTED
#define EKEYREJECTED EPROTO
#endif

enum {
	RECHECK_MS = 1000,
	RECHECK_E2E_MS = 15000,     /* DTLS 1.3 on the phone, and a lost packet */
};

/* a call to hang up, or to look at again, once the event that found it is
 * over: hanging up inside an event would free the call under its emitter */
struct later {
	struct le le;
	struct tmr tmr;
	char *id;              /* the call's id: a remote Call-ID, any length */
	char *why;             /* NULL: look at its audio again */
};

static struct list laters;


static bool pq_only(const struct ua *ua)
{
	const char *x = ua ? account_extra(ua_account(ua)) : NULL;

	return x && strstr(x, "t48pq") != NULL;
}


/* SDES-SRTP: the keys go in the SDP, so inside the TLS connection */
static bool sdes(const struct ua *ua)
{
	const char *m = account_mediaenc(ua_account(ua));

	return m && (!strcmp(m, "srtp") || !strcmp(m, "srtp-mand") ||
		     !strcmp(m, "srtp-pq"));
}


/* quantum-safe only, end to end (quantum_safe_only e2e or verified,
 * docs/e2e.md): the audio is t48e2e's DTLS-SRTP, which holds the call to
 * DTLS 1.3 with ML-KEM and keeps the audio back until it is keyed */
static bool e2e_mode(const struct ua *ua)
{
	const char *x = ua ? account_extra(ua_account(ua)) : NULL;
	const char *m = ua ? account_mediaenc(ua_account(ua)) : NULL;

	/* the module itself must be there: an account names its mediaenc
	   whether or not it loaded, and without it calls go out plain */
	return x && m && !strcmp(m, "t48e2e") &&
		menc_find(baresip_mencl(), "t48e2e") &&
		(strstr(x, ",e2e,") || strstr(x, ",e2e-verified") ||
		 (strlen(x) >= 4 && !strcmp(x + strlen(x) - 4, ",e2e")));
}


static bool media_ok(const struct ua *ua)
{
	return sdes(ua) || e2e_mode(ua);
}


static const char *media_why(const struct ua *ua)
{
	const char *m = account_mediaenc(ua_account(ua));

	return m && !strcmp(m, "t48e2e") ? "DTLS-SRTP" : "no SRTP";
}


/* an a=crypto value, "<tag> <suite> inline:<key>[|...]": 1 a suite
 * baresip's srtp takes (in any case, as it does) with a key of that suite's
 * length; 0 such a suite with any other key; -1 a line srtp passes over.
 * srtp settles on the first line of a suite it takes, and starts nothing if
 * that line's key is the wrong length: so that line decides */
static int crypto_ok(const struct pl *val)
{
	static const struct { const char *name; size_t len; } suites[] = {
		{"AES_CM_128_HMAC_SHA1_80", 30}, {"AES_CM_128_HMAC_SHA1_32", 30},
		{"AEAD_AES_128_GCM", 28}, {"AEAD_AES_256_GCM", 44},
	};
	struct pl suite, key;
	uint8_t buf[64];
	size_t n = sizeof(buf), i;

	/* fields one space apart, as srtp's own parser wants them */
	if (re_regex(val->p, val->l, "[0-9]+ [^ ]+ inline:[^| \r\n]+", NULL,
		     &suite, &key))
		return -1;
	for (i = 0; i < RE_ARRAY_SIZE(suites); i++) {
		if (pl_strcasecmp(&suite, suites[i].name))
			continue;
		/* a key that is not base64: srtp passes over the line */
		if (base64_decode(key.p, key.l, buf, &n))
			return -1;
		return n == suites[i].len;
	}
	return -1;
}


/* the first a=crypto line srtp would take: stops there, and says if good */
static bool crypto_apply(const char *name, const char *value, void *arg)
{
	struct pl pl;
	int *ok = arg, r;
	(void)name;

	pl_set_str(&pl, value);
	r = crypto_ok(&pl);
	if (r < 0)
		return false;
	*ok = r;
	return true;
}


/* the start of the line after p, or end */
static const char *next_line(const char *p, const char *end)
{
	const char *nl = memchr(p, '\n', end - p);

	return nl ? nl + 1 : end;
}


/* a header's value in a message we built or got, by its long or short name */
static bool hdr_value(const struct mbuf *mb, const char *name,
		      const char *compact, struct pl *val)
{
	const char *p = (const char *)mbuf_buf(mb);
	const char *end = p + mbuf_get_left(mb);

	for (p = next_line(p, end); p < end; p = next_line(p, end)) {
		const char *eol = next_line(p, end), *c;
		size_t n;

		if (*p == '\r' || *p == '\n')
			return false;           /* the body */
		c = memchr(p, ':', eol - p);
		if (!c)
			continue;
		n = c - p;
		while (n && (p[n - 1] == ' ' || p[n - 1] == '\t'))
			n--;
		if (!((n == strlen(name) && !strncasecmp(p, name, n)) ||
		      (n == strlen(compact) && !strncasecmp(p, compact, n))))
			continue;
		for (c++; c < eol && (*c == ' ' || *c == '\t'); c++)
			;
		val->p = c;
		val->l = eol - c;
		while (val->l && (val->p[val->l - 1] == '\r' ||
				  val->p[val->l - 1] == '\n'))
			val->l--;
		return true;
	}
	return false;
}


/* the account a message we send is from, and its call: by Call-ID first
 * (in a call we answered, our From is whatever the caller put in To) */
static struct ua *ua_of_msg(const struct mbuf *mb, struct call **callp)
{
	struct pl val;
	struct sip_addr addr;
	struct le *le;

	*callp = NULL;
	if (hdr_value(mb, "Call-ID", "i", &val)) {
		/* any length: the far end chooses it */
		for (le = list_head(uag_list()); le; le = le->next) {
			*callp = call_find_id_pl(ua_calls(le->data), &val);
			if (*callp)
				return le->data;
		}
	}
	if (!hdr_value(mb, "From", "f", &val) || sip_addr_decode(&addr, &val))
		return NULL;
	for (le = list_head(uag_list()); le; le = le->next) {
		const struct uri *u = account_luri(ua_account(le->data));

		if (u && !pl_cmp(&u->user, &addr.uri.user) &&
		    !pl_casecmp(&u->host, &addr.uri.host))
			return le->data;
	}
	return NULL;
}


static void later_destructor(void *arg)
{
	struct later *l = arg;

	tmr_cancel(&l->tmr);
	list_unlink(&l->le);
	mem_deref(l->id);
	mem_deref(l->why);
}


static void refuse_call(struct call *call, const char *why);


static void later_handler(void *arg)
{
	struct later *l = arg;
	struct call *call = uag_call_find(l->id);

	if (call && !l->why) {
		/* the audio, a second after the answer */
		if (!stream_is_secure(audio_strm(call_audio(call))))
			refuse_call(call, "no SRTP");
	}
	else if (call)
		ua_hangupf(call_get_ua(call), call, 488, "Not Acceptable Here",
			   NULL);
	mem_deref(l);
}


static void later_add(struct call *call, const char *why, uint32_t ms)
{
	struct later *l = mem_zalloc(sizeof(*l), later_destructor);

	if (!l || str_dup(&l->id, call_id(call)) ||
	    (why && str_dup(&l->why, why))) {
		warning("t48pq: out of memory: call %s not looked at\n",
			call_id(call));
		mem_deref(l);
		return;
	}
	list_append(&laters, &l->le, l);
	tmr_start(&l->tmr, ms, later_handler, l);
}


/* the call is already being hung up */
static bool refusing(const struct call *call)
{
	struct le *le;

	for (le = list_head(&laters); le; le = le->next) {
		const struct later *l = le->data;

		if (l->why && !str_cmp(l->id, call_id(call)))
			return true;
	}
	return false;
}


static void refuse_call(struct call *call, const char *why)
{
	if (refusing(call))
		return;         /* a 2xx sent again, say */
	warning("t48pq: %s: call %s refused: %s, not quantum-safe\n",
		account_aor(ua_account(call_get_ua(call))), call_peeruri(call),
		why);
	module_event("t48pq", "call_refused", call_get_ua(call), call, "%s",
		     why);
	later_add(call, why, 0);
}


/* the key exchange and server authentication of each TLS connection, for
 * the log, and what is classical when it is not quantum-safe */
static int tls_handler(const struct sa *paddr, const char *host,
		       const char *group, const char *auth, bool auth_pq,
		       void *arg)
{
	bool kx = t48pq_group_safe(group), au = auth_pq;
	/* no certificate at all says so itself */
	const char *what = !kx && !au && auth ?
		": classical key exchange and server authentication" :
		!kx ? ": classical key exchange" :
		!au && auth ? ": classical server authentication" : "";
	(void)arg;

	if (host)
		info("t48pq: TLS to %s (%J): %s, %s%s, %squantum-safe%s\n",
		     host, paddr, group ? group : "no key exchange",
		     auth ? "server " : "", auth ? auth : "no server certificate",
		     kx && au ? "" : "not ", what);
	else
		info("t48pq: TLS from %J: %s, not authenticated, not"
		     " quantum-safe\n", paddr,
		     group ? group : "no key exchange");
	return 0;
}


/* every message, just before it goes */
static int send_handler(enum sip_transp tp, const struct sa *dst,
			const char *host, const char *group, const char *auth,
			bool auth_pq, const struct mbuf *mb, void *arg)
{
	const char *p = (const char *)mbuf_buf(mb);
	size_t n = mbuf_get_left(mb);
	bool resp = n > 8 && !memcmp(p, "SIP/2.0 ", 8);
	bool keys = re_regex(p, n, "\na=crypto:") == 0;
	struct call *call;
	struct ua *ua = ua_of_msg(mb, &call);
	const char *why;
	char buf[300];
	struct pl met = PL("?");
	bool tls = tp == SIP_TRANSP_TLS;
	(void)arg;

	why = tls ? t48pq_why(group, auth, buf, sizeof(buf)) :
		sip_transp_name(tp);
	if (ua && !pq_only(ua)) {
		/* a call that showed quantum-safe sends its keys over a path
		 * that is not: it no longer is (mode off: it still goes) */
		if (call && keys &&
		    t48pq_safe(call_tls_group(call), call_tls_auth_pq(call)) &&
		    !(tls && t48pq_safe(group, auth_pq))) {
			warning("t48pq: %s: call %s is no longer quantum-safe:"
				" keys over %s\n", account_aor(ua_account(ua)),
				call_peeruri(call), why);
			call_set_tls_group(call, tls ? group : NULL,
					   tls ? auth : NULL, tls && auth_pq);
			module_event("t48pq", "unsafe", ua, call, "%s", why);
		}
		return 0;
	}
	if (!pq_only(ua) || (resp && !keys))
		return 0;
	(void)re_regex(p, n, "[^ \r\n]+", &met);
	if (resp)
		(void)re_regex(p, n, "SIP/2.0 [0-9]+", &met);
	/* no keys, and a call must always be able to end */
	if (!keys && (!pl_strcmp(&met, "BYE") || !pl_strcmp(&met, "ACK") ||
		      !pl_strcmp(&met, "CANCEL")))
		return 0;
	if (tls && t48pq_safe(group, auth_pq))
		return 0;
	warning("t48pq: %s: %s%r to %s (%J) refused: %s, not quantum-safe\n",
		account_aor(ua_account(ua)), resp ? "response " : "", &met,
		host ? host : "?", dst, why);
	if (!call)
		module_event("t48pq", "refused", ua, NULL, "%s", why);
	else if (resp || call_state(call) != CALL_STATE_ESTABLISHED)
		refuse_call(call, why);    /* our keys were asked for there */
	else
		module_event("t48pq", "limited", ua, call, "%s", why);
	return EKEYREJECTED;
}


/* the offer's audio carries an SDES key that baresip's srtp takes */
static bool offer_has_key(const struct sip_msg *msg)
{
	const char *p, *end;
	bool audio = false;

	if (!msg->mb || !mbuf_get_left(msg->mb))
		return true;    /* no offer: the answer in the ACK is checked */
	p = (const char *)mbuf_buf(msg->mb);
	end = p + mbuf_get_left(msg->mb);
	for (; p < end; p = next_line(p, end)) {
		struct pl val;

		if (end - p > 2 && !memcmp(p, "m=", 2)) {
			if (audio)
				break;          /* past the audio section */
			audio = end - p > 8 && !memcmp(p, "m=audio ", 8);
			continue;
		}
		if (!audio || end - p < 9 || memcmp(p, "a=crypto:", 9))
			continue;
		val.p = p + 9;
		val.l = next_line(p, end) - val.p;
		switch (crypto_ok(&val)) {
		case 1:  return true;
		case 0:  return false;   /* the line srtp would take: bad */
		default: break;
		}
	}
	return false;
}


/* set up over no Record-Route, to a far end not over TLS: its in-call
 * requests go straight to the far end, and are refused or fail */
static bool limited(const struct call *call)
{
	const struct sip_msg *msg = call_setup_msg(call);
	const struct sip_hdr *c;

	if (!msg || sip_msg_hdr(msg, SIP_HDR_RECORD_ROUTE))
		return false;
	c = sip_msg_hdr(msg, SIP_HDR_CONTACT);
	return !c || !pl_strstr(&c->val, "transport=tls");
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	(void)arg;

	if (ev == BEVENT_SIPSESS_CONN) {
		/* before the call exists, so before menu.so takes it */
		const struct sip_msg *msg = bevent_get_msg(event);
		struct ua *ua = uag_find_msg(msg);
		const char *group = sip_msg_tls_group(msg), *why = NULL;
		const char *auth = sip_msg_tls_auth(msg);
		char buf[300];

		if (!pq_only(ua))
			return;
		if (!group)
			why = "no TLS";
		else if (!t48pq_safe(group, sip_msg_tls_auth_pq(msg)))
			why = t48pq_why(group, auth, buf, sizeof(buf));
		else if (!media_ok(ua))
			why = media_why(ua);
		else if (!e2e_mode(ua) && !offer_has_key(msg))
			why = "no usable SRTP key";
		if (!why)
			return;
		(void)sip_treply(NULL, uag_sip(), msg, 488,
				 "Not Acceptable Here");
		warning("t48pq: %s: incoming call from %r refused: %s,"
			" not quantum-safe\n", account_aor(ua_account(ua)),
			&msg->from.auri, why);
		module_event("t48pq", "call_refused", ua, NULL, "%s,%r", why,
			     &msg->from.auri);
		bevent_stop(event);
		return;
	}

	if (ev == BEVENT_CALL_LOCAL_SDP) {
		/* an offer only goes out through the server over TLS, where
		 * every request is asked about (above) */
		struct call *call = bevent_get_call(event);
		struct ua *ua = call_get_ua(call);
		const char *ob, *t = bevent_get_text(event);

		if (!call || !pq_only(ua) || !t || strcmp(t, "offer"))
			return;
		ob = account_outbound(ua_account(ua), 0);
		if (ob && strstr(ob, "transport=tls"))
			return;
		warning("t48pq: %s: call %s refused: no TLS route to the"
			" server\n", account_aor(ua_account(ua)),
			call_peeruri(call));
		module_event("t48pq", "call_refused", ua, call, "no TLS route");
		bevent_set_error(event, EPERM);
		return;
	}

	if (ev == BEVENT_CALL_REMOTE_SDP) {
		/* early media, an answer, or an offer in the call: before any
		 * stream starts on it */
		struct call *call = bevent_get_call(event);
		struct ua *ua = call_get_ua(call);
		const struct sdp_media *m;
		int ok;

		if (!call || !pq_only(ua) || e2e_mode(ua))
			return;         /* end to end: t48e2e's to check */
		m = stream_sdpmedia(audio_strm(call_audio(call)));
		ok = 0;
		if (!m || (sdp_media_rattr_apply(m, "crypto", crypto_apply,
						 &ok) && ok))
			return;
		refuse_call(call, "no usable SRTP key");
		bevent_set_error(event, EPROTO);
		return;
	}

	if (ev == BEVENT_CALL_ESTABLISHED) {
		struct call *call = bevent_get_call(event);
		struct ua *ua = call_get_ua(call);
		const char *group, *auth;
		char buf[300];

		if (!call || !pq_only(ua))
			return;
		/* the INVITE that came in, or the 2xx to ours, as it was */
		group = call_tls_group(call);
		auth = call_tls_auth(call);
		if (!group)
			refuse_call(call, "no TLS");
		else if (!t48pq_safe(group, call_tls_auth_pq(call)))
			refuse_call(call, t48pq_why(group, auth, buf,
						    sizeof(buf)));
		else if (!media_ok(ua))
			refuse_call(call, media_why(ua));
		else {
			/* end to end: DTLS takes longer than a second on the
			   phone when a packet is lost; looked at all the same */
			if (!stream_is_secure(audio_strm(call_audio(call))))
				later_add(call, NULL, e2e_mode(ua) ?
					  RECHECK_E2E_MS : RECHECK_MS);
			if (limited(call)) {
				warning("t48pq: %s: call %s: the server did"
					" not Record-Route; no hold or"
					" transfer\n",
					account_aor(ua_account(ua)),
					call_peeruri(call));
				module_event("t48pq", "limited", ua, call,
					     "no Record-Route");
			}
		}
	}
}


static int module_init(void)
{
	int err = bevent_register(event_handler, NULL);

	if (err)
		return err;
	sip_set_tls_handler(uag_sip(), tls_handler, NULL);
	sip_set_send_handler(uag_sip(), send_handler, NULL);
	return 0;
}


static int module_close(void)
{
	sip_set_tls_handler(uag_sip(), NULL, NULL);
	sip_set_send_handler(uag_sip(), NULL, NULL);
	bevent_unregister(event_handler);
	list_flush(&laters);
	return 0;
}


const struct mod_export DECL_EXPORTS(t48pq) = {
	"t48pq",
	"application",
	module_init,
	module_close
};
