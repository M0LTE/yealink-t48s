/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48pq: quantum-safe calls (docs/sip.md#quantum-safe). Covers the phone's
 * own leg, to its server: a call counts when its SIP came over a TLS 1.3
 * connection whose key exchange is post-quantum (an ML-KEM hybrid, t48pq.h)
 * and its audio is SDES-SRTP, whose keys travel inside that connection.
 *
 * Every TLS connection the SIP stack opens is logged with its key exchange
 * once the handshake is done, before anything is sent on it (the handler in
 * sip/patches/re-0003). An account that is quantum-safe only (t48-sip
 * writes ;extra=t48pq for quantum_safe_only=on, and makes its SRTP
 * Compulsory) is held to that:
 *
 *  - A connection to its server (Server host or outbound proxy, the name
 *    the certificate is checked against) whose key exchange is classic is
 *    closed before any SIP goes over it. The account does not register and
 *    no call goes out. The phone offers its usual groups, the post-quantum
 *    one first, rather than only post-quantum ones: then a classic server
 *    still completes the handshake and the refusal can say why. TLS 1.3
 *    signs the server's choice into the handshake, so nobody on the path
 *    can push it down to a classic group.
 *  - An incoming call that did not come over a quantum-safe connection, or
 *    on an account whose audio is not SDES-SRTP, is refused with 488 before
 *    it rings. (t48-sip does not start such an account with DTLS-SRTP: it
 *    is DTLS 1.2 with a classic key exchange. End-to-end, DTLS 1.3 with
 *    ML-KEM, is a later step.)
 *  - An established call that is not quantum-safe after all is hung up
 *    (a backstop: the checks above should leave none).
 *
 * Each refusal is logged and given to the shell as a MODULE event:
 *   t48pq,refused,<group>       the account's server chose a classic group
 *   t48pq,call_refused,<why>    a call refused: its group, or the audio;
 *                               for a call in that never rang, then a
 *                               comma and the caller's address
 */
#include <errno.h>
#include <string.h>
#include <re.h>
#include <baresip.h>
#include "t48pq.h"

#ifndef EKEYREJECTED
#define EKEYREJECTED EPROTO
#endif

/* calls to hang up once the event that found them is over */
static struct {
	struct tmr tmr;
	char id[8][160];
	unsigned n;
} later;


static bool pq_only(const struct ua *ua)
{
	const char *x = account_extra(ua_account(ua));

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


/* host names the account's TLS connections are checked against */
static bool serves(const struct ua *ua, const char *host)
{
	const struct account *acc = ua_account(ua);
	const struct uri *luri = account_luri(acc);
	unsigned i;

	if (luri && !pl_strcasecmp(&luri->host, host))
		return true;
	for (i = 0; i < 2; i++) {
		const char *ob = account_outbound(acc, i);
		struct uri u;
		struct pl pl;

		if (!ob)
			continue;
		pl_set_str(&pl, ob);
		if (!uri_decode(&u, &pl) && !pl_strcasecmp(&u.host, host))
			return true;
	}
	return false;
}


static int tls_handler(const struct sa *paddr, const char *host,
		       const char *group, void *arg)
{
	bool safe = t48pq_group_safe(group), refused = false;
	struct le *le;
	(void)arg;

	if (!host) {
		/* one the far end opened */
		info("t48pq: TLS from %J: %s, %squantum-safe\n", paddr,
		     group ? group : "no key exchange", safe ? "" : "not ");
		return 0;
	}
	info("t48pq: TLS to %s (%J): %s, %squantum-safe\n", host, paddr,
	     group ? group : "no key exchange", safe ? "" : "not ");
	if (safe)
		return 0;

	for (le = list_head(uag_list()); le; le = le->next) {
		struct ua *ua = le->data;

		if (!pq_only(ua) || !serves(ua, host))
			continue;
		warning("t48pq: %s: %s chose %s, not quantum-safe;"
			" connection refused\n", account_aor(ua_account(ua)),
			host, group ? group : "no key exchange");
		module_event("t48pq", "refused", ua, NULL, "%s",
			     group ? group : "none");
		refused = true;
	}
	return refused ? EKEYREJECTED : 0;
}


static void hangup_later(void *arg)
{
	unsigned i;
	(void)arg;

	for (i = 0; i < later.n; i++) {
		struct call *call = uag_call_find(later.id[i]);

		if (call)
			ua_hangupf(call_get_ua(call), call, 488,
				   "Not Acceptable Here", NULL);
	}
	later.n = 0;
}


static void refuse_call(struct call *call, const char *why)
{
	warning("t48pq: %s: call %s refused: %s, not quantum-safe\n",
		account_aor(ua_account(call_get_ua(call))), call_peeruri(call),
		why);
	module_event("t48pq", "call_refused", call_get_ua(call), call, "%s",
		     why);
	if (later.n < RE_ARRAY_SIZE(later.id))
		str_ncpy(later.id[later.n++], call_id(call),
			 sizeof(later.id[0]));
	tmr_start(&later.tmr, 0, hangup_later, NULL);
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	(void)arg;

	if (ev == BEVENT_SIPSESS_CONN) {
		/* before the call exists, so before menu.so takes it */
		const struct sip_msg *msg = bevent_get_msg(event);
		struct ua *ua = uag_find_msg(msg);
		const char *group = sip_msg_tls_group(msg), *why = NULL;

		if (!ua || !pq_only(ua))
			return;
		if (!t48pq_group_safe(group))
			why = group ? group : "no TLS";
		else if (!sdes(ua))
			why = media_why(ua);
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

	if (ev == BEVENT_CALL_ESTABLISHED) {
		/* a backstop: what is above, and t48-sip, should leave none */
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
	}
}


static int module_init(void)
{
	int err = bevent_register(event_handler, NULL);

	if (err)
		return err;
	sip_set_tls_handler(uag_sip(), tls_handler, NULL);
	return 0;
}


static int module_close(void)
{
	sip_set_tls_handler(uag_sip(), NULL, NULL);
	bevent_unregister(event_handler);
	tmr_cancel(&later.tmr);
	later.n = 0;
	return 0;
}


const struct mod_export DECL_EXPORTS(t48pq) = {
	"t48pq",
	"application",
	module_init,
	module_close
};
