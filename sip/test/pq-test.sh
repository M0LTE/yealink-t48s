#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Quantum-safe calls (docs/sip.md#quantum-safe). As tls-test.sh: the test
# Kamailio on TLS 5061 with a certificate for sip.test and alias.test from a
# CA made here, a DNS server on loopback, accounts through t48-sip with the
# CA as an added root. The server's TLS is OpenSSL's default (the
# post-quantum X25519MLKEM768 first) or narrowed through an OpenSSL config
# file of its own: classic groups only, TLS 1.2 only, or one group the
# phone sends no key share for, so that the server asks again
# (HelloRetryRequest).
#
#   1. post-quantum server: registration and calls both ways are
#      quantum-safe, also with the ARM binary under qemu-arm; a far-end
#      transfer to an address over UDP still goes through the server (whose
#      Record-Route carries it), and is quantum-safe; an answer or early
#      media of RTP/SAVP with no key ends the call and no RTP reaches the far
#      end; calls in with a good key, a short key, or over UDP; an offer in
#      the call over UDP, in a call in to an alias (found by its Call-ID,
#      also one of 300 characters); a server with no Record-Route: told, and
#      the hold never reaches the far end
#   2. classic server: mode off as before; quantum-safe only refused before
#      any SIP is sent, a late client told why, a call out refused; and an
#      account on a connection another account opened for another name is
#      still held to it
#   3. TLS 1.2 only; secp384r1 only (a retry, classic); SecP256r1MLKEM768
#      only (a retry, post-quantum, with OpenSSL 4.1)
#   4. quantum-safe only with UDP, TCP or DTLS-SRTP: the account is not used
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

echo "== a test CA and a certificate, made now (test only)"
cd $W
openssl req -x509 -newkey ec -pkeyopt ec_paramgen_curve:P-256 -nodes -days 2 \
    -keyout ca.key -out ca.pem -subj "/O=t48 test only/CN=t48 test CA" \
    -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign 2>/dev/null
openssl req -newkey rsa:2048 -nodes -keyout server.key -out server.csr -subj "/CN=sip.test" 2>/dev/null
printf 'subjectAltName=DNS:sip.test,DNS:alias.test\nextendedKeyUsage=serverAuth\n' > server.ext
openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 2 \
    -extfile server.ext -out server.crt 2>/dev/null
mkdir -p certs && cp ca.pem certs/test-ca.pem
# the server's TLS, narrowed: OpenSSL's own config, read by Kamailio's TLS module
for g in classic:x25519:secp256r1 p384:secp384r1 p256mlkem:SecP256r1MLKEM768; do
    printf 'openssl_conf = conf\n[conf]\nssl_conf = ssl\n[ssl]\nsystem_default = groups\n[groups]\nGroups = %s\n' \
        "${g#*:}" > ${g%%:*}.cnf
done
cd - >/dev/null

kam_start() { # pq | classic | tls12 | p384 | p256mlkem, then kamailio.cfg defines (NO_RR)
    method=TLSv1.2+; [ "$1" = tls12 ] && method=TLSv1.2
    cat > $W/tls.cfg <<EOF
[server:default]
method = $method
verify_certificate = no
require_certificate = no
certificate = $W/server.crt
private_key = $W/server.key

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
check "the log names the key exchange" '[ "$(seen alice "t48pq: TLS to sip.test (127.0.0.1:5061): X25519MLKEM768, quantum-safe")" -ge 1 ]'
check "quantum-safe only: every request goes through the server over TLS" 'grep -q ";outbound=\"sip:sip.test;transport=tls\"" $W/bob/run/accounts'
echo "-- alice calls bob"
if pq_call call $W alice bob pq; then pass "a call to a quantum-safe only account: SRTP, quantum-safe both sides"; else fail "a call to a quantum-safe only account: SRTP, quantum-safe both sides"; fi
stop
echo "-- bob (quantum-safe only, SRTP Off, so Compulsory) calls alice"
instance bob "$HOST_BARESIP" 5093 440 tls off on
instance alice "$HOST_BARESIP" 5091 1000 tls compulsory off
settle alice; settle bob
if pq_call call $W bob alice pq; then pass "a call from a quantum-safe only account: quantum-safe"; else fail "a call from a quantum-safe only account: quantum-safe"; fi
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
check "a connection shared by address is still asked about for each account" \
    '[ "$rd" = "1 x25519 False -" ] && [ "${re%% *}" = 0 ] && [ "$(seen dave "TLS to")" = 1 ] && ! grep -q "REGISTER erin" $W/kamailio.log'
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
    kam_start $mode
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

echo "failures: $FAILS"
[ $FAILS = 0 ]
