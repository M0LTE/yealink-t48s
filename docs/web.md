# The web setup page

Issue [#37](https://github.com/M0LTE/yealink-t48s/issues/37). Source: [`webconfig/`](../webconfig) (the server `t48-web`: [`http.c`](../webconfig/http.c), the pages: [`pages.c`](../webconfig/pages.c)), [`shell/watch.c`](../shell/watch.c) (how the phone's screens notice a change), the Access page in [`shell/settings.c`](../shell/settings.c).

Typing a SIP password on the phone's on-screen keyboard works but is fiddly. This is the comfortable way: a page served by the phone itself, for a browser on the same network. It reads and writes the same settings files as the phone's own Settings screens ([settings.md](settings.md)), so the two always agree. It uses the same words and the same look as the phone's screen: [style.md](style.md), [design/](design/README.md).

| | |
|---|---|
| ![the overview](img/web-overview.png) | ![phone accounts](img/web-accounts.png) |
| ![an account's Advanced part](img/web-account-advanced.png) | ![remembered keys](img/web-e2e-keys.png) |
| ![contacts](img/web-contacts-saved.png) | ![access](img/web-access.png) |

## Turning it on, and pairing a browser

The page is **off until the owner turns it on at the phone's own screen**: Settings, Access, Web setup. The phone asks first. The Access page then shows the address to open.

| | |
|---|---|
| ![the question](img/web-phone-confirm.png) | ![on](img/web-phone-on.png) |

Open that address in a browser. A browser the phone has not seen gets one page only, with one button: **Show code**. The phone puts six digits on its screen; type them into the page and the browser is paired. Being able to read the phone's screen is the proof of ownership, as it is for SSH ([access.md](access.md)).

| | |
|---|---|
| ![the browser asks](img/web-welcome.png) | ![the code on the phone](img/web-phone-code.png) |
| ![typing it](img/web-pair.png) | |

- The code shows over the idle screen, Settings, the launcher, the history and the contact list; not over a call or an app.
- X, or a touch on the box, refuses: the code is thrown away.
- A browser stays paired until it signs out, has not been used for twelve hours, the phone restarts, or the page is turned off. Off and on again at the screen forgets every browser.

## What is on it

| Page | What it does |
|---|---|
| Overview | where things stand, a tile for each page. Do not disturb, and an account that forwards every call, as DND and FWD on the phone's home screen; an update the daily check found, and the count of app updates, as the home screen's notices |
| Accounts | Do not disturb, on and off: the same switch as Right on the home screen. The SIP accounts that are set and one to add, up to 16, each headed by what the phone calls it (its Account name, or its domain: [phone.md](phone.md#several-accounts)): every field the phone's screen has, ringtone and call forwarding included (an account that forwards every call says Forwarding), and the account's Advanced (registration expiry, DTMF, codecs with Up and Down, NAT keepalive, session timer, 100rel, SRTP, Quantum-safe only: Off, To server, End to end, Verified), folded until one is changed. A custom ringtone: a WAV of up to 2 MB, made into the phone's format here ([phone.md](phone.md#ringtones)), or removed. The default account. Remove. The page's own Advanced: the dial plan ([phone.md](phone.md#dial-plan)), Block direct calls ([sip.md](sip.md#block-direct-calls)), Certificates: root certificates for SIP over TLS, PEM or DER, listed with issuer and expiry, each with Remove; a file over 64 KB, one holding a private key, or a certificate that is not a root is refused ([sip.md](sip.md#certificates)); and Remembered keys: this phone's identity fingerprint in its short form and all 64 digits in groups of 4, and the people whose code was confirmed, each with its short fingerprint and date, Forget and Forget all, both after the Confirm tick box ([e2e.md](e2e.md#remembered-keys-on-the-screen)) |
| Network | DHCP, or a fixed address, netmask, gateway and DNS server |
| Date and time | the time zone, from the phone's list, or a TZ string for a place the list lacks |
| Sound and screen | ringer, handset, speaker and headset levels; the loudspeaker's limit, Standard or lifted 3 to 9 dB for a phone on a 5 V supply of 1.5 A or more, with a warning ([audiod.md](audiod.md#the-loudspeakers-limit)); brightness, and when the screen dims and goes off; the theme, which the page wears too ([design](design/README.md)) |
| Contacts | add, change, delete; import a CSV or vCard file (added to the list, or replacing it); download as CSV or vCard |
| Calls | the call history, and Clear |
| Apps | what is installed and what the feeds offer, grouped by category as on the phone, each module straight after its app ([apps.md](apps.md#modules)), each app with its feed: install, update, remove; Update all when there is more than one update, as on the phone; each app's own settings, under the headings its manifest gives, with its hints under the fields; each app's [files](#an-apps-files), uploaded and downloaded; the feeds, added and removed ([apps.md](apps.md#feeds)). Everything from a feed is shown as text |
| Access | SSH on and off, the host key's fingerprint, the keys that can log in: **paste a public key** to add one, remove one, forget all. [HTTPS](#https): the certificate, the ACME directory, upload, Remove. The browsers paired with the page; turn the page off |
| Backup | download the settings as one text file; put a saved file back |
| Update | the version and slot that are running, the channel, the newest release on it and when it was checked; check, install, restart, and the kernel when the channel's differs; the daily check, on or off |

**Passwords go one way only.** A password box is always empty and says only "Set" or "Not set"; leaving it empty keeps the one that is set. That goes for SIP passwords and for any app setting its manifest calls a password.

**Pasting a key** is the easy way to get SSH access: turn SSH on, paste the line from `~/.ssh/id_ed25519.pub`, done. The ten-minute password door on the phone's screen ([access.md](access.md)) is still there for when there is no browser.

## An app's files

An app whose manifest has `files` ([app-protocol.md](app-protocol.md#the-manifest)) gets a Files part on the Apps page: for each file its label, its size or "Not there yet", Download, and a box to upload another in its place.

![an app's files](img/web-app-files.png)

- The file lives in the app's own folder, `/data/appdata/<id>/<name>`, owned by the app's user, mode 600. An upload is written beside it, synced and renamed over it; the one before is kept as `<name>.old`.
- **No bigger than its manifest's `max`, and never over 1 MB.** The ceiling is `APP_FILE_MAX` in `shell/shell.h`; the server takes a form that size and a little more on `/apps/file` (`MAX_APP_FILE_BODY` in `webconfig/web.h`). A bigger one is read to the end and dropped, and the page says so.
- Only the names the manifest gives, and nothing outside the folder. The app owns its folder, so the page follows no link there: a file is made new (`O_EXCL`) before it is renamed into place, and a download opens it without following a link and, as root, only if the app's user owns it.
- The page does not look inside a file: the app checks it when it reads it. An app that is open is not closed; it can have the kernel tell it of the new file (inotify), or read it next time it starts.
- App files are not in the [backup file](#the-backup-file).

## Staying in step with the phone's screens

- The page writes through the shell's own settings store (`shell/config.c` is compiled into `t48-web`), with the same atomic save. Contacts and the call history are the shell's files in `/data/phone`.
- **The shell looks at those files once a second** (`shell/watch.c`): about two dozen `stat` calls. A file that is not the one it last saw is read again, by the part of the shell that holds it: accounts, volumes (told to the audio service; nothing is played), the time zone, brightness, contacts, history, the installed apps. If Settings is showing, the page on the screen is built again. An app whose settings changed is closed, as when they are changed on the phone.
- This also means `t48-config set` from SSH now shows on the screen by itself.
- An app that is open on the phone is closed when it is removed or updated from the page (or by `t48-app` over SSH): its files have gone.
- For the things the screens hand to `t48-apply` (restart the phone service after an account changes, bring the network up differently, SSH on or off), the web page runs `t48-apply` too. A network change is applied two seconds after the page has answered, so the answer gets back first. The page is then at the new address, and the browser pairs again there.
- The other way needs nothing: every page is made from the files at the moment it is asked for.

## The backup file

Plain text you can read: a first line that says what it is, then a part for each settings file and one for the contacts, then an end mark.

```
# T48S settings backup, format 1
# made: 2026-11-23 16:10 UTC
# passwords: left out
[config sip]
user=1001
domain=pbx.example.org
[contacts]
Alice Example|1002
[end]
```

- In it: the phone accounts, `phone`, `network`, `system`, `audio`, `screen`, `feed`, apps' settings, the contacts.
- Not in it: whether SSH and the web page are on, SSH keys, the host key, the call history, the apps themselves. A restore can never turn SSH on.
- **Passwords are left out unless the box is ticked.** With them, the file says `# SENSITIVE` at the top and its name ends `-SENSITIVE-with-passwords`.
- Restoring a file without passwords keeps the passwords the phone has now.
- A restore replaces each part that is in the file and leaves the rest alone. The whole file is read and checked first; a file that is cut short, or has anything in it that is not a setting, changes nothing.
- Custom ringtones are not in it: after a restore an account set to Custom rings Standard until its sound is given again.
- The settings of an app that is no longer installed are only in a backup with passwords: without the app's manifest there is no telling which of them are passwords.

## Update

A front end for `t48-update` ([install.md](install.md)), which does all of the work: the page runs `t48-update info` to draw itself and the other commands for its buttons.

- **Nothing is installed by itself.** Opening the page asks the network nothing; Check now does, and so does the daily check ([install.md](install.md#the-daily-check)), whose finding the overview shows as `Update available` (with the channel when it is not Stable) and the Apps tile as a count. Daily check is a tick box with its own Save, on unless turned off, there on a phone that is not installed and while an update runs.
- Install is offered once a check has found an update. It writes the slot that is not in use; Restart, offered when it is done, tries it.
- Install kernel is offered only when the channel's kernel differs from the one in flash, with a Confirm box: there is one kernel slot.
- Check, install and kernel are started and left to run; the page answers at once and asks for itself again every three seconds while one is going (a `Refresh` header, so no script is needed). One at a time.
- A failure is shown in the updater's own words, and so is the last result, with its time.
- The channel is Stable, Testing or a URL. The updater decides what is a URL.
- On a phone started without installing: the version and "Not installed".

## HTTPS

Issue [#112](https://github.com/M0LTE/yealink-t48s/issues/112). Source: [`webconfig/tls.c`](../webconfig/tls.c) (the listener, the certificate), [`webconfig/acme.c`](../webconfig/acme.c) (the ACME client), [`shell/webcert.c`](../shell/webcert.c) (what both sides show, and when to renew).

Plain HTTP until a certificate is installed. Then the page is served over HTTPS on port 443 as well, and plain HTTP sends every request there (307), except `/.well-known/acme-challenge/`. It does so whatever the certificate's dates and the phone's clock: falling back to plain HTTP when renewal fails would hand the page back to whoever blocks renewal. An expired certificate gives a browser warning instead, and the screens say why.

- **The first plain request** can still be stripped by an active attacker on the network, who then keeps the browser on plain HTTP. Type `https://` or keep a bookmark to it. There is no HSTS: browsers ignore it for an address, and for a DNS name it would lock the owner out once the certificate lapsed.
- **Browsers without ML-DSA** cannot open the page once the redirect is on with an ML-DSA certificate. Tested: Chromium 151 ([Testing](#testing)). The way back is Remove, at the phone: Settings, Access, HTTPS.
- **Not before the random number generator is seeded**: HTTPS waits for it as key making does (below), and until then the page is plain HTTP and both screens say `Not served`.

- **TLS 1.3 only.** Key exchange: X25519MLKEM768, then SecP384r1MLKEM1024, then secp384r1 for a browser with no hybrid. No 256-bit curve on its own ([sip.md](sip.md#quantum-safe) has why). Chrome, Edge and Firefox pick X25519MLKEM768.
- **The certificate** the phone gets for itself through ACME is ML-DSA. An uploaded one may be any kind: the screens say so when its key, or any signature up the chain, is not ML-DSA (the rule of [sip.md](sip.md#quantum-safe)), and the footer says `HTTPS with a classical certificate: not quantum-safe.` Browsers trust an ML-DSA chain once its private root is trusted on the computer. Publicly trusted ML-DSA certificates do not exist yet, so ML-DSA is for owners with their own CA.
- **Sessions and pairing** work the same over HTTPS. Cookies set over HTTPS are `Secure`. Once HTTPS is up, browsers paired over plain HTTP are signed out and pair again over HTTPS: their cookies crossed the network in the clear. A form is refused unless its `Origin` is this page with the scheme it came over. Removing the certificate over HTTPS sends the browser to plain HTTP, where it pairs again (its cookie was for HTTPS only).
- **Replacing a certificate** writes the key and chain into a new folder and swaps the link `current` to it in one rename, so the server never reads one of each; any other folder, a crash's leftovers included, is then removed. The server builds the new TLS context before dropping the old, and keeps the old if the new pair is unusable. An upload while the ACME client runs stops it first.

### Two ways to a certificate

**ACME.** Give the phone the directory URL of an ACME CA (RFC 8555) that issues ML-DSA certificates, such as a private step-ca: `https://ca.example.com/acme/directory`. The CA's root must be one of the phone's trusted roots: the image's list, or one added under Accounts, Advanced, Certificates, as for SIP. Then the phone:

- asks for its address (RFC 8738 IP identifier) and, when the address resolves back to a DNS name that resolves to the address again, that name too. Reverse DNS may be steered by others on the network, so when an order with the name fails it asks again for the address alone. The CSR carries the names in subjectAltName only, with an empty subject;
- proves them with HTTP-01 on port 80, answered by the page itself. HTTP-01 rather than TLS-ALPN-01: the server already listens on port 80, and needs no second certificate for the check;
- makes a new ML-DSA-65 key for each certificate, on the phone. Only a CSR signed with it goes to the CA, and what comes back is installed only if it is for that key;
- signs its requests with an ECDSA P-384 account key (ES384), made once and kept. P-384, not P-256 or Ed25519, after the December 2026 advisory ([sip.md](sip.md#quantum-safe));
- renews once two thirds of the certificate's life have gone (30 days before the end of a 90-day one), at once when the phone's address is no longer in it, when the directory is changed, or when an uploaded certificate is there. After a failure it waits 5 minutes, then 15, 45 and so on up to 6 hours.
- makes keys only once the random number generator is seeded: on Linux 3.6 that is `/run/t48-seeded`, as for end-to-end calls' keys ([e2e.md](e2e.md#randomness)). Until then the try fails with `random seed not saved yet`.

The client runs in a child process of `t48-web`, at most 10 minutes a try, so the page keeps answering, the CA's check included. It runs only while the page is on; a certificate that lapsed while it was off is renewed when it is turned on again. Nothing secret crosses: requests are signed, and the CA's answer is a public certificate. The connection to the CA is checked against the trusted roots, offers the hybrids first as baresip does, and accepts TLS 1.2.

**Upload.** With the ACME directory empty, the Access page takes a certificate chain (PEM, the certificate first) and its private key (PEM, no passphrase). Over plain HTTP the key crosses the network unencrypted, and the form says so: `Sent unencrypted. Prefer ACME.` Refused: a key that does not match, an expired certificate, an encrypted key, files over 64 KB. Turning ACME on replaces an uploaded certificate at once.

**Remove**, on the phone or the page, takes the certificate and its key away. With ACME on, the phone asks for a new one.

### On the phone and the page

Settings, Access, HTTPS and the page's Access, HTTPS show the same: whether HTTPS is actually served (`On`, or `Not served` with the reason: web setup off, no random seed yet, certificate or key unusable), the names in the certificate, its key (`ML-DSA-65`; `ECDSA P-384, not ML-DSA`; `ML-DSA-65, issuer not ML-DSA`), its issuer, its expiry (`In 5 days, 2027-03-06` once a sixth of its life is left, at most 14 days; `Expired 2027-03-06`), where it came from (ACME or Uploaded), `Requesting a certificate` while the client runs, and `Renewal failed:` (or `Request failed:`) with the reason after a failed try. The ACME directory is a text setting on both (on the phone, the keyboard; a URL not starting `https://` is refused). Remove is on both. Upload is on the page only: the phone has no way to take a file.

![HTTPS on the phone](img/settings-https.png) ![renewal failed](img/settings-https-failed.png) ![a classical certificate](img/settings-https-classical.png)

![HTTPS on the web page](img/web-https.png)

### Where things are

| | |
|---|---|
| `/data/config/access` | `acme=` the directory URL; empty or missing is off |
| `/data/https/` | root only (700), kept over updates, never in a settings backup |
| `/data/https/current` | a link to the folder in use, `g...`, which holds `key.pem` (the certificate's private key, PKCS#8, 600) and `chain.pem` (the certificate, then its intermediates, 600) |
| `/data/https/acme-account.pem` | the ACME account's P-384 key, 600 |
| `/data/https/state` | `source` (acme, upload), `directory`, `last_try`, `fails`, `error` |
| `/run/t48-web/acme/` | the HTTP-01 answer while a check is on |

The log says what happened, never a key:

```
t48-web: acme: asking https://ca.example.com/acme/directory for 192.0.2.10, phone.example.com
t48-web: acme: the CA's check from 192.0.2.5 answered
t48-web: acme: certificate installed: 192.0.2.10, phone.example.com, ML-DSA-65, expires 2027-03-06
t48-web: https: certificate loaded
t48-web: https: plain HTTP now sends browsers to HTTPS
t48-web: acme: failed: CA certificate not trusted
```

### The TLS library

OpenSSL 4.1, linked statically into `t48-web` as it already is into baresip: the same library, version and configuration on both, so one set of fixes and one idea of what the phone offers. Measured on the ARM build, stripped (2026-12-06):

| | `t48-web` | in the system image (xz, 128 KB blocks, estimated) |
|---|---|---|
| Before | 331,268 bytes | 160 KB |
| With HTTPS and ACME | 3,407,368 bytes | 1,403 KB |

So the image grows by about 1.24 MB, and the image is held in RAM (install.md). On a 64-bit PC, a server that has done five handshakes holds 1.5 MB more private memory than the plain one; on the phone it runs only while the page is on.

The others, looked at:

- **One shared OpenSSL for baresip and `t48-web`.** Its code is about 3.4 MB (the sum of the static archives), so a shared library and musl's dynamic loader together would come to about 1.5 MB more than the copy baresip has now, against 3.1 MB for a second static copy: roughly 0.6 MB less in the image. But every program in the image is static today: one dynamic library means a dynamic loader and a Buildroot build that is no longer static throughout, a change to how the whole image is built, not to this page. Apps, which are static, would not notice. Kept static for now.
- **`t48-web` inside baresip's program**, one file with two names. The smallest: no second copy at all. It would tie the web page's build to baresip's CMake build and patch baresip's `main`; left as a later saving if the 1.2 MB matters.
- **wolfSSL or mbedTLS.** mbedTLS (curl's) has neither ML-KEM in TLS nor ML-DSA. wolfSSL has both and is smaller, but a second TLS library to configure, follow and trust, for one page.

How long a handshake takes on the phone's 500 MHz ARMv6 is not yet measured. Session tickets are on, so a browser's later connections skip the ML-DSA signature.

## How it is kept safe

Sized for a hobby phone on a home network: not careless, not a bank.

- **Off until turned on at the screen.** `web=on` in `/data/config/access`. `t48-web` refuses to start without it, looks every second, and leaves when it is gone. Under runit the service puts itself down when the setting is off and `t48-apply access` brings it up.
- **The LAN only.** It listens on `eth0`'s own address (and ties the socket to `eth0`), follows the address when it changes, and turns away callers whose address is not a private one.
- **Pairing.** Six digits from `/dev/urandom`, shown only on the phone's screen (the file the shell reads them from is root's alone, and apps run as other users). Good for two minutes and five tries, and only for the browser that asked for it. A new code at most every three seconds. Fifteen wrong tries in a row and pairing is closed for ten minutes.
- **Sessions.** A paired browser holds 256 random bits in a cookie (`HttpOnly`, `SameSite=Strict`), kept in the server's memory only. Eight browsers at most.
- **Changes need the page's own token.** Every form carries a token tied to the session, and is refused without it. A form sent from another site is refused by its `Origin` as well. Nothing is changed by a GET. No page can be framed, and the pages load nothing from anywhere else (`Content-Security-Policy: default-src 'none'`; the style sheet, the script and the font files are the phone's own).
- **Nothing typed is logged.** The log says which form was sent and from where, never a value. The pairing code and the cookie are not logged either.
- **Plain HTTP until a certificate is installed, and every page says so.** Anyone who can watch the network can read what is sent, passwords included. With a certificate, [HTTPS](#https). A self-signed key, made on the phone, was not done: it means a browser warning on every visit, which teaches clicking through. Turn the page off when done.
- **A paired browser can do what the owner can do at the screen**, including turning SSH on and adding a key, which is root on the phone. That is the point of it, and why pairing needs the screen.

### Why a server of our own, and not busybox httpd with CGI scripts

- Pairing, sessions, the tries counter and the lock all want to live in one process's memory. With CGI they would be files, with locking, written by shell scripts.
- Shell scripts that take form fields and write settings are where quoting mistakes become root. Here every value is a C string that goes to the settings store, which already refuses anything that is not one line of text.
- It is one static program (about 330 KB, 3.4 MB with OpenSSL for [HTTPS](#https)) with the style sheet and script inside it, and it shares the store and the manifest reader with the shell as source, so there is one implementation of each.

It handles one request at a time, each with a 20 second limit: there is one owner. An app install holds the page until it is done; an update does not.

## Running it

```
t48-web                     # on the phone: eth0, port 80; under runit as /etc/service/web
t48-web --help              # where everything lives, and how to point it elsewhere
```

On a PC, against a throwaway folder, with the shell's simulator tools:

```
make -C webconfig                     # also builds what it needs of the shell
mkdir -p /tmp/t48/config
shell/build/t48-config --config /tmp/t48/config set access web on
webconfig/build/t48-web --listen 127.0.0.1:8080 --config /tmp/t48/config --state /tmp/t48/phone \
    --apps /tmp/t48/apps:shell/build/apps --data /tmp/t48/appdata --apply /bin/true \
    --app shell/build/t48-app --access /tmp/t48/access --keys /tmp/t48/keep --run /tmp/t48/run
grep pair_code /tmp/t48/run/status    # the code the phone's screen would show
```

| | |
|---|---|
| `/data/config/access` | `web=on` or `off` (off when missing), beside `ssh` |
| `/run/t48-web/status` | for the shell: `url`, `paired`, `https` (on; off: no certificate; broken: installed but unusable; seed: waiting for the random seed), `acme` (requesting, idle), `cert` (its expiry), and while a browser is pairing `pair_code`, `pair_until`, `pair_from`. Root only |
| `/run/t48-web/refuse` | written by the shell when the owner presses X on a code |
| `/var/log/t48/web/current` | the log |

## Testing

```
make -C webconfig check
```

CI runs this and `make -C shell check` on every push to main, as the quick job `check` beside the image build ([build.yml](../.github/workflows/build.yml)).

1. **The handlers** ([`tests/test_web.py`](../webconfig/tests/test_web.py)): the real program over HTTP against a temporary settings tree, 74 tests with the HTTPS ones below. It does not start with the setting off, and leaves when it is turned off. Without pairing: only the welcome page, every other page sends the browser back to it, every form is refused. Pairing: the code, a wrong code, another browser trying the right code, five tries, asking again too soon, refused at the phone, fifteen wrong tries closing it, another site's form. Paired: forms without the token, with a wrong one, and from another site are refused and change nothing; then every form, good and bad values; Do not disturb both ways, and Forwarding shown only when the phone would show FWD; contacts in and out as CSV and vCard; apps installed from the test feed, updated one at a time and with Update all, their settings, removed; SSH and keys (a private key, a line with options and junk are refused); Remembered keys against a stand-in for baresip's control socket (the list, the full fingerprint, the Confirm tick box, forgetting one and all, 150 long addresses fetched in pages, a hostile address shown as text and not forgotten by a GET, and No service without the phone service); and the backup both ways, with and without passwords, with seven kinds of damaged file. The Update page against a stand-in for `t48-update` ([`tests/update.sh`](../webconfig/tests/update.sh)): before a check, a check that finds an update, an install watched through downloading and writing to the restart, a failed check, the channels and a refused URL, the kernel and its Confirm box, a phone that is not installed, the daily check turned off and on, and the overview's notice on both channels. The overview's count of app updates is checked against the feeds on disk. Passwords, the code and the cookie are checked to be in no page and no log.
2. **With the phone's shell** ([`tests/phone.script`](../webconfig/tests/phone.script), run by `with-phone.sh`): the shell as its PC simulator, the real `t48-web`, and a scripted browser. The page is not there until it is turned on at the Access screen; the code appears on the screen; X refuses it; the next one pairs. Then changes made on the web are watched arriving on the phone (time zone, an account, the ringer level while the Sound page is showing, brightness, a contact, Do not disturb, the history cleared, an app installed), and changes made on the phone are read back from the web (the volume key, Do not disturb, the time zone, SSH). Off at the screen: the page is gone and the browser is a stranger when it comes back.
3. **HTTPS** ([`tests/test_web.py`](../webconfig/tests/test_web.py), classes `Https`, `HttpsClock`, `Acme`, with [`tests/tlstest.c`](../webconfig/tests/tlstest.c), a TLS client and test CA on the same OpenSSL): plain HTTP until a certificate; an uploaded ML-DSA chain served with TLS 1.3, X25519MLKEM768 and an ML-DSA-65 signature, checked against its root; SecP384r1MLKEM1024 and secp384r1 taken, x25519 and P-256 alone and TLS 1.2 refused; the redirect, at the name the browser used; pairing over HTTPS with `Secure` cookies, a browser paired over plain HTTP signed out once HTTPS is up; the `Origin` check by scheme; six kinds of bad upload; Remove over HTTPS back to plain HTTP; a key and chain swapped in one rename; an unusable pair said on the page; the ACME challenge path; an expired certificate still redirected; no HTTPS before the random seed. Against a small ACME CA in Python ([`FakeAcme`](../webconfig/tests/test_web.py)) that checks each request's form and fetches the HTTP-01 answer: a certificate got and served, renewal after two thirds of its life (the clock moved with `T48_NOW`), a failed check said on the page and not retried at once, an untrusted CA, no keys without a seeded generator, the DNS name in the order and the CSR with no common name, a refused name falling back to the address alone, leftover HTTP-01 answers cleared. With the shell: an ACME directory set on the page reaches the phone. On a PC with OpenSSL older than 3.5, `tools/host-openssl.sh` builds the phone's version and `make -C webconfig check OPENSSL=...` uses it; CI does that.
4. **A real ACME CA** ([`tests/acme/run.sh`](../webconfig/tests/acme/run.sh), needs Docker, not in CI): step-ca built from source, unchanged, with an ML-DSA-87 root and ML-DSA-65 intermediate, and `t48-web` beside it in one container. The phone gets a certificate for its address and its DNS name over HTTP-01, serves it (openssl and curl: X25519MLKEM768, `mldsa65`, verified; plain HTTP redirects), and renews it when the clock is moved on. Passed 2026-12-06.
5. **Chromium** ([`tests/chromium-https.sh`](../webconfig/tests/chromium-https.sh), needs Playwright and NSS 3.120 or later): an ML-DSA test root trusted in a throwaway NSS database, Chromium sent to plain HTTP: it follows the redirect and loads the page over TLS 1.3 with X25519MLKEM768 and an ML-DSA-65 server signature (`0x905`), the chain validated. Chromium 151, 2026-12-06. Without the root it refuses the certificate as an unknown authority, not as one it cannot read.
6. The test hooks (`T48_NOW`, `T48_NOSEED`, `T48_DNS_NAME`, the simulator's `clock`) are compiled in only with `T48_TEST=1`, which `make check` sets and Buildroot does not. The handler tests also run against the phone's own ARM build under qemu: `make -C webconfig CC=.../armcc O=build-arm T48_TEST=1`, then `RUNNER=qemu-arm SHELL_BUILD=$PWD/shell/build python3 webconfig/tests/test_web.py webconfig/build-arm`.
7. `make -C webconfig shots` takes the pictures on this page with Playwright. Taking them found a fault the scripted tests could not: with `Referrer-Policy: no-referrer` a real browser sends `Origin: null` with its own forms, and every form was refused. It is `same-origin` now.

| | |
|---|---|
| ![apps](img/web-apps.png) | ![calls](img/web-history.png) |
| ![backup](img/web-backup.png) | ![sound and screen](img/web-sound.png) |
| ![on a mobile phone](img/web-mobile-overview.png) | ![the history on a mobile phone](img/web-mobile-history.png) |
| ![the ringer level arriving on the phone](img/web-phone-sound.png) | ![a contact arriving on the phone](img/web-phone-contact.png) |

## On the phone

Run on the real phone on 2026-11-23, with a build of main under Linux 3.6, a real browser (Chromium, driven by Playwright from another computer on the LAN) and the phone's keys and screen worked through `tools/phone-input.sh`. The code was read off a picture of the screen.

| | |
|---|---|
| ![turning it on](img/web-on-phone-confirm.png) | ![on, with the address](img/web-on-phone-on.png) |
| ![the code](img/web-on-phone-code.png) | ![registered after the account was saved](img/web-on-phone-registered.png) |
| ![two accounts, one made up](img/web-on-phone-accounts.png) | ![an app from the feed, open](img/web-on-phone-app.png) |
| ![pairing again at the fixed address](img/web-on-phone-fixed-address.png) | ![off again](img/web-on-phone-off.png) |

| What | How it went |
|---|---|
| The service at boot | down with the setting off, nothing on port 80. Turned on at the screen: listening on the phone's address two seconds later |
| Pairing | the code came up on the screen within a second of the browser asking; typed in, the browser was paired |
| Account 1 saved from the page (the bench account, password and all) | baresip was restarted and had registered four seconds later; the idle screen showed it |
| A second account with a made-up server | on the screen at once, "not registered"; removed from the page, gone from the screen |
| An app from the real feed | Hello, fetched by the phone over HTTPS: the page answered in under two seconds. It opened from the launcher |
| A key pasted in | `ssh` with that key logged in; removed on the page, it was refused |
| A backup without passwords | the account is in it, the password is not |
| A fixed address | the page answered at the new address three seconds after Save, and DHCP came back the same way. The browser has to pair again there: its pairing belongs to the address it was made at |
| Off | at the screen, and from the page's own button: the service is down and the port is closed |

Four faults showed up there and are fixed:

- **An app removed or updated from the page while it was open on the phone stayed on the screen**, running from files that had gone. The shell now closes it (`shell/watch.c`, and a step in `tests/phone.script`).
- **After a change of address the phone could not register or be called** until baresip was restarted: baresip listens on the address it finds when it starts. `t48-apply network` and the DHCP script now start it again when the address is a different one. This was there for the Network page on the phone's own screen too.
- **"SSH is off: turn it on to use it"** after adding a key on a development build, where SSH is always on. The page and the overview now ask the same question the Access page does.
- **The question on the phone's screen was cut short** ("...shown on this screen ge.."). Shorter words.

And one in the shell that the test rig found: a touch in line with the last touch before the shell was restarted landed in the wrong place, because the kernel sends only the coordinate that changed. The shell asks the kernel for both when it starts (`shell/be_fb.c`).

## Not done

- The registration state of each account, and whether it is quantum-safe (the phone's screen has both; the page does not ask the shell).
- Anything about a call in progress.
- Uploading an app package from the computer.
- A page per account for a narrow screen; many accounts on one page is long.
- The pairing box does not show over an app. The page says to leave the app.
