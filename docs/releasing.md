# Releasing

Phones never install anything by themselves. They check their channel once a day and show "Update available"; the owner chooses to install. So a release reaches phones as fast as their owners tap Install.

## Channels

| Channel | What it serves | Published by |
|---|---|---|
| `testing` | the newest build of `main`: rolling pre-release `system-latest` | every push to `main` that changes more than docs |
| `stable` | the newest `v*` release (GitHub's "Latest") | pushing a `v*` tag |

Each channel is a folder with `VERSION`, `SHA256SUMS`, `SHA256SUMS.sig` (once the release key is set, below), `system.img` and one kernel per model (`T48S-kernel.uimg`, `T46S-kernel.uimg`). The system image is shared; each phone takes only its own model's kernel. Each also has the app SDK from the same commit, `t48s-sdk.tar.gz`, which phones do not fetch (`system-latest` also has `t48s-sdk.tar.gz.sha256`). A phone follows `stable` unless its owner picks `testing` (Settings, Update, or `t48-update channel testing`). More in [install.md](install.md#updates-and-fallback).

Other rolling pre-releases, also from builds of `main`:

- `t46s-latest`: the T46S stick, `t46s-stick.zip`.
- `sdk-latest`: the app SDK, rebuilt only by a run started by hand on `main`, or a tag. The newest build's SDK is on `system-latest` too, for apps in testing (below).

## A testing release

Merge to `main`. CI builds and moves `system-latest` (with its SDK) and `t46s-latest` to that commit, in about half an hour. Pushes that change only docs do not build.

To rebuild without a commit, or to refresh `sdk-latest`: `gh workflow run build.yml --ref main`.

A run started by hand on any other branch publishes nothing. Its files are artifacts on the run, for trying a build on your own phone with `t48-update install FILE SHA256` and `t48-update kernel FILE SHA256`.

A push to `main` cancels a run on `main` still in progress, so the newest commit wins.

## A stable release

1. Pick a commit on `main` whose build passed and which has been on `testing` long enough to trust. Install it from the testing channel on a real phone: system, kernel, restart, and check it confirms itself (Settings, Update, Last result: "installed").
2. Write the notes. Start from [release-notes-draft.md](release-notes-draft.md): what changed for an owner, known limits, and credit for contributors. Plain words, no list of commits.
3. Tag that commit by its full SHA and push the tag:

   ```
   git tag -a v0.2.0 <full-sha> -m v0.2.0
   git push origin v0.2.0
   ```

   Versions are `vMAJOR.MINOR.PATCH`. CI builds the tag and creates the release with every file: sticks, images, kernels, SDK, source.
4. When the release appears, paste the notes in above CI's text (`gh release edit v0.2.0 --notes-file notes.md`, keeping CI's paragraph).
5. Phones on `stable` see it at their next daily check.

A T46S on `stable` gets updates only from releases that carry `T46S-kernel.uimg`, so from the first release after v0.1.0.

## The release key

CI signs every `SHA256SUMS` it publishes with an ML-DSA-65 key (issue [#108](https://github.com/M0LTE/yealink-t48s/issues/108)): the testing channel's, a release's (which lists the sticks and the source archive too), and each stick's `install/SHA256SUMS`, with a different context string for a stick. The signature goes beside it as `SHA256SUMS.sig`. Phones check it once their image carries the public key ([install.md](install.md#updates-and-fallback)).

The private key lives in the secret `RELEASE_SIGNING_KEY` of the GitHub environment `release`, which only the workflow's `sign` job uses, and only for builds of `main` and `v*` tags. Anyone who can push to `main` or a `v*` tag, or change those rules, can sign. CI signs only when the image carries a key: no signed release exists whose image checks nothing, which a phone could otherwise be sent back to.

### Making it

Once, before any of the rest. The `sign` job names the environment, and GitHub makes an empty one on its first run if it does not exist; it has no rules until you add them.

1. **Environment.** Settings, Environments, `release` (New environment if it is not there). Deployment branches and tags: Selected branches and tags; add the branch `main` and the tag `v*`.
2. **Tags.** Settings, Rules, Rulesets, New tag ruleset: target `v*`; restrict creations, updates and deletions; bypass for Repository admin. Only you can then make a release.

Then, on a machine with OpenSSL 3.5 or later, in this repository:

```
openssl genpkey -algorithm ML-DSA-65 -out key.pem
openssl pkey -in key.pem -pubout >> buildroot/board/t48s/rootfs-overlay/etc/t48-release-keys.pem
gh secret set RELEASE_SIGNING_KEY --env release < key.pem
shred -u key.pem
```

Keep an offline copy of `key.pem` before the `shred` if you want one; without it a lost secret means a new key (below). Edit the comment at the top of `t48-release-keys.pem` so it no longer says placeholder. `tools/t48-sign -k key.pem channel FILE` signs by hand, as CI does.

### Turning it on

1. Push the public key to `main`, in the same push as setting the secret or after it. Each build of `main` signs (the `sign` job's log lists each file as verifies) and the phones that install it check every release after it. A build with the key and no secret yet passes and publishes nothing: run `gh workflow run build.yml --ref main` once the secret is set.
2. Prove it on a phone on `testing`, then make a stable release as usual. Phones on `stable` start checking from that release.

Never set the secret before the key is on `main` hoping to sign early: CI ignores it until then. With the secret gone, or holding a key the image does not have, the build passes, publishes nothing, and says why in a warning, so no phone is offered a release it would refuse.

### Changing keys

1. Make a new key. Add its public half to `t48-release-keys.pem` (two blocks), and set the secret to both private keys: `cat old.pem new.pem | gh secret set RELEASE_SIGNING_KEY --env release`. Every release now carries two signatures, and a phone takes one made by any key it holds.
2. After a stable release with both keys has been out long enough for phones to have it, remove the old public key and set the secret to the new key alone.

A phone that skipped every release with both keys then refuses updates and needs a USB stick. A leaked key is trusted by every phone that holds it until it installs an image without it: change keys at once and release.

### Checking a release by hand

```
openssl pkeyutl -verify -pubin -inkey t48-release-keys.pem -rawin -pkeyopt 'context-string:t48 channel v1' -in SHA256SUMS -sigfile SHA256SUMS.sig
sha256sum -c --ignore-missing SHA256SUMS
```

A stick's `install/SHA256SUMS.sig` is the same with `t48 stick v1`.

OpenSSL reads the first key in the file. While keys change the `.sig` holds two signatures of 3309 bytes each: `head -c 3309` is the old key's, `tail -c 3309` the new one's.

## A bad release

Ship a fix as a new patch release. Do not move or reuse a `v*` tag: phones and people may already hold its files. If a release must be withdrawn before a fix is ready, mark it as a pre-release so "Latest" falls back to the one before; phones on `stable` will then be offered that one.

On `testing`, revert on `main` and let CI publish.

## Rules

- Release files never contain SSH keys or passwords. CI builds without them; never upload a build from your own machine.
- Do not edit or delete the rolling tags by hand; CI force-moves them.
- Do not re-run an old `main` run: it rebuilds old code with a new build time, signs it and publishes it to `testing`. Revert on `main` instead.
- No `pull_request` triggers in CI without the owner's agreement: the runners must not run outside code.
- Apps are separate: every push to `main` or `testing` of [yealink-t48s-apps](https://github.com/M0LTE/yealink-t48s-apps) rebuilds its feeds on GitHub Pages straight away. Its stable feed builds against `sdk-latest` unless a release tag is set in its workflow; its Testing feed builds against the SDK on `system-latest`, so an app can use what a change to `main` added to the app protocol as soon as testing phones have it.
