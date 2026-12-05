#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""One call for sip/test/e2e-test.sh (docs/e2e.md): alice dials bob, bob
answers, and what t48e2e said on each side is checked.

    e2e_call.py DIR CHECK...

DIR holds alice/, bob/ (and mallory/) as e2e-test.sh made them. Checks, all
of which must hold:
    e2e             both sides end to end: DTLS 1.3 with an ML-KEM group, and
                    each showed the other its ML-DSA identity certificate
    alice-e2e       alice's side end to end, with a classic certificate from
                    bob (not a phone like this one): nothing to remember
    classic         both sides DTLS-SRTP, not post-quantum
    alice-classic   alice's side so (bob is not ours)
    same-code       both sides show the same code
    other-code      both show a code, and they differ
    confirm         confirm the code on both sides: both then verified
    confirm-refused alice cannot confirm
    remembered      both verified at once by a remembered key
    changed         both warn that the key changed
    new             neither knows the other's key
    alice-new       alice alone treats it as a first call
    bob-remembered  bob alone knows alice's key
    keys-list       alice lists bob's key and its date, and her own identity
    forget-one      alice forgets bob's key; bob still has alice's
    forget-all      both forget every key, and the list is empty
    sas-failed=WHY  alice says the code failed, for WHY
    refused=WHY     alice ends the call, or refuses to make it, saying WHY
    bob-refused=WHY the same on bob's side
    dial-fails      alice's call never rings bob (say why with logged=)
    logged=TEXT     alice's log says TEXT (checked at the end)
    once=TEXT       alice's log says TEXT exactly once
    ends-after=N    alice ends the call N s after it was answered, unverified
    stays           the call is still up 4 s later
    no-secure       neither side reports the audio secure
    sink-quiet      udpsink.py saw no RTP or RTCP at all
    tones           each side hears the other's tone
    first-hello     alice, the DTLS server, held bob's ClientHello, which came
                    before the answer, and answered it: the handshake did not
                    wait for bob to send it again
    spray=N,SIZE    before bob answers, a stranger sends N datagrams of SIZE
                    bytes that look like a ClientHello to each of alice's RTP
                    ports (30100 to 30199), from another address
    early=T,E,O     alice's log of what she held before the answer: T taken,
                    E from elsewhere dropped, O over the limit dropped; each
                    a number, or N+ for at least N
    early-client=N  alice, the DTLS client, dropped the N datagrams she held
    timing          print how long after the answer each side's audio was
                    secure (not checked)
    sync            a catch-up (t48ctrl's sync) gives alice's call's level and code
    mitm            mallory answers alice and calls bob as alice
Exit 0 when every check held."""
import base64, hashlib, json, re, socket, sys, time
from ctrl import Ctrl, tone_hz


def identity_fp(path):
    """SHA-256 of the certificate in an identity.pem, in hex."""
    pem = open(path).read()
    b64 = re.search(r"-----BEGIN CERTIFICATE-----(.*?)-----END CERTIFICATE-----", pem, re.S).group(1)
    return hashlib.sha256(base64.b64decode("".join(b64.split()))).hexdigest()


class Side:
    """One baresip: its control socket, and what t48e2e and baresip said."""
    def __init__(self, name, w):
        self.c = Ctrl(name, f"{w}/{name}/run/ctrl.sock")
        self.c.events = []
        self.name = name
        self.got = {}           # t48e2e events: what -> detail
        self.seen = []          # baresip's other events
        self.at = {}            # event type -> when first read

    def pump(self, timeout):
        end = time.time() + timeout
        while True:
            for e in self.c.events:
                self._take(e)
            self.c.events = []
            left = end - time.time()
            if left <= 0:
                return
            e = self.c._recv_one(min(left, 0.2))
            if e and e.get("event"):
                self._take(e)

    def _take(self, e):
        p = e.get("param", "")
        self.at.setdefault(e.get("type"), time.time())
        if e.get("type") == "MODULE" and p.startswith("t48e2e,"):
            _, what, detail = (p.split(",", 2) + [""])[:3]
            print(f"  {self.name}: t48e2e {what} {detail}".rstrip())
            self.got.setdefault(what, detail)
        else:
            if e.get("type") in ("CALL_INCOMING", "CALL_ESTABLISHED", "CALL_CLOSED", "CALL_MENC"):
                print(f"  {self.name}: {e.get('type')} {p}".rstrip())
            self.seen.append(e)

    def wait(self, cond, timeout):
        end = time.time() + timeout
        while time.time() < end and not cond():
            self.pump(0.2)
        return cond()

    def has(self, etype):
        return next((e for e in self.seen if e.get("type") == etype), None)

    def cmd(self, *a, **k):
        r = self.c.cmd(*a, **k)
        self.pump(0)
        return r

    def cmd_as(self, command, params, account):
        c = self.c
        c.tok += 1
        m = {"command": command, "params": params, "token": str(c.tok), "account": account}
        b = json.dumps(m).encode()
        c.s.sendall(b"%d:%s," % (len(b), b))
        end = time.time() + 5
        while time.time() < end:
            r = c._recv_one(end - time.time())
            if r and r.get("response") and r.get("token") == str(c.tok):
                return r
            if r and r.get("event"):
                c.events.append(r)
        raise SystemExit(f"{self.name}: no answer to {command}")

    def status(self):
        r = self.cmd("e2e_status")
        return dict(kv.split("=", 1) for kv in r["data"].split() if "=" in kv)

    def keys(self):
        """The remembered keys, as e2e_keys gives them: contact, short fingerprint, date."""
        return [k.split() for k in self.cmd("e2e_keys")["data"].split(";")
                if k.strip() and not k.startswith("total=")]

    def identity(self):
        return self.cmd("e2e_identity")["data"].split()


def main():
    w, checks = sys.argv[1], sys.argv[2:]
    arg = {c.split("=", 1)[0]: c.split("=", 1)[1] for c in checks if "=" in c}
    flags = set(c for c in checks if "=" not in c)
    alice, bob = Side("alice", w), Side("bob", w)
    mallory = Side("mallory", w) if "mitm" in flags else None
    ok = True

    def check(cond, what):
        nonlocal ok
        print(("PASS " if cond else "FAIL ") + what)
        ok = ok and bool(cond)

    def logged(text, count=False):
        try:
            log = open(f"{w}/alice/log", errors="replace").read()
        except OSError:
            log = ""
        return log.count(text) if count else text in log

    def sink():
        try:
            return json.load(open(f"{w}/sink.json"))
        except (OSError, ValueError):
            return {"rtp": -1}

    for s in (alice, bob) + ((mallory,) if mallory else ()):
        if s is alice and "dial-fails" in flags:
            continue            # alice's account may be the thing refused
        if "OK" not in s.cmd("reginfo")["data"]:
            print(f"  {s.name} not registered")
            return 1

    # the store, through t48e2e's own commands (docs/e2e.md)
    if "keys-list" in flags:
        bobfp = identity_fp(w + "/bob-e2e/identity.pem")[:16]
        ks = alice.keys()
        check(any(k[0] == "sip:bob@sip.test" and k[1] == bobfp for k in ks),
              f"alice lists bob's key ({ks})")
        check(bool(ks) and ks[0][2].isdigit(), f"and when it was remembered ({ks})")
        check(alice.identity() == ["made", identity_fp(w + "/alice-e2e/identity.pem")],
              f"alice's own identity ({alice.identity()})")
    if "forget-one" in flags:
        r = alice.cmd("e2e_forget", "sip:bob@sip.test")
        check(r["ok"] and not alice.keys(), f"alice forgot bob's key ({r['data']})")
        check(any(k[0] == "sip:alice@sip.test" for k in bob.keys()),
              "bob still has alice's")
    if "forget-all" in flags:
        ra, rb = alice.cmd("e2e_forget", "all"), bob.cmd("e2e_forget", "all")
        check(ra["ok"] and rb["ok"] and not alice.keys() and not bob.keys(),
              "both forgot every key")

    alice.cmd("dial", "bob")
    minc = None
    if mallory:
        if not mallory.wait(lambda: mallory.has("CALL_INCOMING"), 10):
            print("  mallory never rang")
            return 1
        minc = mallory.has("CALL_INCOMING")
        mallory.cmd_as("dial", "bob", "sip:alice@sip.test")
    rang = bob.wait(lambda: bob.has("CALL_INCOMING"), 6)
    if "dial-fails" in flags:
        check(not rang, "bob never rang")
        if "refused" in arg:
            alice.wait(lambda: "refused" in alice.got, 3)
            check(arg["refused"] in alice.got.get("refused", ""), f"alice says why: {alice.got.get('refused', 'nothing')}")
        if "logged" in arg:
            time.sleep(0.5)
            check(logged(arg["logged"]), f"alice's log says why ({arg['logged']})")
        return 0 if ok else 1
    if not rang:
        print("  bob saw no incoming call")
        return 1
    print(f"  bob: call from {bob.has('CALL_INCOMING').get('peeruri')}")
    if "spray" in arg:
        n, size = (int(x) for x in arg["spray"].split(","))
        # record header (content type 22, DTLS 1.2, epoch 0), then a
        # handshake header: ClientHello, message_seq 0, offset 0
        body = bytes([1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0])
        rec = bytes([22, 0xfe, 0xfd] + [0] * 8) + (size - 13).to_bytes(2, "big") + body
        rec += bytes(size - len(rec))
        st = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        st.bind(("127.0.0.1", 0))
        for _ in range(n):
            for port in range(30100, 30200):
                st.sendto(rec, ("127.0.0.1", port))
        print(f"  stranger: {n} of {size} bytes to each of alice's ports from {st.getsockname()[1]}")
        time.sleep(0.3)
    bob.cmd("accept")
    t_accept = time.time()
    if "timing" in flags:
        # read both sides closely, so the times are when the events came
        end = time.time() + 10
        while time.time() < end and not (alice.has("CALL_MENC") and bob.has("CALL_MENC")):
            alice.pump(0.005)
            bob.pump(0.005)
        for s in (alice, bob):
            t = s.at.get("CALL_MENC")
            print(f"  {s.name}: audio secure {(t - t_accept) * 1000:.0f} ms after the answer" if t
                  else f"  {s.name}: audio never secure")
    if mallory:
        mallory.wait(lambda: mallory.has("CALL_ESTABLISHED"), 10)
        mallory.cmd("accept", minc.get("id"))
    est = alice.wait(lambda: alice.has("CALL_ESTABLISHED"), 10)
    t_answer = time.time()
    bob.wait(lambda: bob.has("CALL_ESTABLISHED"), 5)
    if not est:
        print("  call not established")
        return 1

    # refusals: the call ends with the reason given, and nothing leaked
    if "refused" in arg or "bob-refused" in arg:
        who, why = (alice, arg["refused"]) if "refused" in arg else (bob, arg["bob-refused"])
        who.wait(lambda: "refused" in who.got and who.has("CALL_CLOSED"), 15)
        check(why in who.got.get("refused", ""), f"{who.name} refused it: {who.got.get('refused', 'no')}")
        check(who.has("CALL_CLOSED") is not None, "the call ended")
        if "sas-failed" in arg:
            check(alice.got.get("sas_failed") == arg["sas-failed"], f"code failed: {alice.got.get('sas_failed')}")
        if "no-secure" in flags:
            check(not who.has("CALL_MENC"), f"{who.name} never said the audio was secure")
        if "sink-quiet" in flags:
            n = sink()
            check(n["rtp"] == 0, f"no RTP to the sink ({n})")
        for s in (alice, bob):
            if not s.has("CALL_CLOSED"):
                s.cmd("hangup")
        return 0 if ok else 1

    want = set()
    if flags & {"same-code", "other-code", "confirm"}:
        want.add("sas")
    if flags & {"e2e", "alice-e2e"}:
        want.add("e2e")
    if flags & {"classic", "alice-classic"}:
        want.add("classic")
    if "remembered" in flags:
        want.add("verified")
    if "changed" in flags:
        want.add("key_changed")
    if "sas-failed" in arg:
        want.add("sas_failed")
    alice.wait(lambda: want <= set(alice.got), 15)
    if not (flags & {"alice-e2e", "alice-classic"}) and "sas-failed" not in arg:
        bob.wait(lambda: want <= set(bob.got), 5)
    sa, sb = alice.status(), bob.status()
    print(f"  alice: {' '.join(f'{k}={v}' for k, v in sa.items())}")
    print(f"  bob:   {' '.join(f'{k}={v}' for k, v in sb.items())}")
    ga, gb = alice.got, bob.got

    if "e2e" in flags:
        check("MLKEM" in ga.get("e2e", "") and "MLKEM" in gb.get("e2e", ""),
              f"end to end both sides ({ga.get('e2e')}, {gb.get('e2e')})")
        check(sa.get("proto") == "DTLSv1.3" and sb.get("proto") == "DTLSv1.3", "DTLS 1.3 both sides")
        if not mallory:
            check(sa.get("peer") == identity_fp(w + "/bob-e2e/identity.pem") and
                  sb.get("peer") == identity_fp(w + "/alice-e2e/identity.pem"),
                  "each saw the other's ML-DSA identity certificate")
        else:
            fm = identity_fp(w + "/mallory-e2e/identity.pem")
            check(sa.get("peer") == fm and sb.get("peer") == fm, "both saw mallory's certificate")
    if "alice-e2e" in flags:
        check("MLKEM" in ga.get("e2e", "") and sa.get("key") == "classic",
              f"alice: end to end, a classic certificate from bob ({ga.get('e2e')}, key={sa.get('key')})")
    if "classic" in flags:
        check("classic" in ga and "classic" in gb and "e2e" not in ga and "e2e" not in gb,
              f"DTLS-SRTP, not post-quantum ({ga.get('classic')}, {gb.get('classic')})")
    if "alice-classic" in flags:
        check("classic" in ga and "e2e" not in ga, f"alice: DTLS-SRTP, not post-quantum ({ga.get('classic')})")
    if "same-code" in flags:
        check(ga.get("sas") and ga.get("sas") == gb.get("sas"),
              f"the same code both sides ({ga.get('sas')}, {gb.get('sas')})")
    if "other-code" in flags:
        check(ga.get("sas") and gb.get("sas") and ga.get("sas") != gb.get("sas"),
              f"different codes ({ga.get('sas')}, {gb.get('sas')})")
    if "new" in flags:
        check(sa.get("key") == "new" and sb.get("key") == "new", "neither key known")
    if "alice-new" in flags:
        check(sa.get("key") == "new", f"alice treats it as a first call ({sa.get('key')})")
    if "bob-remembered" in flags:
        check(sb.get("key") == "same", f"bob still knows alice's key ({sb.get('key')})")
    if "remembered" in flags:
        check(ga.get("verified") == "remembered" and gb.get("verified") == "remembered",
              "verified by the remembered key, both sides")
    if "changed" in flags:
        check("key_changed" in ga and "key_changed" in gb, "key changed, both sides")
        check(sa.get("level") == "e2e" and sb.get("level") == "e2e", "neither verified")
    if "sas-failed" in arg:
        check(ga.get("sas_failed") == arg["sas-failed"], f"alice: code failed: {ga.get('sas_failed')}")
    if "confirm" in flags:
        time.sleep(1)           # both sides finish the exchange
        ra, rb = alice.cmd("e2e_confirm"), bob.cmd("e2e_confirm")
        alice.wait(lambda: "verified" in alice.got, 3)
        bob.wait(lambda: "verified" in bob.got, 3)
        # a side that already knew the other's key stays remembered, and says so
        want_b = "remembered" if "bob-remembered" in flags else "confirmed"
        check(ra["ok"] and rb["ok"] and ga.get("verified") == "confirmed" and
              gb.get("verified") == want_b, "confirmed, both sides verified")
        check(alice.status().get("level") == "verified" and bob.status().get("level") == "verified",
              "status says verified")
    if "sync" in flags:
        alice.c.cmd("sync")
        end, ev = time.time() + 3, None
        while time.time() < end and not ev:
            e = alice.c._recv_one(end - time.time())
            if e and e.get("sync") and e.get("class") == "call":
                ev = e
        check(ev is not None and ev.get("e2e") == alice.status().get("level") and ev.get("sas") == ga.get("sas"),
              f"catch-up: e2e={ev and ev.get('e2e')} sas={ev and ev.get('sas')}")
    if "confirm-refused" in flags:
        r = alice.cmd("e2e_confirm")
        check(not r["ok"] and "verified" not in ga, f"alice cannot confirm ({r['data']})")
    if "no-secure" in flags:
        alice.pump(6)
        bob.pump(0.5)
        check(not alice.has("CALL_MENC") and not bob.has("CALL_MENC"), "neither side says the audio is secure")
    if "sink-quiet" in flags:
        n = sink()
        check(n["rtp"] == 0, f"no RTP or RTCP to the sink, where bob's RTP DTLS went ({n})")
    if "ends-after" in arg:
        n = float(arg["ends-after"])
        alice.wait(lambda: alice.has("CALL_CLOSED"), n + 4)
        took = time.time() - t_answer
        check(ga.get("refused") == "not verified" and alice.has("CALL_CLOSED") is not None and
              n - 1 <= took <= n + 2,
              f"ended unverified {took:.1f} s after the answer ({ga.get('refused')})")
        bob.wait(lambda: bob.has("CALL_CLOSED"), 5)
        return 0 if ok else 1
    if "stays" in flags:
        alice.pump(4)
        check(not alice.has("CALL_CLOSED") and not bob.has("CALL_CLOSED"), "the call stays up")
    if "tones" in flags:
        time.sleep(3)
    alog = open(f"{w}/alice/log", errors="replace").read()
    early = re.findall(r"early DTLS: (\d+) taken, (\d+) from elsewhere dropped, (\d+) over the limit", alog)
    if "first-hello" in flags:
        n = re.findall(r", (\d+) ClientHello resends", alog)
        check("before the answer: held" in alog and early and int(early[0][0]) >= 1,
              f"alice held DTLS from before the answer and took it ({early})")
        check(n and all(x == "0" for x in n), f"alice answered bob's first ClientHello (resends: {n})")
    if "early" in arg:
        def fits(want, got):
            return int(got) >= int(want[:-1]) if want.endswith("+") else int(got) == int(want)
        want = arg["early"].split(",")
        check(early and all(fits(a, b) for a, b in zip(want, early[0])),
              f"alice's early DTLS: taken, elsewhere, over {early} (want {want})")
    if "early-client" in arg:
        m = re.findall(r"early DTLS: (\d+) dropped, this side is the DTLS client", alog)
        check(m == [arg["early-client"]], f"alice, the client, dropped what she held ({m})")
    if "logged" in arg:
        check(logged(arg["logged"]), f"alice's log says {arg['logged']}")
    if "once" in arg:
        n = logged(arg["once"], True)
        check(n == 1, f"alice's log says {arg['once']} once ({n})")
    alice.cmd("hangup")
    bob.wait(lambda: bob.has("CALL_CLOSED"), 5)
    if mallory:
        mallory.cmd("hangup")
        mallory.cmd("hangup")
    time.sleep(0.5)
    if "tones" in flags:
        for who, path, f0 in (("bob", w + "/bob-heard.wav", 440), ("alice", w + "/alice-heard.wav", 1000)):
            f, rms, _ = tone_hz(path)
            check(f == f0 and rms > 1000, f"{who} heard {f} Hz, rms {rms:.0f}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
