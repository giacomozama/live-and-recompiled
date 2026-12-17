#!/usr/bin/env python3
"""Compiles an Icon Composer bundle into macOS's Assets.car and .icns, on any host.

    apple_icon.py <Name.icon> <out dir>
    apple_icon.py --render <Name.icon>

The first writes <out dir>/Assets.car and <out dir>/Name.icns, for Info.plist's
CFBundleIconName and CFBundleIconFile. macOS 26 draws the glass from the car's
layers. Older systems take its bitmaps, scaled from Name.png beside the bundle:
the second draws that picture again (to be committed) after the art or icon.json
changes, with Liquid Composer's imitation of the glass.

Not a general actool: one group holding one SVG layer, on a linear sRGB
gradient. The layout follows what Apple's actool wrote for such a bundle, and
of icon.json's glass settings only the layer's offset, shadow opacity,
translucency and refraction are read; the rest are as actool wrote them.

Needs Pillow. --render also needs Node 22, npm, and Google Chrome or Chromium.
"""
import hashlib
import io
import json
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

from PIL import Image, ImageFilter, PngImagePlugin

ICNS_TYPES = {b"icp4": 16, b"icp5": 32, b"ic11": 32, b"ic12": 64, b"ic07": 128,
              b"ic13": 256, b"ic08": 256, b"ic14": 512, b"ic09": 512, b"ic10": 1024}


COMPOSER = "liquid-composer@2.1.0"  # github.com/frontedu/liquid-composer, MIT


def source_hash(icon):
    """of what the picture is drawn from"""
    h = hashlib.sha256()
    for f in sorted([icon / "icon.json", *(icon / "Assets").iterdir()]):
        h.update(f.name.encode() + b"\0" + f.read_bytes())
    return h.hexdigest()


def render(icon):
    """Name.png beside the bundle: the icon as Liquid Composer draws it, 1024
    pixels of iOS's rounded square"""
    with tempfile.TemporaryDirectory() as tmp:
        subprocess.run(["npm", "install", "--ignore-scripts", "--no-audit", "--no-fund", COMPOSER],
                       cwd=tmp, check=True)
        package = Path(tmp) / "node_modules/liquid-composer"
        chromium = shutil.which("chromium")
        if not shutil.which("google-chrome") and chromium:  # it only asks for Chrome
            session = package / "scripts/agent/session.mjs"
            text = session.read_text()
            assert "channel: 'chrome'" in text
            session.write_text(text.replace("channel: 'chrome'", f"executablePath: {json.dumps(chromium)}"))
        subprocess.run(["node", str(package / "scripts/agent/cli.mjs"), "import", str(icon.resolve()),
                        "--render", "1024", "--out", tmp], check=True, stdout=subprocess.DEVNULL)
        picture = Image.open(Path(tmp) / "icon-1024.png").convert("RGBA")
    info = PngImagePlugin.PngInfo()
    info.add_text("source", source_hash(icon))
    picture.save(icon.with_suffix(".png"), pnginfo=info, optimize=True)


def mac_icon(icon):
    """the picture on macOS's 1024 grid: 824 wide, over a soft shadow"""
    path = icon.with_suffix(".png")
    picture = Image.open(path) if path.exists() else None
    if not picture or picture.info.get("source") != source_hash(icon):
        sys.exit(f"{path} is missing or older than the art: apple_icon.py --render {icon}")
    tile = picture.convert("RGBA").resize((824, 824), Image.LANCZOS)
    shadow = Image.new("RGBA", (1024, 1024))
    shadow.paste((0, 0, 0, 77), (100, 110), tile.getchannel("A"))
    out = shadow.filter(ImageFilter.GaussianBlur(10))
    out.alpha_composite(tile, (100, 100))
    return out


def lzfse(data):
    """an LZFSE stream holding one uncompressed block"""
    return b"bvx-" + struct.pack("<I", len(data)) + data + b"bvx$"


def mlec(pic, row_bytes):
    """premultiplied BGRA rows, as one chunk"""
    r, g, b, a = pic.convert("RGBa").split()
    raw = Image.merge("RGBA", (b, g, r, a)).tobytes()
    w, h = pic.size
    rows = b"".join(raw[y * w * 4:(y + 1) * w * 4].ljust(row_bytes, b"\0") for y in range(h))
    stream = lzfse(rows)
    return (b"MLEC" + struct.pack("<III", 1, 4, 1)
            + b"KCBC" + struct.pack("<IIII", 0, 0, h, len(stream)) + stream)


# ---- records -------------------------------------------------------------
# A rendition is keyed by nine uint16 attributes, in KEYFORMAT's order. The
# identifiers are actool's for these names; CoreUI finds them through FACETKEYS,
# so any distinct values would do.

KEY_ATTRIBUTES = (7, 13, 1, 2, 3, 17, 9, 11, 12)  # appearance, _, element, part, _, identifier, dim1, _, scale
ELEMENT, PACKED = 85, 9
PART_IMAGE, PART_COLOR, PART_MULTISIZE, PART_ICON, PART_STACK, PART_GROUP, PART_GRADIENT = \
    181, 217, 218, 220, 245, 246, 247
ID_ICON, ID_GROUP, ID_LAYER = 11448, 20274, 25115
ID_WHITE, ID_TOP, ID_BOTTOM, ID_DARK_TOP, ID_DARK_BOTTOM = 11619, 47556, 17957, 53894, 24295
ID_GRADIENT, ID_DARK = 51324, 12154
APPEARANCES = {"NSAppearanceNameSystem": 0, "NSAppearanceNameDarkAqua": 1,
               "NSAppearanceNameAqua": 8, "ISAppearanceTintable": 10}
ATLAS = (198, 132)
PACKED_AT = {128: (2, 2), 64: (132, 2), 32: (132, 68)}  # x, y counted from the bottom
# (pixels, scale) by multisize index, from 1
SIZES = ((32, 2), (64, 2), (128, 2), (256, 2), (512, 2), (1024, 2), (1024, 1))


def key(part, identifier=0, element=ELEMENT, appearance=0, dim=0, scale=1):
    return struct.pack("<9H", appearance, 0, element, part, 0, identifier, dim, 0, scale)


def gradient(doc):
    """the background's two colours as written, and its start and end (y down)"""
    fill = doc["fill"]
    start, stop = (fill["orientation"][k] for k in ("start", "stop"))
    return fill["linear-gradient"], (start["x"], start["y"]), (stop["x"], stop["y"])


def csi(name, layout, body, tlv, width=0, height=0, scale=0, pixels=b"\0\0\0\0", space=0, flags=0):
    meta = b"".join(struct.pack("<II", kind, len(value)) + value for kind, value in tlv)
    head = b"ISTC" + struct.pack("<IIIII4sIIHH", 1, flags, width, height, scale, pixels, space, 0, layout, 0)
    return head + name.encode().ljust(128, b"\0") + struct.pack("<IIII", len(meta), 1, 0, len(body)) + meta + body


def common(opacity=1.0, *before):
    """the blend and orientation entries every record ends with"""
    return [*before, (1004, struct.pack("<If", 0, opacity)), (1006, struct.pack("<I", 1))]


def bitmap_tlv(w, h, row_bytes=None, linked=False, atlas=False):
    out = [(1001, struct.pack("<5I", 1, 0, 0, 0 if atlas else w, 0 if atlas else h))]
    if not atlas:
        out.append((1003, struct.pack("<7I", 1, 0, 0, 0, 0, w, h)))
    if linked:
        x, y = PACKED_AT[w]
        data = struct.pack("<8H", 1, PACKED, 2, PART_IMAGE, 12, 2, 0, 0)
        out.append((1010, b"KLNI" + struct.pack("<IIIIIHI", 0, x, y, w, h, 12, len(data)) + data))
    tail = [(1007, struct.pack("<I", row_bytes))] if row_bytes else []
    return out + [(1004, struct.pack("<If", 0, 1.0)), (1006, struct.pack("<I", 1))] + tail


def csi_color(name, values, space):
    values = struct.unpack("<%df" % len(values), struct.pack("<%df" % len(values), *(round(v, 3) for v in values)))
    body = b"RLOC" + struct.pack("<III%dd" % len(values), 1, space, len(values), *values)
    return csi(name, 1009, body, common(0.0))


def csi_gradient(name, start, stop, colours):
    body = b"ARGG" + struct.pack("<III4f", 2, 1, 0, *start, *stop)
    for at, colour in enumerate(colours):
        text = colour.encode() + b"\0"
        body += struct.pack("<fI", float(at), len(text)) + text
    return csi(name, 1021, body, common(0.0))


# The icon stack and the icon group, as actool wrote them: CoreUI's glass layer
# description, of which only what is filled in here is understood: the gradient's
# identifier, the layer's offset in points and the group's glass settings.
STACK = {
    1012: "02000000000000000000000000000000000000000000000000000000000000000000803f"
          "10000000010055000200f7001100{fill}00000000000000000000000000000000000000"
          "0000000000000000000000803f10000000010055000200f6001100324f00000000",
    1020: "02000000000000000000000000000000010000000002000000000000000100000000",
    1021: "0200000000000000000000000000000000000000000000000000000001000000{translucency}03000000{shadow}02000000",
    1022: "0200000000000000000000000000000000000000{strength}{depth}00000000",
    1005: "14000000000000007075626c69632e6c617965726564696d61676500",
}
GROUP = {
    1012: "010000000000000000000000{x}{y}0004000000040000000000000000803f"
          "10000000010055000200b50011001b6200000000",
    1020: "010000000000000001000000000000000100000000",
    1021: "01000000000000000000000000000000000000000000000000000000",
    1022: "0100000000000000000000000000000000000000",
}


def renditions(name, doc, svg, master):
    """(key, record) for everything in the car"""
    scaled = lambda size: master.resize((size, size), Image.LANCZOS)
    out = []

    # the layer
    stream = lzfse(svg)
    out.append((key(PART_IMAGE, ID_LAYER), csi(
        "image.svg", 9, b"DWAR" + struct.pack("<II", 1, len(stream)) + stream, common(), pixels=b" GVS", flags=4)))

    # colours: the fill's two, white, and the two greys of the dark appearance
    colours, start, stop = gradient(doc)
    fill = []
    for colour in colours:
        space, values = colour.split(":")
        assert space == "srgb", "only sRGB colours"
        fill.append([float(v) for v in values.split(",")])
    for n, identifier, values, space in (
            (1, ID_WHITE, (1.0, 1.0), 6), (2, ID_TOP, fill[0], 1), (3, ID_BOTTOM, fill[1], 1),
            (4, ID_DARK_TOP, (0.192, 1.0), 2), (5, ID_DARK_BOTTOM, (0.078, 1.0), 2)):
        out.append((key(PART_COLOR, identifier), csi_color(f"{name}_Assets/Color-{n}", values, space)))
    colour = lambda n: f"{name}_Assets/Color-{n}"
    out.append((key(PART_GRADIENT, ID_GRADIENT),
                csi_gradient(f"{name}_Assets/Gradient-1", start, stop, (colour(2), colour(3)))))
    out.append((key(PART_GRADIENT, ID_DARK),
                csi_gradient(f"{name}_Assets/system-dark", (0.5, 0.0), (0.5, 1.0), (colour(4), colour(5)))))

    # the stack and its group, for dark, light and tinted
    group = doc["groups"][0]
    x, y = group["layers"][0].get("position", {}).get("translation-in-points", (0, 0))
    number = lambda v: struct.pack("<f", v).hex()
    refraction = group.get("refractivity", {})
    settings = {
        "{x}": struct.pack("<i", int(x)).hex(), "{y}": struct.pack("<i", int(y)).hex(),
        "{translucency}": number(group.get("translucency", {}).get("value", 0.5)),
        "{shadow}": number(group.get("shadow", {}).get("opacity", 0.5)),
        "{strength}": number(refraction.get("strength", 0)), "{depth}": number(refraction.get("depth", 0)),
    }

    def filled(value, fill_id):
        for name_, hexes in {**settings, "{fill}": fill_id}.items():
            value = value.replace(name_, hexes)
        return bytes.fromhex(value)

    for appearance in (APPEARANCES["NSAppearanceNameDarkAqua"], APPEARANCES["NSAppearanceNameAqua"],
                       APPEARANCES["ISAppearanceTintable"]):
        dark = appearance == APPEARANCES["NSAppearanceNameDarkAqua"]
        fill_id = struct.pack("<H", ID_DARK if dark else ID_GRADIENT).hex()
        for part, identifier, layout, template, width, rendition in (
                (PART_STACK, ID_ICON, 1019, STACK, 1024, f"{name}.iconstack"),
                (PART_GROUP, ID_GROUP, 1020, GROUP, 0, "IconGroup")):
            tlv = [(kind, filled(value, fill_id)) for kind, value in template.items()]
            tail = common()
            tlv = [t for t in tlv if t[0] != 1005] + tail[:1] + [t for t in tlv if t[0] == 1005] + tail[1:]
            out.append((key(part, identifier, appearance=appearance), csi(
                rendition, layout, b"DWAR" + bytes(8), tlv, width, width, 100, b"ATAD")))

    # the flat icon: which sizes there are, then the bitmaps
    sizes = b"".join(struct.pack("<III", w // scale, w // scale, i) for i, (w, scale) in enumerate(SIZES, 1))
    out.append((key(PART_MULTISIZE, ID_ICON), csi(
        name, 1010, b"SISM" + struct.pack("<II", 1, len(SIZES)) + sizes, common(0.0))))
    atlas = Image.new("RGBA", ATLAS)
    for index, (w, scale) in enumerate(SIZES, 1):
        k = key(PART_ICON, ID_ICON, dim=index, scale=scale)
        rendition = f"{name}{w // scale}x{w // scale}@{scale}x.png"
        space = dict(width=w, height=w, scale=scale * 100, pixels=b"BGRA", space=1)
        if w in PACKED_AT:  # the small ones share a picture
            x, y = PACKED_AT[w]
            atlas.paste(scaled(w), (x, ATLAS[1] - y - w))
            out.append((k, csi(rendition, 1003, b"", bitmap_tlv(w, w, linked=True), **space)))
        else:
            out.append((k, csi(rendition, 12, mlec(scaled(w), w * 4), bitmap_tlv(w, w, w * 4), **space)))
    row = (ATLAS[0] * 4 + 31) // 32 * 32
    out.append((key(PART_IMAGE, element=PACKED, scale=2), csi(
        "ZZZZPackedAsset-2.0.0-gamut0", 1004, mlec(atlas, row), bitmap_tlv(*ATLAS, row, atlas=True),
        ATLAS[0], ATLAS[1], 200, b"BGRA", 1)))
    return out


def facets(name):
    """asset names to the attributes their renditions are keyed by"""
    assets = {name: (PART_STACK, ID_ICON), f"{name}/Group": (PART_GROUP, ID_GROUP),
              f"{name}_Assets/foreground": (PART_IMAGE, ID_LAYER),
              f"{name}_Assets/Gradient-1": (PART_GRADIENT, ID_GRADIENT),
              f"{name}_Assets/system-dark": (PART_GRADIENT, ID_DARK)}
    for n, identifier in enumerate((ID_WHITE, ID_TOP, ID_BOTTOM, ID_DARK_TOP, ID_DARK_BOTTOM), 1):
        assets[f"{name}_Assets/Color-{n}"] = (PART_COLOR, identifier)
    return {asset.encode(): struct.pack("<IH6H", 0, 3, 1, ELEMENT, 2, part, 17, identifier)
            for asset, (part, identifier) in assets.items()}


# ---- the file ------------------------------------------------------------

class Bom:
    """blocks by number, some of them named; trees are one leaf each"""

    def __init__(self):
        self.blocks, self.names = [b""], []

    def add(self, data, name=None):
        self.blocks.append(data)
        if name:
            self.names.append((name, len(self.blocks) - 1))
        return len(self.blocks) - 1

    def tree(self, name, entries, size=4096, inline=False):
        """entries: (key, value) in order; an inline key is the number itself"""
        assert 12 + 8 * len(entries) <= size
        pairs = b"".join(struct.pack(">II", self.add(v), k if inline else self.add(k)) for k, v in entries)
        leaf = self.add((struct.pack(">HHII", 1, len(entries), 0, 0) + pairs).ljust(size, b"\0"))
        self.add(b"tree" + struct.pack(">IIIIB", 1, leaf, size, len(entries), 0), name)

    def bytes(self):
        out, table = bytearray(512), b""
        for block in self.blocks:
            out += bytes(-len(out) % 16)
            table += struct.pack(">II", len(out) if block else 0, len(block))
            out += block
        names = struct.pack(">I", len(self.names)) + b"".join(
            struct.pack(">IB", number, len(n)) + n.encode() for n, number in self.names)
        names_at = len(out)
        out += names
        index = struct.pack(">I", len(self.blocks)) + table + struct.pack(">I", 0)
        index_at = len(out)
        out += index
        out[:32] = b"BOMStore" + struct.pack(">6I", 1, len(self.blocks) - 1, index_at, len(index),
                                             names_at, len(names))
        return bytes(out)


def car(name, records):
    text = lambda s, n: s.encode().ljust(n, b"\0")
    bom = Bom()
    bom.add(b"RATC" + struct.pack("<IIII", 1011, 17, 0, len(records))
            + text("@(#)PROGRAM:CoreUI  PROJECT:CoreUI-1011.4", 128) + text("tools/art/apple/apple_icon.py", 256)
            + bytes(20) + struct.pack("<III", 2, 1, 1), "CARHEADER")
    bom.tree("RENDITIONS", sorted(records))
    bom.tree("FACETKEYS", sorted(facets(name).items()))
    bom.tree("APPEARANCEKEYS", sorted((n.encode(), struct.pack("<H", v)) for n, v in APPEARANCES.items()))
    bom.add(b"tmfk" + struct.pack("<II%dI" % len(KEY_ATTRIBUTES), 0, len(KEY_ATTRIBUTES), *KEY_ATTRIBUTES),
            "KEYFORMAT")
    bom.add(b"META" + text("", 256) + text("26.0", 256) + text("macosx", 256) + text("tools/art/apple/apple_icon.py", 256),
            "EXTENDED_METADATA")
    identifiers = sorted({struct.unpack("<9H", k)[5] for k, _ in records} - {0})
    bom.tree("BITMAPKEYS", [(i, struct.pack("<13i", 1, 0, 40, 9, -1, 1, -1, -1, 1, -1,
                                            *((255, 1, 6) if i == ID_ICON else (1, 1, 2))))
                            for i in identifiers], size=1024, inline=True)
    return bom.bytes()


def icns(master):
    chunks = b""
    for kind, size in ICNS_TYPES.items():
        png = io.BytesIO()
        master.resize((size, size), Image.LANCZOS).save(png, "PNG", optimize=True)
        chunks += kind + struct.pack(">I", 8 + png.tell()) + png.getvalue()
    return b"icns" + struct.pack(">I", 8 + len(chunks)) + chunks


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    if sys.argv[1] == "--render":
        render(Path(sys.argv[2]))
        return
    icon, out = Path(sys.argv[1]), Path(sys.argv[2])
    name = icon.stem
    doc = json.loads((icon / "icon.json").read_text())
    assert len(doc["groups"]) == 1 and len(doc["groups"][0]["layers"]) == 1, "one group, one layer"
    assert doc["groups"][0]["layers"][0].get("position", {}).get("scale", 1) == 1, "the layer unscaled"
    svg = (icon / "Assets" / doc["groups"][0]["layers"][0]["image-name"]).read_bytes()
    master = mac_icon(icon)
    out.mkdir(parents=True, exist_ok=True)
    (out / "Assets.car").write_bytes(car(name, renditions(name, doc, svg, master)))
    (out / f"{name}.icns").write_bytes(icns(master))


if __name__ == "__main__":
    main()
