#!/usr/bin/env python3
"""Writes the linker stubs the Mac's Setup links the game with, in place of Apple's SDK on the player's Mac.

A stub (.tbd) names a system library, its versions and the symbols the game takes from it, nothing else. This finds
them by linking a probe of the Mac kit's libraries, everything in them, against the SDK and reading what it imports,
then links the probe again against the stubs alone, which must import the same. libSystem (the C library) is left to
Zig, which has its own stub.

    macos_stubs.py KIT ZIG SDK     writes KIT/lib/macos/sdk/
"""
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

LC_SYMTAB = 0x2
LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB = 0xC, 0x80000018, 0x8000001F
MH_MAGIC_64 = 0xFEEDFACF
UNRESOLVED_ORDINALS = (0, 0xFE)  # the game's own symbols, which the probe leaves out


def version(v):
    return f"{v >> 16}.{(v >> 8) & 0xFF}.{v & 0xFF}"


def imports(binary):
    """{install name: (current version, compatibility version, symbols)} of a 64-bit Mach-O."""
    data = Path(binary).read_bytes()
    magic, _, _, _, ncmds, _, _, _ = struct.unpack_from("<8I", data, 0)
    if magic != MH_MAGIC_64:
        sys.exit(f"{binary}: not a 64-bit Mach-O")
    libs, symtab, at = [], None, 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from("<2I", data, at)
        if cmd in (LC_LOAD_DYLIB, LC_LOAD_WEAK_DYLIB, LC_REEXPORT_DYLIB):
            name_at, _, current, compat = struct.unpack_from("<4I", data, at + 8)
            name = data[at + name_at:at + size].split(b"\0")[0].decode()
            libs.append((name, version(current), version(compat)))
        elif cmd == LC_SYMTAB:
            symtab = struct.unpack_from("<4I", data, at + 8)
        at += size
    symoff, nsyms, stroff, _ = symtab
    out = {name: (current, compat, set()) for name, current, compat in libs}
    for i in range(nsyms):
        strx, kind, _, desc, value = struct.unpack_from("<IBBHQ", data, symoff + 16 * i)
        # an external symbol with no definition here (not a debugger's entry, not a common)
        if kind & 0xE0 or kind & 0x0E or not kind & 1 or value:
            continue
        ordinal = desc >> 8
        if ordinal in UNRESOLVED_ORDINALS:
            continue
        if ordinal > len(libs):
            sys.exit(f"{binary}: a symbol with library ordinal {ordinal}")
        start = stroff + strx
        out[libs[ordinal - 1][0]][2].add(data[start:data.index(b"\0", start)].decode())
    return out


def stub_path(root, install):
    leaf = install.rsplit("/", 1)[1]
    if "/System/Library/Frameworks/" in install:
        return root / "System/Library/Frameworks" / f"{leaf}.framework" / f"{leaf}.tbd"
    return root / "usr/lib" / f"{leaf.split('.')[0]}.tbd"


def write_stub(path, install, current, compat, symbols):
    text = ("--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-macos ]\n"
            f"install-name: '{install}'\ncurrent-version: {current}\ncompatibility-version: {compat}\n")
    if symbols:
        names = ",\n               ".join(f"'{s}'" for s in sorted(symbols))
        text += f"exports:\n  - targets: [ arm64-macos ]\n    symbols: [ {names} ]\n"
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text + "...\n", newline="\n")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    kit, zig, sdk = (Path(a).resolve() for a in sys.argv[1:])
    toml = tomllib.loads((kit / "macos.toml").read_text())
    stubs = kit / "lib/macos/sdk"
    shutil.rmtree(stubs, ignore_errors=True)

    def link(host, search, out):
        libs = []
        for lib in toml["libs"]:
            if lib == toml["host"]:
                lib = host  # its -force_load is in the list already
            elif lib.endswith(".a"):
                libs += ["-Xlinker", "-force_load", "-Xlinker"]
            libs.append(lib)
        subprocess.run([zig, *toml["driver"], *search, *toml["ldflags"], *libs, "-Wl,-undefined,dynamic_lookup",
                        "-o", out], cwd=kit, check=True)
        return imports(out)

    with tempfile.TemporaryDirectory() as tmp:
        # both hosts: the one with the debug features may take more
        hosts = [toml["host"], toml["host_debug"]]
        frameworks = sdk / "System/Library/Frameworks"
        search = ["-isysroot", sdk, "-iframework", frameworks, f"-F{frameworks}", f"-L{sdk / 'usr/lib'}"]
        probes = [link(h, search, Path(tmp) / f"sdk{i}") for i, h in enumerate(hosts)]

        found = {}
        for probe in probes:
            for install, (current, compat, symbols) in probe.items():
                if "libSystem" not in install:
                    found.setdefault(install, (current, compat, set()))[2].update(symbols)
        for install, (current, compat, symbols) in found.items():
            write_stub(stub_path(stubs, install), install, current, compat, symbols)

        search = [f"-F{stubs / 'System/Library/Frameworks'}", f"-L{stubs / 'usr/lib'}"]
        for i, host in enumerate(hosts):
            if link(host, search, Path(tmp) / f"stub{i}") != probes[i]:
                sys.exit(f"linked against the stubs, {os.path.basename(host)} imports other than against the SDK")

    print(f"      {len(found)} linker stubs, {sum(len(s) for _, _, s in found.values())} symbols")


if __name__ == "__main__":
    main()
