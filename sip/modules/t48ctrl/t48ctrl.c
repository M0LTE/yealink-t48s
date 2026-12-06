/* SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * t48ctrl: call control and events for the shell (t48-shell, issue #26) on a
 * Unix socket only root can open. It speaks the protocol of baresip's own
 * ctrl_tcp module (JSON in netstrings, docs/sip.md), which listens on TCP
 * where any app could connect and place calls. This module replaces it.
 *
 *   in:   <len>:{"command":"dial","params":"1002","token":"7"},
 *   out:  <len>:{"response":true,"ok":true,"data":"...","token":"7"},
 *   out:  <len>:{"event":true,"class":"call","type":"CALL_INCOMING",...},
 *
 * Additions to ctrl_tcp:
 *  - Several clients at once (the shell, and a tool over SSH). Each gets
 *    every event.
 *  - A client that has just connected is told how things stand, as events
 *    marked "sync":true: one REGISTER_OK, REGISTER_FAIL or REGISTERING for
 *    each account, and one CALL_INCOMING, CALL_OUTGOING, CALL_RINGING or
 *    CALL_ESTABLISHED for each call. So a restarted shell picks a call back
 *    up. The command "sync" asks for the same again. A call's "secure"
 *    says its audio is SRTP, as the CALL_MENC event did (issue #78).
 *  - Live call events carry "secure" too, as it stands at that moment.
 *  - Quantum-safe (docs/sip.md#quantum-safe): REGISTER_OK and call events,
 *    live and caught up, carry "tlsgroup", the key exchange of the TLS
 *    connection the registration was answered on or the call set up over
 *    (its INVITE in, or the 2xx to ours), "tlsauth", how its server proved
 *    who it is ("ML-DSA-65", "RSA-2048 under ECDSA P-256"; left out when it
 *    did not), and "tlspq", true when that connection is quantum-safe
 *    (t48pq.h: both post-quantum). Left out when there was no TLS. An account's
 *    caught-up REGISTER_FAIL carries the last failure's "param", and is
 *    followed by t48pq's refusal of its server (a MODULE event,
 *    "t48pq,refused,<group>") if that is why: a shell that starts after the
 *    refusal still says so.
 *  - A command may name an account, "account":"sip:user@domain". It is then
 *    run for that account: "dial" calls out from it. Without one baresip
 *    picks, which with a single account is that account.
 *  - The command "joincalls <call-id> <call-id>" connects the two people we
 *    are talking to with each other and takes us out: an attended transfer.
 *    The first call is the one sent away (it must be on hold), the second
 *    the one it is sent to.
 *  - "accept" while the caller has yet to acknowledge our reliable 180
 *    (100rel, RFC 3262) is refused by baresip with EAGAIN. It is tried again
 *    here every 100 ms for up to 10 s, and the client is told it is done.
 *  - The command "redirect <call-id> <target>" turns away a call that is
 *    still ringing with 302 Moved Temporarily and the target as its
 *    Contact: call forwarding (issue #77). The caller's phone or server
 *    calls the target. A target with no sip: and no @ is a number at the
 *    account's own server.
 *
 * Who may connect: the socket is made mode 0600 inside t48-sip's run
 * directory (0700), and each connection's peer is checked: only root, or the
 * user baresip itself runs as, is let in.
 *
 * Config:  t48ctrl_socket /run/t48-sip/ctrl.sock     (optional; that is the default)
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <re.h>
#include <baresip.h>
#include "../t48pq/t48pq.h"
#include "../t48e2e/t48e2e.h"

#define DEFAULT_SOCKET "/run/t48-sip/ctrl.sock"

enum {
	MAX_MSG = 4096,       /* longest command we accept */
	MAX_CLIENTS = 4,
};

struct client {
	struct le le;
	int fd;
	struct re_fhs *fhs;
	char rx[MAX_MSG + 16];
	size_t rxn;
};

static struct {
	int fd;
	struct re_fhs *fhs;
	struct list clients;
	char path[108];
} ctl = { .fd = -1 };

/* why each account last failed to register, for clients that arrive later.
 * Kept by the account's address, so an account that goes leaves nothing
 * that a new one could be mistaken for; the accounts are at most 16 */
static struct regwhy {
	char aor[160];
	char why[80];            /* REGISTER_FAIL's param */
	char pq[320];            /* t48pq's refusal of its server, or "" */
} regwhy[16];


static struct regwhy *regwhy_of(const struct ua *ua, bool add)
{
	const char *aor = account_aor(ua_account(ua));
	struct regwhy *free_one = NULL;
	size_t i;

	if (!aor)
		return NULL;
	for (i = 0; i < RE_ARRAY_SIZE(regwhy); i++) {
		if (!strcmp(regwhy[i].aor, aor))
			return &regwhy[i];
		if (!regwhy[i].aor[0] && !free_one)
			free_one = &regwhy[i];
	}
	if (add && free_one) {
		memset(free_one, 0, sizeof(*free_one));
		str_ncpy(free_one->aor, aor, sizeof(free_one->aor));
	}
	return add ? free_one : NULL;
}


/* an accept waiting for the caller's PRACK */
static struct {
	struct tmr tmr;
	char line[256];
	struct ua *ua;
	unsigned tries;
} later;

enum { LATER_MS = 100, LATER_TRIES = 100 };

static int print_handler(const char *p, size_t size, void *arg);


static bool ua_alive(const struct ua *ua)
{
	struct le *le;

	for (le = list_head(uag_list()); le; le = le->next)
		if (le->data == ua)
			return true;
	return false;
}


static void accept_later(void *arg)
{
	struct re_printf pf = {print_handler, NULL};
	struct mbuf *mb = mbuf_alloc(128);
	int err;
	(void)arg;

	if (!mb)
		return;
	pf.arg = mb;
	/* the account may have gone in the meantime */
	if (later.ua && !ua_alive(later.ua))
		later.ua = NULL;
	err = cmd_process_long(baresip_commands(), later.line,
			       str_len(later.line), &pf, later.ua);
	if (err == EAGAIN && ++later.tries < LATER_TRIES)
		tmr_start(&later.tmr, LATER_MS, accept_later, NULL);
	else if (err)
		warning("t48ctrl: %s: %m\n", later.line, err);
	mem_deref(mb);
}


static void client_destructor(void *arg)
{
	struct client *c = arg;

	list_unlink(&c->le);
	c->fhs = fd_close(c->fhs);
	if (c->fd >= 0)
		close(c->fd);
}


static int print_handler(const char *p, size_t size, void *arg)
{
	return mbuf_write_mem(arg, (const uint8_t *)p, size);
}


/* Send one JSON object as a netstring. A client that does not read is
 * dropped rather than waited for: returns false if it has gone. */
static bool client_send(struct client *c, const struct odict *od)
{
	struct mbuf *mb = mbuf_alloc(1024);
	struct re_printf pf = {print_handler, mb};
	char head[16];
	struct iovec iov[3];
	struct msghdr msg = {.msg_iov = iov, .msg_iovlen = 3};
	ssize_t n = -1;

	if (!mb)
		return true;
	if (json_encode_odict(&pf, od)) {
		warning("t48ctrl: cannot encode JSON\n");
		mem_deref(mb);
		return true;
	}

	iov[0].iov_base = head;
	iov[0].iov_len = (size_t)re_snprintf(head, sizeof(head), "%zu:",
					     mb->end);
	iov[1].iov_base = mb->buf;
	iov[1].iov_len = mb->end;
	iov[2].iov_base = (void *)",";
	iov[2].iov_len = 1;
	n = sendmsg(c->fd, &msg, MSG_NOSIGNAL | MSG_DONTWAIT);
	if (n != (ssize_t)(iov[0].iov_len + mb->end + 1)) {
		info("t48ctrl: client dropped (%s)\n",
		     n < 0 ? strerror(errno) : "not reading");
		mem_deref(mb);
		mem_deref(c);
		return false;
	}
	mem_deref(mb);
	return true;
}


/* the TLS connection a registration or call came over, if it did: its key
 * exchange, how its server proved who it is, and whether both are
 * post-quantum */
static int add_tls(struct odict *od, const char *group, const char *auth,
		   bool auth_pq)
{
	int err;

	if (!group)
		return 0;
	err  = odict_entry_add(od, "tlsgroup", ODICT_STRING, group);
	if (auth)
		err |= odict_entry_add(od, "tlsauth", ODICT_STRING, auth);
	err |= odict_entry_add(od, "tlspq", ODICT_BOOL,
			       t48pq_safe(group, auth_pq));
	return err;
}


/* on every live call event: its audio is SRTP now, and the key exchange it
 * was set up over, so the shell never depends on the order of events */
/* end to end (docs/e2e.md): "e2e" (classic, e2e, verified), "sas" once both
 * sides have the code, "sasfail" why there is none, "keychanged" */
static int add_e2e(struct odict *od, const struct call *call)
{
	struct t48e2e_state st;
	int err = 0;

	if (!t48e2e_call_state(call, &st))
		return 0;
	err |= odict_entry_add(od, "e2e", ODICT_STRING, st.level);
	if (st.sas)
		err |= odict_entry_add(od, "sas", ODICT_STRING, st.sas);
	if (st.sas_fail)
		err |= odict_entry_add(od, "sasfail", ODICT_STRING,
				       st.sas_fail);
	if (st.key_changed)
		err |= odict_entry_add(od, "keychanged", ODICT_BOOL, true);
	return err;
}


static int add_call(struct odict *od, const struct call *call)
{
	int err = odict_entry_add(od, "secure", ODICT_BOOL,
				  stream_is_secure(audio_strm(call_audio(call))));

	err |= add_e2e(od, call);
	return err | add_tls(od, call_tls_group(call), call_tls_auth(call),
			     call_tls_auth_pq(call));
}


/* ---------- how things stand, for a client that has just arrived ---------- */

static bool sync_one(struct client *c, struct ua *ua, struct call *call,
		     const char *type)
{
	struct odict *od = NULL;
	bool alive;
	int err;

	if (odict_alloc(&od, 8))
		return true;
	err  = odict_entry_add(od, "event", ODICT_BOOL, true);
	err |= odict_entry_add(od, "sync", ODICT_BOOL, true);
	err |= odict_entry_add(od, "class", ODICT_STRING,
			       call ? "call" : "register");
	err |= odict_entry_add(od, "type", ODICT_STRING, type);
	err |= odict_entry_add(od, "accountaor", ODICT_STRING,
			       account_aor(ua_account(ua)));
	if (call) {
		const struct sdp_media *m =
			stream_sdpmedia(audio_strm(call_audio(call)));

		err |= odict_entry_add(od, "direction", ODICT_STRING,
				       call_is_outgoing(call) ?
				       "outgoing" : "incoming");
		if (call_peeruri(call))
			err |= odict_entry_add(od, "peeruri", ODICT_STRING,
					       call_peeruri(call));
		if (call_peername(call))
			err |= odict_entry_add(od, "peerdisplayname",
					       ODICT_STRING,
					       call_peername(call));
		if (call_id(call))
			err |= odict_entry_add(od, "id", ODICT_STRING,
					       call_id(call));
		err |= odict_entry_add(od, "remoteaudiodir", ODICT_STRING,
				       sdp_dir_name(sdp_media_rdir(m)));
		err |= odict_entry_add(od, "onhold", ODICT_BOOL,
				       call_is_onhold(call));
		err |= odict_entry_add(od, "duration", ODICT_INT,
				       (int64_t)call_duration(call));
		/* the audio is SRTP (issue #78): the CALL_MENC event, again */
		err |= odict_entry_add(od, "secure", ODICT_BOOL,
				       stream_is_secure(
					       audio_strm(call_audio(call))));
		err |= add_e2e(od, call);
		err |= add_tls(od, call_tls_group(call), call_tls_auth(call),
			       call_tls_auth_pq(call));
	}
	else {
		const struct regwhy *w = regwhy_of(ua, false);

		err |= add_tls(od, ua_tls_group(ua), ua_tls_auth(ua),
			       ua_tls_auth_pq(ua));
		if (w && !strcmp(type, "REGISTER_FAIL") && w->why[0])
			err |= odict_entry_add(od, "param", ODICT_STRING,
					       w->why);
	}
	alive = err ? true : client_send(c, od);
	mem_deref(od);
	if (alive && !call && !strcmp(type, "REGISTER_FAIL")) {
		const struct regwhy *w = regwhy_of(ua, false);

		/* and why, if t48pq refused its server */
		if (w && w->pq[0] && !odict_alloc(&od, 8)) {
			err  = odict_entry_add(od, "event", ODICT_BOOL, true);
			err |= odict_entry_add(od, "sync", ODICT_BOOL, true);
			err |= odict_entry_add(od, "class", ODICT_STRING, "ua");
			err |= odict_entry_add(od, "type", ODICT_STRING,
					       "MODULE");
			err |= odict_entry_add(od, "accountaor", ODICT_STRING,
					       account_aor(ua_account(ua)));
			err |= odict_entry_add(od, "param", ODICT_STRING,
					       w->pq);
			alive = err ? true : client_send(c, od);
			mem_deref(od);
		}
	}
	return alive;
}


static void sync_client(struct client *c)
{
	struct le *le, *lec;

	for (le = list_head(uag_list()); le; le = le->next) {
		struct ua *ua = le->data;
		const char *type = ua_isregistered(ua) ? "REGISTER_OK" :
			ua_regfailed(ua) ? "REGISTER_FAIL" : "REGISTERING";

		if (!sync_one(c, ua, NULL, type))
			return;
		for (lec = list_head(ua_calls(ua)); lec; lec = lec->next) {
			struct call *call = lec->data;

			switch (call_state(call)) {
			case CALL_STATE_INCOMING: type = "CALL_INCOMING"; break;
			case CALL_STATE_OUTGOING: type = "CALL_OUTGOING"; break;
			case CALL_STATE_RINGING:
			case CALL_STATE_EARLY: type = "CALL_RINGING"; break;
			case CALL_STATE_ESTABLISHED:
			case CALL_STATE_TRANSFER:
				type = "CALL_ESTABLISHED"; break;
			default: continue;
			}
			if (!sync_one(c, ua, call, type))
				return;
		}
	}
}


/* ---------- commands ---------- */

/* returns false if the client has gone */
static bool handle_command(struct client *c, const char *json, size_t len)
{
	struct mbuf *resp = mbuf_alloc(1024);
	struct re_printf pf = {print_handler, resp};
	struct odict *od = NULL, *out = NULL;
	const char *cmd, *prm, *tok, *acc;
	struct ua *ua = NULL;
	char line[1024], m[128];
	char *data = NULL;
	bool alive = true;
	int err, cerr;

	if (!resp)
		return true;
	err = json_decode_odict(&od, 32, json, len, 16);
	if (err) {
		warning("t48ctrl: not JSON (%m)\n", err);
		goto out;
	}
	cmd = odict_string(od, "command");
	prm = odict_string(od, "params");
	tok = odict_string(od, "token");
	acc = odict_string(od, "account");
	if (!cmd) {
		warning("t48ctrl: no command in message\n");
		goto out;
	}

	if (!strcmp(cmd, "sync")) {
		cerr = 0;
	}
	else if (acc && !(ua = uag_find_aor(acc))) {
		mbuf_printf(resp, "no account %s", acc);
		cerr = ENOENT;
	}
	else {
		re_snprintf(line, sizeof(line), "%s%s%s", cmd,
			    prm ? " " : "", prm ? prm : "");
		cerr = cmd_process_long(baresip_commands(), line,
					str_len(line), &pf, ua);
		if (cerr == EAGAIN && !strcmp(cmd, "accept")) {
			str_ncpy(later.line, line, sizeof(later.line));
			later.ua = ua;
			later.tries = 0;
			tmr_start(&later.tmr, LATER_MS, accept_later, NULL);
			mbuf_rewind(resp);
			cerr = 0;
		}
	}

	resp->pos = 0;
	if (resp->end)
		err = mbuf_strdup(resp, &data, resp->end);
	if (err || odict_alloc(&out, 8))
		goto out;
	err  = odict_entry_add(out, "response", ODICT_BOOL, true);
	err |= odict_entry_add(out, "ok", ODICT_BOOL, (bool)!cerr);
	err |= odict_entry_add(out, "data", ODICT_STRING,
			       data ? data :
			       cerr ? str_error(cerr, m, sizeof(m)) : "");
	if (tok)
		err |= odict_entry_add(out, "token", ODICT_STRING, tok);
	if (!err)
		alive = client_send(c, out);
	if (alive && !strcmp(cmd, "sync"))
		sync_client(c);

 out:
	mem_deref(data);
	mem_deref(resp);
	mem_deref(od);
	mem_deref(out);
	return alive;
}


/* joincalls <call sent away> <call it is sent to>: attended transfer */
static int cmd_joincalls(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	struct pl a, b;
	char ida[200], idb[200];
	struct call *away, *to;
	int err;

	if (re_regex(carg->prm, str_len(carg->prm), "[^ ]+ [^ ]+", &a, &b)) {
		re_hprintf(pf, "usage: joincalls <call-id> <call-id>");
		return EINVAL;
	}
	pl_strcpy(&a, ida, sizeof(ida));
	pl_strcpy(&b, idb, sizeof(idb));
	away = uag_call_find(ida);
	to = uag_call_find(idb);
	if (!away || !to || away == to) {
		re_hprintf(pf, "no such calls");
		return ENOENT;
	}
	err = call_hold(to, true);
	if (!err)
		err = call_replace_transfer(away, to);
	return err;
}


/* redirect <call-id> <target>: 302 to a call that is still ringing */
static int cmd_redirect(struct re_printf *pf, void *arg)
{
	const struct cmd_arg *carg = arg;
	struct pl id, to;
	char cid[200], target[160], uri[300];
	const struct uri *luri;
	struct call *call;

	if (re_regex(carg->prm, str_len(carg->prm), "[^ ]+ [^ ]+", &id, &to)) {
		re_hprintf(pf, "usage: redirect <call-id> <target>");
		return EINVAL;
	}
	pl_strcpy(&id, cid, sizeof(cid));
	pl_strcpy(&to, target, sizeof(target));
	call = uag_call_find(cid);
	if (!call || call_state(call) != CALL_STATE_INCOMING) {
		re_hprintf(pf, "no such ringing call");
		return ENOENT;
	}
	/* nothing that would break out of the Contact header */
	if (strpbrk(target, "<>\"\r\n,")) {
		re_hprintf(pf, "bad target");
		return EINVAL;
	}
	luri = account_luri(ua_account(call_get_ua(call)));
	if (!strncasecmp(target, "sip:", 4) || !strncasecmp(target, "sips:", 5))
		str_ncpy(uri, target, sizeof(uri));
	else if (strchr(target, '@'))
		re_snprintf(uri, sizeof(uri), "sip:%s", target);
	else if (luri) {
		/* an IPv6 server keeps its brackets */
		bool v6 = pl_strchr(&luri->host, ':') != NULL;

		re_snprintf(uri, sizeof(uri), "sip:%s@%s%r%s", target,
			    v6 ? "[" : "", &luri->host, v6 ? "]" : "");
		if (luri->port) {
			size_t at = strlen(uri);
			re_snprintf(uri + at, sizeof(uri) - at, ":%u",
				    luri->port);
		}
	}
	else
		return EINVAL;

	info("t48ctrl: call %s forwarded to %s\n", cid, uri);
	ua_hangupf(call_get_ua(call), call, 302, "Moved Temporarily",
		   "Contact: <%s>\r\nContent-Length: 0\r\n\r\n", uri);
	return 0;
}


static const struct cmd cmdv[] = {
	{"joincalls", 0, CMD_PRM, "Attended transfer <call-id> <call-id>",
	 cmd_joincalls},
	{"redirect", 0, CMD_PRM, "Forward a ringing call <call-id> <target>",
	 cmd_redirect},
};


static void client_read(int flags, void *arg)
{
	struct client *c = arg;
	ssize_t n;
	(void)flags;

	n = recv(c->fd, c->rx + c->rxn, sizeof(c->rx) - 1 - c->rxn,
		 MSG_DONTWAIT);
	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n <= 0) {
		mem_deref(c);
		return;
	}
	c->rxn += (size_t)n;

	/* netstrings: <decimal length>:<bytes>, */
	for (;;) {
		size_t i = 0, len = 0;

		while (i < c->rxn && c->rx[i] >= '0' && c->rx[i] <= '9' &&
		       i < 6)
			len = len * 10 + (size_t)(c->rx[i++] - '0');
		if (i == c->rxn)
			break;                   /* length not complete */
		if (i == 0 || c->rx[i] != ':' || len > MAX_MSG) {
			warning("t48ctrl: bad framing, client dropped\n");
			mem_deref(c);
			return;
		}
		if (c->rxn < i + 1 + len + 1)
			break;                   /* message not complete */
		if (c->rx[i + 1 + len] != ',') {
			warning("t48ctrl: bad framing, client dropped\n");
			mem_deref(c);
			return;
		}
		c->rx[i + 1 + len] = '\0';
		if (!handle_command(c, c->rx + i + 1, len))
			return;
		memmove(c->rx, c->rx + i + len + 2, c->rxn - (i + len + 2));
		c->rxn -= i + len + 2;
	}
}


static void accept_handler(int flags, void *arg)
{
	struct client *c;
	struct ucred cred;
	socklen_t cl = sizeof(cred);
	int fd;
	(void)flags;
	(void)arg;

	fd = accept4(ctl.fd, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
	if (fd < 0)
		return;
	if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &cl) < 0 ||
	    (cred.uid != 0 && cred.uid != geteuid())) {
		warning("t48ctrl: refused a connection from user %d\n",
			(int)cred.uid);
		close(fd);
		return;
	}
	if (list_count(&ctl.clients) >= MAX_CLIENTS) {
		warning("t48ctrl: too many clients\n");
		close(fd);
		return;
	}
	c = mem_zalloc(sizeof(*c), client_destructor);
	if (!c) {
		close(fd);
		return;
	}
	c->fd = fd;
	list_append(&ctl.clients, &c->le, c);
	if (fd_listen(&c->fhs, fd, FD_READ, client_read, c)) {
		mem_deref(c);
		return;
	}
	sync_client(c);
}


static void event_handler(enum bevent_ev ev, struct bevent *event, void *arg)
{
	struct odict *od = NULL;
	struct le *le;
	(void)arg;

	/* level meters and RTCP reports are no use to the shell */
	if (ev == BEVENT_VU_TX || ev == BEVENT_VU_RX || ev == BEVENT_CALL_RTCP)
		return;
	/* why an account failed to register, kept for clients to come */
	if (bevent_get_ua(event) && !bevent_get_call(event)) {
		const char *t = bevent_get_text(event);
		struct regwhy *w = regwhy_of(bevent_get_ua(event),
					     ev == BEVENT_REGISTER_FAIL ||
					     ev == BEVENT_MODULE);

		if (w && ev == BEVENT_REGISTER_OK)
			w->why[0] = w->pq[0] = '\0';
		else if (w && ev == BEVENT_REGISTER_FAIL)
			str_ncpy(w->why, t ? t : "", sizeof(w->why));
		else if (w && ev == BEVENT_MODULE && t &&
			 !strncmp(t, "t48pq,refused,", 14))
			str_ncpy(w->pq, t, sizeof(w->pq));
	}
	if (!list_head(&ctl.clients) || odict_alloc(&od, 8))
		return;
	if (odict_entry_add(od, "event", ODICT_BOOL, true) ||
	    bevent_odict_encode(od, event) ||
	    (bevent_get_call(event) && ev != BEVENT_CALL_CLOSED &&
	     add_call(od, bevent_get_call(event))) ||
	    (ev == BEVENT_REGISTER_OK &&
	     add_tls(od, ua_tls_group(bevent_get_ua(event)),
		     ua_tls_auth(bevent_get_ua(event)),
		     ua_tls_auth_pq(bevent_get_ua(event))))) {
		warning("t48ctrl: cannot encode an event\n");
		mem_deref(od);
		return;
	}
	le = list_head(&ctl.clients);
	while (le) {
		struct client *c = le->data;

		le = le->next;
		client_send(c, od);
	}
	mem_deref(od);
}


static int module_init(void)
{
	struct sockaddr_un sa = {.sun_family = AF_UNIX};
	mode_t old;
	int err;

	if (conf_get_str(conf_cur(), "t48ctrl_socket", ctl.path,
			 sizeof(ctl.path)))
		str_ncpy(ctl.path, DEFAULT_SOCKET, sizeof(ctl.path));
	str_ncpy(sa.sun_path, ctl.path, sizeof(sa.sun_path));

	ctl.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK,
			0);
	if (ctl.fd < 0)
		return errno;
	unlink(ctl.path);
	old = umask(0177);       /* never open to others, even for a moment */
	err = bind(ctl.fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ? errno : 0;
	umask(old);
	if (!err && listen(ctl.fd, 4) < 0)
		err = errno;
	if (!err)
		err = fd_listen(&ctl.fhs, ctl.fd, FD_READ, accept_handler,
				NULL);
	if (!err)
		err = bevent_register(event_handler, NULL);
	if (!err)
		err = cmd_register(baresip_commands(), cmdv,
				   RE_ARRAY_SIZE(cmdv));
	if (err) {
		warning("t48ctrl: %s: %m\n", ctl.path, err);
		ctl.fhs = fd_close(ctl.fhs);
		close(ctl.fd);
		ctl.fd = -1;
		return err;
	}
	info("t48ctrl: listening on %s\n", ctl.path);
	return 0;
}


static int module_close(void)
{
	bevent_unregister(event_handler);
	tmr_cancel(&later.tmr);
	cmd_unregister(baresip_commands(), cmdv);
	list_flush(&ctl.clients);
	ctl.fhs = fd_close(ctl.fhs);
	if (ctl.fd >= 0) {
		close(ctl.fd);
		unlink(ctl.path);
	}
	ctl.fd = -1;
	return 0;
}


const struct mod_export DECL_EXPORTS(t48ctrl) = {
	"t48ctrl",
	"application",
	module_init,
	module_close
};
