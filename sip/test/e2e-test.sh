#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# End-to-end post-quantum calls (docs/e2e.md): DTLS-SRTP over DTLS 1.3 with
# an ML-KEM key exchange between two baresips, the code both people read out,
# remembered keys, and a server in the middle. All on loopback, through the
# test Kamailio over TLS (a CA and a certificate for sip.test made here, a DNS
# server on loopback, as tls-test.sh), as Quantum-safe only needs TLS; alice
# and bob run through t48-sip as on the phone, each with its own identity
# key, made at the first call.
#
#   0. the code and the key store on their own (e2e-unit.c)
#   1. alice and bob, srtp=dtls: DTLS 1.3, X25519MLKEM768, the same code,
#      tones both ways; both confirm it
#   2. again: verified at once by the remembered keys. Then the list and
#      this phone's identity through t48e2e's commands; forget one key and
#      the next call is a first call again; forget all of them and both
#      sides start over
#   3. the server sends alice's call to mallory, who calls bob as alice:
#      each side's code differs, and both warn that the key changed. And the
#      same with keys nobody remembers: the codes still differ
#   4. a far end that only does DTLS 1.2 (OpenSSL limited to it): a plain
#      DTLS-SRTP call, and refused by an account that is quantum-safe only,
#      end to end
#   5. quantum-safe only, verified: a remembered key stays up; a new one is
#      ended when not confirmed in time
#   6. alice as the ARM binary under qemu-arm: end to end, the same code
#   7. bob as an older phone, with baresip's own dtls_srtp: given
#      STOCK_BARESIP (a build of main before t48e2e) and STOCK_SIP (that
#      checkout's sip/), a plain DTLS-SRTP call; with STOCK41_BARESIP (the
#      same on OpenSSL 4.1) DTLS 1.3, shown only the P-384 certificate.
#      Skipped without them
#   9. End to end holds the account to To server too: a server that chooses
#      a classic key exchange, and the account is not registered and calls
#      nobody
#  10. an owner's config from an older release (dtls_srtp, no t48pq): t48-sip
#      puts the modules in and the call is end to end
#  11. 1000 addresses of 255 characters through e2e_keys, a page at a time:
#      the t48ctrl answer stays small, the link still answers, and one is
#      forgotten
#   8. failing closed: bob's RTP DTLS sent to a black hole (udpsink.py) so
#      only RTCP's finishes: nothing flows; no rtcp-mux; and attackers, by
#      t48e2e_test_attack: a different certificate on RTCP, a fingerprint
#      not in the SDP, a nonce withheld, a commitment changed, a second
#      DTLS connection; DTLS from a stranger before the answer, too much
#      of it, and held by a DTLS client; and an identity key that cannot
#      be read
#
#   sip/test/e2e-test.sh        in the sip/Dockerfile container, after
#                               sip/build.sh and TARGET=host sip/build.sh.
#                               About 5 minutes. SECTIONS=34 runs only
#                               those.
set -e
SIP=$(cd "$(dirname "$0")/.." && pwd)
T=${T:-$HOME/src-build/t48s}
HOST_BARESIP=${HOST_BARESIP:-$T/sip-host/bin/baresip}
ARM_BARESIP=${ARM_BARESIP:-$T/sip-arm/bin/baresip}
W=${W:-/tmp/t48-sip-test}
rm -rf $W/* && mkdir -p $W
SECTIONS=${SECTIONS:-0123456789AB}
on() { case "$SECTIONS" in *$1*) return 0 ;; esac; return 1; }
FAILS=0
OLDCFG= KAM_CONF= PIDS= MITM= MALLORY_BIN= MALLORY_SIP= BOB_CONF= BOB_BIN= BOB_SIP= ALICE_BIN= SIP2= ALICE_CFG= BOB_CFG= ALICE_PORTS= SINK=
cleanup() { kill $PIDS $KAM $SINK $DNS 2>/dev/null || true; }
trap cleanup EXIT
pass() { echo "PASS $1"; }
fail() { echo "FAIL $1"; FAILS=$((FAILS + 1)); }

if on 0; then
echo "== 0. the code and the key store"
P=$(dirname "$HOST_BARESIP")/../prefix
cc -std=gnu99 -Wall -Wextra -O1 -I"$P/include" -I"$SIP/modules/t48e2e" -o $W/e2e-unit \
    "$SIP/test/e2e-unit.c" "$SIP/modules/t48e2e/sas.c" "$SIP/modules/t48e2e/keys.c" \
    "$P/lib/libcrypto.a" -lpthread
if $W/e2e-unit $W/unit; then pass "unit"; else fail "unit"; fi
fi

# the server's TLS: a test CA and a certificate for sip.test, made now, both
# ML-DSA-65, as Quantum-safe only needs the server's whole chain post-quantum
(cd $W && openssl req -x509 -newkey ML-DSA-65 -nodes -days 2 \
    -keyout ca.key -out ca.pem -subj "/O=t48 test only/CN=t48 test CA" \
    -addext basicConstraints=critical,CA:TRUE -addext keyUsage=critical,keyCertSign 2>/dev/null &&
    openssl req -newkey ML-DSA-65 -nodes -keyout server.key -out server.csr \
        -subj "/CN=sip.test" 2>/dev/null &&
    printf 'subjectAltName=DNS:sip.test\nextendedKeyUsage=serverAuth\n' > server.ext &&
    openssl x509 -req -in server.csr -CA ca.pem -CAkey ca.key -CAcreateserial -days 2 \
        -extfile server.ext -out server.crt 2>/dev/null &&
    mkdir -p certs && cp ca.pem certs/test-ca.pem)
printf '[server:default]\nmethod = TLSv1.2+\nverify_certificate = no\nrequire_certificate = no\ncertificate = %s\nprivate_key = %s\n\n[client:default]\nverify_certificate = no\nrequire_certificate = no\n' \
    $W/server.crt $W/server.key > $W/tls.cfg
DNSPORT=5353
python3 "$SIP/test/dns.py" $DNSPORT SRV:_sips._tcp.sip.test=0,0,5061,sip.test A:sip.test=127.0.0.1 &
DNS=$!

kam_start() { # [DEFINE...] (env KAM_CONF: an OpenSSL config for the server)
    defs=
    for d in "$@"; do defs="$defs -A $d"; done
    OPENSSL_CONF=$KAM_CONF kamailio -f "$SIP/test/kamailio.cfg" -A WITH_TLS $defs -DD -E -Y $W -w $W >$W/kamailio.log 2>&1 &
    KAM=$!
    sleep 1
}
kam_stop() { kill $KAM 2>/dev/null || true; wait $KAM 2>/dev/null || true; KAM=; }

# a far end limited to DTLS 1.2 and classic groups, as an older phone
cat > $W/classic.cnf <<EOF
openssl_conf = conf
[conf]
ssl_conf = ssl
[ssl]
system_default = sys
[sys]
MaxProtocol = DTLSv1.2
Groups = x25519:P-256
EOF

# instance NAME BINARY PORT SETTINGS SOURCE PLAYER [OPENSSL_CONF [SIPDIR]]
# Each has its own identity key in $W/NAME-e2e, which outlives the instance.
# (env: CFG, extra config lines; PORTS, the RTP port range)
instance() {
    d=$W/$1 S=${8:-$SIP}
    ports=${PORTS:-$(( ($3 - 5090) * 100 + 30000 ))-$(( ($3 - 5090) * 100 + 30099 ))}
    mkdir -p $d
    sed -e "s|^sip_listen.*|sip_listen\t\t127.0.0.1:$3|" \
        -e "s|^rtp_ports.*|rtp_ports\t\t$ports|" \
        -e "s|^audio_source.*|audio_source\t\t$5|" \
        -e "s|^audio_player.*|audio_player\t\t$6|" \
        "$S/config/config" > $d/config.in
    # an owner's config kept from an older release: baresip's dtls_srtp, no t48pq
    [ -z "$OLDCFG" ] || sed -i -e 's/t48e2e\.so/dtls_srtp.so/' -e '/t48pq\.so/d' $d/config.in
    printf 'net_interface\t\t127.0.0.1\ndns_server\t\t127.0.0.1:%s\nt48e2e_verify_seconds\t3\nt48e2e_sas_seconds\t3\n' \
        $DNSPORT >> $d/config.in
    [ -z "$CFG" ] || printf "$CFG\n" >> $d/config.in
    printf 'user=%s\npassword=test-only-%s\ndomain=sip.test\ntransport=tls\nregister_seconds=60\nmwi=off\n%s\n' \
        "$1" "$1" "$4" | tr ' ' '\n' > $d/sip
    rm -f $d/sip2
    [ -z "$SIP2" ] || printf "$SIP2" > $d/sip2
    case "$2" in *sip-arm*) BIN="qemu-arm $2" ;; *) BIN=$2 ;; esac
    printf '#!/bin/sh\n%sexec %s "$@"\n' "${7:+OPENSSL_CONF=$7 export OPENSSL_CONF; }" "$BIN" > $d/baresip
    chmod +x $d/baresip
    T48_SIP_SETTINGS=$d/sip T48_SIP_CONFIG=$d/config.in T48_SIP_RUN=$d/run BARESIP=$d/baresip \
        T48_SIP_E2E=$W/$1-e2e T48_SIP_TEST=1 T48_SIP_CERTS=$W/certs "$S/t48-sip" -c >$d/log 2>&1 &
    PIDS="$PIDS $!"
}
stop() { kill $PIDS 2>/dev/null || true; wait $PIDS 2>/dev/null || true; PIDS=; }
registered() { # NAME...
    for n in "$@"; do
        PYTHONPATH="$SIP/test" python3 -c '
import sys
from ctrl import Ctrl
c = Ctrl("x", sys.argv[1]); c.events = []
sys.exit(0 if "OK" in c.cmd("reginfo")["data"] else 1)' $W/$n/run/ctrl.sock 2>/dev/null || return 1
    done
}
wait_registered() {
    i=0
    until registered "$@"; do i=$((i + 1)); [ $i -lt 40 ] || return 1; sleep 0.5; done
}

# call NAME "ALICE SETTINGS" "BOB SETTINGS" CHECKS...
# (env: ALICE_BIN, ALICE_CFG, ALICE_PORTS, BOB_BIN, BOB_CFG, BOB_CONF, BOB_SIP,
# MITM)
call() {
    name=$1 as=$2 bs=$3
    shift 3
    echo "-- $name"
    rm -f $W/*.wav
    CFG=$ALICE_CFG PORTS=$ALICE_PORTS
    instance alice "${ALICE_BIN:-$HOST_BARESIP}" 5091 "$as" ausine,440 aufile,$W/alice-heard.wav
    CFG=$BOB_CFG PORTS=
    instance bob "${BOB_BIN:-$HOST_BARESIP}" 5093 "$bs" ausine,1000 aufile,$W/bob-heard.wav "$BOB_CONF" "$BOB_SIP"
    CFG=
    if [ -n "$MITM" ]; then
        # mallory: her own account, and alice's, not registered, to call bob as her
        SIP2='user=alice\ndisplay_name=Mallory\npassword=test-only-alice\ndomain=sip.test\ntransport=tls\nregister_seconds=0\nmwi=off\nsrtp=dtls\n'
        instance mallory "${MALLORY_BIN:-$HOST_BARESIP}" 5095 "srtp=dtls" ausine,700 aufile,$W/mallory-heard.wav \
            "" "$MALLORY_SIP"
        SIP2=
        wait_registered alice bob mallory || true
    else
        wait_registered alice bob || true
    fi
    if PYTHONPATH="$SIP/test" python3 "$SIP/test/e2e_call.py" $W "$@"; then pass "$name"; else fail "$name"; fi
    grep -h "t48e2e: .*\(end to end\|post-quantum\|code\|refused\|changed\)" $W/alice/log $W/bob/log | sed "s/.*t48e2e:/  log: t48e2e:/" | head -6
    stop
    for n in alice bob mallory; do [ -f $W/$n/log ] && mv $W/$n/log $W/$name-$n.log; done
    return 0
}

if on 1 || on 2; then
kam_start
echo "== 1. a first call: end to end, a code to read out, confirmed"
call first "srtp=dtls" "srtp=dtls" e2e new same-code confirm sync tones timing first-hello
echo "== 2. the next call: verified by the remembered keys"
call again "srtp=dtls" "srtp=dtls" e2e remembered same-code tones timing first-hello
echo "== 2b. the list, forgetting one, and a first call again"
call keys-forget-one "srtp=dtls" "srtp=dtls" keys-list forget-one e2e alice-new bob-remembered same-code confirm
call keys-remembered "srtp=dtls" "srtp=dtls" e2e remembered same-code
echo "== 2c. forgetting all of them"
call keys-forget-all "srtp=dtls" "srtp=dtls" keys-list forget-all e2e new same-code confirm
call keys-remembered-again "srtp=dtls" "srtp=dtls" e2e remembered same-code
kam_stop
fi

if on 3; then
echo "== 3. the server puts mallory in the middle"
kam_start WITH_MITM
MITM=1
call mitm "srtp=dtls" "srtp=dtls" mitm e2e other-code changed sync
rm -rf $W/alice-e2e $W/bob-e2e $W/mallory-e2e
call mitm-fresh "srtp=dtls" "srtp=dtls" mitm e2e new other-code
MITM=
kam_stop
fi

kam_start
if on 4; then
echo "== 4. a far end with DTLS 1.2 only"
# bob with no identity (unseeded, so it names none) and limited to DTLS 1.2:
# a far end that is not a phone like this one
BOB_CONF=$W/classic.cnf BOB_CFG='t48e2e_test_attack\tnoseed'
rm -rf $W/bob-e2e
call classic "srtp=dtls" "srtp=dtls" alice-classic tones
call classic-refused "quantum_safe_only=e2e" "srtp=dtls" refused=DTLSv1.2 no-secure
# the same, but it names an ML-DSA identity: then it must show it
BOB_CFG=
call classic-named "srtp=dtls" "srtp=dtls" "refused=not its identity" no-secure
BOB_CONF=
fi

if on 5; then
echo "== 5. quantum-safe only, verified"
rm -rf $W/alice-e2e $W/bob-e2e
call verified-first "quantum_safe_only=verified" "srtp=dtls" e2e new ends-after=3
call verified-confirm "srtp=dtls" "srtp=dtls" e2e same-code confirm
call verified-remembered "quantum_safe_only=verified" "srtp=dtls" e2e remembered stays
fi

if on 6 && command -v qemu-arm >/dev/null && [ -x "$ARM_BARESIP" ]; then
    echo "== 6. the ARM binary under qemu-arm"
    ALICE_BIN=$ARM_BARESIP
    call arm "srtp=dtls" "srtp=dtls" e2e same-code tones timing first-hello
    ALICE_BIN=
    grep -h "handshake" $W/arm-alice.log | sed "s/.*t48e2e:/  log: t48e2e:/"
fi
if on 7 && [ -x "$STOCK_BARESIP" ] && [ -f "$STOCK_SIP/t48-sip" ]; then
    echo "== 7. an older phone, with baresip's dtls_srtp"
    BOB_BIN=$STOCK_BARESIP BOB_SIP=$STOCK_SIP
    call stock "srtp=dtls" "srtp=dtls" alice-classic tones timing first-hello
    call stock-refused "quantum_safe_only=e2e" "srtp=dtls" refused=DTLSv1.2 no-secure
    BOB_BIN= BOB_SIP=
fi
if on 7 && [ -x "$STOCK41_BARESIP" ] && [ -f "$STOCK_SIP/t48-sip" ]; then
    echo "== 7. the same, built on OpenSSL 4.1: DTLS 1.3, and it is shown the P-384 certificate"
    BOB_BIN=$STOCK41_BARESIP BOB_SIP=$STOCK_SIP
    rm -rf $W/alice-e2e
    call stock41 "srtp=dtls" "srtp=dtls" alice-e2e sas-failed=none confirm-refused tones timing first-hello
    BOB_BIN= BOB_SIP=
    # a server that strips a=t48e2e-fingerprint and puts in the middle a
    # DTLS-SRTP stack without the code (the stock build): on a first call it
    # cannot be told from a far end without codes; once keys are
    # remembered, both sides say the key changed
    kam_stop
    echo "== 7. the identity attribute stripped, someone without codes in the middle"
    rm -rf $W/alice-e2e $W/bob-e2e
    kam_start STRIP_ID WITH_MITM
    MITM=1 MALLORY_BIN=$STOCK41_BARESIP MALLORY_SIP=$STOCK_SIP
    call strip-first "srtp=dtls" "srtp=dtls" mitm alice-e2e sas-failed=none confirm-refused
    MITM= MALLORY_BIN= MALLORY_SIP=
    kam_stop
    kam_start
    call strip-pin "srtp=dtls" "srtp=dtls" e2e same-code confirm
    kam_stop
    kam_start STRIP_ID WITH_MITM
    MITM=1 MALLORY_BIN=$STOCK41_BARESIP MALLORY_SIP=$STOCK_SIP
    call strip-known "srtp=dtls" "srtp=dtls" mitm changed sas-failed=none confirm-refused
    MITM= MALLORY_BIN= MALLORY_SIP=
    kam_stop
    kam_start
fi
kam_stop

if on 8; then
echo "== 8. failing closed, and attackers"
rm -rf $W/alice-e2e $W/bob-e2e
sink_start() { rm -f $W/sink.json; python3 "$SIP/test/udpsink.py" 40000 $W/sink.json & SINK=$!; sleep 0.3; }
sink_stop() { kill $SINK 2>/dev/null || true; wait $SINK 2>/dev/null || true; SINK=; }
# the server points bob's RTP at a black hole and leaves RTCP alone: RTCP's
# DTLS finishes first and alone. No audio may flow, clear or otherwise.
kam_start SINK_RTP
sink_start
ALICE_PORTS=30100-30101
call rtp-dtls-dropped "srtp=dtls" "srtp=dtls" no-secure sink-quiet "logged=audio RTCP: SRTP"
BOB_CONF=$W/classic.cnf BOB_CFG='t48e2e_test_attack\tnoseed'
rm -rf $W/bob-e2e.kept; [ ! -d $W/bob-e2e ] || mv $W/bob-e2e $W/bob-e2e.kept
call rtp-dtls-dropped-classic "quantum_safe_only=e2e" "srtp=dtls" refused=DTLSv1.2 no-secure sink-quiet
[ ! -d $W/bob-e2e.kept ] || { rm -rf $W/bob-e2e && mv $W/bob-e2e.kept $W/bob-e2e; }
BOB_CONF= BOB_CFG= ALICE_PORTS=
sink_stop
kam_stop
# no rtcp-mux: two DTLS connections, both checked, the audio secure after both
kam_start NO_MUX
call no-mux "srtp=dtls" "srtp=dtls" e2e same-code tones "logged=audio RTCP: SRTP"
BOB_CFG='t48e2e_test_attack\trtcpcert'
call rtcp-cert "srtp=dtls" "srtp=dtls" "refused=certificate changed" no-secure
BOB_CFG=
kam_stop
# a certificate the SDP did not name
kam_start BAD_FP
call bad-fingerprint "srtp=dtls" "srtp=dtls" "bob-refused=certificate not in SDP" no-secure
kam_stop
kam_start
# a far end that commits and never reveals, or changes its commitment
BOB_CFG='t48e2e_test_attack\twithhold'
call withhold "quantum_safe_only=e2e" "srtp=dtls" "refused=code withheld" sas-failed=withheld
call withhold-plain "srtp=dtls" "srtp=dtls" sas-failed=withheld confirm-refused stays
BOB_CFG='t48e2e_test_attack\trecommit'
call recommit "quantum_safe_only=e2e" "srtp=dtls" "refused=code mismatch" sas-failed=mismatch
# a second DTLS connection once the keys are in: not taken, the call goes on
BOB_CFG='t48e2e_test_attack\trehandshake'
call rehandshake "srtp=dtls" "srtp=dtls" e2e same-code stays tones "once=audio RTP: SRTP"
grep -q "test: a second DTLS connection" $W/rehandshake-bob.log && pass "bob tried a second connection" ||
    fail "bob tried a second connection"
BOB_CFG=
# DTLS before the answer from a stranger, who sprays every port of alice's
# range from another address: dropped, and bob's own ClientHello still
# taken at once; more than 8 datagrams, or 16 KB, are not held (bob's
# ClientHello then waits for its resend); and alice as the DTLS client
# (bob answers passive) drops what she held
call early-stray "srtp=dtls" "srtp=dtls" e2e tones spray=1,100 first-hello early=1+,1,0
call early-full "srtp=dtls" "srtp=dtls" e2e tones spray=9,100 early=0,8,2+
call early-bytes "srtp=dtls" "srtp=dtls" e2e tones spray=3,6000 first-hello early=1+,2,1
BOB_CFG='t48e2e_test_attack\tpassive'
call early-client "srtp=dtls" "srtp=dtls" e2e tones spray=2,100 early-client=2
BOB_CFG=
# a far end that names its ML-DSA identity and shows the P-384 certificate
BOB_CFG='t48e2e_test_attack\tshowec'
call show-ec "srtp=dtls" "srtp=dtls" "refused=not its identity" no-secure
BOB_CFG=
# no seeded random number generator (Linux 3.6 before a seed was saved after
# real uptime): an e2e account takes no call, in or out; another makes no
# identity and shows no code
ALICE_CFG='t48e2e_test_attack\tnoseed'
call noseed-out "quantum_safe_only=e2e" "srtp=dtls" dial-fails "logged=random seed not saved" \
    "refused=random seed not saved yet"
rm -rf $W/alice-e2e
call noseed-plain "srtp=dtls" "srtp=dtls" alice-classic confirm-refused tones
[ ! -e $W/alice-e2e/identity.pem ] && pass "no identity made unseeded" || fail "no identity made unseeded"
ALICE_CFG= BOB_CFG='t48e2e_test_attack\tnoseed'
call noseed-in "srtp=dtls" "quantum_safe_only=e2e" dial-fails
grep -q "call refused: random seed not saved" $W/noseed-in-bob.log && pass "bob refused it: no seed" ||
    fail "bob refused it: no seed"
BOB_CFG=
# an identity key that cannot be read: no call at all, never plain RTP
mkdir -p $W/alice-e2e && echo "not a key" > $W/alice-e2e/identity.pem
call bad-identity "quantum_safe_only=e2e" "srtp=dtls" dial-fails logged=unusable
call bad-identity-plain "srtp=dtls" "srtp=dtls" dial-fails logged=unusable
rm -f $W/alice-e2e/identity.pem
kam_stop
fi

if on 9; then
echo "== 9. end to end needs a quantum-safe server too"
printf 'openssl_conf = conf\n[conf]\nssl_conf = ssl\n[ssl]\nsystem_default = groups\n[groups]\nGroups = x25519:secp256r1\n' > $W/kam-classic.cnf
KAM_CONF=$W/kam-classic.cnf
kam_start
call classic-server "quantum_safe_only=e2e" "srtp=dtls" dial-fails "logged=not quantum-safe"
kam_stop
KAM_CONF=
fi

if on A; then
echo "== 10. an owner's config from an older release"
kam_start
OLDCFG=1
call old-config "quantum_safe_only=e2e" "srtp=dtls" e2e same-code tones "logged=t48pq.so added to the config"
OLDCFG=
grep -q "^module.*t48e2e.so" $W/alice/run/config 2>/dev/null || grep -q "t48e2e" $W/old-config-alice.log &&
    pass "dtls_srtp became t48e2e" || fail "dtls_srtp became t48e2e"
kam_stop
fi

if on B; then
echo "== 11. 1000 long addresses, a page at a time"
kam_start
PYTHONPATH="$SIP/test" python3 "$SIP/test/e2e_keys.py" $W seed
instance alice "${ALICE_BIN:-$HOST_BARESIP}" 5091 "srtp=dtls" ausine,440 aufile,$W/alice-heard.wav
wait_registered alice || true
if PYTHONPATH="$SIP/test" python3 "$SIP/test/e2e_keys.py" $W check; then pass "keys-pages"; else fail "keys-pages"; fi
stop
kam_stop
fi

echo "failures: $FAILS"
[ $FAILS = 0 ]
