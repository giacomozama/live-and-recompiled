#!/usr/bin/env python3
"""Make the tables a texture pack without a manifest is matched by: where each dump puts each texture.

    tools/extract/pack_paths.py OUT/index.tsv textures.tsv

index.tsv is a full dump by tools/extract/dump_textures.py, textures.tsv the manifest of a full dump by
conker-live-recompiled (github.com/cdetv/conker-live-recompiled). Written to src/runtime/gpu:

texture_pack_names.inc   our dump's named textures (the unnamed ones' files are their keys already): each PNG's path
                         as written, <name>.png or <name>.<frame>.png, and the texture's key
texture_pack_paths.inc   theirs: each PNG's path in lower case, and their hash. A texture their dump writes once is
                         listed under the other packages holding it too

Each line is a path's FNV-1a ('/' between folders, no ".png" left off) and the key or hash, in path hash order.
"""
import csv
import os
import sys

GPU = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "src", "runtime", "gpu")


def fnv(s):
    h = 0xCBF29CE484222325
    for c in s.encode():
        h = (h ^ c) * 0x100000001B3 & (1 << 64) - 1
    return h


def read(path):
    with open(path, newline="") as f:
        return list(csv.DictReader(f, delimiter="\t", quoting=csv.QUOTE_NONE))


def ours(rows):
    paths = {}
    for r in rows:
        if r["name"].startswith("unnamed/"):
            continue
        for frame, key in enumerate(r["key"].split(",")):
            if key != "-":
                paths[r["name"] + (f".{frame}" if frame else "") + ".png"] = int(key, 16)
    return paths


def theirs(rows):
    rows = [r for r in rows if not r["replace"].startswith("no") and r["hash"] != "-"]
    paths, folders = {}, {}
    # the PNGs the dump writes; a package's folder is the one of them named after it
    for r in rows:
        paths[r["png"].replace("\\", "/").lower()] = int(r["hash"], 16)
        folder = r["png"].split("\\")[:-1]
        if "_".join(folder[-2:]) == r["package"]:
            folders[r["package"]] = "/".join(folder)
    for r in rows:
        if r["package"] in folders:
            paths.setdefault(f"{folders[r['package']]}/{r['name']}.png".lower(), int(r["hash"], 16))
    return paths


def write(name, paths):
    table = sorted((fnv(p), h) for p, h in paths.items())
    assert len({p for p, _ in table}) == len(table)
    with open(os.path.join(GPU, name), "w") as f:
        f.write("// made by tools/extract/pack_paths.py\n")
        for p, h in table:
            f.write(f"{{0x{p:016x}, 0x{h:016x}}},\n")
    print(f"{name}: {len(table)} paths")


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    write("texture_pack_names.inc", ours(read(sys.argv[1])))
    write("texture_pack_paths.inc", theirs(read(sys.argv[2])))


if __name__ == "__main__":
    main()
