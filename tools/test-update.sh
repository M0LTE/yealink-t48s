#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# test-update.sh: the updater's network side on any PC, no root (issues 31 and
# 80, docs/install.md). The phone's own t48-update and slots.sh run against files
# standing in for the UBI volumes and the kernel partition, and a web server on
# this machine standing in for a release channel. What it shows: check, install
# and kernel from a channel, the checksums, what the Settings screen is told,
# every refusal, the daily check on both channels, and signed releases (issue
# #108): throwaway ML-DSA-65 keys made here, never the release key. The flash
# itself and the start after an update are tools/test-install.sh's business.
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d)
trap 'kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
pass() { echo "ok   $*"; }
fail() { echo "FAIL $*" >&2; exit 1; }
sum() { sha256sum < "$1" | cut -d' ' -f1; }

# the phone: four volumes, a kernel partition, a lock
mkdir -p "$T/sys" "$T/dev" "$T/proc" "$T/run" "$T/tmp" "$T/data/config" "$T/data/phone" "$T/bin" "$T/chan"
n=0
for v in system-a system-b bootstate0 bootstate1; do
    mkdir "$T/sys/ubi0_$n"; echo $v > "$T/sys/ubi0_$n/name"
    echo 160 > "$T/sys/ubi0_$n/reserved_ebs"; echo 126976 > "$T/sys/ubi0_$n/usable_eb_size"
    : > "$T/dev/ubi0_$n"; n=$((n + 1))
done
printf 'mtd7: 00280000 00020000 "t48kernel"\n' > "$T/proc/mtd"
echo "console=ttyAMA0 t48boot=flash" > "$T/proc/cmdline"
cat > "$T/bin/ubiupdatevol" <<'EOS'
#!/bin/sh
cp "$2" "$1"
EOS
# the plain file, then ff to the end of the partition, as the flash reads back
cat > "$T/bin/nandrestore" <<'EOS'
#!/bin/sh
[ "$1" = -b ] || exit 2
[ "$(cat "$T48_LOCK")" = open-kernel ] || exit 1
cat > "$2"
EOS
chmod +x "$T/bin/"*
# which phone: the device tree and the Holtek chip, as t48-model reads them
ln -s "$HERE/buildroot/board/t48s/rootfs-overlay/usr/bin/t48-model" "$T/bin/t48-model"
mkdir -p "$T/dt"; printf 'yealink,sip-t48s\0yealink,sip-t4xs\0brcm,bcm11188\0' > "$T/dt/compatible"; echo 65 > "$T/hwid"
export T48_DT="$T/dt" T48_HWID="$T/hwid"
export PATH="$T/bin:$PATH" T48_SLOTS="$HERE/buildroot/board/t48s/rootfs-overlay/usr/lib/t48/slots.sh"
export T48_UBISYS="$T/sys" T48_DEV="$T/dev" T48_PROC="$T/proc" T48_RUN="$T/run" T48_TMP="$T/tmp" T48_LOCK="$T/lock"
export T48_UPDATE_CONF="$T/data/config/update" T48_UPDATE_KEEP="$T/data/phone" T48_RELEASE="$T/release" T48_CA=/dev/null T48_NO_SV=1
# no release key in this image until the signed part below
export T48_RELEASE_KEYS="$T/no-keys"
UPD="sh $HERE/buildroot/board/t48s/rootfs-overlay/usr/bin/t48-update"
info() { $UPD info | sed -n "s/^$1=//p"; }

# images: a system image is anything that starts hsqs; a kernel is a U-Boot image
# named for its model as kernel6/build.sh names it (t48s unless told)
mksys() { { printf hsqs; echo "$1"; head -c 3000 /dev/zero; } > "$2"; }
mkker() { python3 -c "
import struct,sys
body=sys.argv[1].encode()*500
name=('Linux-6.18.65-' + sys.argv[2]).encode() if sys.argv[2] != '-' else b''
sys.stdout.buffer.write(struct.pack('>7I',0x27051956,0,0,len(body),0x408000,0x408000,0)+bytes(4)+name.ljust(32,b'\0')+body)" "$1" "${3:-t48s}" > "$2"; }
publish() { # VERSION SYSTEM KERNEL
    echo "$1" > "$T/chan/VERSION"; cp "$2" "$T/chan/system.img"; cp "$3" "$T/chan/T48S-kernel.uimg"
    ( cd "$T/chan" && sha256sum system.img T48S-kernel.uimg > SHA256SUMS )
}
mksys one "$T/sys1.img"; mksys two "$T/sys2.img"; mkker k1 "$T/k1.uimg"; mkker k2 "$T/k2.uimg"

# installed: version one in slot a, kernel k1
. "$T48_SLOTS"
cp "$T/sys1.img" "$T/dev/ubi0_0"; cp "$T/k1.uimg" "$T/dev/mtd7"
state_read; state_write a - 0
printf 'slot=a\nnote=\n' > "$T/run/t48-slot"
echo "v1" > "$T/release"

PORT=$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')
( cd "$T" && exec python3 -m http.server "$PORT" --bind 127.0.0.1 >/dev/null 2>&1 ) &
SRV=$!
for i in 1 2 3 4 5 6 7 8 9 10; do curl -fs "http://127.0.0.1:$PORT/" >/dev/null 2>&1 && break; sleep 0.3; done
URL=http://127.0.0.1:$PORT/chan

[ "$($UPD channel)" = stable ] && pass "the channel is stable until the owner says otherwise" || fail "default channel"
[ "$(info url)" = https://github.com/M0LTE/yealink-t48s/releases/latest/download ] && pass "stable is the newest release on GitHub" || fail "stable url"
$UPD channel testing >/dev/null
[ "$(info url)" = https://github.com/M0LTE/yealink-t48s/releases/download/system-latest ] && pass "testing is the rolling build of main" || fail "testing url"
if $UPD channel "ftp://x" 2>/dev/null || $UPD channel 'http://x/$(reboot)' 2>/dev/null; then fail "a bad channel was accepted"; fi
pass "a channel that is not stable, testing or a plain URL is refused"
$UPD channel "$URL/" >/dev/null
[ "$(info url)" = "$URL" ] && [ "$(info update)" = unknown ] && pass "the owner's own URL; nothing known before a check" || fail "own url"

if $UPD check 2>/dev/null; then fail "a check with nothing published passed"; fi
[ "$(info state)" = failed ] && [ "$(info message)" = "No release found" ] && pass "nothing published: No release found" || fail "empty channel"

publish v1 "$T/sys1.img" "$T/k1.uimg"
$UPD check | sed 's/^/     /'
[ "$(info latest)" = v1 ] && [ "$(info update)" = no ] && [ "$(info kernel)" = same ] && [ "$(info state)" = idle ] && pass "check: the channel holds what is running: up to date, kernel the same" || fail "check up to date"
[ "$($UPD install)" = "Up to date" ] && pass "install with nothing new does nothing" || fail "install up to date"

publish v2 "$T/sys2.img" "$T/k2.uimg"
$UPD check >/dev/null
[ "$(info latest)" = v2 ] && [ "$(info update)" = yes ] && [ "$(info kernel)" = differs ] && pass "check: v2 published: update available, kernel differs" || fail "check v2"

# a download that is not what SHA256SUMS says
cp "$T/chan/system.img" "$T/keep"; mksys evil "$T/chan/system.img"
if $UPD install 2>/dev/null; then fail "an image that does not match SHA256SUMS was installed"; fi
[ "$(info message)" = "Checksum mismatch" ] && [ ! -s "$T/dev/ubi0_1" ] && pass "an image that does not match SHA256SUMS: Checksum mismatch, nothing written" || fail "checksum"
grep -q "result=Checksum mismatch" "$T/data/phone/update-result" && pass "and that is kept as the last result" || fail "result kept"
cp "$T/keep" "$T/chan/system.img"

$UPD install | sed 's/^/     /'
state_read
[ "$S_ACTIVE $S_TRIAL $S_TRIES" = "a b 1" ] && cmp -s "$T/dev/ubi0_1" "$T/sys2.img" && pass "install: v2 downloaded, checked, in slot b, on trial" || fail "install"
[ "$(info state)" = restart ] && pass "the screen is told a restart is wanted" || fail "restart state"
cmp -s "$T/dev/mtd7" "$T/k1.uimg" && pass "install leaves the kernel alone" || fail "kernel touched by install"

# the restart: slot b on its try, then a healthy minute
rm -rf "$T/run/t48-update"; state_write a b 0; printf 'slot=b\nnote=trial\n' > "$T/run/t48-slot"; echo v2 > "$T/release"
$UPD boot
# but first with a cable in and no address (the switch's link register as
# the Ethernet driver shows it; eth0 as ifconfig does)
echo "imp ctrl 0x0c (bcast on, put back 0 times), gblmgmt 0x80, imp enable 0x1d, link 0x0102" > "$T/diag"
printf '#!/bin/sh\ncat %s 2>/dev/null\n' "$T/ifconfig" > "$T/bin/ifconfig"; chmod +x "$T/bin/ifconfig"
printf '#!/bin/sh\necho reboot >> %s\n' "$T/reboots" > "$T/bin/fake-reboot"; chmod +x "$T/bin/fake-reboot"
echo "eth0      Link encap:Ethernet  HWaddr 80:5E:C0:03:1C:05" > "$T/ifconfig"
export T48_ETH_DIAG="$T/diag" T48_REBOOT=fake-reboot T48_CONSOLE=/dev/null
! $UPD confirm 2>/dev/null && state_read && [ "$S_TRIAL" = b ] && [ ! -e "$T/reboots" ] && pass "a cable in and no address: not confirmed" || fail "confirmed with no network"
! $UPD confirm last 2>/dev/null && state_read && [ "$S_TRIAL" = b ] && [ "$(cat "$T/reboots")" = reboot ] && pass "the last try restarts, so the start goes back" || fail "no restart on the last try"
# the start after that restart: the first stage went back to a
cp "$T/data/phone/update-pending" "$T/pending.keep"
state_write a - 0; printf 'slot=a\nnote=failed=b\n' > "$T/run/t48-slot"
$UPD boot
[ "$(info result)" = "v2 had no network, went back" ] && pass "and that start says why: v2 had no network, went back" || fail "result after no network: $(info result)"
# back to slot b on trial for what follows
cp "$T/pending.keep" "$T/data/phone/update-pending"; sed -i '/^why=/d' "$T/data/phone/update-pending"
state_write a b 0; printf 'slot=b\nnote=trial\n' > "$T/run/t48-slot"; rm -f "$T/reboots"
# a slot standing in for one that did not start (not on trial): no verdict,
# or it would restart for ever while the DHCP server is down
state_write b - 0; printf 'slot=a\nnote=\n' > "$T/run/t48-slot"
$UPD confirm last >/dev/null 2>&1; state_read
[ "$S_ACTIVE $S_TRIAL" = "a -" ] && [ ! -e "$T/reboots" ] && pass "a slot standing in, no address: confirmed, no restart" || fail "standing-in slot restarted or not confirmed"
state_write a b 0; printf 'slot=b\nnote=trial\n' > "$T/run/t48-slot"
# a cable in the PC jack only (port 0) is no cable for this
echo "imp ctrl 0x0c, gblmgmt 0x80, link 0x0101" > "$T/diag"
$UPD confirm >/dev/null 2>&1; state_read; [ "$S_TRIAL" = - ] && [ ! -e "$T/reboots" ] && pass "no cable in the LAN jack (PC jack only): no verdict, confirmed as before" || fail "PC jack only: not confirmed"
state_write a b 0
echo "imp ctrl 0x0c, gblmgmt 0x80, link 0x0102" > "$T/diag"; echo "          inet addr:10.0.0.5  Bcast:10.0.0.255" >> "$T/ifconfig"
$UPD confirm >/dev/null
state_read; [ "$S_ACTIVE $S_TRIAL" = "b -" ] && [ "$(info result)" = "v2 installed" ] && pass "after the restart and a minute: slot b active, last result v2 installed" || fail "confirm"
[ "$(info update)" = unknown ] && [ -z "$(info latest)" ] && pass "what the check before the update found no longer counts once it runs" || fail "latest kept past the update: $(info update)"

# the next one does not start: back on b with the note
mksys three "$T/sys3.img"; publish v3 "$T/sys3.img" "$T/k2.uimg"
$UPD install >/dev/null
rm -rf "$T/run/t48-update"; state_read; state_write b - 0; printf 'slot=b\nnote=failed=a\n' > "$T/run/t48-slot"
$UPD boot
[ "$(info result)" = "v3 did not start, went back" ] && pass "an update that did not start: v3 did not start, went back" || fail "failed note: $(info result)"
printf 'slot=b\nnote=\n' > "$T/run/t48-slot"
# or does not even mount: the first stage starts the active slot in the same start
$UPD install >/dev/null
rm -rf "$T/run/t48-update"; state_read; state_write b a 0; printf 'slot=b\nnote=trial\n' > "$T/run/t48-slot"
$UPD boot
state_read
[ "$S_ACTIVE $S_TRIAL" = "b -" ] && [ "$(info result)" = "v3 did not start, went back" ] && grep -q "note=failed=a" "$T/run/t48-slot" && pass "an update that does not mount: the trial is dropped and noted in the same start" || fail "same-start fallback"
$UPD confirm >/dev/null; state_read; [ "$S_ACTIVE $S_TRIAL" = "b -" ] && pass "and the slot that stood in stays the active one" || fail "confirm after same-start fallback"
printf 'slot=b\nnote=\n' > "$T/run/t48-slot"
$UPD channel http://127.0.0.1:1/none >/dev/null
if $UPD check 2>/dev/null; then fail "check against nothing passed"; fi
[ "$(info result)" = "v3 did not start, went back" ] && pass "a check that fails does not replace the last result" || fail "check result"
$UPD channel "$URL" >/dev/null

# the kernel
if $UPD kernel "$T/k2.uimg" 0000 2>/dev/null; then fail "a kernel with the wrong checksum was written"; fi
head -c 1000 "$T/k2.uimg" > "$T/short.uimg"
if $UPD kernel "$T/short.uimg" "$(sum "$T/short.uimg")" 2>/dev/null; then fail "a kernel cut short was written"; fi
if $UPD kernel "$T/sys2.img" "$(sum "$T/sys2.img")" 2>/dev/null; then fail "a system image was written as a kernel"; fi
mkker k9 "$T/k46.uimg" t46s; mkker k9 "$T/knone.uimg" -
if $UPD kernel "$T/k46.uimg" "$(sum "$T/k46.uimg")" 2>/dev/null; then fail "a T46S kernel was written on a T48S"; fi
if $UPD kernel "$T/knone.uimg" "$(sum "$T/knone.uimg")" 2>/dev/null; then fail "a kernel named for no model was written"; fi
cmp -s "$T/dev/mtd7" "$T/k1.uimg" && pass "kernel: wrong checksum, cut short, not a kernel, a T46S kernel, one named for no model: all refused, partition untouched" || fail "kernel refusals"
$UPD kernel | sed 's/^/     /'
cmp -s "$T/dev/mtd7" "$T/k2.uimg" && [ "$(cat "$T/lock")" = close-kernel ] && pass "kernel from the channel: downloaded, checked, written, read back, lock closed" || fail "kernel write"
$UPD check >/dev/null; [ "$(info kernel)" = same ] && pass "check: kernel the same" || fail "kernel same"
[ "$($UPD kernel)" = "Kernel up to date" ] && pass "kernel with nothing new does nothing" || fail "kernel up to date"
echo "console=ttyAMA0 t48boot=live" > "$T/proc/cmdline"
if $UPD kernel "$T/k1.uimg" "$(sum "$T/k1.uimg")" 2>/dev/null; then fail "a kernel was written on a live start"; fi
pass "started without installing: the kernel is refused"
echo "console=ttyAMA0 t48boot=flash" > "$T/proc/cmdline"

# two at once
mkdir -p "$T/run/t48-update/lock"; echo $$ > "$T/run/t48-update/lock/pid"
if $UPD check 2>/dev/null; then fail "two updates ran at once"; fi
pass "a second run while one is going is refused"
echo 999999 > "$T/run/t48-update/lock/pid"
$UPD check >/dev/null && pass "a lock left by a run that died is taken over" || fail "stale lock"

# ---- the daily check (issue 80) ----
# the two channels, laid out as GitHub serves them: stable v4, testing v5
mksys four "$T/sys4.img"; mksys five "$T/sys5.img"
mkdir -p "$T/gh/latest/download" "$T/gh/download/system-latest"
publish v4 "$T/sys4.img" "$T/k2.uimg"; cp "$T/chan/"* "$T/gh/latest/download/"
publish v5 "$T/sys5.img" "$T/k2.uimg"; cp "$T/chan/"* "$T/gh/download/system-latest/"
export T48_UPDATE_GITHUB="http://127.0.0.1:$PORT/gh" T48_APP="$T/bin/t48-app" TZ=UTC0
printf '#!/bin/sh\n[ "$1" = check ] || exit 2\necho "2 updates"\n' > "$T/bin/t48-app"; chmod +x "$T/bin/t48-app"
before_a=$(sum "$T/dev/ubi0_0"); before_b=$(sum "$T/dev/ubi0_1")
$UPD channel stable >/dev/null
line=$($UPD daily now)
[ "$line" = "daily check: firmware v4 available, 2 app updates" ] && pass "daily check, stable: the newest release and the apps, one line: $line" || fail "daily stable: $line"
[ "$(info latest)" = v4 ] && [ "$(info update)" = yes ] && [ "$(info state)" = idle ] && pass "and the screen is told: v4, update available" || fail "daily stable info"
[ "$(sed -n 's/^last=//p' "$T/data/phone/update-check")" -gt 0 ] && pass "the time of the check is kept" || fail "last not kept"
$UPD channel testing >/dev/null
[ "$($UPD daily now)" = "daily check: firmware v5 available, 2 app updates" ] && [ "$(info latest)" = v5 ] && pass "daily check, testing: the rolling build" || fail "daily testing"
[ "$(sum "$T/dev/ubi0_0")" = "$before_a" ] && [ "$(sum "$T/dev/ubi0_1")" = "$before_b" ] && cmp -s "$T/dev/mtd7" "$T/k2.uimg" && [ ! -e "$T/data/phone/update-pending" ] && pass "it installs nothing: both slots and the kernel as they were" || fail "the daily check wrote something"
grep -q '^running=v2$' "$T/data/phone/update-latest" && pass "what it found is kept in /data, with the version it was compared with" || fail "update-latest"
# several feeds (issue 81): one not reached is said on the same line, the others still counted
printf '#!/bin/sh\n[ "$1" = check ] || exit 2\necho "Up to date, 1 feed not reached"\n' > "$T/bin/t48-app"
line=$($UPD daily now)
[ "$line" = "daily check: firmware v5 available, apps up to date, 1 feed not reached" ] && pass "one feed of several not reached: $line" || fail "daily feeds: $line"
printf '#!/bin/sh\n[ "$1" = check ] || exit 2\necho "1 update, 2 feeds not reached"\n' > "$T/bin/t48-app"
line=$($UPD daily now)
[ "$line" = "daily check: firmware v5 available, 1 app update, 2 feeds not reached" ] && pass "an update, two feeds not reached: $line" || fail "daily feeds: $line"
rm -rf "$T/run/t48-update"
[ "$(info latest)" = v5 ] && [ "$(info update)" = yes ] && pass "after a restart on the same version it still counts" || fail "latest lost at restart"
# quiet when it fails: no status, no result, what was found stays
printf '#!/bin/sh\necho "t48-app: cannot reach the server" >&2\nexit 1\n' > "$T/bin/t48-app"
mv "$T/gh" "$T/gh.away"
was=$(info result)
line=$($UPD daily now)
[ "$line" = "daily check: firmware not reached, apps not reached (cannot reach the server)" ] && pass "nothing reached: one line, $line" || fail "daily failure: $line"
[ "$(info state)" = idle ] && [ "$(info latest)" = v5 ] && [ "$(info result)" = "$was" ] && pass "and quiet: no failure shown, the last find and the last result kept" || fail "daily failure is not quiet: $(info state) $(info latest)"
if $UPD check --quiet 2>/dev/null; then fail "a quiet check against nothing passed"; fi
[ "$(info state)" = idle ] && [ "$(info latest)" = v5 ] && pass "check --quiet: the same" || fail "check --quiet"
mv "$T/gh.away" "$T/gh"
# it leaves the state alone: a kernel written and waiting for its restart, the words of a failed install
for st in 'state=restart\nmessage=' 'state=failed\nmessage=Checksum mismatch'; do
    printf "$st\n" > "$T/run/t48-update/state"; cp "$T/run/t48-update/state" "$T/state.before"
    $UPD daily now >/dev/null
    cmp -s "$T/run/t48-update/state" "$T/state.before" || fail "the daily check changed the state: $(cat "$T/run/t48-update/state")"
done
[ "$(info state)" = failed ] && [ "$(info message)" = "Checksum mismatch" ] && pass "the daily check leaves Restart to finish and a failed install's words as they were" || fail "state after daily"
printf 'state=idle\nmessage=\n' > "$T/run/t48-update/state"

# when it is due: soon after a start when the last check is over a day old, and at this phone's time in the night
due() { echo "${3:-200}.5 1.0" > "$T/proc/uptime"; T48_NOW=$1 $UPD daily due; }
D0=1795392000                             # 2026-11-23 00:00 UTC
printf 'slot=1800\nlast=\n' > "$T/data/phone/update-check"      # 01:30
[ "$(due $((D0 + 50000)))" = yes ] && pass "never checked: due once started" || fail "never checked"
[ "$(due $((D0 + 50000)) x 100)" = no ] && pass "not in the first 3 minutes after a start" || fail "start delay"
[ "$(due 1000)" = no ] && pass "not before the clock is set" || fail "clock not set"
printf 'slot=1800\nlast=%s\n' $((D0 - 86400 + 50000)) > "$T/data/phone/update-check"
[ "$(due $((D0 + 50000)))" = yes ] && pass "last check over a day ago: due" || fail "over a day"
printf 'slot=1800\nlast=%s\n' $((D0 - 3 * 3600)) > "$T/data/phone/update-check"      # 21:00 the day before
[ "$(due $((D0 + 5000)))" = no ] && [ "$(due $((D0 + 5500)))" = yes ] && pass "due at its time in the night, 01:30, not before" || fail "night slot"
printf 'slot=1800\nlast=%s\n' $((D0 + 5500)) > "$T/data/phone/update-check"
[ "$(due $((D0 + 6000)))" = no ] && pass "and once a night" || fail "twice a night"
printf 'slot=1800\nlast=%s\n' $((D0 - 3 * 3600)) > "$T/data/phone/update-check"
[ "$(due $((D0 + 7 * 3600)))" = no ] && pass "a night missed is not made up after 06:00 until a day has passed" || fail "after the night"
printf 'channel=testing\ndaily=off\n' > "$T/data/config/update"
[ "$(due $((D0 + 50000)) x 100000)" = no ] && pass "daily=off: never due" || fail "daily off"
printf 'channel=testing\n' > "$T/data/config/update"
rm "$T/data/phone/update-check"
due $((D0 + 50000)) >/dev/null
s=$(sed -n 's/^slot=//p' "$T/data/phone/update-check")
[ "$s" -ge 0 ] && [ "$s" -lt 14400 ] && pass "this phone's time is chosen at random between 01:00 and 05:00, and kept: slot $s" || fail "slot $s"
# ---- a T46S (issue 10): its own kernel, never the T48S's; the system image is shared ----
printf 'yealink,sip-t46s\0yealink,sip-t4xs\0brcm,bcm11188\0' > "$T/dt/compatible"; echo 66 > "$T/hwid"
mkker t46a "$T/k46a.uimg" t46s; mkker t46b "$T/k46b.uimg" t46s
cp "$T/k46a.uimg" "$T/dev/mtd7"
$UPD channel "$URL" >/dev/null
printf '#!/bin/sh\n[ "$1" = check ] || exit 2\necho "Up to date"\n' > "$T/bin/t48-app"
# a release from before the T46S: system image and T48S kernel only
mksys six "$T/sys6.img"; publish v6 "$T/sys6.img" "$T/k2.uimg"
if $UPD check 2>/dev/null; then fail "a T46S took a release without a T46S kernel"; fi
[ "$(info message)" = "No release for this phone" ] && pass "T46S: a release without a T46S kernel is not for it: No release for this phone" || fail "T46S old release: $(info message)"
if $UPD install 2>/dev/null; then fail "a T46S installed from a release without a T46S kernel"; fi
[ "$(info state)" = failed ] && [ ! -e "$T/data/phone/update-pending" ] && pass "T46S: and install from it writes nothing" || fail "T46S install from an old release"
[ "$($UPD daily now)" = "daily check: no firmware release for this phone, apps up to date" ] && pass "T46S: the daily check says so in its line" || fail "T46S daily: $($UPD daily now)"
# both kernels published
cp "$T/k46b.uimg" "$T/chan/T46S-kernel.uimg"
( cd "$T/chan" && sha256sum system.img T48S-kernel.uimg T46S-kernel.uimg > SHA256SUMS )
$UPD check >/dev/null
[ "$(info latest)" = v6 ] && [ "$(info update)" = yes ] && [ "$(info kernel)" = differs ] && pass "T46S: both kernels published: update available, compared with the T46S kernel" || fail "T46S check"
$UPD kernel >/dev/null
cmp -s "$T/dev/mtd7" "$T/k46b.uimg" && pass "T46S: the kernel from the channel is the T46S's, never the T48S's" || fail "T46S kernel write"
$UPD check >/dev/null; [ "$(info kernel)" = same ] && pass "T46S: check: kernel the same" || fail "T46S kernel same"
# a release whose T46S kernel is really the T48S's
cp "$T/k2.uimg" "$T/chan/T46S-kernel.uimg"
( cd "$T/chan" && sha256sum system.img T48S-kernel.uimg T46S-kernel.uimg > SHA256SUMS )
$UPD check >/dev/null
if $UPD kernel 2>/dev/null; then fail "a T48S kernel published as the T46S's was written"; fi
[ "$(info message)" = "Kernel is not for this phone" ] && cmp -s "$T/dev/mtd7" "$T/k46b.uimg" && pass "T46S: a T48S kernel under the T46S's name: Kernel is not for this phone, nothing written" || fail "T46S mislabelled kernel: $(info message)"
if $UPD kernel "$T/k2.uimg" "$(sum "$T/k2.uimg")" 2>/dev/null; then fail "a T48S kernel was written on a T46S by hand"; fi
cmp -s "$T/dev/mtd7" "$T/k46b.uimg" && pass "T46S: a T48S kernel by hand is refused too" || fail "T46S kernel by hand"
# the chip says T48S, the device tree T46S: no model, nothing fetched
echo 65 > "$T/hwid"
if $UPD check 2>/dev/null; then fail "a check passed with the model in doubt"; fi
[ "$(info message)" = "Phone model not known" ] && pass "the chip and the device tree disagree: Phone model not known" || fail "model in doubt: $(info message)"
if $UPD kernel "$T/k46a.uimg" "$(sum "$T/k46a.uimg")" 2>/dev/null; then fail "a kernel was written with the model in doubt"; fi
cmp -s "$T/dev/mtd7" "$T/k46b.uimg" && pass "and no kernel is written by hand either" || fail "kernel with the model in doubt"
# ---- signed releases (issue #108) ----
# the phone's t48-verify, and test-mldsa for throwaway keys, from the same code
M=$HERE/native/third_party/mldsa-native
MF="-I$M -DMLD_CONFIG_PARAMETER_SET=65 -DMLD_CONFIG_NAMESPACE_PREFIX=t48_mldsa"
${CC:-cc} -O2 $MF -DMLD_CONFIG_NO_KEYPAIR_API -DMLD_CONFIG_NO_SIGN_API -DMLD_CONFIG_NO_RANDOMIZED_API \
    -o "$T/bin/t48-verify" "$HERE/native/t48-verify.c" "$M"/src/*.c "$M"/src/fips202/*.c
${CC:-cc} -O2 $MF -o "$T/bin/test-mldsa" "$HERE/tools/test-mldsa.c" "$M"/src/*.c "$M"/src/fips202/*.c
for k in key1 key2 other; do test-mldsa keygen "$T/$k.pub" "$T/$k.sk"; done
printf '# release keys\n' | cat - "$T/key1.pub" > "$T/keys.pem"
# a T48S again, slot b running and known good, built at time 1000
printf 'yealink,sip-t48s\0yealink,sip-t4xs\0brcm,bcm11188\0' > "$T/dt/compatible"; echo 65 > "$T/hwid"
cp "$T/k2.uimg" "$T/dev/mtd7"; state_write b - 0; printf 'slot=b\nnote=\n' > "$T/run/t48-slot"
rm -rf "$T/run/t48-update"; rm -f "$T/data/phone/update-pending"
printf 'v6\nbuilt=1970-01-01\ntime=1000\n' > "$T/release"
$UPD channel "$URL" >/dev/null
# as CI publishes: VERSION with the build time, and in the signed list
mksys seven "$T/sys7.img"; mkker k7 "$T/k7.uimg"
pubs() { # VERSION TIME SYSTEM KERNEL
    publish "$1" "$3" "$4"; rm -f "$T/chan/T46S-kernel.uimg" "$T/chan/SHA256SUMS.sig"
    [ -z "$2" ] || printf '%s\ntime=%s\n' "$1" "$2" > "$T/chan/VERSION"
    ( cd "$T/chan" && sha256sum VERSION system.img T48S-kernel.uimg > SHA256SUMS )
}
# sign [KIND] KEY...: SHA256SUMS.sig, one signature per key; KIND channel unless told
sign() {
    kind=channel; case "$1" in channel|stick) kind=$1; shift ;; esac
    : > "$T/chan/SHA256SUMS.sig"; for k in "$@"; do test-mldsa sign "$T/$k.sk" $kind "$T/chan/SHA256SUMS" >> "$T/chan/SHA256SUMS.sig"; done
}
slots() { echo "$(sum "$T/dev/ubi0_0") $(sum "$T/dev/ubi0_1") $(sum "$T/dev/mtd7")"; }
# refused NAME MESSAGE: check, install and kernel all refuse with MESSAGE, and nothing is written
refused() {
    before=$(slots)
    if $UPD check 2>/dev/null || $UPD install 2>/dev/null || $UPD kernel 2>/dev/null; then fail "$1: accepted"; fi
    [ "$(info message)" = "$2" ] && [ "$(slots)" = "$before" ] && [ ! -e "$T/data/phone/update-pending" ] &&
        pass "$1: $2, check, install and kernel refused, nothing written" || fail "$1: $(info message)"
}

# an image from before the release key: the placeholder has no key, so no signature is asked for
printf '# SPDX-License-Identifier: AGPL-3.0-or-later\n# PLACEHOLDER: no key yet.\n' > "$T/placeholder.pem"
T48_RELEASE_KEYS=$T/placeholder.pem
export T48_RELEASE_KEYS
t48-verify -k "$T48_RELEASE_KEYS" && fail "the placeholder holds a key"
# the image as built now: the key file in the tree holds a key t48-verify reads
t48-verify -k "$HERE/buildroot/board/t48s/rootfs-overlay/etc/t48-release-keys.pem" && pass "the tree's key file holds a release key" || fail "the tree's key file does not read"
pubs v7 "" "$T/sys7.img" "$T/k7.uimg"
$UPD check >/dev/null && [ "$(info latest)" = v7 ] && pass "the placeholder key file holds no key: an unsigned release is taken, as before #108" || fail "placeholder: $(info message)"
# and an image with no key does not look at the signature file at all
sign other
$UPD check >/dev/null && [ "$(info latest)" = v7 ] && pass "an image with no key ignores SHA256SUMS.sig, even a bad one" || fail "no key, signature present"
# a t48-verify that will not run (crash, not executable) must not stop updates on the placeholder
printf '#!/bin/sh\nexit 139\n' > "$T/bin/broken-verify"; chmod +x "$T/bin/broken-verify"
T48_VERIFY="$T/bin/broken-verify" $UPD check >/dev/null && [ "$(info latest)" = v7 ] && pass "a broken t48-verify with the placeholder: updates go on" || fail "broken verify, placeholder: $(info message)"

export T48_RELEASE_KEYS="$T/keys.pem"
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"
refused "no signature file" "Release not signed. Try again later"
export T48_VERIFY="$T/bin/broken-verify"
refused "a broken t48-verify with a key" "Release key unreadable. Install from a USB stick"
unset T48_VERIFY
[ "$($UPD daily now)" = "daily check: firmware refused (not signed), apps up to date" ] && pass "the daily check says so in its line" || fail "daily unsigned: $($UPD daily now)"
sign other
refused "signed with a key the image does not hold" "Bad release signature. Try again later"
sign key1; printf '\001' | dd of="$T/chan/SHA256SUMS.sig" bs=1 seek=1000 conv=notrunc 2>/dev/null
refused "a signature with one byte changed" "Bad release signature. Try again later"
sign key1; head -c 3000 "$T/chan/SHA256SUMS.sig" > "$T/cut"; mv "$T/cut" "$T/chan/SHA256SUMS.sig"
refused "a signature cut short" "Bad release signature. Try again later"
[ "$($UPD daily now)" = "daily check: firmware refused (bad signature), apps up to date" ] && pass "the daily check says so in its line" || fail "daily bad: $($UPD daily now)"
sign stick key1
refused "a stick's signature (its own context) in a channel's place" "Bad release signature. Try again later"
# the attack itself: a good signature, then another image and its sum in SHA256SUMS
sign key1; mksys evil "$T/evil.img"; cp "$T/evil.img" "$T/chan/system.img"
sed -i "s/^[0-9a-f]*  system.img\$/$(sum "$T/evil.img")  system.img/" "$T/chan/SHA256SUMS"
refused "SHA256SUMS changed after signing" "Bad release signature. Try again later"
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"; sign key1; printf 'v99\ntime=2000\n' > "$T/chan/VERSION"
refused "VERSION changed after signing" "Checksum mismatch"
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"; ( cd "$T/chan" && sha256sum system.img T48S-kernel.uimg > SHA256SUMS ); sign key1
refused "a signed list without VERSION in it (as a stick's is)" "Checksum mismatch"
# far too long a list: curl stops at 64 KB; t48-verify calls a longer file bad, not a broken key
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"; head -c 70000 /dev/zero | tr '\0' a >> "$T/chan/SHA256SUMS"; sign key1
refused "a SHA256SUMS over 64 KB" "No release found"
rc=0; t48-verify "$T/keys.pem" channel "$T/chan/SHA256SUMS.sig" "$T/chan/SHA256SUMS" || rc=$?
[ $rc = 1 ] && pass "and t48-verify calls it bad (1), not a key that does not read (2)" || fail "oversized: t48-verify $rc"
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"; sign key1
cp "$T/keys.pem" "$T/keys.keep"; sed -i '3s/./!/' "$T/keys.pem"
refused "a key in the image that does not read" "Release key unreadable. Install from a USB stick"
# one rule for a key: a block that is indented still counts, and is checked
sed 's/^/  /' "$T/keys.keep" > "$T/keys.pem"
t48-verify -k "$T/keys.pem" && rm "$T/chan/SHA256SUMS.sig" && refused "an indented key block still counts as a key" "Release not signed. Try again later" || fail "indented key"
cp "$T/keys.keep" "$T/keys.pem"; sign key1
# and a channel's signature is no stick's
t48-verify "$T/keys.pem" stick "$T/chan/SHA256SUMS.sig" "$T/chan/SHA256SUMS" && fail "a channel signature passed as a stick's"
pass "a channel's signature is refused in a stick's place"

# older than the running release: refused on any channel
pubs v5 999 "$T/sys7.img" "$T/k7.uimg"; sign key1
refused "a release built before the running one" "Older than the running release"
[ "$($UPD daily now)" = "daily check: firmware refused (older than running), apps up to date" ] && pass "the daily check says so in its line" || fail "daily older: $($UPD daily now)"
pubs v7 "" "$T/sys7.img" "$T/k7.uimg"; sign key1
refused "a signed VERSION with no time" "Release not dated. Try again later"
# a channel change does not get round it: testing at 3000, stable at 1500, running 2500
mksys tst "$T/systst.img"; mksys stb "$T/sysstb.img"
pubs 20261210-aaaaaaa 3000 "$T/systst.img" "$T/k7.uimg"; sign key1; rm -rf "$T/gh/download/system-latest"; mkdir -p "$T/gh/download/system-latest"; cp "$T/chan/"* "$T/gh/download/system-latest/"
pubs v0.3.0 1500 "$T/sysstb.img" "$T/k7.uimg"; sign key1; rm -rf "$T/gh/latest/download"; mkdir -p "$T/gh/latest/download"; cp "$T/chan/"* "$T/gh/latest/download/"
printf '20261209-bbbbbbb\ntime=2500\n' > "$T/release"
$UPD channel testing >/dev/null
$UPD check >/dev/null && [ "$(info latest)" = 20261210-aaaaaaa ] && pass "testing, built after the running one: taken" || fail "testing newer: $(info message)"
$UPD channel stable >/dev/null
refused "stable after testing, its release built before the running one" "Older than the running release"
printf 'v0.3.0\ntime=1500\n' > "$T/release"
$UPD check >/dev/null && [ "$(info update)" = yes ] && pass "the same release built at the same time as the running one is no older" || fail "same time: $(info message)"
printf 'v6\nbuilt=1970-01-01\ntime=1000\n' > "$T/release"
$UPD channel "$URL" >/dev/null

# a good signature: check, install and kernel go ahead, from a folder of their own
pubs v7 2000 "$T/sys7.img" "$T/k7.uimg"; sign key1
mksys planted "$T/tmp/t48-update.img"; cp "$T/tmp/t48-update.img" "$T/planted"; ln -sf "$T/evil.img" "$T/tmp/t48-update.kernel"
$UPD check >/dev/null && [ "$(info latest)" = v7 ] && [ "$(info update)" = yes ] && pass "signed with the image's key: check finds v7" || fail "good signature: $(info message)"
$UPD install >/dev/null && cmp -s "$T/dev/ubi0_0" "$T/sys7.img" && pass "and install writes it" || fail "install signed"
$UPD kernel >/dev/null && cmp -s "$T/dev/mtd7" "$T/k7.uimg" && pass "and kernel writes its kernel" || fail "kernel signed"
cmp -s "$T/tmp/t48-update.img" "$T/planted" && [ -L "$T/tmp/t48-update.kernel" ] && [ -z "$(find "$T/tmp" -mindepth 1 -type d)" ] &&
    pass "downloads go to a fresh private folder, removed after: files planted under the old names are neither used nor touched" || fail "download folder"
state_write b - 0; printf 'slot=b\nnote=\n' > "$T/run/t48-slot"; rm -rf "$T/run/t48-update"; rm -f "$T/data/phone/update-pending"

# changing keys: an image with both; releases signed with the new one, or both
cat "$T/key1.pub" "$T/key2.pub" > "$T/keys.pem"
mksys eight "$T/sys8.img"; pubs v8 3000 "$T/sys8.img" "$T/k7.uimg"; sign key2
$UPD check >/dev/null && [ "$(info latest)" = v8 ] && pass "an image with two keys takes a release signed with the second" || fail "second key: $(info message)"
cp "$T/key1.pub" "$T/keys.pem"
refused "an image with the old key alone, a release signed with the new one" "Bad release signature. Try again later"
sign other key2 key1
$UPD check >/dev/null && [ "$(info latest)" = v8 ] && pass "a release signed with several keys: any one the image holds will do" || fail "several signatures: $(info message)"

# tools/t48-sign, the release signer, with OpenSSL; only where it has ML-DSA (3.5 and later)
if openssl genpkey -algorithm ML-DSA-65 -out "$T/ossl1.pem" 2>/dev/null; then
    openssl genpkey -algorithm ML-DSA-65 -out "$T/ossl2.pem"
    openssl pkey -in "$T/ossl1.pem" -pubout -out "$T/ossl1.pub"; openssl pkey -in "$T/ossl2.pem" -pubout -out "$T/ossl2.pub"
    sh "$HERE/tools/t48-sign" -k "$T/ossl1.pem" channel "$T/chan/SHA256SUMS" >/dev/null
    cp "$T/ossl1.pub" "$T/keys.pem"
    $UPD check >/dev/null && pass "t48-sign channel with an OpenSSL key: the phone's check takes it" || fail "t48-sign: $(info message)"
    sh "$HERE/tools/t48-sign" -k "$T/ossl1.pem" stick "$T/chan/SHA256SUMS" >/dev/null
    t48-verify "$T/keys.pem" stick "$T/chan/SHA256SUMS.sig" "$T/chan/SHA256SUMS" && ! $UPD check 2>/dev/null &&
        pass "t48-sign stick: verifies as a stick's, refused as a channel's" || fail "t48-sign stick"
    RELEASE_SIGNING_KEY=$(cat "$T/ossl1.pem" "$T/ossl2.pem") sh "$HERE/tools/t48-sign" channel "$T/chan/SHA256SUMS" >/dev/null
    [ "$(wc -c < "$T/chan/SHA256SUMS.sig")" = 6618 ] && cp "$T/ossl2.pub" "$T/keys.pem" && $UPD check >/dev/null &&
        pass "t48-sign with two keys in RELEASE_SIGNING_KEY, as CI does while keys change: both signatures, either verifies" || fail "t48-sign two keys"
    if RELEASE_SIGNING_KEY= sh "$HERE/tools/t48-sign" channel "$T/chan/SHA256SUMS" 2>/dev/null || sh "$HERE/tools/t48-sign" -k "$T/key1.pub" channel "$T/chan/SHA256SUMS" 2>/dev/null; then fail "t48-sign without a private key"; fi
    pass "t48-sign with no key, or a public key: refused"
else
    echo "skip t48-sign: this OpenSSL has no ML-DSA (3.5 or later)"
fi
echo "all updater tests passed"
