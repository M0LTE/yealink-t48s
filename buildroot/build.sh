#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# Build the T48S root filesystem (and optionally the SDK) with Buildroot.
#   buildroot/build.sh WORKDIR [MAKE TARGETS...]
# Downloads the pinned Buildroot release into WORKDIR, checks its SHA-256, and
# builds t48s_defconfig in WORKDIR/output. With no targets it runs "all", which
# leaves the root filesystem in WORKDIR/output/images/rootfs.cpio; add "sdk" for
# the SDK tarball. Set BR2_DL_DIR and BR2_CCACHE_DIR to share downloads and the
# compiler cache between builds. Host needs: Buildroot's usual packages.
# The pin follows Buildroot's long-term (YYYY.02.x) line.
set -e
BR_VERSION=2026.02.3
BR_SHA256=5a59e7501b0b4ec52c41f4bfa79412320e0b37eae5f719605a258e8d0c6fc7fb
[ -n "$1" ] || { echo "usage: $0 WORKDIR [MAKE TARGETS...]" >&2; exit 2; }
EXT=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$1"; WORK=$(cd "$1" && pwd); shift
BR="$WORK/buildroot-$BR_VERSION"
if [ ! -d "$BR" ]; then
    TARBALL="$WORK/buildroot-$BR_VERSION.tar.xz"
    [ -f "$TARBALL" ] || curl -fsSL -o "$TARBALL" "https://buildroot.org/downloads/buildroot-$BR_VERSION.tar.xz"
    echo "$BR_SHA256  $TARBALL" | sha256sum -c -
    tar -C "$WORK" -xf "$TARBALL"
fi
# OpenSSL 4.1 rather than the release's 3.6, for DTLS 1.3 (end-to-end
# calls, docs/e2e.md). The release's package and its patches build it
# unchanged; only the version and the checksum differ. OpenSSL 4 has no
# c_rehash script, so the CA list is hashed with "openssl rehash".
OSSL_VERSION=4.1.0
OSSL_SHA256=50c17baf54cb008f6ce42d50deb4b28050a1aad711636cabd4b241c7e90cc2fd
sed -i "s/^LIBOPENSSL_VERSION = .*/LIBOPENSSL_VERSION = $OSSL_VERSION/" "$BR/package/libopenssl/libopenssl.mk"
sed -i "s/^sha256 .* openssl-.*\.tar\.gz\$/sha256  $OSSL_SHA256  openssl-$OSSL_VERSION.tar.gz/" \
    "$BR/package/libopenssl/libopenssl.hash"
sed -i 's|$(HOST_DIR)/bin/c_rehash |$(HOST_DIR)/bin/openssl rehash |' "$BR/package/ca-certificates/ca-certificates.mk"
grep -q 'openssl rehash' "$BR/package/ca-certificates/ca-certificates.mk" &&
    grep -q "^LIBOPENSSL_VERSION = $OSSL_VERSION\$" "$BR/package/libopenssl/libopenssl.mk" &&
    grep -q "$OSSL_SHA256  openssl-$OSSL_VERSION" "$BR/package/libopenssl/libopenssl.hash" ||
    { echo "could not set OpenSSL $OSSL_VERSION in $BR/package/libopenssl" >&2; exit 1; }
# dropbear 2026.94 rather than the release's 2026.91: later security fixes
# (authorized_keys parsing, X11, memory use). It has the ML-KEM hybrid key
# exchange (mlkem768x25519-sha256), on by default; OpenSSH 10 picks it.
DB_VERSION=2026.94
DB_SHA256=e098034a843699200c8c977a991fff73159735bf795d5f72ef672c41a6b1ae81
sed -i "s/^DROPBEAR_VERSION = .*/DROPBEAR_VERSION = $DB_VERSION/" "$BR/package/dropbear/dropbear.mk"
sed -i "s/^sha256 .* dropbear-.*\.tar\.bz2\$/sha256  $DB_SHA256  dropbear-$DB_VERSION.tar.bz2/" \
    "$BR/package/dropbear/dropbear.hash"
grep -q "^DROPBEAR_VERSION = $DB_VERSION\$" "$BR/package/dropbear/dropbear.mk" &&
    grep -q "$DB_SHA256  dropbear-$DB_VERSION" "$BR/package/dropbear/dropbear.hash" ||
    { echo "could not set dropbear $DB_VERSION in $BR/package/dropbear" >&2; exit 1; }
OUT="$WORK/output"
make -C "$BR" O="$OUT" BR2_EXTERNAL="$EXT" t48s_defconfig >/dev/null
# T48S_BR_FRAGMENT: a file of options laid over the defconfig (configs/kernel6.fragment)
if [ -n "$T48S_BR_FRAGMENT" ]; then
    FRAG=$(cd "$(dirname "$T48S_BR_FRAGMENT")" && pwd)/$(basename "$T48S_BR_FRAGMENT")
    (cd "$OUT" && "$BR/support/kconfig/merge_config.sh" -m .config "$FRAG" >/dev/null)
    make -C "$OUT" olddefconfig >/dev/null
    grep -v '^#' "$FRAG" | grep . | while read -r o; do
        grep -qxF "$o" "$OUT/.config" || { echo "fragment option not taken: $o" >&2; exit 1; }
    done
fi
[ $# -gt 0 ] || set -- all
make -C "$OUT" "$@"
ls -l "$OUT/images"
