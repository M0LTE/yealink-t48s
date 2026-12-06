# SPDX-License-Identifier: AGPL-3.0-or-later
# t48-web: the phone's web setup page (docs/web.md). Plain make.
#   make            for this PC: build/t48-web
#   make check      the tests: the handlers over HTTP, then the page and the
#                   shell's simulator together (pictures land in build/shots/)
#   make shots      pictures of the pages for the docs (needs Playwright)
#   make CC=~/src-build/t48s/bin/armcc O=build-arm     for the phone (static, musl)
#   make LIB=/path/to/libt48.a $(O)/t48-web   against an installed libt48 (Buildroot)
CC ?= cc
O ?= build
CFLAGS ?= -O2
SHELL_DIR ?= ../shell
AUDIOD_INCLUDE ?= ../audiod/include
LIBT48_INCLUDE ?= ../libt48/include
CFLAGS += -std=gnu99 -Wall -Wextra -Wno-format-truncation -D_GNU_SOURCE -ffunction-sections -fdata-sections \
	-I. -I$(SHELL_DIR) -I$(LIBT48_INCLUDE) -I$(AUDIOD_INCLUDE)
LIB ?= ../libt48/$(O)/libt48.a
# OpenSSL for HTTPS (docs/web.md#https), 3.5 or later for ML-KEM and ML-DSA: this PC's own through pkg-config,
# or OPENSSL=PREFIX for one built elsewhere (the phone's, Buildroot's staging), linked statically
OPENSSL ?=
ifeq ($(OPENSSL),)
SSL_CFLAGS := $(shell pkg-config --cflags openssl 2>/dev/null)
SSL_LIBS := $(shell pkg-config --libs openssl 2>/dev/null || echo -lssl -lcrypto)
else
SSL_CFLAGS := -I$(OPENSSL)/include
SSL_LIBS := $(OPENSSL)/lib/libssl.a $(OPENSSL)/lib/libcrypto.a
endif
CFLAGS += $(SSL_CFLAGS)
# the settings store, the reader of app manifests, the dial plan's checker and the accounts' names are the shell's own files:
# one implementation of each
SRC = http.c pages.c ctrl.c wav.c tls.c acme.c $(O)/assets.c $(SHELL_DIR)/config.c $(SHELL_DIR)/manifest.c $(SHELL_DIR)/dialplan.c \
	$(SHELL_DIR)/certs.c $(SHELL_DIR)/webcert.c $(SHELL_DIR)/names.c $(SHELL_DIR)/e2ekeys.c
T48_VERSION ?= $(shell git describe --always --dirty 2>/dev/null)
ifneq ($(T48_VERSION),)
CFLAGS += -DT48_VERSION='"$(T48_VERSION)"'
endif

# Test hooks (T48_NOW, the simulator's clock, T48_NOSEED, T48_DNS_NAME) are compiled in only with
# T48_TEST=1, which make check sets and Buildroot does not; a change of mode rebuilds
ifneq ($(filter check,$(MAKECMDGOALS)),)
T48_TEST := 1
endif
ifneq ($(T48_TEST),)
CFLAGS += -DT48_TEST
endif

all: $(O)/t48-web

$(O)/.test-mode: FORCE
	@mkdir -p $(O)
	@echo "$(T48_TEST)" | cmp -s - $@ || echo "$(T48_TEST)" > $@

ifeq ($(origin LIB),file)
$(LIB): FORCE
	$(MAKE) -C ../libt48 CC="$(CC)" O=$(O)
endif

# the style sheet (every theme) and two faces of each theme's font (libt48/tools/mkwebfont.py makes those)
FONTS = fonts/b612-regular.woff2 fonts/b612-bold.woff2 fonts/plex-regular.woff2 fonts/plex-bold.woff2 \
	fonts/figtree-regular.woff2 fonts/figtree-bold.woff2

$(O)/assets.c: style.css t48.js $(FONTS) mkassets.sh
	@mkdir -p $(O)
	sh mkassets.sh style.css t48.js $(FONTS) > $@

$(O)/t48-web: $(SRC) web.h $(SHELL_DIR)/shell.h $(SHELL_DIR)/zones.h $(SHELL_DIR)/certs.h $(SHELL_DIR)/webcert.h $(SHELL_DIR)/names.h $(LIB) $(O)/.test-mode
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -Wl,--gc-sections -o $@ $(SRC) $(LIB) $(SSL_LIBS) -lm

# the tests' TLS client and test CA (tests/tlstest.c), on the same OpenSSL
$(O)/t48-tlstest: tests/tlstest.c $(O)/.test-mode
	@mkdir -p $(O)
	$(CC) $(CFLAGS) -o $@ tests/tlstest.c $(SSL_LIBS)

# the shell's simulator and t48-config, for the tests
shell: FORCE
	$(MAKE) -C $(SHELL_DIR) O=$(O) T48_TEST=$(T48_TEST) all $(O)/apps $(O)/feeds

check: all shell $(O)/t48-tlstest
	python3 tests/test_web.py $(O)
	sh tests/with-phone.sh $(O)
	@echo "all web tests passed"

shots: all shell
	sh tests/shots.sh $(O)

clean:
	rm -rf build build-arm

FORCE:
.PHONY: all shell check shots clean FORCE
