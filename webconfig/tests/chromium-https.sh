#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# chromium-https.sh BUILD_DIR: does Chromium (BoringSSL) take the page over HTTPS with an ML-DSA
# chain (docs/web.md#https)? A test CA (ML-DSA-87 root, ML-DSA-65 intermediate and leaf) from
# t48-tlstest, its root trusted in a throwaway NSS database, the real t48-web, and Playwright's
# Chromium sent to plain HTTP first, which must send it on to HTTPS. Needs Playwright (NODE_PATH),
# NSS's certutil 3.120 or later (older ones cannot import ML-DSA), and CHROMIUM if Playwright's own
# browser is not installed. Not part of make check.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
O=$(cd "$HERE/../$1" && pwd)
SB=$(cd "$HERE/../../shell/$(basename "$1")" && pwd)
T=$(mktemp -d)
trap 'kill $PID 2>/dev/null; rm -rf "$T"' EXIT
mkdir -p "$T/ca" "$T/https" "$T/config" "$T/home/.pki/nssdb"
"$O/t48-tlstest" mkca "$T/ca" mldsa
"$O/t48-tlstest" issue "$T/ca" "$T/https" mldsa -60 90 ip:127.0.0.1
certutil -N -d "sql:$T/home/.pki/nssdb" --empty-password
certutil -A -d "sql:$T/home/.pki/nssdb" -n t48-test-root -t C,, -i "$T/ca/root.pem"
"$SB/t48-config" --config "$T/config" set access web on
"$O/t48-web" --listen 127.0.0.1:18480 --https-port 18443 --config "$T/config" --state "$T/state" --run "$T/run" \
    --https "$T/https" --apply /bin/true 2> "$T/log" &
PID=$!
for i in $(seq 50); do grep -q "plain HTTP now sends" "$T/log" 2>/dev/null && break; sleep 0.1; done
HOME="$T/home" node "$HERE/chromium-https.js" http://127.0.0.1:18480/
