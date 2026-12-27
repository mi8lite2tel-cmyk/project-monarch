![Monarch Project](assets/readme-banner.jpg)

# Monarch

Monarch recompiles Linux x86-64 games into native ARM64 code before they run, so an Android phone executes ARM instructions instead of translating x86 on the fly.

[Описание на русском](README.ru.md) | [Architecture (Russian)](docs/architecture.md)

**Status: early research.** No game runs yet. The first target is Euro Truck Simulator 2 on a Snapdragon 888 phone.

## How it works

1. Find every function in the game's executable from its unwind tables.
2. Lift each function from x86-64 to LLVM IR, keeping track of which memory accesses need x86 ordering and which do not.
3. Let LLVM optimise it and produce one ARM64 library.
4. Load that library on the phone. Code that could not be recompiled falls back to [FEXCore](https://github.com/FEX-Emu/FEX).

You bring your own copy of the game. This repository contains no game files.

## What is in here

| Path | Contents |
|---|---|
| `docs/architecture.md` | The design: registers, memory ordering, flags, runtime, risks |
| `experiments/` | Small programs behind the measurements quoted in the design |
| `assets/` | Cover images |

## License

[Apache 2.0](LICENSE)
