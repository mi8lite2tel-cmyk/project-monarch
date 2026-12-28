![Monarch Project: a samurai whose helmet has golden butterfly wings](../assets/readme-banner.jpg)

# Project Monarch progress

[Русский](progress.ru.md) | [About the project](../README.md) | [Architecture (Russian)](architecture.md)

**The first game works on a phone.** OpenTTD, an ordinary PC game, runs on a Xiaomi Mi 11 Ultra: touch works, there is sound, and the phone's counter shows 120 FPS.

As of 28 December 2026.

## Now: starting Brick Rigs

The game is built with its real physics and Steam libraries. Next it starts with its data and is compared with the original. This repository contains no game files.

| | Step | Details |
|---|---|---|
| ✅ | OpenTTD works on the Mi 11 Ultra | Touch, sound, 120 FPS on the phone's counter |
| ✅ | Torn pictures fixed | No torn frames on the server any more, not confirmed on the phone yet |
| ✅ | Brick Rigs built with its physics and Steam libraries | The physics libraries load |
| 🔄 | Start Brick Rigs with its game data | |
| ⬜ | Compare speed on the phone with Box64 and the native build | |

## OpenTTD on the Mi 11 Ultra

![OpenTTD on the phone: a factory on a green map and an open window describing it](progress/phone-openttd.webp)

*A frame from the phone's screen recording.*

The 120 FPS come from the counter in Android's developer options. No other program has been measured on the phone yet, so there is nothing to compare the speed with.

The picture itself was compared with the original on the server: the same six actions, seven screenshots, not one differing pixel.

## SuperTuxKart: the first 3D game on ARM

| Original on x86 | Recompiled for ARM |
|---|---|
| ![SuperTuxKart, original: a kart at the start of the track](progress/stk-original.webp) | ![SuperTuxKart, recompiled: the same kart at the start of the track](progress/stk-recompiled.webp) |

88% of the pixels hardly differ, and 99.9% on a still part of the road. The rest changes in every race: rivals, the clock, rain and exhaust. A whole race without graphics reaches the finish. Lap times on the game's clock: 52.7–59.0 s, the original's 52.6–61.1 s.

![Three frames of the SuperTuxKart tutorial: the kart drives straight, left and right](progress/stk-gamepad.webp)

*The tutorial with a gamepad: straight, left, right.*

SuperTuxKart runs only under emulation so far. The graphics driver is emulated there too, so one frame takes several seconds. This says nothing about speed on a phone.

## Proof: identical savegames

The same game ran on a real x86 processor and recompiled for ARM. Had the translation made a single mistake in the game's calculations, the checksums of the savegames would differ. 5 savegames from the busy title map and 16 from a new map were compared, and all of them match.

| Title map | x86 | ARM64 |
|---|---|---|
| `autosave0.sav` | `c5e01988` | `c5e01988` |
| `autosave1.sav` | `4a2ec847` | `4a2ec847` |
| `autosave2.sav` | `b6279e5b` | `b6279e5b` |
| `autosave3.sav` | `ca8dec4f` | `ca8dec4f` |
| `autosave4.sav` | `d90f1071` | `d90f1071` |

*The start of each SHA-256 checksum.*

<details>
<summary>All commands, checksums and the game's output</summary>

```
OpenTTD 13.4 (Ubuntu package openttd 13.4-1build3), 2026-12-27 UTC

The unchanged x86-64 program, 75 of its libraries included, was recompiled to ARM64 by monarchc
and run under qemu-aarch64 on the server. The original ran directly on the server's x86 processor.
Game without window, sound or music; an autosave at the start of every month; savegames stored uncompressed.

== title: the busy map of the title screen, 12000 ticks
$ openttd -v null:ticks=12000 -s null -m null -b 8bpp-simple -g opntitle.dat
SHA-256 of the savegames, original x86:
c5e019888b5faf395dfecb0bfa8fb307f88b6b342d93c6ff9af27bc7c63af7b4  autosave0.sav
4a2ec847aad9a4ba6354235195988ff9e0e10c86d2a844eb8e892d50d147c8dc  autosave1.sav
b6279e5b7efb72e302862017bad9398919b5ed45b296a703817f2bb9c1973666  autosave2.sav
ca8dec4fe0f3a4420c152f94e543ac3e11a769e0d2d6d56b0ed9a560b4e5f7fd  autosave3.sav
d90f10715e6c894b783f866d443b61ca2284bf759b0226cf732c64d9df5b687a  autosave4.sav
SHA-256 of the savegames, recompiled ARM64:
c5e019888b5faf395dfecb0bfa8fb307f88b6b342d93c6ff9af27bc7c63af7b4  autosave0.sav
4a2ec847aad9a4ba6354235195988ff9e0e10c86d2a844eb8e892d50d147c8dc  autosave1.sav
b6279e5b7efb72e302862017bad9398919b5ed45b296a703817f2bb9c1973666  autosave2.sav
ca8dec4fe0f3a4420c152f94e543ac3e11a769e0d2d6d56b0ed9a560b4e5f7fd  autosave3.sav
d90f10715e6c894b783f866d443b61ca2284bf759b0226cf732c64d9df5b687a  autosave4.sav
result: all identical

== seed777: a new map with the random number 777, 40000 ticks
$ openttd -v null:ticks=40000 -s null -m null -b 8bpp-simple -g -G 777
SHA-256 of the savegames, original x86:
d1367c114eb2c74b73014845a4226381de4ed17fabb1195c161e655ee71beb91  autosave0.sav
70bdffa2c2657f4b461d4b4f1ae0e7acb64edf8d1cf55d3961ff789bec9126c8  autosave1.sav
49067492f5eee50ad227b0599621eb1f7851fc99ff005ba169a2c5aef3de8013  autosave10.sav
41ba0c5e1be3fdd151daa49d76e213359dcd5743836eb27f8e2fe69dbb5067de  autosave11.sav
29260c59ea8044e3b75b04447cd2f7d132ff5ad40f5f2bf5949aba81dafad1cc  autosave12.sav
63f04737b57c23a58ae6170f238930ee3ffd2012a9c03402dfe6034148b7de89  autosave13.sav
b4f94c04fee54a5256e1501c08a8deebcf2234ece431def7905f2b5b827cbc91  autosave14.sav
6a82f51314293efe180f4a843eb1183cc9fc6dc4c0f85184ac11f8cf866d7a12  autosave15.sav
dc54cba05a7abac921bc1613fce854069f7b00d67e05560d3031dcd4fcd0dc85  autosave2.sav
8a07c18e252359000822f820bc1586d759acac96ba9f50dd70ec2abc5e952395  autosave3.sav
3664da4ee8d6a5e54e7818d3a4bef82c2f721f2a4d3cce29ae25ef2e9f442c30  autosave4.sav
44e809ff14d30a4eea582e047c05778b5d7de8ee941df27604fbd6e64caac2ee  autosave5.sav
a883fb3d46234e8578048e16e1b61a527dd4000f48f22a307d3585bbb81c0194  autosave6.sav
c37c7741b79af891e33bf8dc10463ecc953c373439c3545b73bc4603794efa9a  autosave7.sav
b76fa0902a6c887f013c487237195edec4502b2ac476758b8d431c8b164611d1  autosave8.sav
ed3bb4ef236e517f579b2073770ffe3c73c886f1deca522e3f01d5df4128053b  autosave9.sav
SHA-256 of the savegames, recompiled ARM64:
d1367c114eb2c74b73014845a4226381de4ed17fabb1195c161e655ee71beb91  autosave0.sav
70bdffa2c2657f4b461d4b4f1ae0e7acb64edf8d1cf55d3961ff789bec9126c8  autosave1.sav
49067492f5eee50ad227b0599621eb1f7851fc99ff005ba169a2c5aef3de8013  autosave10.sav
41ba0c5e1be3fdd151daa49d76e213359dcd5743836eb27f8e2fe69dbb5067de  autosave11.sav
29260c59ea8044e3b75b04447cd2f7d132ff5ad40f5f2bf5949aba81dafad1cc  autosave12.sav
63f04737b57c23a58ae6170f238930ee3ffd2012a9c03402dfe6034148b7de89  autosave13.sav
b4f94c04fee54a5256e1501c08a8deebcf2234ece431def7905f2b5b827cbc91  autosave14.sav
6a82f51314293efe180f4a843eb1183cc9fc6dc4c0f85184ac11f8cf866d7a12  autosave15.sav
dc54cba05a7abac921bc1613fce854069f7b00d67e05560d3031dcd4fcd0dc85  autosave2.sav
8a07c18e252359000822f820bc1586d759acac96ba9f50dd70ec2abc5e952395  autosave3.sav
3664da4ee8d6a5e54e7818d3a4bef82c2f721f2a4d3cce29ae25ef2e9f442c30  autosave4.sav
44e809ff14d30a4eea582e047c05778b5d7de8ee941df27604fbd6e64caac2ee  autosave5.sav
a883fb3d46234e8578048e16e1b61a527dd4000f48f22a307d3585bbb81c0194  autosave6.sav
c37c7741b79af891e33bf8dc10463ecc953c373439c3545b73bc4603794efa9a  autosave7.sav
b76fa0902a6c887f013c487237195edec4502b2ac476758b8d431c8b164611d1  autosave8.sav
ed3bb4ef236e517f579b2073770ffe3c73c886f1deca522e3f01d5df4128053b  autosave9.sav
result: all identical

== output of the recompiled game, title
dbg: [script] The savegame has an AI by the name 'SuperSimpleAI', version 19 which is no longer available.
dbg: [script] A random other AI will be loaded in its place.
dbg: [script] The savegame has an AI by the name 'SuperSimpleAI', version 19 which is no longer available.
dbg: [script] A random other AI will be loaded in its place.
dbg: [script] The savegame has an GameScript by the name 'Intro Game Tools', version 1 which is no longer available.
dbg: [script] This game will continue to run without GameScript.
```

</details>

## Fewer instructions than Box64, more than the native build

**These are processor instructions, not time.** Counted under QEMU with OpenTTD, in billions, lower is better. No such comparison has been made on a phone yet, and the difference there may not be the same.

| Work | Native ARM build | Monarch | Box64 |
|---|---:|---:|---:|
| Start and 100 ticks of the title map | 1.60 | **2.43** | 7.31 |
| The next 500 ticks of the same map | 1.99 | **3.14** | 4.12 |
| New map, 2000 ticks | 1.35 | **1.97** | 6.08 |

- Box64 translates code while the game runs, so it loses the most at the start.
- It ran with its default settings and does not keep x86 memory ordering, while Monarch does. On the other hand, Box64 uses the native C library and Monarch a recompiled one.
- Monarch was tuned beforehand on the title map and had not seen the new map. Without that tuning the start takes 5.55 billion instructions.

## Five stages to the goal

| | Stage | State | What it covers |
|---|---|---|---|
| 1 | Compiler | Almost ready | Translates x86 code to ARM64. Left to do: remove needless memory accesses and compare speed with FEX on a phone. |
| 2 | OpenTTD | In progress | Works on the phone with touch and sound. Left to do: compare speed with the competition. Goal: an hour of play without a crash. |
| 3 | Brick Rigs | Started | The first Steam game. Needs Vulkan graphics, controls, sound and Steam sign-in. Goal: 20 minutes without a crash. |
| 4 | Speed and the app | Later | Speed-ups, heat, the interface, and a comparison with the best competitor in the same scene. |
| 5 | Euro Truck Simulator 2 | Later | Checking the game's file and the first drive. |

## How much of each game is translated

| Game | Functions translated |
|---|---:|
| Brick Rigs | **99.8%** |
| OpenTTD | 100% |
| SuperTuxKart | 100% |

On its first start, without game data, graphics or Steam, Brick Rigs ran 14,577 functions in 15 threads and crashed where the original crashes without that data, with the same messages. It has not reached the menu yet.

## Size of OpenTTD's translated code

How many times larger it is than the original x86 code, which takes 6.4 MB. Lower is better. This is size, not speed.

| Version | Size |
|---|---:|
| First | 3.1× |
| After slimmer calls | 2.2× |
| With C++ exceptions | 3.5× |
| After shrinking | 2.2× |
| **Now, with direct calls** | **2.6×** |

Direct calls raised the size from 14.0 to 16.6 MB, but the game executes fewer instructions.

## Checked against a real x86 processor

- **1,795** instruction tests match, with 2,000 random inputs each.
- **2 of 2** ready-made libraries, zlib and SQLite, give byte-identical results after recompilation.
- **7,550** deliberately damaged files caused no crash after one bug they revealed was fixed.
- **0** memory leaks and data races were found in the compiler.

These checks ran on a PC under an ARM emulator (QEMU), not on a phone.

## What we do not know yet

- **Speed of heavy games on a phone.** OpenTTD shows 120 FPS, but it is a light game. No 3D game has run on the Mi 11 Ultra yet.
- **The gain over the competition.** There is no comparison with FEX yet, and with Box64 only instructions were counted. Our bar: at least 1.3 times faster than FEX.
- **Whether the graphics chip can handle Brick Rigs.** By our estimate the Adreno 660 is weaker than the game's minimum card, the GTX 960. Low settings will probably be needed.
- **Steam's ownership check on Android.** The Brick Rigs stage will show whether it passes.

## What happened

### 28 December 2026

- Libraries aligned to 2 MB now load. The physics and Steam libraries of Brick Rigs are built that way. [Commit 2de8176](https://github.com/zaverty-arch/project-monarch/commit/2de8176)
- Frames reach the screen through shared memory: 0.2 ms instead of 0.9 ms on a PC. Not checked on a phone yet. [Commit 607d574](https://github.com/zaverty-arch/project-monarch/commit/607d574)
- OpenTTD works on the Mi 11 Ultra: touch and sound work, the phone's counter shows 120 FPS.
- Torn pictures fixed: unfinished frames used to reach the screen, now only finished ones do. [Commit a506772](https://github.com/zaverty-arch/project-monarch/commit/a506772)
- Fixed the bug that made OpenTTD ignore touches on the phone. It was reproduced on the server: the old version logged 122 thousand faults, the new one none. [Commit b4b5390](https://github.com/zaverty-arch/project-monarch/commit/b4b5390)
- OpenTTD started on a real phone for the first time. Controls did not work yet.
- Only 16 OpenTTD functions are now translated the slow way instead of 462, and 2 in SuperTuxKart instead of 255. The number of instructions barely changed. 19 of 19 savegames match the original. [Commit c653b6b](https://github.com/zaverty-arch/project-monarch/commit/c653b6b)
- Games can be played with a gamepad, and a finger turns the camera. The camera has only been tried in a test program so far. [Commit dc09b1b](https://github.com/zaverty-arch/project-monarch/commit/dc09b1b)
- Fixed a compiler bug that closed SuperTuxKart in its main menu. Tests pass, 12 of 12. [Commit e583be8](https://github.com/zaverty-arch/project-monarch/commit/e583be8)
- A Vulkan game survives being sent to the background: a SuperTuxKart race lost its window for 15 seconds and went on when it came back. Checked under emulation. [Commit 68618a6](https://github.com/zaverty-arch/project-monarch/commit/68618a6)
- A check against the rules of Android's loader found 4 libraries that would not have opened on a phone. Fixed. A new map no longer needs any slow repairs of memory accesses. [Commit f93da52](https://github.com/zaverty-arch/project-monarch/commit/f93da52)
- Built an Android app with OpenTTD inside, with its own window, touch and sound. Wayland was the first choice, but it did not suit games that draw with the processor, so X11 took its place. [Commit 28b9a29](https://github.com/zaverty-arch/project-monarch/commit/28b9a29)
- The runtime that recompiled games live in builds for Android. Three test programs and 8 OpenTTD savegames match the original. [Commit f32d619](https://github.com/zaverty-arch/project-monarch/commit/f32d619)
- SuperTuxKart, the first 3D game, is recompiled whole and races in a window. Four compiler bugs were found and fixed on the way, each with a test. [Commit bbc8301](https://github.com/zaverty-arch/project-monarch/commit/bbc8301)
- The Vulkan bridge is ready: recompiled programs draw 3D through the native ARM driver. A test picture matches in every pixel, and the ready-made program vkcube showed its turning cube. [Commit 168e900](https://github.com/zaverty-arch/project-monarch/commit/168e900)
- The Brick Rigs file is recompiled and started under emulation for the first time. Without the game data it got as far as the original. One difference: our call list after a crash is still empty. The compiler learned to foresee some misaligned memory accesses: together with a recording from a trial run, this cut their repairs in Brick Rigs from 123,995 to 609. [Commit 26efcb2](https://github.com/zaverty-arch/project-monarch/commit/26efcb2)
- OpenTTD opened in a window and answers to the mouse and keyboard, 7 screenshots match the original in every pixel. A trial build with relaxed memory ordering on the stack gained only 2%, so it waits for measurements on a phone. [Commit 84727c3](https://github.com/zaverty-arch/project-monarch/commit/84727c3)
- The game and its libraries call each other directly: 10% fewer instructions in the game itself, 21 of 21 savegames match. The code grew from 14.0 to 16.6 MB. Passing fewer registers to unknown functions was dropped: it gained less than 1%. [Commit 179be38](https://github.com/zaverty-arch/project-monarch/commit/179be38)
- Loading a map in OpenTTD takes 3.4 times fewer ARM instructions. 13 of 13 savegames match the original. First comparison with the native build and Box64. [Commit e1d385a](https://github.com/zaverty-arch/project-monarch/commit/e1d385a)
- OpenTTD's ARM code shrank from 22 to 14 MB, all 21 savegames match again. [Commit 83c0d5b](https://github.com/zaverty-arch/project-monarch/commit/83c0d5b)
- Running whole programs is on GitHub, with tests. Another 9 OpenTTD savegames match the original. The downside: C++ exceptions made the game's code grow from 14.0 to 22.0 MB. [Commit f252602](https://github.com/zaverty-arch/project-monarch/commit/f252602)
- The first game runs whole: OpenTTD 13.4 without a window. 21 of 21 savegames match the original to the byte.
- Whole programs work for the first time: recompiled to ARM64 together with the system libraries, they give the same output as on a real x86 processor. Text, C++ exceptions, threads, signals and files were checked. A hang when a thread ended very fast and a bug in memory copying were fixed on the way.
- System calls, threads and signals are written.
- Functions pass each other only the data they need, and the ARM code became about a third smaller. Instructions that Brick Rigs lacked were added. [Commit 67d37e5](https://github.com/zaverty-arch/project-monarch/commit/67d37e5)
- Brick Rigs file analysed: Unreal Engine 4.27 and Vulkan graphics inside.

### 27 December 2026

- First version of the compiler, checked against a real x86 processor. [Commit b05789a](https://github.com/zaverty-arch/project-monarch/commit/b05789a)
- The architecture and the first experiments are on GitHub. [Commit d20cfa2](https://github.com/zaverty-arch/project-monarch/commit/d20cfa2)

---

The screenshots show [OpenTTD](https://www.openttd.org/) and [SuperTuxKart](https://supertuxkart.net/). Their artwork belongs to its authors and is distributed under those projects' licences.
