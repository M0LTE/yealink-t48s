#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# The microphone for apps, end to end on this PC and without a sound card:
# the simulator runs the mic example against a real t48-audiod whose
# "microphone" is a WAV file (a 1 kHz tone on a DC offset), and the app's own
# figures in the log say what reached it.
#   mic-test.sh BUILD_DIR     (run by make check and make check-mic; BUILD_DIR/apps and
#                              BUILD_DIR/extra must be built, as those targets do)
set -e
[ -d "$1/apps" ] && [ -d "$1/extra/mic" ] || { echo "mic-test.sh: $1/apps or $1/extra is not built: use make check-mic"; exit 1; }
O=$(cd "$1" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
make -s -C "$HERE/../../../audiod" >/dev/null
AUDIOD=$HERE/../../../audiod/build/t48-audiod
RUN=$(mktemp -d)
trap 'kill $PID 2>/dev/null || true; rm -rf "$RUN"' EXIT
python3 - "$RUN/mic.wav" <<'PY'
import math, struct, sys, wave
w = wave.open(sys.argv[1], "wb"); w.setnchannels(1); w.setsampwidth(2); w.setframerate(16000)
w.writeframes(struct.pack("<16000h", *[int(3000 + 8000 * math.sin(2 * math.pi * 1000 * i / 16000)) for i in range(16000)]))
PY
"$AUDIOD" --run-dir "$RUN" --mic "$RUN/mic.wav" --spk "$RUN/spk.wav" 2>"$RUN/audiod.log" &
PID=$!
echo "== tests/sound/mic.script (with t48-audiod)"
cd "$O"
mkdir -p shots
rm -rf simdata
./t48-sim --apps simdata/installed:apps --data simdata/appdata --config simdata/config --state simdata/state \
    --audio "$RUN/ctl.sock" --script ../tests/sound/mic.script 2>sim.log || { cat sim.log "$RUN/audiod.log"; exit 1; }
# rings so far: the permitted app's alone (the T46S run below opens one more)
rings=$(grep -c "app microphone open" "$RUN/audiod.log" || true)
echo "== tests/sound/mic-t46s.script (with t48-audiod)"
rm -rf simdata
./t48-sim --model t46s --apps simdata/installed:apps --data simdata/appdata --config simdata/config --state simdata/state \
    --audio "$RUN/ctl.sock" --script ../tests/sound/mic-t46s.script 2>sim-t46s.log || { cat sim-t46s.log "$RUN/audiod.log"; exit 1; }
echo "== tests/sound/phonekeys.script (with t48-audiod and a stand-in for baresip)"
rm -rf simdata; mkdir -p simdata/config
./t48-config --config simdata/config set sip user 1001 && ./t48-config --config simdata/config set sip domain pbx.example.org
python3 ../tests/small/fakesip.py simdata/sip.sock sip:1001@pbx.example.org 2>fakesip.log & FAKE=$!
sleep 0.3
./t48-sim --apps simdata/installed:apps --data simdata/appdata --config simdata/config --state simdata/state \
    --audio "$RUN/ctl.sock" --sip simdata/sip.sock --script ../tests/sound/phonekeys.script 2>sim-phone.log ||
    { kill $FAKE; cat sim-phone.log "$RUN/audiod.log"; exit 1; }
kill $FAKE; wait $FAKE 2>/dev/null || true
kill $PID; wait $PID 2>/dev/null || true
cat "$RUN/audiod.log"
fails=0
check() { if eval "$1"; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails + 1)); fi; }
# the tone's peak is 8000 once the DC is off; 11000 would mean the offset got through
peak=$(sed -n 's/.*mic: closed: [0-9]* samples, peak \([0-9]*\),.*/\1/p' sim.log | head -1)
check '[ -n "$peak" ] && [ "$peak" -gt 7000 ] && [ "$peak" -lt 9500 ]' "the app heard the tone without its DC offset (peak ${peak:-none}, want about 8000)"
check 'grep -q "mic: listening: .* live" sim.log' "the app was told the microphone is live"
check '[ "$rings" = 1 ]' "without the permission no ring reaches the audio service"
check 'grep -q "mic: no microphone from this shell" sim.log' "and the app is told it has no microphone"
check 'grep -q "sneaky: 0 tries got anywhere" sim.log && ! grep -q "sneaky: .*GOT IT" sim.log' "an app without the permission that tries anyway finds no ring and opens nothing"
check '[ "$(grep -c "app sneaky asked for the microphone without the audio-in permission: ignored" sim.log)" = 1 ]' "its MIC by hand is ignored, and logged once for three tries"
check 'grep -q "mic: listening: .* live" sim-t46s.log' "on a T46S too, at the screen's own size"
# the phone keys (override-phone)
check 'grep -q "phonekeys: phone keys: yes" sim-phone.log && grep -q "nophonekeys: phone keys: no" sim-phone.log' "an app knows whether it has the phone keys"
check 'for k in speaker mute headset hold transfer redial message; do grep -q "^phonekeys: $k down" sim-phone.log || exit 1; done' "every phone key but the volume reaches the app that has them"
check '[ "$(grep -c "phonekeys: hook down" sim-phone.log)" -ge 3 ]' "the handset reaches it, and a handset still lifted is a press when it is back in front"
check 'grep -q "app route handset" "$RUN/audiod.log" && grep -q "app route speaker" "$RUN/audiod.log"' "its route reaches the audio service, and goes back"
check 'grep -q "nophonekeys asked for a route without the override-phone permission: ignored" sim-phone.log' "without the permission a route is refused, and the log says so"
check '! grep -q "nophonekeys: hook\|nophonekeys: speaker" sim-phone.log' "and no phone key reaches it"
check 'grep -q "^phonekeys: call from 1002" sim-phone.log && grep -q "phone: call from Bob, shown by the app" sim-phone.log' "a call while the app has the phone is shown by the app"
check 'grep -q "fakesip: hangup call-1 scode=486" fakesip.log' "rejected by the app: the caller hears busy"
check 'grep -q "phone: the app answered" sim-phone.log && grep -q "fakesip: accept call-2" fakesip.log' "answered by the app: the phone takes the call"
check 'grep -q "phone: the app has gone: the call rings here" sim-phone.log' "a call still ringing when the app leaves becomes the phone's"
check 'grep -q "turned away busy: the app in front has the phone" sim-phone.log && grep -q "fakesip: hangup call-4 scode=486" fakesip.log' "an app with the phone that does not show calls: the caller hears busy"
check 'grep -q "app microphone closed" "$RUN/audiod.log"' "the audio service let the ring go when the app quit"
[ $fails = 0 ]
