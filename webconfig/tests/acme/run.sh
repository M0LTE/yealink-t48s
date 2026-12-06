#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# End-to-end test of the phone's ACME client and HTTPS (issue #112, docs/web.md#https) against a
# real ACME CA that issues ML-DSA certificates: step-ca, in a container with t48-web.
#   sh webconfig/tests/acme/run.sh        from the repository; needs Docker; a few minutes
# The phone's address and a DNS name that resolves back to it are both asked for, the CA checks
# them with HTTP-01 on port 80, and the certificate is then served with X25519MLKEM768. Then the
# clock is moved past two thirds of the certificate's life and the phone renews it.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
if [ "$1" != inside ]; then
    docker build -q -t t48-acme-test "$HERE" >/dev/null
    exec docker run --rm -v "$ROOT:/repo:ro" t48-acme-test sh /repo/webconfig/tests/acme/run.sh inside
fi

fail() { echo "FAIL: $*"; echo "---- t48-web ----"; cat /tmp/web.log 2>/dev/null; echo "---- step-ca ----"; tail -20 /tmp/ca.log; exit 1; }
IP=$(ip -4 -o addr show eth0 | sed 's/.* inet \([0-9.]*\).*/\1/')
# names for the CA and the phone, both this container; reverse and forward through /etc/hosts
printf "127.0.0.1 localhost\n%s phone.example.test ca.example.test\n" "$IP" > /etc/hosts

# ---- the CA ----
mkdir -p /ca && cd /ca
openssl genpkey -algorithm ML-DSA-87 -provparam ml-dsa.output_formats=seed-only -out root.key
openssl req -x509 -key root.key -subj "/O=t48 test only/CN=T48 ACME Test Root" -days 3650 -out root.pem \
    -addext "basicConstraints=critical,CA:TRUE" -addext "keyUsage=critical,keyCertSign,cRLSign"
openssl genpkey -algorithm ML-DSA-65 -provparam ml-dsa.output_formats=seed-only -out int.key
openssl req -new -key int.key -subj "/O=t48 test only/CN=T48 ACME Test Intermediate" -out int.csr
printf 'basicConstraints=critical,CA:TRUE,pathlen:0\nkeyUsage=critical,keyCertSign,cRLSign\n' > int.ext
openssl x509 -req -in int.csr -CA root.pem -CAkey root.key -days 3650 -extfile int.ext -out int.pem 2>/dev/null
cat > ca.json <<JSON
{
  "root": "/ca/root.pem", "crt": "/ca/int.pem", "key": "/ca/int.key",
  "address": ":9000", "dnsNames": ["ca.example.test"],
  "db": {"type": "badgerv2", "dataSource": "/ca/db"},
  "authority": {"provisioners": [{"type": "ACME", "name": "phones"}]},
  "tls": {"minVersion": 1.3, "maxVersion": 1.3}
}
JSON
step-ca ca.json > /tmp/ca.log 2>&1 &
for i in $(seq 100); do curl -sf --cacert root.pem https://ca.example.test:9000/health >/dev/null && break; sleep 0.2; done
curl -sf --cacert root.pem https://ca.example.test:9000/health >/dev/null || fail "the CA did not start"
DIRECTORY=https://ca.example.test:9000/acme/phones/directory

# ---- the phone ----
cp -r /repo/shell /repo/webconfig /repo/libt48 /tmp/ && mkdir -p /tmp/audiod && cp -r /repo/audiod/include /tmp/audiod/
cd /tmp/webconfig && rm -rf build && make -s T48_VERSION=acme-test build/t48-web build/t48-tlstest >/dev/null 2>&1 || fail "build"
make -s -C /tmp/shell build/t48-config >/dev/null 2>&1 || make -s -C /tmp/shell >/dev/null 2>&1 || fail "shell build"
CFG=/tmp/phone/config
mkdir -p $CFG/certs /tmp/phone/run /tmp/phone/state
/tmp/shell/build/t48-config --config $CFG set access web on
/tmp/shell/build/t48-config --config $CFG set access acme "$DIRECTORY"
# the CA's root, added as the owner adds one for SIP
cp /ca/root.pem $CFG/certs/0123456789abcdef.pem
web() {
    /tmp/webconfig/build/t48-web --listen "$IP:80" --https-port 443 --config $CFG --state /tmp/phone/state \
        --run /tmp/phone/run --https /tmp/phone/https --apply /bin/true >> /tmp/web.log 2>&1 &
    WEB=$!
}
status() { grep "^$1=" /tmp/phone/run/status 2>/dev/null | cut -d= -f2; }
web
for i in $(seq 300); do [ "$(status https)" = on ] && break; sleep 0.2; done
[ "$(status https)" = on ] || fail "no certificate from the CA"

# ---- what the phone serves ----
echo "issued:"
openssl x509 -in /tmp/phone/https/current/chain.pem -noout -subject -issuer -dates -ext subjectAltName | sed 's/^/  /'
openssl x509 -in /tmp/phone/https/current/chain.pem -noout -text | grep -q "Public Key Algorithm: ML-DSA-65" || fail "the key is not ML-DSA-65"
openssl x509 -in /tmp/phone/https/current/chain.pem -noout -ext subjectAltName | grep -q "IP Address:$IP" || fail "the address is not in it"
openssl x509 -in /tmp/phone/https/current/chain.pem -noout -ext subjectAltName | grep -q "DNS:phone.example.test" || fail "the DNS name is not in it"
S=$(openssl s_client -connect "$IP:443" -servername phone.example.test -verify_hostname phone.example.test -CAfile /ca/root.pem </dev/null 2>/dev/null)
echo "$S" | grep -E "^(Protocol|Negotiated TLS1.3 group|Peer signature type|Verify return code)" | sed 's/^/  /'
echo "$S" | grep -q "Negotiated TLS1.3 group: X25519MLKEM768" || fail "not X25519MLKEM768"
echo "$S" | grep -q "Peer signature type: mldsa65" || fail "the handshake is not signed with ML-DSA-65"
echo "$S" | grep -q "Verify return code: 0 (ok)" || fail "the chain does not verify against the root"
code=$(curl -s -o /dev/null -w '%{http_code}' --cacert /ca/root.pem https://phone.example.test/)
[ "$code" = 200 ] || fail "curl over HTTPS: $code"
loc=$(curl -s -o /dev/null -w '%{redirect_url}' http://phone.example.test/access)
[ "$loc" = https://phone.example.test/access ] || fail "plain HTTP did not send curl to HTTPS: $loc"
grep -q "^source=acme$" /tmp/phone/https/state || fail "state"
echo "  curl: 200 over HTTPS; plain HTTP -> $loc"

# ---- renewal: two thirds of its life gone ----
FIRST=$(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -serial)
END=$(date -d "$(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -enddate | cut -d= -f2)" +%s)
START=$(date -d "$(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -startdate | cut -d= -f2)" +%s)
kill $WEB; wait $WEB 2>/dev/null || true
T48_NOW=$((END - (END - START) / 4)) web
for i in $(seq 300); do
    [ "$(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -serial 2>/dev/null)" != "$FIRST" ] && break; sleep 0.2
done
[ "$(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -serial)" != "$FIRST" ] || fail "not renewed"
echo "renewed: $(openssl x509 -in /tmp/phone/https/current/chain.pem -noout -serial)"
kill $WEB
echo "---- t48-web ----"
cat /tmp/web.log
echo "ACME end-to-end test passed"
