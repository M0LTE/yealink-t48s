#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Serial ports for apps (API level 8), end to end on this PC without an
# adapter: pseudo-terminals stand in for the adapters (fakeport.py), sysfs is
# a folder laid out as the kernel lays it out (plug.sh), and the simulator runs
# the ports app against them, then the same app without the permission.
#   serial-test.sh BUILD_DIR     (run by make check)
set -e
O=$(cd "$1" && pwd)
cd "$O"
for t in serial noserial; do
    echo "== tests/serial/$t.script"
    rm -rf simdata && mkdir -p simdata/installed
    cp -r extra/ports extra/noports simdata/installed/
    python3 ../tests/serial/fakeport.py simdata 2 & fake=$!
    i=0; until [ -e simdata/ptys-ready ]; do i=$((i + 1)); [ $i -lt 50 ] || { kill $fake; exit 1; }; sleep 0.1; done
    sh ../tests/serial/plug.sh in ttyUSB0 ftdi 0
    app=ports; [ $t = noserial ] && app=noports
    r=0
    T48_SYS=simdata/sys T48_DEV=simdata/dev ./t48-sim --apps simdata/installed:apps --data simdata/appdata --config simdata/config \
        --state simdata/state --app $app --script ../tests/serial/$t.script 2>sim.log || r=$?
    kill $fake; wait $fake 2>/dev/null || true
    cat sim.log
    [ $r = 0 ] || exit 1
done
