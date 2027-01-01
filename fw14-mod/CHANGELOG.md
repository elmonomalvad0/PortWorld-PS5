# Changelog

## 1.1 - FW 14 mod by Magixdevil (2026-12-31)

Based on `PortWorld-Compiler-1.0.pkg` by elmonomalvad0 and contributors.

### Fixed

- "recibe.elf did not answer" and "drives not known (no answer from discos.elf)": added system software 14.00, 14.10,
  14.20, 14.22, 14.23, 14.40 and 14.42.
- The built game closed right at start on 14.42 ("dispatch: sealing the table failed"): the memory is now backed before
  it is protected. The protection stays on.

### Added

- Everything is in one PKG: no extra files in `backports`.
- Cover, background, home music and start screen are made from your own `.nup`, with no download. The PKG contains no
  game images or music. If something is not found, the original artwork is used.
- The built game is named "Mario Kart World"; the compiler shows its new name and version 1.1.

### Updating from an older version

- An unfinished build made by another version is not reused.
- A game PKG that is already there is renamed to `.old`, never deleted, and a message asks you to close and reopen
  PortWorld.
- Damaged artwork files, or files from another version, are made again automatically.
- A message warns you if old PortWorld fixes are still in `homebrew` or `backports`.

### Not changed

- Build speed, game performance and required game version (1.9.0).

### Known limits

- Tested on one console only: PS5 with disc drive, 14.42. Other 14.x versions were only checked in emulation on a PC.
- Versions not listed (for example 14.30 and 14.32) and anything above 14.42 are not recognised.
- Two-player games can have some frame drops.

PKG sha256: `8b94c83be557ee54b627855cc0d85cfbd0d7085ad77973d2e76fc75acb0e0666`
