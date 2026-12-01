# The app SDK

Everything needed to build apps for the T48 firmware without this repository: the cross compiler and musl for the phone (Buildroot's relocatable SDK), libt48 and its headers, mbedTLS, the PC simulator, a packaging tool and shared make rules. Issue [#21](https://github.com/M0LTE/yealink-t48s/issues/21). Apps themselves live in [M0LTE/yealink-t48s-apps](https://github.com/M0LTE/yealink-t48s-apps), which has a guide to writing one.

## Getting it

The newest build is always at the same address, on the rolling pre-release `sdk-latest`:

```
curl -fsSLO https://github.com/M0LTE/yealink-t48s/releases/download/sdk-latest/t48s-sdk.tar.gz
curl -fsSLO https://github.com/M0LTE/yealink-t48s/releases/download/sdk-latest/t48s-sdk.tar.gz.sha256
sha256sum -c t48s-sdk.tar.gz.sha256
tar -xzf t48s-sdk.tar.gz                 # makes t48s-sdk/
t48s-sdk/relocate-sdk.sh                 # once, after unpacking or moving it
export T48_SDK=$PWD/t48s-sdk
```

Each firmware release (a `v*` tag) also carries `t48s-sdk.tar.gz`, built from the same commit as the firmware; use one of those when you want a fixed SDK. `sdk-latest` is updated by the build workflow when it is run by hand (`gh workflow run build.yml`) or for a release tag; its notes say which commit it came from. It runs on x86-64 Linux.

Every build of `main` also puts its SDK on `system-latest`, the phones' testing channel ([releasing.md](../docs/releasing.md#channels)), at the same two names under `.../releases/download/system-latest/`. It speaks the app protocol level that testing phones have, which can be ahead of `sdk-latest`'s; the apps repository's Testing feed builds against it. An app that needs that level runs only on phones that have it.

## What is in it

| | |
|---|---|
| `bin/arm-buildroot-linux-musleabi-gcc` | the cross compiler: ARM1176, soft-float, musl, static |
| `arm-buildroot-linux-musleabi/sysroot` | musl, libt48 (`-lt48`, `t48.h`), mbedTLS and the rest of the phone's libraries |
| `bin/t48-sim` | the PC simulator ([docs/shell.md](https://github.com/M0LTE/yealink-t48s/blob/main/docs/shell.md#the-simulator)) |
| `bin/t48-pack` | makes a `.t48app` from an app folder, and `index.json` for a feed |
| `share/t48/app.mk` | make rules: an app's Makefile is three lines |
| `share/t48/libt48/` | libt48's source, for building apps to run in the simulator |
| `share/t48/api` | the app protocol level this SDK speaks (2 added the theme, 3 flipping for games, 4 sound, 5 the lamps, 6 screens of other sizes, 7 the microphone and the phone keys). An app built with this SDK still runs on older firmware, without what that firmware lacks ([docs/app-protocol.md](https://github.com/M0LTE/yealink-t48s/blob/main/docs/app-protocol.md)) |
| `share/t48/VERSION` | the commit and date it was built from |

## An app's Makefile

```make
APP = hello
SRC = hello.c
include $(T48_SDK)/share/t48/app.mk
```

`make` builds the phone's app folder in `build/arm/hello` and the same for the PC in `build/host/hello`; `make package` makes `build/hello-VERSION.t48app`; `make shot` starts it in the simulator and saves `build/shot.png`; `make check` runs `tests/*.script` in the simulator.

## Packages and feeds

A `.t48app` is a tar.gz holding one folder named after the app's id, with its `manifest.json`, program and icon, so `tar -C /data/apps -xzf hello-0.1.0.t48app` installs it by hand. `t48-pack --index DIR` writes `DIR/index.json` for every package in `DIR`:

```json
{
  "feed": 1,
  "generated": "2026-11-23T12:00:00Z",
  "apps": [
    { "id": "hello", "name": "Hello", "version": "0.1.0", "api": 1,
      "description": "The smallest useful app", "permissions": [], "category": "General",
      "url": "hello-0.1.0.t48app", "size": 41234, "sha256": "..." }
  ]
}
```

`category` is the manifest's, General if it has none; `t48-pack` refuses a manifest whose category is not one of General, Games, Radio, Tools, Media. A module's entry also has `module_of`, the app it belongs to; `t48-pack` refuses a module whose `module_of` is not another app's id, or whose `api` is below 9 ([app-protocol.md](../docs/app-protocol.md#modules)). `url` is relative to the address of `index.json`. A feed is just that file and the packages beside it on any web server.

## Building the SDK

CI does it (`.github/workflows/build.yml`): `buildroot/build.sh WORKDIR sdk` for Buildroot's part, then `sdk/assemble.sh` adds the rest.
