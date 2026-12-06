#!/bin/sh
# SPDX-License-Identifier: AGPL-3.0-or-later
# OpenSSL 4.1 for this PC, for the web setup page's tests (docs/web.md#https): its HTTPS needs
# ML-KEM and ML-DSA, which OpenSSL before 3.5 lacks (Ubuntu 24.04 has 3.0). The phone's version
# and the same configuration as sip/build.sh, static, in PREFIX (default ~/.cache/t48-openssl-4.1.0).
#   tools/host-openssl.sh [PREFIX]  then  make -C webconfig check OPENSSL=PREFIX
set -e
V=openssl-4.1.0
SHA=50c17baf54cb008f6ce42d50deb4b28050a1aad711636cabd4b241c7e90cc2fd
P=${1:-$HOME/.cache/t48-$V}
[ -f "$P/lib/libcrypto.a" ] && [ -f "$P/lib/libssl.a" ] && { echo "$P"; exit 0; }
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
curl -fsSL -o "$W/$V.tar.gz" "https://github.com/openssl/openssl/releases/download/$V/$V.tar.gz"
echo "$SHA  $W/$V.tar.gz" | sha256sum -c - >/dev/null
tar -C "$W" -xzf "$W/$V.tar.gz"
cd "$W/$V"
./Configure linux-x86_64 --prefix="$P" --libdir=lib --openssldir=/etc/ssl threads no-shared no-dso \
    no-docs no-tests no-apps no-fuzz-libfuzzer no-fuzz-afl \
    no-rc5 no-rc2 no-rc4 no-md2 no-md4 no-mdc2 no-blake2 no-idea no-seed no-des no-rmd160 \
    no-whirlpool no-bf no-cast no-weak-ssl-ciphers no-psk no-comp no-argon2 \
    no-cmp no-thread-pool no-default-thread-pool no-module \
    no-quic no-siv no-sm2-precomp no-ssl-trace no-unit-test no-crypto-mdebug no-autoerrinit -DOPENSSL_NO_ASYNC >/dev/null
make -j"$(nproc)" build_libs >/dev/null
make install_dev >/dev/null
echo "$P"
