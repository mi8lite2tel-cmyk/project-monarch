#!/usr/bin/env python3
"""Writes the two halves of the Vulkan bridge from the official description of Vulkan.

Usage: generate.py <vk.xml> <output dir>

commands.guest.inc: every function as x86-64 code. It puts the arguments into an
array and hands it to the runtime with the number of the function.
commands.numbers.inc: the numbers of the functions for the ARM64 side.
commands.host.inc: takes the arguments out again and calls the ARM64 driver.
All files must come from the same run: they agree on the numbers of the functions.
"""
import os
import sys
import xml.etree.ElementTree as ElementTree
import zlib


CHANGED = {"VkInstanceCreateInfo", "VkDeviceCreateInfo", "VkImageCreateInfo", "VkPhysicalDeviceImageFormatInfo2"}  # copied by the bridge with all that hangs on them
BY_HAND = ("vkGetInstanceProcAddr", "vkGetDeviceProcAddr")  # written out in guest.c


def usable(element, attribute):
    return "vulkan" in element.get(attribute, "vulkan").split(",") and not element.get("platform")


def read(path):
    """[(name, return type, [(declaration, type, name)])] for all functions of vulkan_core.h, and the
    structures that may hang on those in CHANGED: [(name, structure type)], and the names in
    VkPhysicalDeviceFeatures."""
    root = ElementTree.parse(path).getroot()
    everything = {}
    for c in root.findall("commands/command"):
        if c.get("alias"):
            everything[c.get("name")] = c.get("alias")
            continue
        if not usable(c, "api"):
            continue
        proto = c.find("proto")
        arguments = [(" ".join("".join(p.itertext()).split()), p.find("type").text, p.find("name").text) for p in c.findall("param") if usable(p, "api")]
        everything[proto.find("name").text] = (proto.find("type").text, arguments)
    groups = [f for f in root.findall("feature") if usable(f, "api")]
    groups += [e for e in root.findall("extensions/extension") if usable(e, "supported")]
    names = sorted({c.get("name") for g in groups for r in g.findall("require") if usable(r, "api") for c in r.findall("command")})
    commands = []
    for name in names:
        c = everything[name]
        commands.append((name, *(everything[c] if isinstance(c, str) else c)))
    known = {t.get("name") for g in groups for r in g.findall("require") if usable(r, "api") for t in r.findall("type")}
    chained = []
    for t in root.findall("types/type"):
        if t.get("name") in known and not t.get("alias") and CHANGED & set(t.get("structextends", "").split(",")):
            kind = next(m.get("values") for m in t.findall("member") if m.get("values"))
            chained.append((t.get("name"), kind))
    features = next(t for t in root.findall("types/type") if t.get("name") == "VkPhysicalDeviceFeatures")
    return commands, chained, [m.find("name").text for m in features.findall("member")]


def main():
    commands, chained, features = read(sys.argv[1])
    check = zlib.crc32("\n".join(f"{n} {r} {[d for d, _, _ in a]}" for n, r, a in commands).encode())
    note = "// Written by bridge/vulkan/generate.py.\n"

    guest = [note, f"enum {{ COMMANDS = {len(commands)} }};\n#define CHECK_NUMBER {check}u\n"]
    for i, (name, result, arguments) in enumerate(commands):
        if name in BY_HAND:
            guest.append(f"enum {{ NUMBER_{name} = {i} }};\n")
            continue
        values = ", ".join(f"bits({a})" if t == "float" and "*" not in d and "[" not in d else f"(uint64_t)({a})" for d, t, a in arguments)
        send = f"native({i}, (uint64_t[]){{{values}}})"
        guest.append(f"EXPORT {result} VKAPI_CALL {name}({', '.join(d for d, _, _ in arguments)}) {{ {send if result == 'void' else f'return ({result}){send}'}; }}\n")
    guest.append("static const Function functions[COMMANDS] = {\n" + "".join(f"  (Function){n},\n" for n, _, _ in commands) + "};\n")

    numbers = [note, f"enum : uint32_t {{ kCommands = {len(commands)}, kCheckNumber = {check}u }};\n"]
    numbers.append("enum : uint32_t {\n" + "".join(f"  k_{n} = {i},\n" for i, (n, _, _) in enumerate(commands)) + "};\n")
    numbers.append("inline size_t chainedSize(VkStructureType type) {\n  switch (type) {\n" + "".join(f"    case {k}: return sizeof({n});\n" for n, k in chained) + "    default: return 0;\n  }\n}\n")
    host = [note]
    host.append("const char* const kNames[kCommands] = {\n" + "".join(f'  "{n}",\n' for n, _, _ in commands) + "};\n")
    host.append("const char* const kFeatures[] = {" + ", ".join(f'"{f}"' for f in features) + "};\n")
    host.append("uint64_t callDriver(uint32_t function, PFN_vkVoidFunction f, const uint64_t* a) {\n  switch (function) {\n")
    host.append("".join(f"    case k_{n}: return call(reinterpret_cast<PFN_{n}>(f), a);\n" for n, _, _ in commands) + "    default: return 0;\n  }\n}\n")

    os.makedirs(sys.argv[2], exist_ok=True)
    for name, text in (("commands.guest.inc", guest), ("commands.numbers.inc", numbers), ("commands.host.inc", host)):
        with open(os.path.join(sys.argv[2], name), "w") as f:
            f.writelines(text)


if __name__ == "__main__":
    main()
