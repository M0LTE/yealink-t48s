# The app manager

Issue [#22](https://github.com/M0LTE/yealink-t48s/issues/22). Design: [architecture.md](architecture.md#the-apps-repository). Source: [`shell/pkg.c`](../shell/pkg.c) (`t48-app`), [`shell/settings.c`](../shell/settings.c) (the screens).

Open **Apps**, then the last tile, **Get apps** (also Settings, Apps; and the Apps page of the web setup page, [web.md](web.md)). It lists what is installed and what the feeds offer; pick one to install, update, open, change its settings or remove it.

| | |
|---|---|
| ![the list](img/apps-list-live.png) | ![installing](img/apps-installing.png) |
| ![an installed app](img/apps-detail.png) | ![removing](img/apps-remove.png) |
| ![a package that fails its check](img/apps-checksum.png) | ![the launcher afterwards](img/apps-launcher.png) |

- Apps are grouped by category under headings: General, Games, Radio, Tools, Media, in that order, installed apps first in each. With only one category there are no headings. The keys step over the headings. An app without a category, or with one this firmware does not know, is General. An installed app's category is its manifest's, else the feed's.
- Each app's page shows its version, its size (download, and on the phone once installed) and what it may use (its manifest's permissions).
- Remove asks first, and takes the app's own data and settings with it. Update keeps them.
- Apps that are part of the firmware (the clock) cannot be removed.
- Installing, updating or removing the app that is open closes it first.
- The feeds are under **Feeds** at the foot of the same screen ([below](#feeds)).
- Modules are listed under the app they belong to ([below](#modules)).

| | |
|---|---|
| ![grouped by category](img/apps-categories.png) | ![the same on the T46S](img/t46s-apps-categories.png) |

## Feeds

Issue [#81](https://github.com/M0LTE/yealink-t48s/issues/81). The official feed, `https://m0lte.github.io/yealink-t48s-apps/main/index.json` from [M0LTE/yealink-t48s-apps](https://github.com/M0LTE/yealink-t48s-apps), is built in, always first, and cannot be removed. Firmware before 2026-11-30 has `https://m0lte.github.io/yealink-t48s-apps/index.json` built in instead; the apps repository publishes the same feed at both, so those phones carry on. Apps installed from the official feed are recorded as `official`, not by address, so they keep their updates after the move. Up to seven more are added by URL under Settings, Apps, Feeds, or on the web setup page's Apps page, and removed there; eight in all. The apps repository also publishes a Testing feed, `https://m0lte.github.io/yealink-t48s-apps/testing/index.json`, with new versions of apps; it is an added feed like any other, so an app takes testing versions only if it was installed from it.

| | | |
|---|---|---|
| ![the feeds](img/apps-feeds.png) | ![each app's feed](img/apps-sources.png) | ![an app in two feeds](img/apps-source-detail.png) |
| ![the feeds on the T46S](img/t46s-apps-feeds.png) | ![each app's feed on the T46S](img/t46s-apps-sources.png) | ![a feed's name on the T46S](img/t46s-apps-feed-name.png) |
| ![a feed's name](img/apps-feed-name.png) | | |

- **Where an app comes from.** Each app shows its feed: `Official`, the name its owner gave it, or the feed's host (two feeds on one host also get the first part of the path). The name is never taken from the feed itself, and names are kept different, so a feed whose host is `official` shows as `official-2`. In the list it is quiet type after the app's name, left out for the official feed; on the app's page it is `Source`.
- **An app in two feeds** is listed once, from the first feed that has it, with `Also in` and the others. Install takes it from the first; `Install from` and a feed's name, one for each of the others, on the app's page and the web setup page's Apps page, takes it from that one, which it then updates from. This is how a testing version is tried, from the apps repository's Testing feed, while the official feed has the app too. For an app already installed, remove it first.
- **A feed's name.** The Testing feed is on the official feed's host, so by its host it would be `m0lte.github.io`, which says nothing. Each added feed can be given a name: `Name` on the feed's page under Settings, Apps, Feeds, or beside the feed on the web setup page's Apps page, which also takes one when the feed is added. One word, so that lists and `t48-app --from` still work: letters, digits, `.`, `-` and `_`, up to 24. Not `Official`, in any case, nor anything starting with it, and not a name another feed has. Emptied, the feed is called by its host again. Apps keep their feed by its address, so a new name changes nothing about their updates.
- **Updates follow the feed an app was installed from**, kept in `/data/phone/app-sources` (`official` for the official feed, so a move of its address changes nothing; `file` for a package copied to the phone). Update, Update all and the daily check's count ask that feed only. Remove a feed and its apps stay, without updates.
- **No added feed can update an app it did not install.** The built-in apps follow the official feed only. So does an app installed from a file, and one installed before this firmware with no record, except that the latter also follows the old single feed setting (below), which it came from if it was set. An added feed offering such an app's id, newer, is ignored, with the official feed up or down. "The first feed that has it" applies only to an app that is not installed.
- **Other feeds are untrusted.** Their apps get every check below and nothing more; the Feeds page says so. Each index may be 512 KB and 128 apps, and a package from an https feed must come over https.
- **One slow or broken feed holds up nothing else.** The feeds are read three at a time, each given 15 seconds and all of them 32; one that fails is named in red above the list (`example.org: download timed out`), and the others are listed as usual. Each fetch is a curl of its own: the phone's curl took about 11 MB at its peak for one https index under qemu-arm, of which about 6 MB is qemu's own, so roughly 5 MB each and 15 MB for three at once (an estimate: not measured on the phone).
- **How many.** 256 apps from all the feeds together, as well as those installed; the Apps screen and the web setup page show them all.
- **Stored** in `/data/config/feed`: `url1` to `url7`, in the order added, each with its name, if it has one, beside it as `name1` to `name7` (`name` for the old `url`, below). A name that is not one the Name row would take, written there by hand, is ignored. Firmware before names ignores them.
- **The old single feed setting.** Before this, `url` in that file replaced the official feed. It is now kept as the first added feed, after the official one, and left where it is, so a phone taken back to older firmware still uses it as before. Removing it on the Feeds page clears it.

## Modules

A module extends one app and is run by it, never by the shell ([app-protocol.md](app-protocol.md#modules)). In the app manager it is a package like an app, with these differences:

| | |
|---|---|
| ![modules under their app](img/apps-modules.png) | ![an app's page with its modules](img/apps-module-host.png) |
| ![the same on the T46S](img/t46s-apps-modules.png) | ![on the web setup page](img/web-app-modules.png) |

- It is listed straight after its app, in its app's group, and says whose it is: "Module of Radio". An app's page lists its modules.
- It installs only when its app is installed. Until then its page says "A module of Radio: install Radio first", and `t48-app install` refuses it the same way.
- It has no Open, no launcher tile and no settings. Its permissions are its app's.
- Removing the app removes its modules first. A module can be removed on its own.
- Installing, updating or removing a module closes its app if it is open.
- Update all, the daily check and the home screen's count of updates include modules.
- A module needs API level 9. Firmware before it shows "needs newer firmware" and installs nothing.

## What is checked before an app is installed

1. The feed's address must be `https://`. curl does the download, with mbedTLS and the image's CA bundle.
2. The app's `api` in the feed must not be higher than the level this shell speaks (9 today). A newer app is listed as "needs newer firmware" and has no Install button.
3. The package must have exactly the `size` and `sha256` the feed it comes from gives. If not it is thrown away and the owner is told.
4. The package must hold one folder, named with a proper app id, with only plain files and folders inside it: no links, no devices, nothing that climbs out with `..`. The shell unpacks the tar itself rather than trusting a tar program with that.
5. The manifest inside must read properly, have the id the feed said, an API level this shell speaks, and a program to run. A module's app must be installed, and an app may not replace a module of the same id, nor a module an app.

Only then is the app moved into `/data/apps` with a rename, so a half-installed app is never visible, and a failed update leaves the old version in place.

## The feed

`index.json`, as `t48-pack --index` writes it ([sdk/README.md](../sdk/README.md#packages-and-feeds)). Nothing had to change: `size` and `sha256` were already there. What the phone reads:

| | |
|---|---|
| `feed` | must be 1 |
| `apps[].id`, `url` | needed. `url` is relative to the index, or a full address |
| `apps[].size`, `sha256` | needed to install: an entry without them is listed but refused |
| `apps[].api` | refused if higher than the shell's |
| `apps[].name`, `version`, `description`, `permissions` | shown to the owner |
| `apps[].category` | the group it is listed under; General when absent (issue [#30](https://github.com/M0LTE/yealink-t48s-apps/issues/30)). Firmware before it ignores the field |
| `apps[].module_of` | the app a module belongs to ([Modules](#modules)); absent for an app |

## On the command line

```
t48-app list                  # installed, and what the feeds have, with each app's feed and category; a module says whose it is
t48-app install hello         # from the first feed that has it
t48-app --from m0lte.github.io install hello   # from that feed, by its name in list: for an app not installed
t48-app install /tmp/my-0.1.0.t48app    # a file copied to the phone: no checksum to check it against
t48-app update                # everything its feed has a newer version of
t48-app update hello
t48-app remove hello
t48-app check                 # "2 updates", with ", 1 feed not reached" if one was not: the daily check's question
t48-app --feed https://example.org/apps/index.json list    # that feed instead of the list; --feed again for more
```

`list --machine` gives a `feederror NAME: REASON` line for each feed that could not be read, before the apps, then one tab-separated line per app; the last three fields are the app's feed, the other feeds that have it (commas between, `-` for none), and the app it is a module of (`-` for an app). Readers ignore fields they do not know. Removing an app with modules gives a `done` line for each module, then one for the app.

Each time `t48-app` reads the feeds it keeps what each offers in `/data/phone/app-offers` (a feed it could not read keeps what it offered last time). The home screen and the web setup page count updates from that against what is installed, so the count goes as soon as an app is updated or removed. The daily check ([install.md](install.md#the-daily-check)) runs `t48-app check` once a night; nothing is installed by itself.

`t48-app` is the shell's own program under another name. The Apps screen runs it as a separate process and reads its progress, so a slow download never holds up the screen or a call.

## Testing

- `make -C shell check` runs [`tests/05-apps.script`](../shell/tests/05-apps.script) against two small feeds made on disk by [`tests/mkfeeds.sh`](../shell/tests/mkfeeds.sh): install, open, the app's settings, an update that keeps them, remove; and the refusals (an app for API level 2, a package one byte wrong, a package that climbs out of its folder, one holding a link, a feed address that is not https, removing the clock, a feed that is not there).
- What an added feed may not do: [`tests/feeds-trust.sh`](../shell/tests/feeds-trust.sh), on the command line: an app from the official feed, one with no record, one from a file and the built-in clock, against a feed offering the same ids newer, with the official feed up and down; the official feed moving; a feed trying to be called Official.
- Several feeds: [`tests/24-feeds.script`](../shell/tests/24-feeds.script) and the T46S's [`tests/small/10-feeds.script`](../shell/tests/small/10-feeds.script) add four (two that share apps, one that is not a feed, one that never answers), check each app's feed and the duplicate note, Install from the other feed, install from the first, update from that feed only, count across feeds as the daily check does, remove one and fill the list to eight. The official feed there is an empty one on disk (`T48_OFFICIAL_FEED`), and a feed that does not answer is given up on after 2 seconds (`T48_FEED_TIMEOUT`). `webconfig/tests` the same on the web page, with HTML in a feed shown as text.
- Categories: [`tests/23-app-categories.script`](../shell/tests/23-app-categories.script) and the T46S's [`tests/small/09-app-categories.script`](../shell/tests/small/09-app-categories.script) against a feed of apps in several categories, one only in the feed and one this firmware does not know; `webconfig/tests` the same on the web page; [`tools/test-pack.sh`](../tools/test-pack.sh) the packer's check and index.
- `make -C shell check-live RUNNER=qemu-arm` uses the real feed: installs hello, links and waterfall from the Apps screen and starts each one (they are the phone's ARM programs, hence qemu).
- On the phone: below.
- [`tests/26-modules.script`](../shell/tests/26-modules.script): modules against feeds 10 and 11. A module refused before its app, listed under it and not in the launcher, handed to it in `T48_MODULES` in order of id, its update closing the open app, and removed with the app. The web setup page's side is `test_75_modules` in [`webconfig/tests/test_web.py`](../webconfig/tests/test_web.py).

## On the phone (2026-11-23)

Done on the real phone with injected touches and keys (`tools/phone-input.sh`), nobody at it; the pictures are read back from its framebuffer.

- Get apps lists the real feed over HTTPS in under a second.
- Hello and Node links were installed by touch, Waterfall by keys: about two seconds each, checksum checked. All three then open from the launcher, each as its own user, and the waterfall and the links screen show live data.
- Hello was removed (it asks first; its data and settings went with it) and installed again. `t48-app update` says everything is up to date.

| | |
|---|---|
| ![the list on the phone](img/apps-on-phone-list.png) | ![installing on the phone](img/apps-on-phone-installing.png) |
| ![the launcher on the phone](img/apps-on-phone-launcher.png) | ![removing on the phone](img/apps-on-phone-remove.png) |
| ![waterfall, installed from the feed](img/apps-on-phone-waterfall.png) | ![links, installed from the feed](img/apps-on-phone-links.png) |

Two faults in the image showed up only here and are fixed: curl had no CA bundle, and `/dev/random` blocked for ever ([buildroot/README.md](../buildroot/README.md)). The phone's kernel also has no `flock`, so `t48-app` keeps a small lock file instead.

## Not done

- Signed feeds are for later.
- While `/data` is in RAM (#29), installed apps are lost at power off. Fetching a list of apps again at boot is not written.
- The image's `/dev/random` is pointed at the non-blocking pool so that HTTPS works at all on this kernel (see `rcS`); its randomness just after boot is weak until a seed can be kept across boots (#29).
