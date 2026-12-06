#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Quantum-safe calls (docs/sip.md#quantum-safe). As tls-test.sh: the test
# Kamailio on TLS 5061 with a certificate for sip.test and alias.test from
# CAs made here (an ML-DSA chain unless a test says otherwise), a DNS server
# on loopback, accounts through t48-sip with the CAs as added roots. The server's TLS is OpenSSL's default (the
# post-quantum X25519MLKEM768 first) or narrowed through an OpenSSL config
# file of its own: classic groups only, TLS 1.2 only, or one group the
# phone sends no key share for, so that the server asks again
# (HelloRetryRequest).
#
#   1. post-quantum server: registration and calls both ways are
#      quantum-safe, also with the ARM binary under qemu-arm; a BYE to the
#      server's Record-Route by address goes over the same connection; a far-end
#      transfer to an address over UDP still goes through the server (whose
#      Record-Route carries it), and is quantum-safe; an answer or early
#      media of RTP/SAVP with no key ends the call and no RTP reaches the far
#      end; calls in with a good key, a short key, or over UDP; an offer in
#      the call over UDP, in a call in to an alias (found by its Call-ID,
#      also one of 300 characters); a server with no Record-Route: told, and
#      the hold never reaches the far end
#   2. classic server (an ML-DSA chain, so the key exchange alone decides):
#      the log names the group used; mode off as before; quantum-safe only refused before
#      any SIP is sent, a late client told why, a call out refused; two
#      accounts under two names at one address get a connection and a
#      check each; a certificate for one name only: the other account's own
#      handshake fails its name check; an account whose server is given by
#      address, quantum-safe only, does not ride on that connection, also
#      after a retry, nor does its call to a URI with ;tag=x
#   3. TLS 1.2 only; secp384r1 only (a retry, classic); SecP256r1MLKEM768
#      only (a retry, post-quantum, with OpenSSL 4.1)
#   4. quantum-safe only with UDP, TCP or DTLS-SRTP: the account is not used
#   5. a post-quantum key exchange, but the server's chain not all ML-DSA:
#      RSA under P-256, P-384 alone, an ML-DSA leaf under an RSA
#      intermediate, under a DSA root, and under a DSA intermediate with an
#      ML-DSA root. Not quantum-safe, and logged as what it is; quantum-safe
#      only refused before any SIP is sent; a call with mode off is not
#      shown quantum-safe
#
#   sip/test/pq-test.sh        in the sip/Dockerfile container, after
#                              sip/build.sh and TARGET=host sip/build.sh.
#                              About 5 minutes.
#
# No key here is a real one: each run makes its own, for 127.0.0.1 only.
set -e
SIP=$(cd "$(dirname "$0")/.." && pwd)
T=${T:-$HOME/src-build/t48s}
HOST_BARESIP=${HOST_BARESIP:-$T/sip-host/bin/baresip}
ARM_BARESIP=${ARM_BARESIP:-$T/sip-arm/bin/baresip}
W=/tmp/t48-sip-test     # kamailio.cfg reads its tls.cfg from here
DNSPORT=5353
rm -rf $W/* && mkdir -p $W
FAILS=0
PIDS=
KAM=
UAC=
cleanup() { kill $PIDS $KAM $DNS $UAC 2>/dev/null || true; }
trap cleanup EXIT
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; FAILS=$((FAILS + 1)); }
check() { if eval "$2"; then pass "$1"; else fail "$1"; fi; }

echo "== test CAs and certificates, made now (test only)"
cd $W
# root NAME KEY: a self-signed CA, added as a root the owner trusts
root() {
    openssl req -x509 -newkey $2 -nodes -days 2 -keyout $1.key -out $1.pem \
        -subj "/O=t48 test only/CN=t48 test $1" \
        -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign 2>/dev/null
    mkdir -p certs && cp $1.pem certs/test-$1.pem
}
# issue NAME KEY ISSUER ca|leaf [SAN]: a certificate signed by ISSUER's key, a
# leaf for sip.test and alias.test unless SAN says otherwise
issue() {
    openssl req -newkey $2 -nodes -keyout $1.key -out $1.csr -subj "/CN=$1" 2>/dev/null
    if [ $4 = ca ]; then
        printf 'basicConstraints=critical,CA:TRUE\nkeyUsage=critical,keyCertSign\n' > $1.ext
    else
        printf 'subjectAltName=%s\nextendedKeyUsage=serverAuth\n' "${5:-DNS:sip.test,DNS:alias.test}" > $1.ext
    fi
    openssl x509 -req -in $1.csr -CA $3.pem -CAkey $3.key -CAcreateserial -days 2 \
        -extfile $1.ext -out $1.pem 2>/dev/null
}
# the server's chains: certificate files the server sends (leaf, then intermediate)
#   mldsa  ML-DSA-65 leaf, ML-DSA-65 intermediate, ML-DSA-87 root: quantum-safe
#   rsa    RSA-2048 leaf under a P-256 root, as most providers
#   p384   P-384 leaf under a P-384 root: a stopgap, not quantum-safe
#   mixed  ML-DSA-65 leaf under an RSA-3072 intermediate under the ML-DSA-87 root
#   dsaroot   ML-DSA-65 leaf under a DSA-2048 root
#   dsaint    ML-DSA-65 leaf under a DSA-2048 intermediate under the ML-DSA-87 root
#   onename   the mldsa chain, its leaf for sip.test only
root mldsa-root ML-DSA-87
issue mldsa-int ML-DSA-65 mldsa-root ca
issue mldsa-leaf ML-DSA-65 mldsa-int leaf
cat mldsa-leaf.pem mldsa-int.pem > mldsa.crt && cp mldsa-leaf.key mldsa.key
root p256-root "ec -pkeyopt ec_paramgen_curve:P-256"
issue rsa-leaf rsa:2048 p256-root leaf
cp rsa-leaf.pem rsa.crt && cp rsa-leaf.key rsa.key
root p384-root "ec -pkeyopt ec_paramgen_curve:P-384"
issue p384-leaf "ec -pkeyopt ec_paramgen_curve:P-384" p384-root leaf
cp p384-leaf.pem p384.crt && cp p384-leaf.key p384.key
issue rsa-int rsa:3072 mldsa-root ca
issue mixed-leaf ML-DSA-65 rsa-int leaf
cat mixed-leaf.pem rsa-int.pem > mixed.crt && cp mixed-leaf.key mixed.key
openssl genpkey -genparam -algorithm DSA -pkeyopt dsa_paramgen_bits:2048 -out dsa.param 2>/dev/null
root dsa-root dsa:dsa.param
issue dsaroot-leaf ML-DSA-65 dsa-root leaf
cp dsaroot-leaf.pem dsaroot.crt && cp dsaroot-leaf.key dsaroot.key
issue dsa-int dsa:dsa.param mldsa-root ca
issue dsaint-leaf ML-DSA-65 dsa-int leaf
cat dsaint-leaf.pem dsa-int.pem > dsaint.crt && cp dsaint-leaf.key dsaint.key
issue onename-leaf ML-DSA-65 mldsa-int leaf DNS:sip.test
cat onename-leaf.pem mldsa-int.pem > onename.crt && cp onename-leaf.key onename.key
# the server's TLS, narrowed: OpenSSL's own config, read by Kamailio's TLS module
for g in classic:x25519:secp256r1 p384:secp384r1 p256mlkem:SecP256r1MLKEM768; do
    printf 'openssl_conf = conf\n[conf]\nssl_conf = ssl\n[ssl]\nsystem_default = groups\n[groups]\nGroups = %s\n' \
        "${g#*:}" > ${g%%:*}.cnf
done
cd - >/dev/null

# kam_start GROUPS [DEFINES]: GROUPS pq | classic | tls12 | p384 | p256mlkem; the
# certificate chain $CHAIN (mldsa unless set), then kamailio.cfg defines (NO_RR)
kam_start() {
    method=TLSv1.2+; [ "$1" = tls12 ] && method=TLSv1.2
    chain=${CHAIN:-mldsa}
    cat > $W/tls.cfg <<EOF
[server:default]
method = $method
verify_certificate = no
require_certificate = no
certificate = $W/$chain.crt
private_key = $W/$chain.key

[client:default]
verify_certificate = no
require_certificate = no
EOF
    conf=; [ -f $W/$1.cnf ] && conf=$W/$1.cnf
    defs=; shift; for d in "$@"; do defs="$defs -A $d"; done
    OPENSSL_CONF=$conf kamailio -f "$SIP/test/kamailio.cfg" -A WITH_TLS -A UAC_TRUSTED $defs -DD -E -Y $W -w $W >$W/kamailio.log 2>&1 &
    KAM=$!
    sleep 1
}
kam_stop() { kill $KAM 2>/dev/null || true; wait $KAM 2>/dev/null || true; KAM=; }

python3 "$SIP/test/dns.py" $DNSPORT SRV:_sips._tcp.sip.test=0,0,5061,sip.test A:sip.test=127.0.0.1 \
    SRV:_sips._tcp.alias.test=0,0,5061,alias.test A:alias.test=127.0.0.1 &
DNS=$!

# account FILE USER DOMAIN TRANSPORT SRTP PQONLY
account() {
    printf 'user=%s\npassword=test-only-%s\ndomain=%s\ntransport=%s\nregister_seconds=60\nmwi=off\nsrtp=%s\nquantum_safe_only=%s\n' \
        "$2" "$2" "$3" "$4" "$5" "$6" > $1
}
# start NAME: t48-sip for the settings files in NAME's folder
start() {
    d=$W/$1
    T48_SIP_SETTINGS=$d/sip T48_SIP_CONFIG=$d/config.in T48_SIP_RUN=$d/run BARESIP=$d/baresip \
        T48_SIP_CERTS=$W/certs "$SIP/t48-sip" -c >$d/log 2>&1 &
    PIDS="$PIDS $!"
}
# prepare NAME BINARY PORT TONE: its folder, config and binary
prepare() {
    d=$W/$1
    rm -rf $d && mkdir -p $d
    sed -e "s|^sip_listen.*|sip_listen\t\t127.0.0.1:$3|" \
        -e "s|^rtp_ports.*|rtp_ports\t\t$(( ($3 - 5090) * 100 + 30000 ))-$(( ($3 - 5090) * 100 + 30099 ))|" \
        -e "s|^audio_source.*|audio_source\t\tausine,$4|" \
        -e "s|^audio_player.*|audio_player\t\taufile,$W/$1-heard.wav|" \
        "$SIP/config/config" > $d/config.in
    printf 'net_interface\t\t127.0.0.1\ndns_server\t\t127.0.0.1:%s\n' $DNSPORT >> $d/config.in
    case "$2" in *sip-arm*) BIN="qemu-arm $2" ;; *) BIN=$2 ;; esac
    printf '#!/bin/sh\nexec %s "$@"\n' "$BIN" > $d/baresip
    chmod +x $d/baresip
}
# instance NAME BINARY PORT TONE TRANSPORT SRTP PQONLY: one account, NAME@sip.test
instance() {
    prepare "$1" "$2" "$3" "$4"
    account $W/$1/sip "$1" sip.test "$5" "$6" "$7"
    start "$1"
}
stop() { kill $PIDS 2>/dev/null || true; wait $PIDS 2>/dev/null || true; PIDS=; }
regline() { PYTHONPATH="$SIP/test" python3 "$SIP/test/pq_call.py" reg $W "$@" 2>/dev/null || echo "0 - False -"; }
# wait until NAME's accounts (COUNT, default 1) have registered or failed (at most 20 s)
settle() {
    i=0
    until [ "$(grep -c "200 OK\|Register:" $W/$1/log 2>/dev/null)" -ge "${2:-1}" ]; do
        i=$((i + 1)); [ $i -lt 80 ] || break; sleep 0.25
    done
}
pq_call() { PYTHONPATH="$SIP/test" python3 "$SIP/test/pq_call.py" "$@"; }
uac() { PYTHONPATH="$SIP/test" python3 "$SIP/test/uac.py" "$@"; }
seen() { grep -c "$2" $W/$1/log || true; }

echo "== 1. post-quantum server"
kam_start pq
instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
instance bob "$HOST_BARESIP" 5093 1000 tls compulsory on
settle alice; settle bob
ra=$(regline alice); rb=$(regline bob)
echo "  alice: $ra"; echo "  bob: $rb"
grep -h "t48pq: TLS to" $W/alice/log | head -1 | sed 's/^/  log: /'
check "registered over a post-quantum key exchange (mode off)" '[ "$ra" = "1 X25519MLKEM768 True -" ]'
check "registered over a post-quantum key exchange (quantum-safe only)" '[ "$rb" = "1 X25519MLKEM768 True -" ]'
check "the log names the key exchange and the server's chain" \
    '[ "$(seen alice "t48pq: TLS to sip.test (127.0.0.1:5061): X25519MLKEM768, server ML-DSA-65 under ML-DSA-87, quantum-safe$")" -ge 1 ]'
check "quantum-safe only: every request goes through the server over TLS" 'grep -q ";outbound=\"sip:sip.test;transport=tls\"" $W/bob/run/accounts'
echo "-- alice calls bob"
if pq_call call $W alice bob pq; then pass "a call to a quantum-safe only account: SRTP, quantum-safe both sides"; else fail "a call to a quantum-safe only account: SRTP, quantum-safe both sides"; fi
stop
echo "-- bob (quantum-safe only, SRTP Off, so Compulsory) calls alice"
instance bob "$HOST_BARESIP" 5093 440 tls off on
instance alice "$HOST_BARESIP" 5091 1000 tls compulsory off
settle alice; settle bob
if pq_call call $W bob alice pq; then pass "a call from a quantum-safe only account: quantum-safe"; else fail "a call from a quantum-safe only account: quantum-safe"; fi
# bob's BYE follows the server's Record-Route, which names it by address
# (127.0.0.1): inside the dialog it goes over the connection checked for sip.test
check "a request inside the call to the server's Record-Route by address: over the same connection" \
    'grep -q "dialog request BYE bob -> alice from 127.0.0.1 (tls)" $W/kamailio.log && [ "$(seen bob "TLS to")" = 1 ]'
stop
if command -v qemu-arm >/dev/null && [ -x "$ARM_BARESIP" ]; then
    echo "-- the ARM binary under qemu-arm, quantum-safe only, calls alice"
    instance bob "$ARM_BARESIP" 5093 440 tls compulsory on
    instance alice "$HOST_BARESIP" 5091 1000 tls compulsory off
    settle alice; settle bob
    rb=$(regline bob); echo "  bob (ARM): $rb"
    check "ARM: registered over X25519MLKEM768" '[ "$rb" = "1 X25519MLKEM768 True -" ]'
    if pq_call call $W bob alice pq; then pass "ARM: a quantum-safe call"; else fail "ARM: a quantum-safe call"; fi
    stop
fi
echo "-- alice transfers bob (quantum-safe only) to carol's own address over UDP"
instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
instance bob "$HOST_BARESIP" 5093 1000 tls compulsory on
instance carol "$HOST_BARESIP" 5095 440 udp compulsory off
settle alice; settle bob; settle carol
if pq_call xfer $W alice bob carol "sip:carol@127.0.0.1:5095;transport=udp"; then
    pass "a far-end transfer goes through the server, and is quantum-safe"; else fail "a far-end transfer goes through the server, and is quantum-safe"; fi
grep -h "t48pq: .*refused" $W/bob/log | head -2 | sed 's/^/  log: /'
stop
echo "-- bob (quantum-safe only) calls a far end that answers RTP/SAVP with no key"
instance bob "$HOST_BARESIP" 5093 440 tls compulsory on
settle bob
check "quantum-safe only: SRTP that sends nothing until it is up" 'grep -q ";mediaenc=srtp-pq" $W/bob/run/accounts'
uac answer 5080 savp-nokey hold=6 > $W/uac.log 2>&1 &
UAC=$!
if pq_call nokey $W bob; then pass "an answer with no SRTP key does not stay up"; else fail "an answer with no SRTP key does not stay up"; fi
wait $UAC 2>/dev/null || true; UAC=
grep -h "rtp in" $W/uac.log | sed 's/^/  uac: /'
check "an answer with no key: t48pq ended it, and no RTP reached the far end" \
    '[ "$(seen bob "refused: no usable SRTP key")" -ge 1 ] && grep -qx "rtp in 0" $W/uac.log'
echo "-- bob (quantum-safe only) calls a far end whose early media (183) has no key"
uac answer 5080 savp-nokey early183 hold=6 > $W/uac183.log 2>&1 &
UAC=$!
if pq_call nokey $W bob; then pass "early media with no key: the call is given up"; else fail "early media with no key: the call is given up"; fi
wait $UAC 2>/dev/null || true; UAC=
grep -h "rtp in\|CANCEL" $W/uac183.log | sed 's/^/  uac: /'
check "early media with no key: no RTP reached the far end" 'grep -qx "rtp in 0" $W/uac183.log'
echo "-- calls in to bob (quantum-safe only)"
uac call sip:bob@127.0.0.1:5060 5080 crypto=good answer-after=$W/bob/run/ctrl.sock hold=2 > $W/uac-in.log 2>&1 || true
check "a call in through the server with a good key: answered" 'grep -q "^got 200" $W/uac-in.log && grep -q "^bye 200" $W/uac-in.log'
uac call sip:bob@127.0.0.1:5060 5080 crypto=badlen > $W/uac-bad.log 2>&1 || true
check "a call in with a key of the wrong length: refused before it rings" \
    'grep -q "^got 488" $W/uac-bad.log && [ "$(seen bob "incoming call from sip:uac@127.0.0.1:5080 refused: no usable SRTP key")" = 1 ]'
uac call sip:bob@127.0.0.1:5060 5080 crypto=badfirst > $W/uac-bad2.log 2>&1 || true
check "a call in whose first usable SRTP line has a short key, and a good one after it: refused before it rings" \
    'grep -q "^got 488" $W/uac-bad2.log && [ "$(seen bob "incoming call from sip:uac@127.0.0.1:5080 refused: no usable SRTP key")" = 2 ]'
uac call sip:bob@127.0.0.1:5093 5080 crypto=good > $W/uac-udp.log 2>&1 || true
check "a call in straight to the phone over UDP: refused before it rings" \
    'grep -q "^got 488" $W/uac-udp.log && [ "$(seen bob "incoming call from sip:uac@127.0.0.1:5080 refused: no TLS")" = 1 ]'
echo "-- a call in whose To is an alias, not the account; the far end offers again in it, straight to the phone over UDP"
uac call sip:bob@127.0.0.1:5060 5080 crypto=good to=sip:alias@sip.test answer-after=$W/bob/run/ctrl.sock \
    refresh=reinvite refresh-to=127.0.0.1:5093 hold=6 > $W/uac-re.log 2>&1 || true
grep "refresh\|BYE\|hung up" $W/uac-re.log | sed 's/^/  uac: /'
grep -ho "t48pq: .*refused.*" $W/bob/log | sort -u | head -3 | sed 's/^/  log: /'
check "an offer in the call over UDP: the call is found by its Call-ID, our keys are not sent, and the call ends" \
    '[ "$(seen bob "response 200 to ? (127.0.0.1:5080) refused: UDP")" -ge 1 ] && grep -q "got BYE\|far end hung up" $W/uac-re.log'
echo "-- the same with a Call-ID of 300 characters"
uac call sip:bob@127.0.0.1:5060 5080 crypto=good to=sip:alias@sip.test callid=long answer-after=$W/bob/run/ctrl.sock \
    refresh=reinvite refresh-to=127.0.0.1:5093 hold=6 > $W/uac-re2.log 2>&1 || true
check "an offer in the call over UDP, a long Call-ID: found all the same, our keys are not sent, and the call ends" \
    '[ "$(seen bob "response 200 to ? (127.0.0.1:5080) refused: UDP")" -ge 2 ] && grep -q "got BYE\|far end hung up" $W/uac-re2.log'
stop
kam_stop

echo "-- a server with no Record-Route: bob (quantum-safe only) calls alice"
kam_start pq NO_RR
instance bob "$HOST_BARESIP" 5093 440 tls compulsory on
instance alice "$HOST_BARESIP" 5091 1000 udp compulsory off
settle alice; settle bob
# In-call requests go straight to alice's Contact, on the call's own transport, TLS: alice
# takes no TLS on that port, so the connection fails before any request is sent; were it
# a TLS connection that is not quantum-safe, t48pq would refuse the request
if pq_call hold $W bob alice; then pass "no Record-Route: told, and the hold never reached alice"; else fail "no Record-Route: told, and the hold never reached alice"; fi
grep -ho "t48pq: .*" $W/bob/log | grep -v "TLS to" | sort -u | head -3 | sed 's/^/  log: /'
check "no Record-Route: the re-INVITE did not go through the server, nor over UDP" \
    '! grep -q "dialog request INVITE" $W/kamailio.log && [ "$(seen bob "refused: UDP")" = 0 ]'
stop
kam_stop

echo "== 2. classic server (x25519 and P-256 only)"
kam_start classic
instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
instance bob "$HOST_BARESIP" 5093 1000 tls compulsory on
settle alice; settle bob
ra=$(regline alice); rb=$(regline bob)
echo "  alice: $ra"; echo "  bob: $rb"
grep -h "t48pq: .*refused\|Register:" $W/bob/log | head -2 | sed 's/^/  log: /'
check "mode off: registered over x25519, not quantum-safe" '[ "$ra" = "1 x25519 False -" ]'
check "a classic server still connects, and the log names its group" \
    '[ "$(seen alice "TLS to sip.test (127.0.0.1:5061): x25519, server ML-DSA-65 under ML-DSA-87, not quantum-safe: classical key exchange$")" -ge 1 ]'
check "quantum-safe only: not registered" '[ "${rb%% *}" = 0 ]'
check "quantum-safe only: a client that arrives later is told why" '[ "${rb##* }" = t48pq,refused,x25519 ]'
check "quantum-safe only: refused before anything was sent, with the reason" \
    '[ "$(seen bob "REGISTER to sip.test (127.0.0.1:5061) refused: x25519, not quantum-safe")" -ge 1 ] && ! grep -q "REGISTER bob" $W/kamailio.log'
echo "-- bob (quantum-safe only) calls alice"
if pq_call call $W bob alice refused-out; then pass "quantum-safe only: a call out to a classic server is refused"; else fail "quantum-safe only: a call out to a classic server is refused"; fi
stop
echo "-- mode off: alice calls bob as before (bob mode off too)"
instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
instance bob "$HOST_BARESIP" 5093 1000 tls compulsory off
settle alice; settle bob
if pq_call call $W alice bob classic; then pass "mode off, classic server: an SRTP call as before, not quantum-safe"; else fail "mode off, classic server: an SRTP call as before, not quantum-safe"; fi
stop
echo "-- one baresip, two accounts on one server under two names: dave@alias.test (mode off), erin@sip.test (quantum-safe only)"
prepare dave "$HOST_BARESIP" 5097 440
account $W/dave/sip dave alias.test tls compulsory off
account $W/dave/sip2 erin sip.test tls compulsory on
start dave
settle dave 2
rd=$(regline dave sip:dave@alias.test); re=$(regline dave sip:erin@sip.test)
echo "  dave: $rd"; echo "  erin: $re"
grep -h "t48pq: " $W/dave/log | head -4 | sed 's/^/  log: /'
check "two names at one address: a connection and a check each, and the quantum-safe only one refused" \
    '[ "$rd" = "1 x25519 False -" ] && [ "${re%% *}" = 0 ] && [ "$(seen dave "TLS to alias.test")" = 1 ] && [ "$(seen dave "TLS to sip.test")" = 1 ] && ! grep -q "REGISTER erin" $W/kamailio.log'
stop
kam_stop
echo "-- a post-quantum server whose certificate names sip.test only: dave@sip.test (quantum-safe only), erin@alias.test (mode off)"
CHAIN=onename kam_start pq
prepare dave "$HOST_BARESIP" 5097 440
account $W/dave/sip dave sip.test tls compulsory on
account $W/dave/sip2 erin alias.test tls compulsory off
start dave
settle dave 2
rd=$(regline dave sip:dave@sip.test); re=$(regline dave sip:erin@alias.test)
echo "  dave: $rd"; echo "  erin: $re"
grep -h "t48pq: TLS\|TLS.*certificate\|alias.test" $W/dave/log | sort -u | head -4 | sed 's/^/  log: /'
check "a certificate for one name: that account quantum-safe, the other gets its own handshake, which fails its name check" \
    '[ "$rd" = "1 X25519MLKEM768 True -" ] && [ "${re%% *}" = 0 ] && [ "$(seen dave "TLS to alias.test")" = 0 ] && ! grep -q "REGISTER erin" $W/kamailio.log'
stop
echo "-- the same server: dave@sip.test, and erin@127.0.0.1 (quantum-safe only, its server given by address)"
prepare dave "$HOST_BARESIP" 5097 440
account $W/dave/sip dave sip.test tls compulsory on
account $W/dave/sip2 erin 127.0.0.1 tls compulsory on
start dave
settle dave 2
: > $W/uareg.log
# a retry now, with dave's connection to the same address open, rather than
# waiting out the back-off
PYTHONPATH="$SIP/test" python3 -c '
import sys
from ctrl import Ctrl
c = Ctrl("dave", sys.argv[1])
c.events = []
print(c.cmd("uareg", "60", account="sip:erin@127.0.0.1"))
' $W/dave/run/ctrl.sock >> $W/uareg.log 2>&1 || true
i=0; until [ "$(grep -c "erin@127.0.0.1.*Register:\|erin@127.0.0.1.*200 OK" $W/dave/log)" -ge 2 ] || [ $i -ge 40 ]; do i=$((i + 1)); sleep 0.25; done
rd=$(regline dave sip:dave@sip.test); re=$(regline dave sip:erin@127.0.0.1)
echo "  dave: $rd"; echo "  erin: $re"
sed 's/^/  ctrl: /' $W/uareg.log
grep -h "erin@127.0.0.1" $W/dave/log | grep -i "regist\|t48pq" | sort -u | head -4 | sed 's/^/  log: /'
check "a server given by address does not ride on another name's connection, also after a retry" \
    '[ "$rd" = "1 X25519MLKEM768 True -" ] && [ "${re%% *}" = 0 ] && [ "$(echo "$re" | cut -d" " -f3)" = False ] && [ "$(grep -c "erin@127.0.0.1.*Register:" $W/dave/log)" -ge 2 ] && ! grep -q "REGISTER erin" $W/kamailio.log'
# erin calls an address whose URI carries ;tag=x: a URI parameter, not the To
# header's tag, so not inside a dialog, and the INVITE with its keys must get
# its own handshake (which fails) rather than dave's connection
mis=$(grep -c "IP address mismatch" $W/dave/log || true)
PYTHONPATH="$SIP/test" python3 -c '
import sys, time
from ctrl import Ctrl
c = Ctrl("dave", sys.argv[1])
c.events = []
print(c.cmd("dial", "sip:bob@127.0.0.1;tag=x", account="sip:erin@127.0.0.1"))
end = time.time() + 8
while time.time() < end:
    e = c._recv_one(end - time.time())
    if e is None:
        break
    if e.get("type") in ("CALL_CLOSED", "MODULE"):
        print(e.get("type"), e.get("param"))
        if e.get("type") == "CALL_CLOSED":
            break
' $W/dave/run/ctrl.sock > $W/tagdial.log 2>&1 || true
sed 's/^/  ctrl: /' $W/tagdial.log
check "a dialled URI with ;tag=x is outside a dialog: its own handshake, refused, nothing reached the server" \
    'grep -q "^CALL_CLOSED" $W/tagdial.log && [ "$(grep -c "IP address mismatch" $W/dave/log)" -gt "$mis" ] && ! grep -q "erin" $W/kamailio.log'
stop
kam_stop

echo "== 3. TLS 1.2 only, and servers that ask for another key share"
# SecP256r1MLKEM768 is post-quantum. OpenSSL 4.1 lists it among the groups the
# phone offers but sends no key share for it, so the server asks again
# (HelloRetryRequest): a retry, and post-quantum (3.6 did not list it: no
# connection)
for m in "tls12|1 x25519 False -|0 - False t48pq,refused,x25519" \
         "p384|1 secp384r1 False -|0 - False t48pq,refused,secp384r1" \
         "p256mlkem|1 SecP256r1MLKEM768 True -|1 SecP256r1MLKEM768 True -"; do
    mode=${m%%|*}; rest=${m#*|}; want_a=${rest%%|*}; want_b=${rest#*|}
    # ML-DSA has no TLS 1.2; these two are classic anyway
    CHAIN=; [ $mode = tls12 ] || [ $mode = p384 ] && CHAIN=rsa
    CHAIN=$CHAIN kam_start $mode
    instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
    instance bob "$HOST_BARESIP" 5093 1000 tls compulsory on
    settle alice; settle bob
    ra=$(regline alice); rb=$(regline bob)
    echo "  $mode: alice $ra; bob $rb"
    check "$mode: mode off \"$want_a\", quantum-safe only \"$want_b\"" '[ "$ra" = "$want_a" ] && [ "$rb" = "$want_b" ]'
    stop
    kam_stop
done

echo "== 4. quantum-safe only over UDP or TCP, or with DTLS-SRTP"
kam_start pq
for c in "udp compulsory" "tcp optional" "tls dtls"; do
    set -- $c
    instance carol "$HOST_BARESIP" 5095 440 $1 $2 on
    # the only account, so t48-sip stops at once: wait for it, up to 10 s
    i=0; while kill -0 $! 2>/dev/null && [ $i -lt 40 ]; do i=$((i + 1)); sleep 0.25; done
    grep -h "quantum-safe" $W/carol/log | sed 's/^/  log: /'
    check "quantum-safe only, transport $1, SRTP $2: the account is not used" \
        '[ "$(seen carol "quantum-safe only needs .*; account not used")" = 1 ] && [ ! -S $W/carol/run/ctrl.sock ]'
    stop
done
kam_stop

echo "== 5. a post-quantum key exchange, a server chain that is not all ML-DSA"
for c in "rsa|RSA-2048 under ECDSA P-256" "p384|ECDSA P-384" "mixed|ML-DSA-65 under RSA-3072 and ML-DSA-87" \
         "dsaroot|ML-DSA-65 under DSA-2048" "dsaint|ML-DSA-65 under DSA-2048 and ML-DSA-87"; do
    chain=${c%%|*}; desc=${c#*|}
    CHAIN=$chain kam_start pq
    instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
    instance bob "$HOST_BARESIP" 5093 1000 tls compulsory on
    settle alice; settle bob
    ra=$(regline alice); rb=$(regline bob)
    echo "  $chain: alice $ra; bob $rb"
    grep -h "t48pq: TLS to" $W/alice/log | head -1 | sed 's/^/  log: /'
    check "$chain: mode off registered, not quantum-safe" '[ "$ra" = "1 X25519MLKEM768 False -" ]'
    check "$chain: the log says what is classical" \
        '[ "$(seen alice "TLS to sip.test (127.0.0.1:5061): X25519MLKEM768, server $desc, not quantum-safe: classical server authentication$")" -ge 1 ]'
    check "$chain: quantum-safe only not registered, and a late client told why" \
        '[ "$rb" = "0 - False t48pq,refused,server $desc" ]'
    check "$chain: quantum-safe only refused before anything was sent" \
        '[ "$(seen bob "REGISTER to sip.test (127.0.0.1:5061) refused: server $desc, not quantum-safe")" -ge 1 ] && ! grep -q "REGISTER bob" $W/kamailio.log'
    stop
    if [ $chain = rsa ]; then
        echo "-- mode off: alice calls bob over the RSA chain"
        instance alice "$HOST_BARESIP" 5091 440 tls compulsory off
        instance bob "$HOST_BARESIP" 5093 1000 tls compulsory off
        settle alice; settle bob
        if pq_call call $W alice bob classic; then pass "rsa: an SRTP call, not shown quantum-safe"; else fail "rsa: an SRTP call, not shown quantum-safe"; fi
        stop
    fi
    kam_stop
done

echo "failures: $FAILS"
[ $FAILS = 0 ]
