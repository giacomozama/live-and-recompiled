"""A small glTF 2.0 binary (.glb) reader for the room tools: triangle meshes with their node transforms, materials and
images (Pillow and numpy only). Meshes come back baked through their node's transform (y up, metres)."""
import io
import json
import struct

import numpy as np
from PIL import Image

_COMP = {5120: np.int8, 5121: np.uint8, 5122: np.int16, 5123: np.uint16, 5125: np.uint32, 5126: np.float32}
_NCOMP = {"SCALAR": 1, "VEC2": 2, "VEC3": 3, "VEC4": 4, "MAT4": 16}


class Glb:
    def __init__(self, path):
        d = open(path, "rb").read()
        assert d[:4] == b"glTF"
        off = 12
        self.bin = b""
        while off < len(d):
            n, kind = struct.unpack("<II", d[off:off + 8])
            chunk = d[off + 8:off + 8 + n]
            if kind == 0x4E4F534A:
                self.j = json.loads(chunk)
            elif kind == 0x004E4942:
                self.bin = chunk
            off += 8 + n
        self._images = {}

    def accessor(self, i):
        a = self.j["accessors"][i]
        bv = self.j["bufferViews"][a["bufferView"]]
        dt = np.dtype(_COMP[a["componentType"]])
        nc = _NCOMP[a["type"]]
        base = bv.get("byteOffset", 0) + a.get("byteOffset", 0)
        stride = bv.get("byteStride", dt.itemsize * nc)
        raw = np.frombuffer(self.bin, dtype=np.uint8)
        size = dt.itemsize * nc
        rows = raw[base: base + (a["count"] - 1) * stride + size]
        out = np.lib.stride_tricks.as_strided(rows, shape=(a["count"], size), strides=(stride, 1)).copy()
        out = out.view(dt).reshape(a["count"], nc)
        if a.get("normalized"):
            out = out.astype(np.float32) / np.iinfo(dt).max
        return out

    def image(self, i):
        if i not in self._images:
            im = self.j["images"][i]
            bv = self.j["bufferViews"][im["bufferView"]]
            data = self.bin[bv.get("byteOffset", 0): bv.get("byteOffset", 0) + bv["byteLength"]]
            self._images[i] = Image.open(io.BytesIO(data)).convert("RGBA")
        return self._images[i]

    def material(self, i):
        """(name, base colour factor, base colour image index or None, emissive image index or None, alpha mode)"""
        if i is None:
            return ("default", [1, 1, 1, 1], None, None, "OPAQUE")
        m = self.j["materials"][i]
        pbr = m.get("pbrMetallicRoughness", {})
        bt = pbr.get("baseColorTexture")
        et = m.get("emissiveTexture")
        tex = self.j.get("textures", [])
        img = lambda t: tex[t["index"]]["source"] if t else None
        return (m.get("name", ""), pbr.get("baseColorFactor", [1, 1, 1, 1]), img(bt), img(et), m.get("alphaMode", "OPAQUE"),
                m.get("emissiveFactor"))

    def _node_matrix(self, n):
        if "matrix" in n:
            return np.array(n["matrix"], dtype=np.float64).reshape(4, 4).T
        t = np.array(n.get("translation", [0, 0, 0]), dtype=np.float64)
        q = n.get("rotation", [0, 0, 0, 1])
        s = np.array(n.get("scale", [1, 1, 1]), dtype=np.float64)
        x, y, z, w = q
        r = np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                      [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                      [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])
        m = np.eye(4)
        m[:3, :3] = r * s
        m[:3, 3] = t
        return m

    def primitives(self):
        """Every triangle primitive of the scene as dicts: pos (n,3), nrm (n,3), uv (n,2), idx (m,) uint32, material."""
        out = []
        nodes = self.j["nodes"]
        scene = self.j["scenes"][self.j.get("scene", 0)]

        def walk(ni, parent):
            n = nodes[ni]
            m = parent @ self._node_matrix(n)
            if "mesh" in n:
                for pr in self.j["meshes"][n["mesh"]]["primitives"]:
                    if pr.get("mode", 4) != 4:
                        continue
                    at = pr["attributes"]
                    pos = self.accessor(at["POSITION"]).astype(np.float64)
                    nrm = self.accessor(at["NORMAL"]).astype(np.float64) if "NORMAL" in at else np.zeros_like(pos)
                    uv = self.accessor(at["TEXCOORD_0"]).astype(np.float32) if "TEXCOORD_0" in at else np.zeros((len(pos), 2), np.float32)
                    idx = self.accessor(pr["indices"]).reshape(-1).astype(np.uint32) if "indices" in pr else np.arange(len(pos), dtype=np.uint32)
                    pos = (np.c_[pos, np.ones(len(pos))] @ m.T)[:, :3]
                    nm = np.linalg.inv(m[:3, :3]).T
                    nrm = nrm @ nm.T
                    ln = np.linalg.norm(nrm, axis=1, keepdims=True)
                    nrm = nrm / np.where(ln == 0, 1, ln)
                    out.append(dict(pos=pos.astype(np.float32), nrm=nrm.astype(np.float32), uv=uv, idx=idx,
                                    material=self.material(pr.get("material"))))
            for c in n.get("children", []):
                walk(c, m)

        for r in scene["nodes"]:
            walk(r, np.eye(4))
        return out
