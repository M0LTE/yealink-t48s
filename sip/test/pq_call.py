#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""Checks for sip/test/pq-test.sh (docs/sip.md#quantum-safe), over t48ctrl.

    pq_call.py reg DIR NAME
        prints the account's registration as a caught-up client sees it:
        "registered tlsgroup tlspq refusal", e.g. "1 X25519MLKEM768 True -",
        "0 - False t48pq,refused,x25519"
    pq_call.py call DIR CALLER CALLEE pq|classic|refused-out|refused-in
        CALLER dials CALLEE by number; CALLEE answers if it rings.
        pq: established, SRTP, and both sides' call events and a fresh
            sync say tlspq true; tones heard
        classic: established, SRTP, tlspq false on both sides
        refused-out: CALLER is told t48pq,call_refused or t48pq,refused and
            its call closes; CALLEE never rings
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


def reg(d, name):
    c = Ctrl(name, f"{d}/{name}/run/ctrl.sock")
    c.events = []
    s = sync_events(c)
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
        m = module_event(caller, ("call_refused", "refused"), 8)
        print(f"  {a}: {m or 'no t48pq refusal'}")
        closed = caller.wait_event("CALL_CLOSED", 8)
        print(f"  {a}: {'CALL_CLOSED ' + closed.get('param', '') if closed else 'call not closed'}")
        rang = callee.wait_event("CALL_INCOMING", 1)
        print(f"  {b}: {'rang' if rang else 'never rang'}")
        return 0 if m and closed and not rang else 1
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


if __name__ == "__main__":
    if sys.argv[1] == "reg":
        sys.exit(reg(sys.argv[2], sys.argv[3]))
    sys.exit(call(sys.argv[2], sys.argv[3], sys.argv[4], sys.argv[5]))
