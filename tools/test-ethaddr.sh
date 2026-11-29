#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# test-ethaddr.sh: run the Ethernet driver's reading of the phone's MAC address
# from U-Boot's environment (kernel6/drivers/t48s_eth_mac.h) on this PC. Before
# it, every phone running our kernel had the same address.
#
#   test-ethaddr.sh [ENV.bin]
#
# Environments are made here, then broken one way at a time. With a dump of a
# phone's env partition (its first 4 KB of data, as dumps/mtd2-env.bin), that
# phone's own address is printed too.
set -e
HERE=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cat > "$T/t.c" <<'EOC'
#include <stdio.h>
#include "t48s_eth_mac.h"
int main(int argc, char **argv)
{
	unsigned char env[T48S_ETHENV_LEN + 1], mac[6];
	FILE *f;
	size_t n;
	int r;

	if (argc != 2 || !(f = fopen(argv[1], "rb")))
		return 2;
	n = fread(env, 1, sizeof env, f);
	fclose(f);
	if (n > T48S_ETHENV_LEN)
		n = T48S_ETHENV_LEN;	/* a whole dump: the block is its start */
	r = t48s_ethenv_mac(env, n, mac);
	if (r)
		printf("%s\n", t48s_ethenv_why[r]);
	else
		printf("%02x:%02x:%02x:%02x:%02x:%02x\n", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return 0;
}
EOC
cc -Wall -Wextra -Werror -O2 -I"$HERE/kernel6/drivers" -o "$T/t" "$T/t.c"
pass() { echo "ok   $*"; }
fail() { echo "FAIL $*" >&2; exit 1; }
want() { got=$("$T/t" "$1"); [ "$got" = "$2" ] && pass "$3" || fail "$3: got \"$got\""; }

python3 -I - "$T" <<'EOP'
import struct, sys, zlib
out = sys.argv[1]
good = [("bootcmd", "run bootnand"), ("bootdelay", "1"),
        ("bootnand", "setenv bootargs eth=$(ethaddr) noinitrd root=/dev/mtdblock8 ro ${mtdparts}; setenv autostart yes; nboot 0x02680000 0 0x015A0000"),
        ("ethaddr", "80:5E:C0:12:34:56"), ("baudrate", "115200")]
def block(vs, crc=True, pad=b"\0", raw=None):
    data = raw if raw is not None else b"".join(("%s=%s" % kv).encode() + b"\0" for kv in vs) + b"\0"
    data = data + pad * (4092 - len(data))
    c = zlib.crc32(data) if crc else zlib.crc32(data) ^ 1
    return struct.pack("<I", c) + data
def put(name, b):
    open("%s/%s" % (out, name), "wb").write(b)
def edit(val):
    return [(k, val if k == "ethaddr" else v) for k, v in good]
put("good", block(good))
put("good-ff", block(good, pad=b"\xff"))
put("dump", block(good) + b"\xff" * 4096)
put("lower", block(edit("80:5e:c0:ab:cd:ef")))
put("first", block([("ethaddr", "00:15:65:00:00:01")] + good))
put("crc", block(good, crc=False))
put("short", block(good)[:4095])
put("erased", b"\xff" * 4096)
put("none", block([kv for kv in good if kv[0] != "ethaddr"]))
put("prefix", block([kv for kv in good if kv[0] != "ethaddr"] + [("ethaddr2", "80:5e:c0:00:00:02"), ("xethaddr", "80:5e:c0:00:00:03")]))
put("empty", block(edit("")))
put("dashes", block(edit("80-5e-c0-12-34-56")))
put("long", block(edit("80:5e:c0:12:34:56:78")))
put("space", block(edit("80:5e:c0:12:34:56 ")))
put("hex", block(edit("80:5e:c0:12:34:5g")))
put("multicast", block(edit("01:00:5e:00:00:01")))
put("zero", block(edit("00:00:00:00:00:00")))
put("broadcast", block(edit("ff:ff:ff:ff:ff:ff")))
raw = b"".join(("%s=%s" % kv).encode() + b"\0" for kv in good[:3])
raw = raw + b"x" * (4092 - len(raw))
put("unterminated", struct.pack("<I", zlib.crc32(raw)) + raw)
EOP
want "$T/good" "80:5e:c0:12:34:56" "the address from a good environment"
want "$T/good-ff" "80:5e:c0:12:34:56" "the same, the rest of the block erased"
want "$T/dump" "80:5e:c0:12:34:56" "the same, from a dump longer than the block"
want "$T/lower" "80:5e:c0:ab:cd:ef" "lower case hex"
want "$T/first" "00:15:65:00:00:01" "the first ethaddr when there are two"
want "$T/crc" "CRC wrong" "a wrong CRC refuses"
want "$T/short" "not one environment block" "a short read refuses"
want "$T/erased" "CRC wrong" "an erased block refuses"
want "$T/none" "no ethaddr" "no ethaddr"
want "$T/prefix" "no ethaddr" "ethaddr2 and xethaddr are not ethaddr"
want "$T/empty" "ethaddr is not a usable address" "an empty ethaddr refuses"
want "$T/dashes" "ethaddr is not a usable address" "dashes refuse"
want "$T/long" "ethaddr is not a usable address" "seven bytes refuse"
want "$T/space" "ethaddr is not a usable address" "a trailing space refuses"
want "$T/hex" "ethaddr is not a usable address" "a digit that is not hex refuses"
want "$T/multicast" "ethaddr is not a usable address" "a multicast address refuses"
want "$T/zero" "ethaddr is not a usable address" "all zeros refuses"
want "$T/broadcast" "ethaddr is not a usable address" "broadcast refuses"
want "$T/unterminated" "environment not terminated" "a list running off the block refuses"

if [ -n "$1" ]; then
    echo "     $1: $("$T/t" "$1")"
fi
echo "all passed"
