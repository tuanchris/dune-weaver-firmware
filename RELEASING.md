# Releasing

Dune Weaver Firmware ships two board targets — **`sandtable`** (MKS-DLC32,
ESP32, 4M flash) and **`sandtable_s3`** (MKS DLC32 MAX, ESP32-S3, 8M flash).
Releases are published as **GitHub Release assets** on
`tuanchris/dune-weaver-firmware`: the flat `.bin` images plus a `manifest.json`
that a web installer consumes.

Every release carries **both** boards. `build-dw-release.py` builds each env in
turn and prefixes the staged filenames with the MCU (`esp32-firmware.bin`,
`esp32s3-firmware.bin`, …), because the release namespace is flat and both envs
emit the same `firmware.bin`.

## Cut a release (automated)

Pushing a **`v*`** tag triggers the **Release** workflow
(`.github/workflows/release.yml`), which runs `build-dw-release.py` on a clean
ubuntu runner and publishes the staged assets as a GitHub Release.

**The release notes are the annotated tag's message body** — write the changelog
into the `git tag -a` annotation (subject line = title, everything after the
blank line = notes). Keep the house style: a one-line summary, bulleted changes
with enough detail to be useful, the torture-gate result, and the install line.

```sh
git tag -a v0.1.11 -F - <<'EOF'
Dune Weaver Firmware v0.1.11

Sand table firmware for MKS-DLC32 (ESP32 4M, `sandtable` build).

- **Headline change.** What it does and why it matters.
- ...

This release passed the 10-minute torture gate (… 0 reboots, 0 alerts).
EOF
git push origin v0.1.11
```

If the tag has only a subject line (no body), the workflow falls back to GitHub's
`--generate-notes` — which for direct-to-`main` commits is just a bare "Full
Changelog" compare link, so **always give the tag a body**.

**Then check what actually got published:**

```sh
gh release view v0.1.11 --json body -q .body | head -5
```

Through v0.1.16 this silently published the *tagged commit's* message instead of
the changelog: `actions/checkout` leaves the triggering tag as a **lightweight**
ref pointing at the commit, and `%(contents:body)` on a lightweight tag returns
the commit message. The workflow now re-fetches the tag object and checks
`git cat-file -t` before trusting it, but a release whose notes read like a
commit message is the symptom to watch for — fix with
`gh release edit <tag> --notes-file <file>`.

### Never let two tags share one commit

Cutting a final release at the same commit as its last RC — the obvious move,
since the code is identical — used to publish the RC instead. Everything
downstream read the tag from `git describe --tags --abbrev=0`, and describe
tie-breaks arbitrarily when a commit carries more than one tag: `actions/checkout`
leaves the **triggering** tag lightweight, describe prefers the annotated
candidate, so pushing `v0.1.18` at `v0.1.18-rc3`'s commit made the runner stage,
version and publish the whole release as `v0.1.18-rc3`. It failed loudly only
because that release already existed; with a fresh RC name it would have shipped
silently, firmware version string included.

The workflow now resolves the tag **once**, from `github.ref_name`, and exports it
as `DW_RELEASE_TAG`. `build-dw-release.py` (staging dir + manifest) and
`git-version.py` (the version baked into the firmware) both honor it and fall
back to `git describe` when it is unset, so local builds are unchanged. A
`workflow_dispatch` from a branch has no tag ref and takes the describe fallback,
which is why dispatching against the **tag** is still the reliable way to re-run.

Two habits follow from this: tag the release commit itself rather than moving a
tag onto a commit that already carries one, and after any release check that
`gh release view <tag>` and the firmware's own `$I` report the same version.

The manual steps
below are the equivalent local flow (useful for a dry run, or if the runner's
bundled mklittlefs ever breaks).

## Cut a release (manual)

1. **Tag the commit** (the firmware bakes its version from `git describe`, so tag
   first):

   ```sh
   git tag -a v0.1.0 -m "Dune Weaver Firmware v0.1.0"
   ```

2. **Build the artifacts** — compiles both envs' firmware + littlefs images,
   then writes flat MCU-prefixed images, a combined `manifest.json`, and one
   convenience zip per board to `release/<tag>/`:

   ```sh
   python3 build-dw-release.py        # add -v for full PlatformIO output
   ```

3. **Publish** the tag and the assets:

   ```sh
   git push origin main v0.1.0
   gh release create v0.1.0 \
     --title "v0.1.0" --notes-file <notes> \
     release/v0.1.0/*
   ```

   (The automated workflow uploads the same glob — one manifest, ten images and
   two zips — so there is no per-filename list to keep in sync as boards are
   added. It then adds the `firmware.bin` alias below.)

   ```sh
   # Compatibility alias for already-shipped app versions -- see below.
   cp release/v0.1.0/esp32-firmware.bin /tmp/firmware.bin
   gh release upload v0.1.0 /tmp/firmware.bin --clobber
   ```

## The `firmware.bin` compatibility alias

The mobile app locates a release's flashable image by looking for an asset named
**exactly `firmware.bin`**, and **drops any release that has none** — so a
release carrying only MCU-prefixed images (every release since the S3 board
landed) does not appear as un-installable in the app, it does not appear *at
all*: not in the version picker, not in the update check. Already-installed app
versions cannot be fixed retroactively, so every release also publishes an
unprefixed copy of the **ESP32** image under that name.

- **ESP32, not S3** — every table in the field is an ESP32. An S3 handed this
  image rejects it at `esp_ota_set_boot_partition`; the `0xE9` magic byte is
  identical on both, so neither the app's header check nor Arduino's
  `Update._verifyHeader` catches the mismatch first. The running slot is left
  untouched either way.
- **Asset only, never committed.** It is not staged into `release/<tag>/`,
  because that directory is committed to the default branch and the installer
  resolves the manifest's MCU-prefixed paths from it — a tracked duplicate would
  add ~1.6 MB per release to the repo forever and never be read.
- This is a **shim for old clients**. New app versions should prefer
  `<mcu>-firmware.bin`, chosen against the board's own reported target, and fall
  back to `firmware.bin` for releases up to v0.1.18.

## Debug symbols (`<mcu>-firmware.elf`)

Every release also publishes each board's `firmware.elf` as a release asset
(`esp32-firmware.elf`, `esp32s3-firmware.elf`). After a panic or watchdog reset
the table writes `crash:` lines (cause plus backtrace PCs) into `/sand_log` and
`crash-0.log`, and those addresses decode only against the ELF of the exact
build that crashed:

```sh
gh release download v0.3.4 -p esp32-firmware.elf
~/.platformio/packages/toolchain-xtensa-esp32/bin/xtensa-esp32-elf-addr2line \
  -pfiaC -e esp32-firmware.elf 0x400d1234 0x400d5678
```

(S3: `toolchain-xtensa-esp32s3/bin/xtensa-esp32s3-elf-addr2line`.)
`build-dw-release.py` stages them in `release/<tag>-elf/`, **beside**
`release/<tag>/` rather than in it, because the workflow commits that directory
to the default branch and each ELF is ~43 MB. The upload is the workflow's last
step, so a failure there cannot block the artifact commit. Releases before
v0.3.4-rc1 kept no ELF: their backtraces cannot be decoded.

## The manifest

`manifest.json` follows the [fluid-installer](https://github.com/breiler/fluid-installer)
schema, trimmed to one variant per MCU (`esp32` → `sandtable`, `esp32s3` →
`sandtable`) with three install types each: `fresh-install`, `firmware-update`,
`filesystem-update`. Each image `path` is a **bare filename** (not a nested
path), resolved relative to the manifest.

The installer picks the MCU at the manifest's *"Processor type"* level — First
Weave asks which board you have before flashing and selects it, and
`flashDevice` re-checks the answer against the chip esptool reports before it
writes anything. **Never share offsets between the two:** they disagree on
where the bootloader goes, so a mismatched install writes a valid image to the
wrong address and leaves a board that will not boot.

**The installer downloads the binaries from `releases/<tag>/` on the default
branch** (`raw.githubusercontent.com/<owner>/<repo>/<branch>/releases/<tag>/…`),
**not** from the GitHub Release assets. So every release must **commit its built
artifacts to `releases/<tag>/`** in addition to publishing the GitHub Release —
omit that and the installer 404s with *"Could not download the release asset"*
even though the Release page has the files. The automated workflow does this
commit (`Track artifacts on the default branch` step); the GitHub Release assets
are a convenience mirror. If cutting a release by hand, commit the artifacts too:

```sh
mkdir -p releases/v0.1.0 && cp release/v0.1.0/* releases/v0.1.0/
git add releases/v0.1.0 && git commit -m "Track v0.1.0 release artifacts" && git push
```

Flash offsets, per board (the source of truth is `TARGETS` in
`build-dw-release.py`):

| image      | ESP32 4M (`min_littlefs.csv`) | ESP32-S3 8M (`sandtable_8MB.csv`) |
| ---------- | ----------------------------- | --------------------------------- |
| bootloader | `0x1000`                      | **`0x0`**                         |
| partitions | `0x8000`                      | `0x8000`                          |
| boot_app0  | `0xe000`                      | `0xe000`                          |
| firmware   | `0x10000`                     | `0x10000`                         |
| littlefs   | `0x3d0000`                    | **`0x610000`**                    |

## Toolchain note (Apple Silicon)

PlatformIO's bundled `tool-mklittlefs` is an x86_64 binary; on an arm64 Mac without
Rosetta, `buildfs` fails with *"Bad CPU type in executable."* Build a native
`mklittlefs` once and drop it over the bundled one:

```sh
git clone --recursive https://github.com/earlephilhower/mklittlefs && cd mklittlefs && make
cp mklittlefs ~/.platformio/packages/tool-mklittlefs/mklittlefs
```
