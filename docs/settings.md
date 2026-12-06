# Settings

Issue [#23](https://github.com/M0LTE/yealink-t48s/issues/23). Design: [architecture.md](architecture.md#the-shell). Source: [`shell/config.c`](../shell/config.c) (the store and `t48-config`), [`shell/settings.c`](../shell/settings.c) (the screens), [`libt48/src/kbd.c`](../libt48/src/kbd.c) (the keyboard).

Press **Down** on the idle screen, or touch **Settings**. Everything here can also be set from a browser, which is easier for anything long: the web setup page, [web.md](web.md). Arrows and OK, or touch, move around; X or the arrow in the header goes back. The words and the look follow [style.md](style.md) and [design/](design/README.md).

| | |
|---|---|
| ![settings](img/settings.png) | ![the accounts](img/settings-accounts.png) |
| ![keyboard](img/keyboard.png) | ![typing a password](img/keyboard-password.png) |
| ![time zone](img/settings-timezone.png) | ![sound](img/settings-sound.png) |
| ![an account's Advanced page](img/settings-account-advanced.png) | ![codecs, in the order offered](img/settings-codecs.png) |
| ![remembered keys](img/phone-settings-e2e-keys.png) | ![the question before a key is forgotten](img/phone-settings-e2e-forget.png) |
| ![eight accounts on the idle screen](img/phone-idle-eight-accounts.png) | ![codecs on the T46S](img/t46s-settings-codecs.png) |

## What is there

| Page | What it sets | Takes effect |
|---|---|---|
| Accounts | up to 16 accounts ([phone.md](phone.md#several-accounts)), and which is the default for calls. For each: User, Password, Server host (`host:port` for a port), Outbound proxy, Auth user, Display name, Transport, Account name (the name on this phone's screens), Voicemail, Ringtone, Call forwarding (its own page: Always, Busy, No answer, each with a number, and the No answer delay; [phone.md](phone.md#call-forwarding)), Enabled, Advanced, and Remove account. The account's Advanced: Registration expiry, DTMF, Codecs (each on or off, moved with ^ and v, or Up and Down on a small screen), NAT keepalive ([sip.md](sip.md#running-it)), Session timer (Off, 5 min to 1 h; off by default) and 100rel (Off or On; off by default) ([sip.md](sip.md#interoperability)), SRTP (Off, Optional, Compulsory, DTLS-SRTP; off by default; [sip.md](sip.md#srtp)), Quantum-safe only (Off, the default, To server, End to end, Verified; [sip.md](sip.md#quantum-safe), [e2e.md](e2e.md#quantum-safe-only)). The account's Status says `Registered, To server` (or End to end, or Verified) when it is held to that level and is, and `Not quantum-safe` when it is held to one and is not. The Accounts page's own Advanced: the dial plan ([phone.md](phone.md#dial-plan)), empty for the default; Block direct calls ([sip.md](sip.md#block-direct-calls)); Certificates, the root certificates added in Web setup for SIP over TLS, each with its expiry, and Remove ([sip.md](sip.md#certificates)); Remembered keys, this phone's identity fingerprint and the people whose code was confirmed, each with its short fingerprint and date, Forget and Forget all, both after a question ([e2e.md](e2e.md#remembered-keys-on-the-screen)) | on leaving an account's page: baresip is restarted if it is running. Ringtone and forwarding at once, with no restart. The usual account changes at once |
| Do not disturb | on or off, the same as Right on the idle screen ([phone.md](phone.md#do-not-disturb)) | at once |
| Network | DHCP, or a fixed address, netmask, gateway and DNS server | on leaving the page. If the address is a different one, baresip is started again, as it listens on the address it started with |
| Date and time | time zone, from a list | at once, in the shell and in apps started afterwards |
| Sound | ringer, handset, speakerphone and headset levels, 0 to 15; the loudspeaker's limit, Standard or lifted 3, 6 or 9 dB, with a warning that above Standard needs a 5 V supply of 1.5 A or more | at once, through the audio service. Nothing is played. The volume keys change the same levels ([audiod.md](audiod.md#the-loudspeakers-limit)) |
| Screen | brightness, 1 to 10; the theme, from a small picture of each ([design](design/README.md)) | at once ([shell.md](shell.md#the-backlight)): the screen, the open app and the web setup page change together. The page also says when the screen dims and goes off |
| Access | SSH on or off, the phone's host key, the keys that can log in, adding a first key; the web setup page on or off | at once ([access.md](access.md), [web.md](web.md)). Both are off until turned on here |
| Apps | the app manager ([apps.md](apps.md)) | |
| App settings | each installed app's own settings, from its manifest | the next time the app is opened (an open app is closed) |
| Update | the release channel (Stable or Testing), the daily check, and the buttons that check it, install what it has and restart ([below](#update)) | when a button is pressed and its question answered. Nothing is installed by itself |
| About | firmware and shell version, app API level, kernel, address, MAC, memory, storage | |

## The keyboard

Touch, or the phone's keypad, or both at once.

- Touch: letters, then **123** for digits and common punctuation, then **#+=** for the rest. Every printable ASCII character is on one of the three pages. Shift once for one capital, twice for CAPS.
- Keypad: multi-tap, as on an old mobile. 2 is a, b, c, 2; 1 is `. , @ - _ / : 1`; 0 is space, 0; `*` is `* # + = ! ?`. `#` steps the keypad through abc, ABC and 123. Left and right move the cursor, X rubs out (or cancels when there is nothing to rub out), OK is Done.
- Where a number or an address is wanted the keyboard opens on digits, and `*` types a dot.
- **Passwords** are typed blind: stars, except the character just typed, which shows for a second. The password already set is never put on the screen (the editor opens empty, and leaving it empty keeps the old one); the list shows only "set" or "not set". Nothing typed is written to the log.

The keyboard is part of libt48 (`t48_kbd_*` in [`t48.h`](../libt48/include/t48.h)), so apps can use it.

## The files

Plain text in `/data/config`, one file per subject, `key=value` a line, `#` for comments. Comments are kept when the screens change a value. Files are readable by root only, because one of them holds the SIP password and apps run as other users.

| File | Keys |
|---|---|
| `sip` | account 1: `user`, `password`, `domain`, `outbound_proxy`, `auth_user`, `display_name`, `transport` (udp, tcp, tls), `register_seconds`: the file `t48-sip` has always read ([sip.md](sip.md#running-it)). Also `enabled` (on or off), `label` (the account name on this phone's screens), `voicemail` (the number the Message key calls), `mwi` (off: do not ask the server about waiting messages), `keepalive` (off), `dtmf` (rfc2833, inband, info), `codecs` (`opus,g722,-pcmu,pcma`: the order offered, `-` for off), `session_timer` (off, the default, or seconds, 90 or more), `100rel` (off, on or required, default off) ([sip.md](sip.md#interoperability)), `srtp` (off, the default, optional, compulsory or dtls; [sip.md](sip.md#srtp)), `quantum_safe_only` (off, the default; on, to the server; e2e, end to end too; verified, and checked: [sip.md](sip.md#quantum-safe), [e2e.md](e2e.md#quantum-safe-only)) |
| `sip2` to `sip16` | accounts 2 to 16, the same keys |
| | in each account file, for the shell (#77): `ringtone` (standard, long, chime, pulse, custom), `forward_always`, `forward_busy`, `forward_noanswer` (on or off), `forward_always_to`, `forward_busy_to`, `forward_noanswer_to` (a number or a SIP address), `forward_noanswer_after` (seconds, 20) |
| `phone` | `default_account`: 1 to 16, the account calls go out from unless another is chosen. `dnd`: on or off. `dialplan`: a digit map ([phone.md](phone.md#dial-plan)); missing is the default. `block_direct`: on, or off (when missing), read by `t48-sip` when baresip starts |
| `network` | `mode` (dhcp or static), `address`, `netmask`, `gateway`, `dns` |
| `system` | `timezone`: a name from the list (`Europe/London`), or any POSIX TZ string (`XYZ-3`) for a zone the list lacks |
| `audio` | `ringer`, `handset`, `speaker`, `headset`: 0 to 15 |
| `screen` | `brightness`: 1 to 10. `theme`: `switchboard` (also when missing or unknown), `directory` or `twotone`. Not on the screen: `dim_seconds` (120) and `off_seconds` (1800), how long nothing is touched before the screen dims and goes off; 0 is never. The shell picks changes to this file up within five seconds |
| `access` | `ssh`: on or off (off when missing); `web`: the web setup page, the same ([web.md](web.md)); `acme`: its ACME directory URL, empty for none ([web.md](web.md#https)); `t48-apply access` makes it so |
| `feed` | `url1` to `url7`: app feeds added after the official one, in order ([apps.md](apps.md#feeds)); `url`, the one feed of older firmware, counts as the first added. `name1` to `name7` (and `name`): the owner's name for the feed beside it |
| `update` | `channel`: stable (also when missing), testing or a URL, set by `t48-update channel`. `daily`: on (also when missing) or off, the daily check ([install.md](install.md#the-daily-check)) |
| `apps/ID.conf` | that app's settings, by the keys in its manifest |
| `e2e/identity.pem`, `e2e/peers` | the phone's identity key for end-to-end calls, made once, and the keys of people whose code was confirmed, each with the date it was remembered ([e2e.md](e2e.md#remembered-keys)). Not in the backup |
| `certs/ID.pem` | root certificates added in Web setup for SIP over TLS: one PEM certificate a file, named by 16 hex digits from it ([sip.md](sip.md#certificates)). Not in the backup |

```
t48-config get sip user
t48-config set network mode static
t48-config unset feed url
t48-config list            # everything; passwords shown only as (set)
t48-apply network          # make the running phone follow a file changed by hand
```

`t48-config` is the shell's own program under another name, so there is one implementation. The shell looks at the files once a second, so a value set this way, or from the web setup page ([web.md](web.md)), shows on the screen by itself; `t48-apply` is still needed for the network, the phone service and SSH. `t48-apply` ([the script](../buildroot/board/t48s/rootfs-overlay/usr/bin/t48-apply)) is what the shell runs when a page that needs it is left.

**Saving is atomic**: the new file is written beside the old one, synced, renamed over it, and the folder synced. A power cut leaves the old file or the new one. All reading and writing goes through two functions at the top of `config.c` (load a file, save a file), which did not need to change when `/data` moved to flash (#29, [flash.md](flash.md)): once `t48-data format` has been run on a phone, settings survive a restart; before that `/data` is in RAM and they are lost at power off.

## An app's settings

From the app's manifest ([app-protocol.md](app-protocol.md#the-manifest)): each has a key, a label, a default and a type, and may have a group and a hint. A group is a heading over its settings, which the keys step over; a hint is quiet words after the label, where there is room.

| Type | Shown as |
|---|---|
| `text` (and anything unknown) | text, edited with the keyboard |
| `number` | the same, with the keyboard on digits |
| `bool` | a switch; stored as `true` or `false` |
| `password` | "Set" or "Not set"; typed blind |

![an app's settings](img/settings-app.png)

## Accounts

| | |
|---|---|
| ![the accounts](img/settings-accounts-two.png) | ![one account](img/settings-account-2.png) |

An account with no user or no domain is not used. Removing an account asks first and deletes its file.

The app gets each value in a SETTING message when it starts. "Reset to defaults" forgets the owner's values.

## Update

Issue [#31](https://github.com/M0LTE/yealink-t48s/issues/31). The page is a front end for `t48-update` ([install.md](install.md), [the script](../buildroot/board/t48s/rootfs-overlay/usr/bin/t48-update)): it shows what `t48-update info` says and runs `check`, `install`, `kernel` and `channel`. Opening the page asks the channel nothing.

| Row | Shows |
|---|---|
| Version | what is running and its slot: `20261124-ac7a8f4, slot a` |
| Channel | Stable or Testing, changed here. A channel that is a URL shows as Custom with the URL under it, and is set with `t48-update channel` or from the web setup page |
| Daily check | On or Off: whether the phone asks its channel and the app feed once a night ([install.md](install.md#the-daily-check)). On unless turned off |
| Latest | the channel's newest version, or `Not checked` |
| Status | `Up to date`, `Update available`, `Checking`, `Downloading`, `Writing`, `Restart to finish`, or the updater's own words for what failed. Absent until there is something to say |
| Check now | asks the channel |
| Install | only when there is an update. Asks first (`Install v0.3.0?`), then downloads and writes the slot not in use |
| Restart | only after an install. Asks first; the new slot gets its one try |
| Install kernel | only when the channel's kernel differs. Asks first, with `A failed kernel needs recovery mode` |
| Last result | the last result and when: `v0.3.0 installed, 23 Nov 16:25` |

A phone that is not installed (started from a USB stick) shows its version, `Not installed` and Daily check, which there asks the app feed only.

**On the home screen.** When the daily check (or Check now) has found a newer release, the home screen has a notice, `Update available`, or `Testing: update available` on the testing channel and `Custom: update available` on a URL; when the feed has newer versions of installed apps, `2 app updates`. They come after missed calls and messages in the notice row, and go when the update is installed (an installed release waiting for its restart is no longer offered) or the channel changes. A touch on one opens this page or Apps. With keys, on the T46S too, Settings opens with the Update or Apps row chosen, and those rows say `Update available` and `3 installed, 2 updates`, so OK opens it.

| | |
|---|---|
| ![a firmware update and an app update](img/update-notice-both.png) | ![the T46S](img/t46s/update-notice-both.png) |

The updater runs as a child process and the screen never waits for it: while it works the page asks `t48-update info` again about once a second, and the other buttons are greyed. The phone works as usual meanwhile, and leaving the page does not stop it. The restart is `t48-apply restart`.

## Testing

Brightness is tested in `06-backlight.script`, the Access page in `07-access.script`, themes in `10-themes.script`, the Update page in `12-update.script`, the home screen's notices of updates in `22-update-notice.script` and `small/08-update-notice.script` (against [`shell/tests/update/update.sh`](../shell/tests/update/update.sh), which plays `t48-update` with files in place of the network and the flash), and Remembered keys in `sip/05-e2e-keys.script` and `small/16-e2e-keys.script` ([shell.md](shell.md#the-backlight), [access.md](access.md#testing), [e2e.md](e2e.md#tests)). `make -C shell check` runs [`shell/tests/04-settings.script`](../shell/tests/04-settings.script) in the simulator: every page, typing by keypad and by touch, the first account, a password (checked to be in the file, mode 600, and absent from the log), a refused address, the time zone reaching `TZ`, volumes, an app's setting reaching the app, and a call taking the screen from the keyboard and giving it back.

## On the phone (2026-11-23)

With injected touches and keys, nobody at it:

- Settings opens from the idle screen; the pages draw and scroll by touch.
- Hello's "Who to greet" was changed to T48 on the touch keyboard (Del, Shift, the numbers page), and Hello then said "Hello, T48".
- The time zone was set to Europe/Berlin by touch: the idle clock went from 05:25 to 06:25 at once. It is back on Europe/London.
- The network came up through `t48-apply network` at boot (DHCP, as before).

| | |
|---|---|
| ![settings on the phone](img/settings-on-phone.png) | ![the keyboard on the phone](img/settings-on-phone-keyboard.png) |
| ![the app with its new setting](img/settings-on-phone-hello.png) | ![the idle clock in Berlin time](img/settings-on-phone-berlin.png) |

Not tried on the phone: a fixed network address (it would cut the test connection; simulator only), the account page against a running baresip, and anything that makes a sound. The keypad multi-tap has only had injected key presses, not fingers.

## Not done

- The network page has no IPv6, VLAN or 802.1X, and a fixed address takes its time from pool.ntp.org.
- The time zone list is about 55 places with their rules built in (there are no zone files in the image); other zones need a TZ string set over SSH.
- On a phone where the flash has not been set up (`t48-data format`), settings are in RAM.
