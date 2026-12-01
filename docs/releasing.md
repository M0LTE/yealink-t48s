# Releasing

Phones never install anything by themselves. They check their channel once a day and show "Update available"; the owner chooses to install. So a release reaches phones as fast as their owners tap Install.

## Channels

| Channel | What it serves | Published by |
|---|---|---|
| `testing` | the newest build of `main`: rolling pre-release `system-latest` | every push to `main` that changes more than docs |
| `stable` | the newest `v*` release (GitHub's "Latest") | pushing a `v*` tag |

Each channel is a folder with `VERSION`, `SHA256SUMS`, `system.img` and one kernel per model (`T48S-kernel.uimg`, `T46S-kernel.uimg`). The system image is shared; each phone takes only its own model's kernel. Each also has the app SDK from the same commit, `t48s-sdk.tar.gz`, which phones do not fetch (`system-latest` also has `t48s-sdk.tar.gz.sha256`). A phone follows `stable` unless its owner picks `testing` (Settings, Update, or `t48-update channel testing`). More in [install.md](install.md#updates-and-fallback).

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

## A bad release

Ship a fix as a new patch release. Do not move or reuse a `v*` tag: phones and people may already hold its files. If a release must be withdrawn before a fix is ready, mark it as a pre-release so "Latest" falls back to the one before; phones on `stable` will then be offered that one.

On `testing`, revert on `main` and let CI publish.

## Rules

- Release files never contain SSH keys or passwords. CI builds without them; never upload a build from your own machine.
- Do not edit or delete the rolling tags by hand; CI force-moves them.
- No `pull_request` triggers in CI without the owner's agreement: the runners must not run outside code.
- Apps are separate: every push to `main` or `testing` of [yealink-t48s-apps](https://github.com/M0LTE/yealink-t48s-apps) rebuilds its feeds on GitHub Pages straight away. Its stable feed builds against `sdk-latest` unless a release tag is set in its workflow; its Testing feed builds against the SDK on `system-latest`, so an app can use what a change to `main` added to the app protocol as soon as testing phones have it.
