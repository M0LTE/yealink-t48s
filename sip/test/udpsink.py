#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
"""A black hole for one UDP port, for sip/test/e2e-test.sh (docs/e2e.md): the
test's Kamailio points a far end's RTP here, so its DTLS never arrives, and
this counts what the far end sent anyway. RTP and RTCP start with a byte
from 128 to 191, DTLS with one from 20 to 63 (RFC 7983).

    udpsink.py PORT FILE      FILE gets {"rtp": n, "dtls": n, "other": n},
                              rewritten after each packet"""
import json, socket, sys

s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", int(sys.argv[1])))
n = {"rtp": 0, "dtls": 0, "other": 0}
json.dump(n, open(sys.argv[2], "w"))
while True:
    d, _ = s.recvfrom(4096)
    b = d[0] if d else 0
    n["rtp" if 128 <= b <= 191 else "dtls" if 20 <= b <= 63 else "other"] += 1
    json.dump(n, open(sys.argv[2], "w"))
