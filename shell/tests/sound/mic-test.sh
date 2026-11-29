#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# The microphone for apps, end to end on this PC and without a sound card:
# the simulator runs the mic example against a real t48-audiod whose
# "microphone" is a WAV file (a 1 kHz tone on a DC offset), and the app's own
# figures in the log say what reached it.
#   mic-test.sh BUILD_DIR     (run by make check)
set -e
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
rm -rf simdata
./t48-sim --apps simdata/installed:apps --data simdata/appdata --config simdata/config --state simdata/state \
    --audio "$RUN/ctl.sock" --script ../tests/sound/mic.script 2>sim.log || { cat sim.log "$RUN/audiod.log"; exit 1; }
kill $PID; wait $PID 2>/dev/null || true
cat "$RUN/audiod.log"
fails=0
check() { if eval "$1"; then echo "  ok   $2"; else echo "  FAIL $2"; fails=$((fails + 1)); fi; }
# the tone's peak is 8000 once the DC is off; 11000 would mean the offset got through
peak=$(sed -n 's/.*mic: closed: [0-9]* samples, peak \([0-9]*\),.*/\1/p' sim.log | head -1)
check '[ -n "$peak" ] && [ "$peak" -gt 7000 ] && [ "$peak" -lt 9500 ]' "the app heard the tone without its DC offset (peak ${peak:-none}, want about 8000)"
check 'grep -q "mic: listening: .* live" sim.log' "the app was told the microphone is live"
check '[ "$(grep -c "app microphone open" "$RUN/audiod.log")" = 1 ]' "without the permission no ring reaches the audio service"
check 'grep -q "mic: no microphone from this shell" sim.log' "and the app is told it has no microphone"
check 'grep -q "app microphone closed" "$RUN/audiod.log"' "the audio service let the ring go when the app quit"
[ $fails = 0 ]
