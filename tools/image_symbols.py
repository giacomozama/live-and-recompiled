#!/usr/bin/env python3
"""image_symbols.py CONFIG XDK_DIR OUT: image_symbols.h as xbe_recomp writes it (src/recomp/codegen_emit.cpp), from the
image's config alone, without the game. For compiling the host (runtime and hooks) before the game is in assets/
(cmake: XBE_HOST_CHECK); xbe_recomp's own replaces it once the game is there. Python 3.8 or newer, no modules."""
import os
import re
import sys


def parse(path):
    """the [xbe], [symbols], [data], [layout] and [abi] entries of a config: {section: {key: value}}"""
    out = {}
    section = None
    with open(path, encoding="utf-8") as f:
        for raw in f:
            line = raw.split("#", 1)[0].strip()
            if not line:
                continue
            m = re.match(r"^\[\[?([A-Za-z0-9_.]+)\]\]?$", line)
            if m:
                section = m.group(1)
                continue
            m = re.match(r"^([A-Za-z0-9_\"]+)\s*=\s*(.+)$", line)
            if not m or section is None:
                continue
            key, value = m.group(1).strip('"'), m.group(2).strip()
            out.setdefault(section, {})[key] = value
    return out


def number(v):
    v = v.strip()
    try:
        return int(v, 0)
    except ValueError:
        return None


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    config, xdk, out = sys.argv[1:]
    cfg = parse(config)
    xbe = cfg.get("xbe", {})
    layout = {}
    build = number(xbe.get("xdk", ""))
    if build is not None:
        layout.update(parse(os.path.join(xdk, str(build), "layout.toml")).get("layout", {}))
    layout.update(cfg.get("layout", {}))

    path = xbe.get("path", '"default.xbe"').strip('"')
    lines = ["#pragma once", '#define IMAGE_XBE "%s"' % os.path.basename(path)]
    absent = 0
    # std::map order: by name, byte for byte
    for name in sorted(cfg.get("symbols", {}), key=lambda s: s.encode()):
        va = number(cfg["symbols"][name]) or 0
        a = va if va else 0xFFFF0000 + absent
        if not va:
            absent += 1
        lines.append("#define SYM_%s %08X\n#define HAS_%s %d" % (name, a, name, 1 if va else 0))
    for name in sorted(cfg.get("data", {}), key=lambda s: s.encode()):
        va = number(cfg["data"][name]) or 0
        lines.append("#define SYM_%s %08X\n#define HAS_%s %d" % (name, va, name, 1 if va else 0))
    for name in sorted(layout, key=lambda s: s.encode()):
        v = number(layout[name])
        if v is not None:
            lines.append("#define XDK_%s 0x%X" % (name, v))
    abi = cfg.get("abi", {})
    if abi:
        rows = "#define IMAGE_ABI(X)"
        for name in sorted(abi, key=lambda s: s.encode()):
            locs = re.findall(r'"([a-z]+)"', abi[name])
            rows += " \\\n\tX(" + ", ".join([name] + locs) + ")"
        lines.append(rows)
    text = "\n".join(lines) + "\n"
    os.makedirs(os.path.dirname(out) or ".", exist_ok=True)
    if os.path.exists(out):
        with open(out, encoding="utf-8") as f:
            if f.read() == text:
                return
    with open(out, "w", encoding="utf-8") as f:
        f.write(text)


if __name__ == "__main__":
    main()
