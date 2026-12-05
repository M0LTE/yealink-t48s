/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48pq: quantum-safe calls (docs/sip.md#quantum-safe). Covers the phone's
 * own leg, to its server: a call counts when its SIP goes over a TLS 1.3
 * connection whose key exchange is post-quantum (an ML-KEM hybrid, t48pq.h)
 * and its audio is SDES-SRTP, whose keys travel inside that connection.
 *
 * Every TLS connection's key exchange is logged once its handshake is done
 * (sip/patches/re-0003). An account that is quantum-safe only (t48-sip
 * writes ;extra=t48pq for quantum_safe_only=on, makes its SRTP Compulsory,
 * and routes everything through its server over TLS) is held to that:
 *
 *  - Every request it sends is asked about just before it goes, on any
 *    transport, over a new connection or one already open (whoever opened
 *    it, for whatever name): the account is found by the request's From.
 *    One that would not go over TLS with a post-quantum key exchange is
 *    refused and nothing of it is sent. So the account does not register
 *    with a classic server, and no INVITE, re-INVITE or REFER'd call sends
 *    its keys over a classic connection. The phone offers its usual groups,
 *    the post-quantum one first: a classic server still completes the
 *    handshake and the refusal can say why. TLS 1.3 signs the server's
 *    choice into the handshake, so nobody on the path can push it down.
 *  - A call out whose INVITE would not go to its server over TLS (no TLS
 *    outbound route) is refused before the INVITE is made.
 *  - A call in is refused with 488 before it rings unless it came over a
 *    quantum-safe connection, the account's audio is SDES-SRTP, and the
 *    offer's audio carries an SDES key the phone can use (a=crypto).
 *  - An established call whose audio is not SRTP a second after it was
 *    answered, or that was not set up over a quantum-safe connection, is
 *    hung up (a backstop: the checks above should leave none).
 *
 * DTLS-SRTP is DTLS 1.2 with a classic key exchange: t48-sip does not start
 * a quantum-safe only account with it. End to end is a later step.
 *
 * Each refusal is logged and given to the shell as a MODULE event:
 *   t48pq,refused,<why>         a request of the account refused: the
 *                               connection's group, or its transport
 *   t48pq,call_refused,<why>    a call refused (a call event, with its id);
 *                               for a call in that never rang, an account
 *                               event, then a comma and the caller
 */
#include <errno.h>
#include <string.h>
#include <re.h>
#include <baresip.h>
#include "t48pq.h"

#ifndef EKEYREJECTED
#define EKEYREJECTED EPROTO
#endif

enum { RECHECK_MS = 1000 };

/* a call to hang up, or to look at again, once the event that found it is
 * over: hanging up inside an event would free the call under its emitter */
struct later {
	struct le le;
	struct tmr tmr;
	char id[160];
	char why[40];          /* "": look at its audio again */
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

	return m && (!strcmp(m, "srtp") || !strcmp(m, "srtp-mand"));
}


static const char *media_why(const struct ua *ua)
{
	const char *m = account_mediaenc(ua_account(ua));

	return m && !strcmp(m, "dtls_srtp") ? "DTLS-SRTP" : "no SRTP";
}


/* the account a request we send is from: its From */
static struct ua *ua_of_request(const struct mbuf *mb)
{
	struct pl val;
	struct sip_addr addr;
	struct le *le;

	if (re_regex((const char *)mbuf_buf(mb), mbuf_get_left(mb),
		     "\r\nFrom:[ \t]*[^\r\n]+", NULL, &val) ||
	    sip_addr_decode(&addr, &val))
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
}


static void refuse_call(struct call *call, const char *why);


static void later_handler(void *arg)
{
	struct later *l = arg;
	struct call *call = uag_call_find(l->id);

	if (call && !l->why[0]) {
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

	if (!l) {
		warning("t48pq: out of memory: call %s not looked at\n",
			call_id(call));
		return;
	}
	str_ncpy(l->id, call_id(call), sizeof(l->id));
	str_ncpy(l->why, why ? why : "", sizeof(l->why));
	list_append(&laters, &l->le, l);
	tmr_start(&l->tmr, ms, later_handler, l);
}


static void refuse_call(struct call *call, const char *why)
{
	warning("t48pq: %s: call %s refused: %s, not quantum-safe\n",
		account_aor(ua_account(call_get_ua(call))), call_peeruri(call),
		why);
	module_event("t48pq", "call_refused", call_get_ua(call), call, "%s",
		     why);
	later_add(call, why, 0);
}


/* the key exchange of each TLS connection, for the log */
static int tls_handler(const struct sa *paddr, const char *host,
		       const char *group, void *arg)
{
	bool safe = t48pq_group_safe(group);
	(void)arg;

	if (host)
		info("t48pq: TLS to %s (%J): %s, %squantum-safe\n", host,
		     paddr, group ? group : "no key exchange",
		     safe ? "" : "not ");
	else
		info("t48pq: TLS from %J: %s, %squantum-safe\n", paddr,
		     group ? group : "no key exchange", safe ? "" : "not ");
	return 0;
}


/* every request, just before it goes */
static int send_handler(enum sip_transp tp, const struct sa *dst,
			const char *host, const char *group,
			const struct mbuf *mb, void *arg)
{
	struct ua *ua = ua_of_request(mb);
	const char *why;
	struct pl met = PL("?");
	(void)arg;

	if (!pq_only(ua))
		return 0;
	if (tp == SIP_TRANSP_TLS && t48pq_group_safe(group))
		return 0;
	why = tp != SIP_TRANSP_TLS ? sip_transp_name(tp) :
		group ? group : "no key exchange";
	(void)re_regex((const char *)mbuf_buf(mb), mbuf_get_left(mb),
		       "[A-Z]+", &met);
	warning("t48pq: %s: %r to %s (%J) refused: %s, not quantum-safe\n",
		account_aor(ua_account(ua)), &met, host ? host : "?", dst,
		why);
	module_event("t48pq", "refused", ua, NULL, "%s", why);
	return EKEYREJECTED;
}


/* the start of the line after p, or end */
static const char *next_line(const char *p, const char *end)
{
	const char *nl = memchr(p, '\n', end - p);

	return nl ? nl + 1 : end;
}


/* the offer's audio carries an SDES key that baresip's srtp takes */
static bool offer_has_key(const struct sip_msg *msg)
{
	static const char *const suites[] = {
		"AES_CM_128_HMAC_SHA1_80", "AES_CM_128_HMAC_SHA1_32",
		"AEAD_AES_128_GCM", "AEAD_AES_256_GCM",
	};
	const char *p, *end;
	bool audio = false;
	size_t i;

	if (!msg->mb || !mbuf_get_left(msg->mb))
		return true;    /* no offer: the answer in the ACK is checked */
	p = (const char *)mbuf_buf(msg->mb);
	end = p + mbuf_get_left(msg->mb);
	for (; p < end; p = next_line(p, end)) {
		const char *s;

		if (end - p > 2 && !memcmp(p, "m=", 2)) {
			if (audio)
				break;          /* past the audio section */
			audio = end - p > 8 && !memcmp(p, "m=audio ", 8);
			continue;
		}
		if (!audio || end - p < 9 || memcmp(p, "a=crypto:", 9))
			continue;
		/* a=crypto:<tag> <suite> inline:<key> */
		s = memchr(p, ' ', next_line(p, end) - p);
		for (i = 0; s && i < RE_ARRAY_SIZE(suites); i++) {
			size_t n = strlen(suites[i]);

			if (end - s > (long)n + 9 &&
			    !memcmp(s + 1, suites[i], n) && s[1 + n] == ' ' &&
			    !memcmp(s + 2 + n, "inline:", 7) &&
			    s[9 + n] != '\r' && s[9 + n] != '\n')
				return true;
		}
	}
	return false;
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	(void)arg;

	if (ev == BEVENT_SIPSESS_CONN) {
		/* before the call exists, so before menu.so takes it */
		const struct sip_msg *msg = bevent_get_msg(event);
		struct ua *ua = uag_find_msg(msg);
		const char *group = sip_msg_tls_group(msg), *why = NULL;

		if (!pq_only(ua))
			return;
		if (!t48pq_group_safe(group))
			why = group ? group : "no TLS";
		else if (!sdes(ua))
			why = media_why(ua);
		else if (!offer_has_key(msg))
			why = "no SRTP key offered";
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

	if (ev == BEVENT_CALL_ESTABLISHED) {
		struct call *call = bevent_get_call(event);
		struct ua *ua = call_get_ua(call);
		const char *group;

		if (!call || !pq_only(ua))
			return;
		/* the INVITE that came in, or the 2xx to ours */
		group = sip_msg_tls_group(call_setup_msg(call));
		if (!t48pq_group_safe(group))
			refuse_call(call, group ? group : "no TLS");
		else if (!sdes(ua))
			refuse_call(call, media_why(ua));
		else if (!stream_is_secure(audio_strm(call_audio(call))))
			later_add(call, NULL, RECHECK_MS);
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
