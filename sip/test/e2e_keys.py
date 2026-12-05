#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""The remembered keys at their limit, for sip/test/e2e-test.sh
(docs/e2e.md): 1000 addresses of 255 characters each, through t48e2e's own
commands. A page at a time, so one t48ctrl answer stays small; the link must
still answer afterwards, and a 255-character address must be forgettable.

    e2e_keys.py DIR seed     write alice's peers file: 1000 long addresses
    e2e_keys.py DIR check    alice must be running and registered
"""
import os
import sys
from ctrl import Ctrl


def contact(i):
    return "sip:" + "x" * 235 + "%04d@example.org" % i


def seed(w):
    d = os.path.join(w, "alice-e2e")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "peers"), "w") as f:
        for i in range(1000):
            f.write("%s mldsa65 %s 1765022400\n" % (contact(i), "ab" * 32))


def main():
    w, what = sys.argv[1], sys.argv[2]
    if what == "seed":
        seed(w)
        return 0
    c = Ctrl("alice", os.path.join(w, "alice", "run", "ctrl.sock"))
    c.events = []
    ok = True

    def check(cond, text):
        nonlocal ok
        print(("PASS " if cond else "FAIL ") + text)
        ok = ok and bool(cond)

    total = -1
    for off in range(0, 1000, 100):
        r = c.cmd("e2e_keys", "%d 100" % off)
        recs = [x for x in r["data"].split(";") if x]
        head = recs[0] if recs and recs[0].startswith("total=") else ""
        if head:
            total = int(head[6:])
        check(r["ok"] and total == 1000 and len(recs) - (1 if head else 0) == 100,
              "page at %d: 100 of 1000" % off)
    r = c.cmd("e2e_keys", "0 100")
    recs = [x for x in r["data"].split(";") if x and not x.startswith("total=")]
    first = recs[0].split()[0] if recs else ""
    check(len(first) == 255, "the newest is 255 characters (%d)" % len(first))
    r = c.cmd("e2e_forget", first)
    check(r["ok"], "the 255-character address is forgotten")
    r = c.cmd("e2e_keys", "0 1")
    recs = [x for x in r["data"].split(";") if x]
    total = int(recs[0][6:]) if recs and recs[0].startswith("total=") else -1
    check(total == 999, "999 left (%d)" % total)
    check("OK" in c.cmd("reginfo")["data"], "the control socket still answers")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
