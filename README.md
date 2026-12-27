![Monarch Project](assets/readme-banner.jpg)

# Monarch

Monarch recompiles Linux x86-64 games into native ARM64 code before they run, so an Android phone executes ARM instructions instead of translating x86 on the fly.

[Описание на русском](README.ru.md) | [Architecture (Russian)](docs/architecture.md)

**Status: early research.** The compiler translates real x86-64 binaries, but no game runs yet and nothing has been measured on a phone. The first target is Euro Truck Simulator 2 on a Snapdragon 888.

What works today, tested under QEMU:

- An unmodified x86-64 `libz.so.1` is recompiled as a whole and produces byte-identical output.
- 1,099 instruction tests match a real x86 processor.
- 99.8% of the functions in SuperTuxKart, OpenTTD and 0 A.D. translate. The games themselves have not been run.

## How it works

1. Find every function in the game's executable from its unwind tables.
2. Lift each function from x86-64 to LLVM IR, keeping track of which memory accesses need x86 ordering and which do not.
3. Let LLVM optimise it and produce one ARM64 library.
4. Load that library on the phone. Code that could not be recompiled falls back to [FEXCore](https://github.com/FEX-Emu/FEX).

You bring your own copy of the game. This repository contains no game files.

## Build and test

You need Ubuntu 24.04 on an x86-64 PC.

```sh
sudo apt install cmake ninja-build g++ llvm-20-dev libzydis-dev g++-aarch64-linux-gnu qemu-user-static
cmake -S . -B build -G Ninja && ninja -C build
ctest --test-dir build -j2 --output-on-failure
```

Print a coverage report for any Linux x86-64 program or library:

```sh
build/monarchc /path/to/program
```

Add `-o DIR` to write ARM64 object files. They are linked with `runtime/runtime.cpp`; `tests/zlib/run.sh` shows every step.

## What is in here

| Path | Contents |
|---|---|
| `compiler/` | `monarchc`: ELF reader, control flow, lifter, LLVM back end |
| `runtime/` | Address lookup, imports, misaligned access repair |
| `tests/` | Comparison with a real x86-64 processor |
| `tools/` | Profile helpers |
| `docs/architecture.md` | The design, its measurements and known weak spots |
| `experiments/` | Small programs behind the first measurements |

## License

[Apache 2.0](LICENSE)
