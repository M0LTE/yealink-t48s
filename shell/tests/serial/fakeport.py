#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later
# Stand-ins for USB serial adapters, for tests/serial/serial-test.sh: COUNT
# pseudo-terminals, each one's terminal end named in DIR/ptyN, and whatever is
# written to one sent straight back, as a loopback plug would. Runs until killed.
#   fakeport.py DIR COUNT
import os, select, sys, time

d, count = sys.argv[1], int(sys.argv[2])
masters = []
for i in range(count):
    m, s = os.openpty()
    with open(os.path.join(d, "pty%d" % i), "w") as f:
        f.write(os.ttyname(s))
    os.close(s)   # the shell opens it; with nobody on it a read of m fails, which is fine
    masters.append(m)
with open(os.path.join(d, "ptys-ready"), "w"):
    pass
while True:
    r, _, _ = select.select(masters, [], [], 0.05)
    for m in r:
        try:
            data = os.read(m, 4096)
        except OSError:
            time.sleep(0.02)   # nobody has the terminal end open: it reads as an error, again at once
            continue
        if data:
            os.write(m, data)
