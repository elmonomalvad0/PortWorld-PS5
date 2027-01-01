# PortWorld 1.1 - FW 14 mod by Magixdevil

Unofficial changes to [Port World 1.0](https://github.com/elmonomalvad0/PortWorld-PS5) by elmonomalvad0 and
contributors. Magixdevil made only the changes below. No game files are included.

## What it fixes

- **"recibe.elf did not answer" / "drives not known"**: system software 14.00, 14.10, 14.20, 14.22, 14.23, 14.40 and
  14.42 are now recognised.
- **The built game closes at start on 14.42** (`FATAL: dispatch: sealing the table failed`): the memory is backed
  before it is protected. The protection stays on.
- **Cover, background, home music and start screen** are made on the console from your own `.nup`. No download.
- **Updating from an older version**: old unfinished builds are not reused and an old game PKG is renamed to `.old`.

## Install

1. Download `PortWorld-1.1-FW14-mod-by-Magixdevil.pkg` from the
   [release page](https://github.com/magixdevil/PortWorld-PS5/releases/tag/v1.1-fw14).
2. Remove any older PortWorld compiler from the home screen.
3. Copy the PKG to the console and install it.
4. Open it, wait for "cover, background and music ready", choose your `.nup` (game 1.9.0) and build (about 28 minutes).

Keep about 50 GB free. Remove old patches in `/data/homebrew/backports/PPSA99180` and `PPSA99181`.
Do not delete `/data/homebrew/PPSA99180/mkwps5/profile`: your saves are there.

## Tested

One console only: PS5 with disc drive, 14.42, game 1.9.0 (full build from zero, install, races). The other 14.x
versions were only checked in emulation on a PC. Reports are welcome.

## Reporting a problem

Send a photo of the error, the zip made by `log-collector/collect-log.bat` and its `info.txt`. The console needs a
klog server on port 3232 (for example klogsrv). Never attach game files or built PKGs.

## License

The changes are GPL-3.0-or-later; third-party parts keep their own licenses (`sources/licenze`). They use zstd 1.5.7,
stb and ps5-payload-sdk. Not affiliated with elmonomalvad0, Nintendo or Sony.

The rest of the PKG is Port World 1.0 by its authors, unchanged; ask them for the sources of that part. The `patch`
folder makes the same PKG from the official 1.0 one, for anyone who wants to check it.

PKG sha256: `8b94c83be557ee54b627855cc0d85cfbd0d7085ad77973d2e76fc75acb0e0666`
