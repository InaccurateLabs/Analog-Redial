# Releasing firmware

Boards update from the `firmware` branch on GitHub, which `release.py` force-pushes. It holds two manifests:

| File | Read by | Holds |
|---|---|---|
| `latest.json` | every board (the stable channel, and all firmware older than the channel setting) | the current stable release, `vX.Y.Z` |
| `beta.json` | only boards set to Settings → Hardware → Update channel → Beta | the current beta, `vX.Y.Z-beta.N`, or a copy of `latest.json` when there's none |

A beta board installs whichever of the two is newer. A release sorts above its own betas (`v1.6.0-beta.3 < v1.6.0`), so when the stable release comes out, beta boards move onto it and wait for the next beta. Nothing installs automatically over a newer version; **Go back to stable** on the Firmware card does that by hand, and switches the board back to the stable channel.

The tag decides the channel: `-beta.N` publishes to beta and leaves the stable release untouched. `release.py` refuses a beta that isn't newer than both the stable release and the beta already out.

## Day to day

Work on `main` as usual. Dev builds (`v1.6.0-beta.1-4-gabc123`, `-dirty`) are never replaced by automatic updates, so your own test boards stay on what you flashed.

## 1. Publish a beta

```
git tag -a v1.6.0-beta.1 -m v1.6.0-beta.1
./release/release.py --version v1.6.0-beta.1 --notes "What changed, and what to try"
./release/release.py --version v1.6.0-beta.1 --publish --no-build
```

Keep `--notes` short, about 1,250 characters: boards read at most 3 KB of the manifest, and `release.py` refuses a longer one before it builds. Before tagging, run part A of [TEST_PLAN.md](TEST_PLAN.md) (the automatic checks). In the notes, tell testers what to try ("call between the two lines; payphone coin return"). Beta boards with automatic updates on get it that night; others see it under Check for updates.

Fixes go out as `-beta.2`, `-beta.3`, ... from `main`.

## 2. Decide whether it's ready

Promote when all of these hold for the **latest** beta (a new beta restarts the clock):

- **Time:** out for at least 7 days.
- **Coverage:** running on at least one board of each image type that boards in the field use: smd6/16MB (most shipped boards), smd5, smd4 (a tester's board counts). If an image type has no beta board, say so in the stable notes.
- **The update path works, both ways:** at least one board went from the current stable release to the beta by a nightly automatic update, and at least one board went back with **Go back to stable** and then forward again. A release that can't update itself strands every board that installs it.
- **Tests:** [TEST_PLAN.md](TEST_PLAN.md) passes on your own boards: the automatic checks, the calls, and the feature checks for anything that changed.
- **Health:** no unexpected restarts (Diagnostics → restart count) and no new low-memory banner on the beta boards; the lowest free memory is no worse than on the stable release.
- **No open reports** from testers against this beta that a stable board would hit.

If any of these fail, fix it in another beta.

## 3. Promote to stable

Tag the **same commit** as the last beta, so stable gets exactly what was tested (`git describe` picks the newer tag, so the build says `v1.6.0`):

```
git tag -a v1.6.0 -m v1.6.0 v1.6.0-beta.3^{}
git checkout v1.6.0
./release/release.py --version v1.6.0 --notes "What changed since v1.5.x"
./release/release.py --version v1.6.0 --publish --no-build
git checkout main
git push origin v1.6.0-beta.1 v1.6.0-beta.2 v1.6.0-beta.3 v1.6.0
```

`beta.json` then points at v1.6.0 too, so beta boards don't get anything older.

## Urgent fix for stable while a beta is out

Fix it on a branch from the stable tag, so the fix doesn't carry the beta's changes:

```
git checkout -b fix-1.5 v1.5.1
# fix, commit
git tag -a v1.5.2 -m v1.5.2
./release/release.py --version v1.5.2 --notes "..."
./release/release.py --version v1.5.2 --publish --no-build
git checkout main && git merge fix-1.5     # or cherry-pick the fix
```

The beta stays up (it's newer). Put the fix in the next beta as well.

## Rules for anything that goes into a beta

- **Settings stay readable both ways.** Testers go back to stable, so a beta may add new settings but must not change the meaning or format of existing ones.
- **No partition table or flash layout changes.** Those need a USB flash for every board and go out as a stable release with instructions.
- The first release that has the channel setting goes out as **stable**: a board has to be running it before it can choose Beta.
