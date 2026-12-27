![Monarch Project](assets/readme-banner.jpg)

# Monarch

Monarch recompiles Linux x86-64 games into native ARM64 code before they run, so an Android phone executes ARM instructions instead of translating x86 on the fly.

[Описание на русском](README.ru.md) | [Architecture (Russian)](docs/architecture.md)

**Status: early research.** The compiler translates real x86-64 binaries, but no game runs yet and nothing has been measured on a phone. The test bench is OpenTTD, the first Steam game is Brick Rigs (Unreal Engine 4), and the reference phone has a Snapdragon 888.

What works today, tested under QEMU:

- Unmodified x86-64 builds of zlib and SQLite are recompiled as a whole and produce byte-identical output.
- 1,716 instruction tests match a real x86 processor: SSE up to 4.1, and x87 down to the last bit.
- 100% of the functions in SuperTuxKart, 99.97% in OpenTTD and 99.8% in Brick Rigs translate. The games themselves have not been run.

## How it works

1. Find every function in the game's executable from its unwind tables.
2. Lift each function from x86-64 to LLVM IR, keeping track of which memory accesses need x86 ordering and which do not.
3. Analyse the whole program to find out which registers each function really takes, returns and preserves. Every function gets its own calling convention instead of passing a full x86 register file through memory. This cut the ARM64 code by about a third.
4. Let LLVM optimise it and produce one ARM64 library.
5. Load that library on the phone. Code that could not be recompiled falls back to [FEXCore](https://github.com/FEX-Emu/FEX).

You bring your own copy of the game. This repository contains no game files.

## Build and test

You need Ubuntu 24.04 on an x86-64 PC.

```sh
sudo apt install cmake ninja-build g++ llvm-20-dev libzydis-dev g++-aarch64-linux-gnu qemu-user-static
cmake -S . -B build -G Ninja && ninja -C build
ctest --test-dir build -j2 --output-on-failure
```

Add `-DMONARCH_SANITIZE=ON` to the first `cmake` line to stop on memory errors and leaks.

Print a coverage report for any Linux x86-64 program or library:

```sh
build/monarchc /path/to/program
```

Add `-o DIR` to write ARM64 object files. They are linked with `runtime/*.cpp`; `tests/common/check-library.sh` shows every step.

## What is in here

| Path | Contents |
|---|---|
| `compiler/` | `monarchc`: ELF reader, control flow, register contracts, lifter, LLVM back end |
| `runtime/` | Address lookup, imports, x87, misaligned access repair |
| `tests/` | Comparison with a real x86-64 processor |
| `tools/` | Profile helpers |
| `upscaler/` | Temporal upscaler for Vulkan with latency correction, tested on Adreno 660 but not in a game ([design and measurements, Russian](docs/upscaler.md)) |
| `docs/architecture.md` | The design, its measurements and known weak spots |
| `experiments/` | Small programs behind the first measurements |

## License

[Apache 2.0](LICENSE)
