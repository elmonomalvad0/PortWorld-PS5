<p align="center"><img src="docs/images/portworld-1.0.jpg" alt="Port World 1.0" width="720"></p>

# Port World 1.0 for PS5

A native PlayStation 5 port of a kart racing game for a current handheld console, **version 1.9.0** of the game. It is
a static recompilation, not an emulator: the game's code is translated ahead of time into a native PS5 program, and its
graphics run on Vulkan.

From version 1.0 on, Port World is released as **a single PKG: the Port World compiler**, an app that runs on the PS5
itself and builds the game there, from your own copy.

- **No copyrighted code from Nintendo or Sony.** The compiler carries no game code, no game data and no Sony SDK code.
  Nothing of the game is included and nothing of the game is ever downloaded.
- **Your own game, version 1.9.0.** You give it your own, legally obtained and already decrypted copy of the game as a
  single `.nup` file, and it builds the game on the console in real time, in **about 21–27 minutes**.
- **From the console or from a computer.** Use it with the controller, or open its page in a web browser on your
  computer or phone: from there you can send the `.nup` file to the console and follow the build.
- **The result is a normal PKG**, and the compiler installs it for you from whichever drive it was built on.

> **Only for people who own Mario Kart World.** Port World exists so that a person who owns Mario Kart World can run
> their own copy on their own PS5, and only there. It does not give you the game and is not a way to get it. What it
> builds is made from your copy and is for you alone: never share it. Read [Legal notice](#legal-notice).

## What is new since 0.78

Port World 1.0 is a complete rework, focused on stability, speed and a 1:1 match with the original game.

- **The compiler now runs on the PS5.** No PC builder, no Docker, nothing to install on a computer. The whole build,
  translating the code, compiling it, the shaders and the PKG, happens on the console.
- **Game version 1.9.0** (0.78 was 1.8.0).
- **Much more stable and faster.** Long sessions no longer close, and the end-of-race save no longer freezes the game.
- **Stutters removed** in races: the stalls from shader and pipeline compilation and from geometry streaming are gone.
- **Image quality improved, with a 1:1 look against the original**: 2560×1440, full-resolution textures, no reduced
  formats. Every texture keeps its original size and format, with no extra compression, and nothing in the game is
  scaled down to gain speed: the performance comes from the port itself, not from lowering the quality.
- **Visual bugs fixed** that came from the original Windows recompilation, among them the **drift marks and dust**, the
  **flickering** of terrain and grass, and the **stripes on distant ground textures**.
- **Always aiming at a real 60 fps**, with an average between 50 and 60 fps in races.

Behind it are **954 test runs on a real PS5 and 422 builds** since mid-November, with detection tools we built to find
each visual bug one by one and compare every change against the original.

### A different, more polished version

Port World 1.0 is a separate line from the current forks and parallel projects. We stopped following them to focus
only on quality, with one rule: **the closest possible match to the original game, 1:1**. That rule stays for
everything that comes next.

Some bugs may still remain. If you find one, please open an issue with your firmware, your setup and what you saw: we
will be grateful for it.

## What you need

- **A PS5 able to run homebrew and fake PKGs**, with a setup like ours or better: **kstuff** for the kernel patches and
  **ShadowMountPlus** with an ELF loader. Developed and tested on an original ("fat") PS5 on system software 11.60.
- **Your own copy of the game, version 1.9.0**, as a single `.nup` file.
- About **75 GB free** on the drive where the PKG is built (the game, the PKG and its work folder).

Stability depends a lot on each console's setup (firmware, kernel patches, loader and other homebrew running at the
same time), sometimes more than on the port itself. If something fails, try first with a clean setup like the one
above.

## How to install

1. Install the **Port World compiler** PKG from the releases and open it.
2. Give it your `.nup`: pick it on the console, or send it from your computer's browser to the address the app shows.
3. Choose the drive where the PKG is made: the internal drive, a second internal drive or a USB drive. The compiler
   creates a `PortWorld` folder there.
4. Press **Build**. In about 21–27 minutes the game's PKG is ready.
5. Press **Install**: the compiler installs the PKG from that same drive. When it is installed, you can **delete the
   PKG** to free space. If a PKG is already made, the compiler finds it and offers only these two steps.
6. Start Port World from the home screen.

### Where to install it

**We recommend installing the game's PKG on the console's main internal drive, because it is the fastest drive.**

- A second internal drive or a USB drive may be slower: we do not know their speed, and loading or streaming during
  races can suffer.
- **We do not recommend mounting the PKG as a virtual disk** (some apps, such as ShadowMount, can do that): it also
  slows the game down.

## Languages

- **The compiler:** 18 languages: English, Spanish (Spain and Latin America), Portuguese (Portugal and Brazil), French,
  German, Italian, Dutch, Polish, Russian, Ukrainian, Turkish, Japanese, Korean, Chinese (Simplified and Traditional)
  and Thai.
- **The game's Port World menus:** 21 languages: the same ones plus Catalan, Basque and Galician.

## What comes next

From now on we will start working with this same port on **other games**, always with the same rule: maximum
quality, a 1:1 match with the original.

## Legal notice

- **What Port World is.** Port World is only a tool that lets a person who owns Mario Kart World run their own copy of
  the game on their own PlayStation 5, and only on that console. It is not a way to obtain the game, and it is not
  meant for anyone who does not own it.
- **What is in this repository and in the release.** The compiler app, its own code, third-party open-source parts
  under their licenses (listed in [`NOTICE`](NOTICE)), and nothing else. There is **no code, data, graphics, sound,
  text, key or file of the game**, and **no code or SDK of Nintendo or Sony**. Nothing published here infringes anyone's
  copyright. The compiler never downloads any part of the game either.
- **Where the game comes from.** Only from the user: their own, legally obtained copy, which they dump themselves from
  hardware and software they own. This project does not provide, link to or help find game files, keys or firmware,
  and does not explain how to obtain them.
- **What it builds stays with you.** The PKG the compiler makes contains the game, translated from your copy. It is for
  your personal use on your console. Sharing it, uploading it or selling it is not allowed and is not supported.
- **No piracy.** Any request, issue or message about getting the game without owning it will be closed. Do not attach
  game files, dumps or built PKGs to issues.
- **No affiliation.** Port World is an independent, non-commercial, free project. It is not affiliated with, endorsed
  by or sponsored by Nintendo, Sony or any game publisher or console maker. All trademarks belong to their owners and
  are named only to describe compatibility.
- **Your responsibility.** Running homebrew on a console may be against its terms of use and may carry risks to the
  console and its data. Use Port World at your own risk and within the law of your country.

If you hold rights to something you believe is published here by mistake, open an issue and it will be looked at and
removed promptly.

## Built with AI

This project is built with a lot of AI help, and that costs a lot. Port World is and will stay free.

## Thanks

Thank you to **Cristhian Duque Rivera** ([@CristhianDuque](https://x.com/CristhianDuque)) for helping with the project.

## References

Projects this work builds on or has studied: mkw-recomp, totk-pc-recomp, LAS Recomp, MacNativeGames, Savage Wind Recomp,
SkyboundTotk, Ryujinx, nxnative, PS5_Vulkan, Longshot, Hookshot, PS5_MihawkGen, Eden, Eglantine, EglantinePS5,
ProsperoEden, AnyPS5, KytyPS5, OpenAGC, OpenProspero AGC, openagc-psbc, ps5-agc-gears, Alembic, ProsperoPkgTool,
LibProsperoPKG and LibOrbisPkg. Thank you to all of them.

## License

The licenses of the third-party parts the compiler carries are listed in [`NOTICE`](NOTICE).

All trademarks belong to their owners. This project is not affiliated with or endorsed by any game publisher or console
maker. See [Legal notice](#legal-notice).
