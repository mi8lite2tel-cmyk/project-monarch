![Monarch Project](assets/readme-banner.jpg)

# Monarch

Monarch recompiles Linux x86-64 games into native ARM64 code before they run, so an Android phone executes ARM instructions instead of translating x86 on the fly.

[Описание на русском](README.ru.md) | [Progress](docs/progress.md) | [Architecture (Russian)](docs/architecture.md)

**Status: early research.** OpenTTD runs on a phone, a Xiaomi Mi 11 Ultra, with touch and sound. The 3D game SuperTuxKart runs whole too, but only under QEMU so far. [Progress with pictures](docs/progress.md). The first Steam game is Brick Rigs (Unreal Engine 4), and the reference phone has a Snapdragon 888.

What works today, tested under QEMU:

- OpenTTD 13.4 and all 75 libraries it loads, C library included, are recompiled from unmodified x86-64 files. After months of game time every savegame is byte-identical to the original's.
- The recompiled OpenTTD opens its window on a virtual Linux screen through its own SDL2 and X11 libraries, recompiled too. It reacts to the mouse and the keyboard, and seven screenshots taken between clicks match the original's in every pixel.
- No X server is needed: `monarch-run` has a small one inside. On it OpenTTD gives the same seven screenshots, and SuperTuxKart races with Vulkan. Sound goes through a small ALSA library of our own; a test tone arrives bit by bit.
- The Android app unpacks the game, shows it on the whole screen and turns fingers into a mouse. While a game from Steam turns its camera with the mouse, there are a stick and buttons on the glass; [`android/controls.txt`](android/controls.txt) says which for each game. On Linux, with a stand-in for the phone, you can start a new game in OpenTTD by tapping.
- A Vulkan game survives losing its window, which is what Android does to an app the player leaves. It stands still without one and goes on in the next. Tried with `vkcube` and in the middle of a SuperTuxKart race.
- The game finds an ordinary Xbox 360 gamepad, although Android hides device files from apps, and in a 3D game a finger turns the camera. Tried with a small SDL program, inside the app too. In SuperTuxKart the gamepad works in the menu and drives the kart.
- A Vulkan bridge hands the calls of a recompiled program to the native ARM64 driver. A test picture matches the one of a native ARM64 program in every pixel, and the ready-made x86-64 program `vkcube` runs in a window.
- SuperTuxKart 1.4, a 3D racing game, runs a race in a window through that bridge and answers to the keyboard. In the closest pair of screenshots 88% of the pixels match the original's to within 2 of 255; the rest is what the game picks at random or animates: rivals, rain, exhaust, sky. A whole race without graphics finishes too.
- OpenTTD executes 1.5 to 1.6 times as many ARM64 instructions as the native ARM64 build of the same version. Box64 0.4.3 executes 2.1 to 4.6 times as many. Time on a phone has not been measured. [Details](docs/architecture.md)
- C++ exceptions, threads, signals, `setjmp` and child processes behave as on a real x86 processor in the test programs.
- Unmodified x86-64 builds of zlib and SQLite are recompiled as a whole and produce byte-identical output.
- 1,795 instruction tests match a real x86 processor: SSE up to 4.1, and x87 arithmetic down to the last bit.
- 100% of the functions in SuperTuxKart and OpenTTD and 99.8% in Brick Rigs translate.
- The recompiled Brick Rigs file (104 MB, Unreal Engine 4.27) starts under QEMU. Without the game data and with stand-ins for Steam and APEX it runs 14,577 functions, stops at the missing data, and prints the same messages as the original. It has not drawn anything yet.

## How it works

1. Find every function in the game's executable from its unwind tables.
2. Lift each function from x86-64 to LLVM IR, keeping track of which memory accesses need x86 ordering and which do not.
3. Analyse the whole program to find out which registers each function really takes, returns and preserves. Every function gets its own calling convention instead of passing a full x86 register file through memory. This cut the ARM64 code by about a third.
4. Let LLVM optimise it and produce one ARM64 library per x86 file. The system loader and the C library of the game are recompiled the same way; only Linux system calls are native.
5. Load those libraries on the phone. Code that could not be recompiled will fall back to [FEXCore](https://github.com/FEX-Emu/FEX).

You bring your own copy of the game. This repository contains no game files.

## Build and test

You need Ubuntu 24.04 on an x86-64 PC.

```sh
sudo apt install cmake ninja-build g++ clang-20 llvm-20-dev libzydis-dev g++-aarch64-linux-gnu qemu-user-static
cmake -S . -B build -G Ninja && ninja -C build
ctest --test-dir build -j2 --output-on-failure
```

Add `-DMONARCH_SANITIZE=ON` to the first `cmake` line to stop on memory errors and leaks.

Print a coverage report for any Linux x86-64 program or library:

```sh
build/monarchc /path/to/program
```

Run a whole program on an ARM64 system or under QEMU:

```sh
tests/common/build-runner.sh monarch-run
tools/recompile.py build/monarchc modules /usr/games/openttd
QEMU_LD_PREFIX=/usr/aarch64-linux-gnu qemu-aarch64-static ./monarch-run modules /usr/games/openttd -v null:ticks=1000 -s null -m null -g
```

On a system without x86-64 libraries, put them in a folder with the same paths below it and set `MONARCH_ROOT` to that folder.

Code that uses misaligned addresses is slow until the compiler knows about it. Many places follow from the code, the rest have to be recorded in one run. Then build those files again. The emulated processor has to be one that faults on such addresses, like the reference phone's:

```sh
MONARCH_KEEP_DEBUG=1 tools/recompile.py build/monarchc modules /usr/games/openttd
MONARCH_PROFILE=$PWD/profile QEMU_LD_PREFIX=/usr/aarch64-linux-gnu qemu-aarch64-static -cpu cortex-a76 ./monarch-run modules /usr/games/openttd -v null:ticks=1000 -s null -m null -g
tools/recompile.py --learn modules profile
tools/recompile.py build/monarchc modules /usr/games/openttd
```

With the packages `openttd` and `openttd-opengfx` installed, `ctest` also plays OpenTTD and compares the savegames; with `xvfb` and `imagemagick` it compares the pictures as well. The first run takes about ten minutes. With `supertuxkart` installed it also drives a race without graphics.

With the package `liblld-20-dev`, `monarchc` can also do all of this itself: it finds the libraries, links the results and, if it was stopped, goes on where it was. This is how a game gets translated on the phone.

```sh
build/monarchc --install modules --builtins "$(aarch64-linux-gnu-gcc -print-libgcc-file-name)" --target aarch64-linux-gnu /usr/games/openttd
```

Most functions of a game hardly ever run. With [TPDE](https://github.com/tpde2/tpde), a very fast code generator, `monarchc --draft` translates four to six times as fast; `--hot` names the functions that still get the good code of LLVM (needs CMake 3.25):

```sh
tools/tpde.sh tpde
cmake -S . -B build -G Ninja -DTPDE="$PWD/tpde" && ninja -C build
MONARCH_OPTIONS=--draft tools/recompile.py build/monarchc modules /usr/games/openttd
```

The functions of a draft count what they do, and the runtime writes that into `modules` when the program ends. Call `monarchc --install ... --draft` again after that, and it translates only the busy functions a second time, now with LLVM. This takes seconds, and no list is needed.

Without an X server, `MONARCH_SCREEN=1280x720:<folder>` makes `monarch-run` one: the picture is the file `screen` in that folder, and `tests/common/screen.py` saves it, clicks and types. `tests/common/x-server.cpp` is the same server alone, for programs that do not run in `monarch-run`.

With `MONARCH_CACHE=<folder>`, `recompile.py` keeps finished libraries there and reuses them for other programs. The tests share `build/cache` this way. The folder grows with every change of the compiler and can be deleted at any time.

Programs that play sound or draw with Vulkan need the bridges. `build-runner.sh` includes it when `libvulkan-dev` is installed; the program gets its own `libvulkan.so.1` and `libasound.so.2`:

```sh
bridge/build-guest.sh modules
tools/recompile.py build/monarchc modules /usr/bin/vkcube "$PWD"/modules/bridge/*
```

SuperTuxKart uses Vulkan with `--render-driver=vulkan` and needs an ARM64 system with a Vulkan driver in `QEMU_LD_PREFIX`. Without a graphics card a frame takes seconds under QEMU.

The runner also builds with the Android NDK, from the same code. Without a phone the test programs can only run in one static program under QEMU:

```sh
VULKAN_XML=/none MONARCH_LINKER=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang++ tests/common/build-runner.sh monarch-run
ANDROID_NDK=/path/to/ndk tests/android/run.sh build/monarchc android-test
```

To put OpenTTD into an Android app (Android 11 or newer), install `openttd`, `openttd-opengfx`, `openttd-opensfx`, `aapt`, `apksigner`, `zipalign`, `android-framework-res`, `dalvik-exchange`, `libandroid-23-java` and a JDK:

```sh
ANDROID_NDK=/path/to/ndk KEYSTORE=debug.keystore android/openttd.sh build/monarchc app openttd.apk
ANDROID_NDK=/path/to/ndk tests/app/run.sh openttd.apk app-test   # tries it on Linux
```

The phone can also translate the game itself. For that `monarchc` is built as a library for Android, together with LLVM, which takes about an hour once, and TPDE (see above). The app then contains x86-64 files and translates them when it starts for the first time. With `MONARCHC` the system libraries come translated, so that only the game itself is left:

```sh
android/translator.sh /path/to/llvm-20.1.2 /path/to/zydis-4.0.0 tpde translator libmonarchc.so   # needs ANDROID_NDK
tests/android/install.sh build/monarchc translator check /usr/bin/true   # makes the same files as the PC
MONARCHC=build/monarchc android/openttd.sh libmonarchc.so app openttd.apk
```

What the game prints ends up in `Android/data/org.projectmonarch.game/files/log.txt`. With `MONARCH_LOG_URL=https://...` the app sends the log of a game that broke off or had errors to a [log server](logserver), after the player has agreed once, and without Steam IDs and mail addresses. The key Log of the app's keyboard shows the errors of the last game, sends its log by hand, shares it as a file, or turns the sending off.

Steam's own client for ARM64 is an ordinary Linux program. `monarch-host` runs such programs inside an app: it loads them itself, moves their file names into the folder of the app and replaces what Android forbids. The test starts a real ARM64 kernel in QEMU with the limits of an Android app. It needs `qemu-system-arm`, `cpio`, a kernel image and a static `busybox` for ARM64, both from Ubuntu's packages:

```sh
CXX=$ANDROID_NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android30-clang++ host/build.sh monarch-host
TEST_KERNEL=/path/to/vmlinuz TEST_BUSYBOX=/path/to/busybox tests/host/run.sh host-test
```

The app can also be the Steam client. Its files may not be passed on, so the app loads them from Valve's server when it starts for the first time (580 MB; it needs 2.7 GB of free space). On a Xiaomi Mi 11 Ultra it installs, starts and signs in. Steam starts Brick Rigs with Monarch as its compatibility tool. The game opens in a window and a process of its own. Before the first start the app translates it. Libraries that a game lacks are loaded from Ubuntu 20.04. On the phone the game gets past Steam's check and shows the interface of a level; the 3D scene is still black:

```sh
MONARCHC=build/monarchc ANDROID_NDK=/path/to/ndk KEYSTORE=debug.keystore android/steam.sh libmonarchc.so steam-app monarch-steam.apk
```

With `GPU_DRIVER=libmonarch-gpu.so` the app brings its own video driver for phones with an Adreno 6xx or 7xx, and tries other ways to draw, at last with the one of the phone, if the game breaks off. It is Turnip, built from the source of [Mesa](https://mesa3d.org) 26.0.3:

```sh
ANDROID_NDK=/path/to/ndk android/gpu/build.sh mesa-26.0.3 work libmonarch-gpu.so
```

With `UPDATES=https://.../` the app looks there for a newer version of itself each time it starts, and goes back if that one does not work. `publish.sh` makes the signed files for that server from an APK with the same key:

```sh
KEYSTORE=debug.keystore android/publish.sh monarch-steam.apk server
ANDROID_NDK=/path/to/ndk tests/start/run.sh start-test   # tries it on Linux
```

## What is in here

| Path | Contents |
|---|---|
| `compiler/` | `monarchc`: ELF reader, control flow, register contracts, lifter, LLVM back end, drafts with TPDE, installer |
| `runtime/` | Program loading, system calls, threads, signals, exceptions, x87, address lookup |
| `runner/` | `monarch-run`, which starts a recompiled program |
| `host/` | `monarch-host`: runs ordinary ARM64 programs for Linux inside an Android app without root |
| `bridge/` | Native libraries for recompiled programs: Vulkan, generated from `vk.xml`, sound, the list of devices, and an X server for windows and input |
| `steam/` | Loads, checks and unpacks Valve's Steam client, and offers Monarch to it as a compatibility tool |
| `update/` | Newer versions of the app without another APK: signature, list of files, choice of one that works |
| `android/` | The app: files, screen, fingers, keyboard, Steam client and its games, APK |
| `tests/` | Comparison with a real x86-64 processor |
| `tools/` | `recompile.py` for a program with all its libraries, `tpde.sh` to get TPDE, `count` to count executed ARM64 instructions |
| `docs/architecture.md` | The design, its measurements and known weak spots |
| `experiments/` | Small programs behind the first measurements |

## License

[Apache 2.0](LICENSE)
