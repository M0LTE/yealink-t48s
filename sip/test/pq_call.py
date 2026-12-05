#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Checks for sip/test/pq-test.sh (docs/sip.md#quantum-safe), over t48ctrl.

    pq_call.py reg DIR NAME [AOR]
        prints the account's registration as a caught-up client sees it:
        "registered tlsgroup tlspq refusal", e.g. "1 X25519MLKEM768 True -",
        "0 - False t48pq,refused,x25519"
    pq_call.py call DIR CALLER CALLEE pq|classic|refused-out|refused-in
        CALLER dials CALLEE by number; CALLEE answers if it rings.
        pq: established, SRTP, and both sides' call events and a fresh
            sync say tlspq true; tones heard
        classic: established, SRTP, tlspq false on both sides
        refused-out: this call is refused (t48pq,call_refused with its id,
            or its CALL_CLOSED with EKEYREJECTED) and closes; CALLEE never
            rings
    pq_call.py nokey DIR CALLER
        CALLER dials uac (uac.py answering RTP/SAVP with no key): the call
        must not stay up
    pq_call.py hold DIR A B
        A calls B through a server with no Record-Route: A must be told
        (t48pq,limited), its hold must not reach B straight, and the call
        must end at A
    pq_call.py xfer DIR A B C TARGET
        A calls B, B answers, A transfers B to TARGET (C answers): B's new
        call must be up and quantum-safe
        refused-in: CALLEE is told t48pq,call_refused and never rings
Exit 0 when it went so."""
import sys, time
from ctrl import Ctrl, tone_hz


def sync_events(c):
    """The events a client that has just arrived is given."""
    c.cmd("sync")
    out, end = [], time.time() + 2
    while time.time() < end:
        e = c._recv_one(end - time.time())
        if e is None:
            break
        if e.get("sync"):
            out.append(e)
    return out


def reg(d, name, aor=None):
    c = Ctrl(name, f"{d}/{name}/run/ctrl.sock")
    c.events = []
    s = [e for e in sync_events(c) if not aor or e.get("accountaor") == aor]
    pq = [e["param"] for e in s if e.get("type") == "MODULE" and e.get("param", "").startswith("t48pq,refused,")]
    for e in s:
        if e.get("class") == "register":
            print(int(e.get("type") == "REGISTER_OK"), e.get("tlsgroup", "-"), e.get("tlspq", False), pq[0] if pq else "-")
            return 0
    print("0 - False -")
    return 0


def module_event(c, what, timeout):
    """A t48pq MODULE event whose param starts t48pq,<what>; its data."""
    end = time.time() + timeout
    while time.time() < end:
        for i, e in enumerate(c.events):
            p = e.get("param", "")
            if e.get("type") == "MODULE" and p.startswith("t48pq,") and p.split(",")[1] in what:
                c.events.pop(i)
                return p
        e = c._recv_one(min(0.5, end - time.time()))
        if e and e.get("event"):
            print(f"  {c.name} event {e.get('type')} {e.get('param', '')}".rstrip())
            c.events.append(e)
    return None


def call(d, a, b, want):
    caller, callee = Ctrl(a, f"{d}/{a}/run/ctrl.sock"), Ctrl(b, f"{d}/{b}/run/ctrl.sock")
    caller.events, callee.events = [], []
    # from the caller's account by name, as the shell does with several:
    # without one baresip only dials from an account that is registered
    caller.cmd("dial", b, account=f"sip:{a}@sip.test")
    if want == "refused-out":
        # this call's own refusal: t48pq,call_refused with its id, or its
        # CALL_CLOSED with the send handler's error (EKEYREJECTED, [129])
        out = caller.wait_event("CALL_OUTGOING", 3)
        cid = out.get("id") if out else None
        end, why, closed = time.time() + 8, None, None
        while time.time() < end and not (why and closed):
            e = caller._recv_one(0.5) if not caller.events else caller.events.pop(0)
            if not e or not e.get("event"):
                continue
            print(f"  {a} event {e.get('type')} {e.get('param', '')}".rstrip())
            p = e.get("param", "")
            if e.get("type") == "MODULE" and p.startswith("t48pq,call_refused,") and e.get("id") == cid:
                why = p
                end = min(end, time.time() + 1)   # refused before its INVITE: no CALL_CLOSED follows
            if e.get("type") == "CALL_CLOSED" and e.get("id") == cid:
                closed = p
                if "[129]" in p:
                    why = why or p
            if closed and not why:
                break
        rang = callee.wait_event("CALL_INCOMING", 1)
        print(f"  {a}: {why or 'no refusal of this call'}; {b}: {'rang' if rang else 'never rang'}")
        return 0 if why and not rang and (closed is not None or why.startswith("t48pq,call_refused,")) else 1
    if want == "refused-in":
        m = module_event(callee, ("call_refused",), 8)
        print(f"  {b}: {m or 'no t48pq refusal'}")
        rang = callee.wait_event("CALL_INCOMING", 1)
        closed = caller.wait_event("CALL_CLOSED", 8)
        print(f"  {b}: {'rang' if rang else 'never rang'}; {a}: {'CALL_CLOSED ' + closed.get('param', '') if closed else 'call not closed'}")
        return 0 if m and closed and not rang else 1
    inc = callee.wait_event("CALL_INCOMING", 10)
    if not inc:
        print(f"  {b} saw no incoming call")
        return 1
    callee.cmd("accept")
    ea, eb = caller.wait_event("CALL_ESTABLISHED", 8), callee.wait_event("CALL_ESTABLISHED", 3)
    if not (ea and eb):
        print("  call not established")
        caller.cmd("hangup")
        return 1
    ma, mb = caller.wait_event("CALL_MENC", 3), callee.wait_event("CALL_MENC", 1)
    pq = want == "pq"
    ok = bool(ma and mb)
    # live: the caller's ESTABLISHED (the 2xx came over its connection), the callee's INCOMING
    for who, e in ((a, ea), (b, inc)):
        print(f"  {who} {e.get('type')}: tlsgroup {e.get('tlsgroup', '-')} tlspq {e.get('tlspq', False)}")
        ok = ok and e.get("tlspq", False) is pq
    for c in (caller, callee):
        s = [e for e in sync_events(c) if e.get("class") == "call"]
        g, p, sec = (s[0].get("tlsgroup", "-"), s[0].get("tlspq", False), s[0].get("secure")) if s else ("-", None, None)
        print(f"  {c.name} sync: secure {sec} tlsgroup {g} tlspq {p}")
        ok = ok and sec is True and p is pq
    time.sleep(3)
    caller.cmd("hangup")
    callee.wait_event("CALL_CLOSED", 5)
    time.sleep(0.5)
    for who, path, f0 in ((b, f"{d}/{b}-heard.wav", 440), (a, f"{d}/{a}-heard.wav", 1000)):
        f, rms, _ = tone_hz(path)
        good = f == f0 and rms > 1000
        print(f"  {who} heard {f} Hz, rms {rms:.0f}: {'ok' if good else 'FAIL'}")
        ok = ok and good
    return 0 if ok else 1


def nokey(d, a):
    """A dials uac, which answers RTP/SAVP with no key: the call must not stay up."""
    c = Ctrl(a, f"{d}/{a}/run/ctrl.sock")
    c.events = []
    c.cmd("dial", "uac", account=f"sip:{a}@sip.test")
    est = c.wait_event("CALL_ESTABLISHED", 6)
    closed = c.wait_event("CALL_CLOSED", 4)
    secure = est.get("secure") if est else None
    print(f"  {a}: {'established' if est else 'never established'} (secure {secure});"
          f" {'closed: ' + closed.get('param', '') if closed else 'still up'}")
    if not closed:
        c.cmd("hangup")
    return 0 if closed else 1


def xfer(d, a, b, c3, target):
    """a calls b (quantum-safe only), b answers; a transfers b to target (c3
    answers). b's new call must be up and quantum-safe."""
    A, B, C = (Ctrl(n, f"{d}/{n}/run/ctrl.sock") for n in (a, b, c3))
    for x in (A, B, C):
        x.events = []
    A.cmd("dial", b, account=f"sip:{a}@sip.test")
    if not B.wait_event("CALL_INCOMING", 10):
        print(f"  {b} saw no incoming call")
        return 1
    B.cmd("accept")
    if not A.wait_event("CALL_ESTABLISHED", 8):
        print("  first call not established")
        return 1
    A.cmd("transfer", target)
    inc = C.wait_event("CALL_INCOMING", 10)
    if not inc:
        print(f"  {c3} saw no transferred call")
        return 1
    C.cmd("accept")
    end, est = time.time() + 8, None
    while time.time() < end and not est:
        e = B.wait_event("CALL_ESTABLISHED", end - time.time())
        if e and e.get("peeruri", "").find(c3) >= 0:
            est = e
    ok = bool(est) and est.get("tlspq") is True
    print(f"  {b}'s call to {c3}: {'tlsgroup ' + str(est.get('tlsgroup')) + ' tlspq ' + str(est.get('tlspq')) if est else 'not established'}")
    for x in (A, B, C):
        try:
            x.cmd("hangup")
        except SystemExit:
            pass
    return 0 if ok else 1


def hold(d, a, b):
    """a (quantum-safe only) calls b through a server with no Record-Route:
    a is told the call cannot be held; its hold must not reach b straight."""
    A, B = Ctrl(a, f"{d}/{a}/run/ctrl.sock"), Ctrl(b, f"{d}/{b}/run/ctrl.sock")
    A.events, B.events = [], []
    A.cmd("dial", b, account=f"sip:{a}@sip.test")
    if not B.wait_event("CALL_INCOMING", 10):
        print(f"  {b} saw no call")
        return 1
    B.cmd("accept")
    est = A.wait_event("CALL_ESTABLISHED", 8)
    if not est:
        print(f"  {a}: not established")
        return 1
    lim = module_event(A, ("limited",), 3)
    A.cmd("hold", est.get("id"))
    # the re-INVITE goes to the server over TLS (the account's outbound
    # route), never straight to b: b is never put on hold
    held = B.wait_event("CALL_HOLD", 3)
    print(f"  {a}: {lim or 'not told'}; {b} {'was put on hold' if held else 'never put on hold'}")
    A.cmd("hangup", est.get("id"))
    closed = A.wait_event("CALL_CLOSED", 5)
    return 0 if lim and not held and closed else 1


if __name__ == "__main__":
    if sys.argv[1] == "hold":
        sys.exit(hold(sys.argv[2], sys.argv[3], sys.argv[4]))
    if sys.argv[1] == "reg":
        sys.exit(reg(*sys.argv[2:5]))
    if sys.argv[1] == "nokey":
        sys.exit(nokey(sys.argv[2], sys.argv[3]))
    if sys.argv[1] == "xfer":
        sys.exit(xfer(*sys.argv[2:7]))
    sys.exit(call(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]))
