<p align="center"><img src="docs/images/portworld-logo.png" alt="PortWorld-PS5" width="256"></p>

<p align="center"><img src="docs/images/cover.jpg" alt="Plumber Boy Racing Universe: parody cover" width="320"></p>

# PortWorld-PS5

A native PlayStation 5 port of a kart racing game for a current handheld console (version 1.8.0 of the game). It is a static recompilation, not
an emulator: the game's code is translated ahead of time into a native PS5 program, and its graphics run on Vulkan
through RADV.

**No game files are included, and nothing of the game is ever downloaded.** You build it on your computer from your own
legally obtained copy. No keys, no firmware, no Sony SDK files.


> Experimental. For research and personal use on your own console.

## Where it stands (November 2026)

> [!IMPORTANT]
> **The 60 fps are real frames, on the most basic PS5.** Port World is developed and tested on an original PS5 (the
> "fat" model, system software 11.60), and that is where it reaches this speed; the Slim, with the same hardware, runs it
> the same way. I have not tried a PS5 Pro. It includes frame generation, but it is **off** by default and in
> everything we show: the frame rate you see (about 56–60 fps while racing) comes from the game itself, with nothing made
> up in between. On top of that, you can turn frame generation on in Port World's menu (*Performance → Frame
> generation*: auto, 2x, 3x, 4x or 120 fps).

**Version 0.78, beta.** In development since 3 November 2026 (about four weeks so far), with more than 550 test
runs on the console.

The goal is the same quality as the original console, 1:1, at 60 frames per second: same picture, same
behaviour, nothing downgraded. It is not there yet, and you will notice it:

- **Hitches.** Some frames still take too long, so the game stutters now and then (about 56 fps on average while
  racing, short of the 60 fps target).
- **Glitches, mostly at the beginning.** Brief flickers of ground or grass, and now and then a larger graphical glitch,
  show up especially in the first minutes of a session.
- **Known bugs:** the karts' smoke (exhaust and drift) is missing, and the skid marks on the ground do not look right.
  There is also a short sound cut when the game starts.

We are working on all of them. What already works:

- Boots, menus, Grand Prix and races play on a PS5.
- Grand Prix sessions of 40–87 minutes without running out of memory.
- Full picture quality: 2560×1440, presented as is.
- Full texture quality: every texture in BC7, no lower-quality formats, no size caps, nothing trimmed.


## What the port is good at

- **Fidelity first.** The original's look and behaviour are the baseline. Nothing is downgraded to save memory or time.
- **Long sessions.** It is built and measured to stay stable for hours of play.
- **Native on the console.** No emulation layer and no Linux: it runs as a regular PS5 title.

## Goals and plans

First, stability: hours of play with no flicker, no hitches and no errors, 1:1 with the original at 60 fps. Gameplay is
already almost perfect.

Once it is stable and running well, these are planned:

- **Online / network play.**
- **Game version 1.9** support.
- **Community mods**, such as the new tracks the scene is making.
- **Other controllers** (I do not have any yet to test with).
- **PS5 Pro** support (I do not have one to test with).
- Higher resolutions and higher frame rates.

## What you need

**Console**
- A PlayStation 5 able to run unsigned homebrew games from a folder or a package file.
- Any model (original, digital, Slim, Pro) on a system software version where those run. Developed and tested on an
  original ("fat") PS5; the Slim runs it the same way; not yet tried on a Pro.
- Developed and tested on an original PS5 on system software 11.60 (and before that on 10.01, exactly the same).
- About **30 GB** free on an extended-storage drive or a USB drive (exFAT: the package is a single 28 GB file).

**Computer** (to build it once from your own copy), one of:
- **macOS** on Apple silicon (`.dmg`),
- **Linux** x86-64 (`.tar.gz`, portable: nothing to install; `create-shortcut.sh` adds it to your applications menu),
- **Windows** 10/11 x86-64 (`.zip`, portable: extract it with `tar -xf` or Explorer and run `PortWorldPS5Builder.exe`),

with about 6 GB of free RAM and 70 GB of free disk space (the package is built beside your copy of the game), and your own, legally obtained and already decrypted copy of
the game, **version 1.8.0**, as a single `.nup` file. The three builders produce exactly the same package from the same
`.nup`, byte for byte.

Nothing else to install: no compiler, no Docker, no NVIDIA driver or SDK. The only extra download is the one
described below, made by the builder itself the first time.

### NVIDIA's SM86 specification, built automatically (builder 1.1.0 and later)

Translating the game's shaders needs NVIDIA's description of its GPU instructions (SM86, `instructions.json`). It
cannot be shipped with the builder, so the builder makes it on your computer the first time it needs it:

1. It explains what it is about to do and downloads NVIDIA's own tools, `nvdisasm` and `ptxas`, from NVIDIA's servers
   (the CUDA 12.8 redistributable packages: about 120 MB on Windows, about 80 MB on Linux and macOS), with a progress
   bar. Each download is checked against a fixed SHA-256 and retried if it arrives damaged.
2. It runs them once (about a minute) with a small helper that ships ready-built with the builder (`port/sm86/spec`
   explains how the specification is read), so no C compiler is needed.
3. It keeps the result and the tools in your user data folder (`PortWorldPS5Builder/sm86`): later builds reuse them.

On **macOS**, NVIDIA does not publish `nvdisasm` for Macs. The builder runs NVIDIA's tools for Linux (arm64) inside a
minimal, invisible Linux that it starts for a few seconds with macOS's own virtualization framework (Apple silicon;
nothing to install, no Docker). The result is identical, byte for byte, to the one made on Linux. The pieces of that
Linux (an Ubuntu 24.04 arm64 kernel, BusyBox and glibc) and their exact versions are listed in the builder's
`THIRD_PARTY_NOTICES.txt` and `tools/sm86/SOURCES.txt`.

You can still give the builder a ready-made `instructions.json` ("SM86 specification" field, or `--sm86-spec`), and
the Windows and Linux builders can save theirs for another computer (`--save-sm86 FOLDER`, or the button in the
window): useful for an Intel Mac, where the builder cannot make it.

### Builder version

The builder has its own version, separate from Port World's: the window title shows both (builder 1.1.1, builds Port
World 0.78). The builder changes when the tool changes; Port World's version is the port's. If a build is cut short
(for example, a power cut), the next one checks what was already compiled and redoes anything incomplete.

Builder 1.1.1: the whole interface and its messages are in English; a second progress bar shows the whole build
(step N of 6 and the minutes left); and on Windows the compiler tools no longer open console windows (closing one of
them used to break that part of the build).

## How to install

1. Download the builder for your system from the releases, open it, pick your `.nup` and an output folder. It
   produces **one package file, `PPSA99180.ffpkg`, with everything inside**: the title, your game, its code, the translated
   shaders and the player settings (about 28 GB). It is made from your own copy: never share it.
2. Copy the package file to the folder your console's game loader reads (extended storage or a USB drive formatted
   as exFAT).
3. Let the loader register it and start Port World from the home screen. On first start, the game creates a data
   folder for saves and logs. With no external data folder available, an all-in-one package can use
   `/download0/mkwps5/` when the launcher provides a writable `/download0` mount. Each data folder has its own
   profile, so saves from an external data folder do not automatically appear in the internal one.

> [!WARNING]
> **Windows 11: antivirus false positive.** Microsoft Defender (or another antivirus) may report the builder, or the
> files it creates while it works, as a threat, and then quarantine them or stop the build. This is a false positive:
> the builder runs compilers (Clang, LLD) that write many new executable files, and NVIDIA's disassembler is run with
> a small helper loaded into it to read the GPU instruction data, which antivirus heuristics can mistake for malware.
> If it happens, the build cannot finish. To build:
>
> 1. Check that your download is genuine: its SHA-256 must match `SHA256SUMS.txt` in the release. You can also scan
>    the `.zip` with any antivirus or upload it to [VirusTotal](https://www.virustotal.com) to confirm it is clean.
> 2. Add **two folder exclusions**: the folder where you extracted the builder, and the output folder you pick in it.
>    In Windows Security: *Virus & threat protection → Manage settings → Exclusions → Add or remove exclusions → Add
>    an exclusion → Folder*.
> 3. Run the build again: it resumes where it stopped. You can remove the exclusions once the package is built.
>
> If SmartScreen shows "Windows protected your PC" when you open `PortWorldPS5Builder.exe`, choose *More info → Run
> anyway*.

The menu shows the version (v0.78). The builder can still make the older layout (`--format folder`: a `PPSA99180/`
folder plus `usb_mkwps5/` and your `.nup` copied by hand).

The package is built for playing: no test tools, autopilot, probes or extra logging are included. The builder refuses
to package a configuration that carries any of them.

### Always the latest version

The builder updates itself to the latest version of the port. Each time it opens (and before each build) it looks at
this repository's releases for the newest **kit** (`kit.json` plus `portworld-kit-<version>.tar.zst`: the PS5 runtime,
already compiled, and the link recipe) and, if it is newer than the one it has, downloads it and checks it before use:

1. the ed25519 signature of `kit.json` (only kits signed by this project are accepted);
2. the SHA-256 of the download;
3. the SHA-256 of every file in the kit against its manifest.

Without a connection, or if anything fails, it keeps using the newest kit it has already checked, and says so. If a
new version needs a newer builder, it tells you where to download it. A damaged kit (for example, an extraction cut
short) is detected before building, with a clear message. Command line: `--update` only updates, `--no-update` skips
the check.

## What is in this repository

| Folder | |
|---|---|
| `port/` | The recompiler, runtime (NVN2 → Vulkan, services) and shader translator, with the PS5 platform layer |
| `ps5/` | The PS5 toolchain container, link recipe, title files and RADV patches |
| `tools/` | Measurement tools used during development |

The builders (macOS, Linux, Windows) are published only as downloads in the releases.

## Build toolchain

- Linux ARM container (Docker, Colima on macOS) that cross-compiles for the PS5 (x86-64, Zen 2).
- Clang/LLVM 18 with the PS5_Vulkan compiler wrapper, and the PS5 payload SDK.
- RADV (Mesa) built for the PS5 as the Vulkan driver.
- Python 3 tools and Ninja for the generator, shader translator and build.

## Built with AI

This project is vibe coding: it is built with a lot of AI help, and that costs a lot. With the stability and speed it
is reaching, the same approach could bring other games to the PS5 in the future.

Port World is and will stay free.

## References

Projects this work builds on or has studied: mkw-recomp, totk-pc-recomp, LAS Recomp, MacNativeGames, Savage Wind Recomp,
SkyboundTotk, Ryujinx, nxnative, Pit Stop, PS5_Vulkan, Longshot, Hookshot, PS5_MihawkGen, Eden,
Eglantine, EglantinePS5, ProsperoEden, AnyPS5, KytyPS5, OpenAGC, OpenProspero AGC, openagc-psbc and ps5-agc-gears.
Thank you to all of them.

## License

GPL-3.0-or-later as a whole ([`COPYING`](COPYING)); every file keeps its own license, see [`NOTICE`](NOTICE). The
builder lists the third-party tools it carries in `THIRD_PARTY_NOTICES.txt`.

All trademarks belong to their owners. This project is not affiliated with or endorsed by any game publisher or console maker.
