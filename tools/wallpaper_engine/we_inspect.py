#!/usr/bin/env python3
"""we_inspect.py - Wallpaper Engine (Steam app 431960) file inspector.

Written for Kurono from the format notes in
  side-session-notes/.../wallpaper-engine-formats.md
(own implementation; the formats were studied from the real files and from
reading a GPL reference implementation, nothing is copied). Python 3 stdlib only.

Commands:
  list  <workshop dir>             id, type, title, file, size of every item
  unpkg <scene.pkg> <outdir>       extract a PKGV package
  tex   <file.tex> [out.png]       decode a TEXV/TEXI/TEXB texture header (+ image)
  scene <item dir> [--json]        summary of a scene wallpaper (objects, effects,
                                   particles, texture resolvability, verdict)

The Wallpaper Engine assets directory (built-in effects/materials/shaders) is
looked up in $WE_ASSETS or in the default Steam path on the owner's host.
"""
import json
import os
import re
import struct
import sys
import zlib

DEFAULT_ASSETS = ("/mnt/windows/Program Files (x86)/Steam/steamapps/common/"
                  "wallpaper_engine/assets")


# LZ4 block decompression (raw block, no frame header)
def lz4_block_decompress(src, usize):
    try:
        import lz4.block  # optional
        return lz4.block.decompress(src, uncompressed_size=usize)
    except ImportError:
        pass
    dst = bytearray()
    i = 0
    n = len(src)
    while i < n:
        tok = src[i]
        i += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]
        i += lit
        if i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        ml = tok & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        if off == 0 or off > len(dst):
            raise ValueError("lz4: bad match offset")
        start = len(dst) - off
        if off >= ml:
            dst += dst[start:start + ml]
        else:  # overlapping copy
            for k in range(ml):
                dst.append(dst[start + k])
    if usize is not None and len(dst) != usize:
        raise ValueError("lz4: size mismatch %d != %d" % (len(dst), usize))
    return bytes(dst)


# PKG container
class Pkg:
    """PKGV container. u32 len + magic ("PKGV00NN"), u32 count, then count x
    {u32 len, name, u32 offset, u32 size}. File data starts right after the table;
    offsets are relative to the end of the table."""

    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        r = self.f
        n, = struct.unpack("<I", r.read(4))
        self.magic = r.read(n).decode("ascii", "replace")
        if not self.magic.startswith("PKGV"):
            raise ValueError("not a PKG: %r" % self.magic)
        cnt, = struct.unpack("<I", r.read(4))
        self.entries = {}
        for _ in range(cnt):
            n, = struct.unpack("<I", r.read(4))
            name = r.read(n).decode("utf-8", "replace")
            off, size = struct.unpack("<II", r.read(8))
            self.entries[name] = (off, size)
        self.base = r.tell()

    def read(self, name):
        off, size = self.entries[name]
        self.f.seek(self.base + off)
        return self.f.read(size)

    def has(self, name):
        return name in self.entries

    def close(self):
        self.f.close()


class Assets:
    """Resolve a virtual path: package first, then the WE assets directory."""

    def __init__(self, pkg=None, assets_dir=None):
        self.pkg = pkg
        self.dir = assets_dir

    def has(self, name):
        if self.pkg and self.pkg.has(name):
            return True
        return bool(self.dir) and os.path.isfile(os.path.join(self.dir, name))

    def where(self, name):
        if self.pkg and self.pkg.has(name):
            return "pkg"
        if self.dir and os.path.isfile(os.path.join(self.dir, name)):
            return "assets"
        return None

    def read(self, name):
        if self.pkg and self.pkg.has(name):
            return self.pkg.read(name)
        with open(os.path.join(self.dir, name), "rb") as f:
            return f.read()

    def json(self, name):
        return load_json(self.read(name))


def load_json(data):
    if isinstance(data, bytes):
        data = data.decode("utf-8-sig", "replace")
    try:
        return json.loads(data)
    except ValueError:
        # some files carry trailing commas; strip them
        return json.loads(re.sub(r",\s*([}\]])", r"\1", data))


# TEX
TEX_FORMATS = {0: "ARGB8888", 1: "RGB888", 2: "RGB565", 4: "DXT5", 6: "DXT3",
               7: "DXT1", 8: "RG88", 9: "R8", 10: "RG1616f", 11: "R16f",
               12: "BC7", 13: "RGBA1010102", 14: "RGBA16161616f",
               15: "RGB161616f"}
FIF_NAMES = {-1: "none", 0: "BMP", 2: "JPEG", 13: "PNG", 17: "TGA", 18: "TIFF",
             24: "DDS", 25: "GIF", 35: "WEBP/MP4", 36: "JXR"}
TEX_FLAGS = [(1, "nointerp"), (2, "clamp"), (4, "isgif"), (8, "clampborder"),
             (32, "video"), (524288, "alphaprio")]


class Tex:
    pass


def parse_tex(data):
    t = Tex()
    p = 0

    def u32():
        nonlocal p
        v, = struct.unpack_from("<I", data, p)
        p += 4
        return v

    def i32():
        nonlocal p
        v, = struct.unpack_from("<i", data, p)
        p += 4
        return v

    def f32():
        nonlocal p
        v, = struct.unpack_from("<f", data, p)
        p += 4
        return v

    def magic():
        nonlocal p
        m = data[p:p + 8].decode("ascii", "replace")
        if data[p + 8] != 0:
            raise ValueError("magic not NUL terminated at %d" % p)
        p += 9
        return m

    t.texv = magic()
    t.texi = magic()
    t.format = u32()
    t.flags = u32()
    t.tex_w = u32()   # allocated (power of two) size
    t.tex_h = u32()
    t.img_w = u32()   # real image size
    t.img_h = u32()
    t.unk0 = u32()
    t.texb = magic()
    t.image_count = u32()
    t.fif = -1
    t.is_video = 0
    if t.texb in ("TEXB0003", "TEXB0004"):
        t.fif = i32()
    if t.texb == "TEXB0004":
        t.is_video = u32()
    t.images = []
    for _ in range(t.image_count):
        mc = u32()
        mips = []
        for _m in range(mc):
            m = {}
            if t.texb == "TEXB0004" and t.is_video:   # extras only for mp4 payloads
                m["x1"] = u32()
                m["x2"] = u32()
                e = data.index(b"\0", p)
                m["json"] = data[p:e].decode("utf-8", "replace")
                p = e + 1
                m["x3"] = u32()
            m["w"] = u32()
            m["h"] = u32()
            m["lz4"] = 0
            if t.texb in ("TEXB0002", "TEXB0003", "TEXB0004"):
                m["lz4"] = u32()
                m["usize"] = i32()
            m["csize"] = i32()
            raw = data[p:p + m["csize"]]
            p += m["csize"]
            if not m["lz4"]:
                m["usize"] = m["csize"]
                m["data"] = raw
            else:
                m["data"] = lz4_block_decompress(raw, m["usize"])
            mips.append(m)
        t.images.append(mips)
    t.frames = []
    t.texs = None
    t.gif_w = t.gif_h = 0
    if p + 9 <= len(data) and data[p:p + 4] == b"TEXS":
        t.texs = magic()
        n = u32()
        if t.texs == "TEXS0003":
            t.gif_w = u32()
            t.gif_h = u32()
        for _ in range(n):
            fr = {"index": u32(), "time": f32()}
            if t.texs == "TEXS0001":
                fr["x"], fr["y"], fr["w"] = u32(), u32(), u32()
                u32()
                u32()
                fr["h"] = u32()
            else:
                fr["x"], fr["y"], fr["w"] = f32(), f32(), f32()
                fr["w2"], fr["h2"], fr["h"] = f32(), f32(), f32()
            t.frames.append(fr)
        if t.texs != "TEXS0003" and t.frames:
            t.gif_w, t.gif_h = int(t.frames[0]["w"]), int(t.frames[0]["h"])
    t.trailing = len(data) - p
    return t


def tex_describe(t):
    fl = ",".join(n for b, n in TEX_FLAGS if t.flags & b) or "-"
    s = ["%s/%s/%s  format=%s(%d) flags=0x%x[%s]" % (
        t.texv, t.texi, t.texb, TEX_FORMATS.get(t.format, "?"), t.format, t.flags, fl),
        "  alloc %dx%d  image %dx%d  images=%d  freeimage=%s%s" % (
            t.tex_w, t.tex_h, t.img_w, t.img_h, t.image_count,
            FIF_NAMES.get(t.fif, t.fif), "  VIDEO" if t.is_video else "")]
    for i, mips in enumerate(t.images):
        s.append("  image %d: %d mips: %s" % (i, len(mips), " ".join(
            "%dx%d%s/%d" % (m["w"], m["h"], "(lz4)" if m["lz4"] else "", m["usize"])
            for m in mips[:6])))
    if t.texs:
        s.append("  %s: %d frames, frame size %dx%d" % (
            t.texs, len(t.frames), t.gif_w, t.gif_h))
        for fr in t.frames[:4]:
            s.append("    frame %s" % fr)
    if t.trailing:
        s.append("  trailing bytes: %d" % t.trailing)
    return "\n".join(s)


def _png(w, h, rgba):
    raw = bytearray()
    stride = w * 4
    for y in range(h):
        raw.append(0)
        raw += rgba[y * stride:(y + 1) * stride]

    def chunk(tag, d):
        c = struct.pack(">I", len(d)) + tag + d
        return c + struct.pack(">I", zlib.crc32(tag + d) & 0xffffffff)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(raw), 6)) + chunk(b"IEND", b""))


def _c565(v):
    return (((v >> 11) & 31) * 255 // 31, ((v >> 5) & 63) * 255 // 63, (v & 31) * 255 // 31)


def dxt_decode(data, w, h, kind):
    """Decode DXT1/3/5 (kind 1/3/5) to RGBA bytes (w x h)."""
    out = bytearray(w * h * 4)
    bw, bh = (w + 3) // 4, (h + 3) // 4
    bsz = 8 if kind == 1 else 16
    pos = 0
    for by in range(bh):
        for bx in range(bw):
            blk = data[pos:pos + bsz]
            pos += bsz
            if len(blk) < bsz:
                return bytes(out)
            cb = blk[bsz - 8:]
            c0, c1 = struct.unpack_from("<HH", cb, 0)
            r0, r1 = _c565(c0), _c565(c1)
            pal = [r0 + (255,), r1 + (255,)]
            if c0 > c1 or kind != 1:
                pal.append(tuple((2 * a + b) // 3 for a, b in zip(r0, r1)) + (255,))
                pal.append(tuple((a + 2 * b) // 3 for a, b in zip(r0, r1)) + (255,))
            else:
                pal.append(tuple((a + b) // 2 for a, b in zip(r0, r1)) + (255,))
                pal.append((0, 0, 0, 0))
            idx, = struct.unpack_from("<I", cb, 4)
            alpha = [255] * 16
            if kind == 3:
                for i in range(16):
                    alpha[i] = ((blk[i // 2] >> (4 * (i & 1))) & 15) * 17
            elif kind == 5:
                a0, a1 = blk[0], blk[1]
                al = [a0, a1]
                if a0 > a1:
                    al += [((7 - i) * a0 + i * a1) // 7 for i in range(1, 7)]
                else:
                    al += [((5 - i) * a0 + i * a1) // 5 for i in range(1, 5)] + [0, 255]
                bits = int.from_bytes(blk[2:8], "little")
                for i in range(16):
                    alpha[i] = al[(bits >> (3 * i)) & 7]
            for i in range(16):
                x, y = bx * 4 + (i & 3), by * 4 + (i >> 2)
                if x >= w or y >= h:
                    continue
                c = pal[(idx >> (2 * i)) & 3]
                o = (y * w + x) * 4
                out[o:o + 4] = bytes((c[0], c[1], c[2], alpha[i] if kind != 1 else c[3]))
    return bytes(out)


def tex_to_rgba(t, image=0, mip=0):
    """Return (w, h, rgba) for raw formats, or ('embedded', ext, bytes)."""
    m = t.images[image][mip]
    d = m["data"]
    if t.is_video:
        return ("embedded", "mp4", d)
    if t.fif != -1:
        ext = {13: "png", 2: "jpg", 0: "bmp", 25: "gif", 17: "tga"}.get(t.fif, "bin")
        return ("embedded", ext, d)
    w, h, f = m["w"], m["h"], t.format
    if f == 0:
        return (w, h, bytes(d[:w * h * 4]))
    if f == 1:
        out = bytearray(w * h * 4)
        out[0::4] = d[0:w * h * 3:3]
        out[1::4] = d[1:w * h * 3:3]
        out[2::4] = d[2:w * h * 3:3]
        out[3::4] = b"\xff" * (w * h)
        return (w, h, bytes(out))
    if f == 9:  # R8 -> grey
        out = bytearray(w * h * 4)
        r = d[:w * h]
        out[0::4] = r
        out[1::4] = r
        out[2::4] = r
        out[3::4] = b"\xff" * (w * h)
        return (w, h, bytes(out))
    if f == 8:  # RG88: R = value, G = alpha
        out = bytearray(w * h * 4)
        r = d[0:w * h * 2:2]
        g = d[1:w * h * 2:2]
        out[0::4] = r
        out[1::4] = r
        out[2::4] = r
        out[3::4] = g
        return (w, h, bytes(out))
    if f in (7, 6, 4):
        return (w, h, dxt_decode(d, w, h, {7: 1, 6: 3, 4: 5}[f]))
    raise ValueError("unsupported texture format %s" % TEX_FORMATS.get(f, f))


def cmd_tex(args):
    t = parse_tex(open(args[0], "rb").read())
    print(tex_describe(t))
    if len(args) > 1:
        r = tex_to_rgba(t)
        out = args[1]
        if r[0] == "embedded":
            if not out.endswith("." + r[1]):
                out = os.path.splitext(out)[0] + "." + r[1]
            open(out, "wb").write(r[2])
        else:
            open(out, "wb").write(_png(r[0], r[1], r[2]))
        print("wrote", out)


# list / unpkg
def cmd_list(args):
    root = args[0]
    for d in sorted(os.listdir(root)):
        pj = os.path.join(root, d, "project.json")
        if not os.path.isfile(pj):
            continue
        try:
            p = load_json(open(pj, "rb").read())
        except Exception as e:
            print(d, "BADJSON", e)
            continue
        if p.get("type"):
            typ = p["type"].lower()
        elif p.get("dependency"):
            typ = "preset->" + str(p["dependency"])
        else:
            typ = "?"
        size = sum(os.path.getsize(os.path.join(dp, f))
                   for dp, _, fs in os.walk(os.path.join(root, d)) for f in fs)
        print("%-11s %-17s %-45s %-30s %8.1f MB" % (
            d, typ, (p.get("title") or "")[:45], (p.get("file") or "-")[:30], size / 1e6))


def cmd_unpkg(args):
    pkg = Pkg(args[0])
    out = args[1]
    print(pkg.magic, len(pkg.entries), "entries")
    for name in pkg.entries:
        parts = name.split("/")
        if ".." in parts or name.startswith("/"):
            continue
        dest = os.path.join(out, *parts)
        os.makedirs(os.path.dirname(dest), exist_ok=True)
        with open(dest, "wb") as f:
            f.write(pkg.read(name))
    print("extracted to", out)


# scene analysis
# Effects judged "easy" for a CPU raster (affine / per-pixel colour / simple UV).
EFFECTS_EASY = {"scroll", "shake", "opacity", "tint", "transform", "blend",
                "colorkey", "pulse", "spin", "swing", "skew", "filmgrain",
                "shine", "blur", "blurprecise", "depthparallax", "waterwaves",
                "waterripple", "waterflow", "shimmer", "foliagesway", "twirl",
                "fisheye", "cursorripple", "chromaticaberration", "iris",
                "perspective"}
# plain textured-quad shaders (genericimage4 adds optional PBR/lighting combos)
IMAGE_SHADERS = {"genericimage", "genericimage2", "genericimage3", "genericimage4", "flat"}
# shaders that read the framebuffer below (post-process layers)
COMPOSE_SHADERS = {"composelayer", "passthrough", "passthroughblend", "passthroughlinear",
                   "effectcomposebackground"}
PARTICLE_SHADERS = {"genericparticle", "genericropeparticle", "genericparticle2"}


def uv(v, props):
    """Resolve a scene value: {"user": name|{name,condition}, "value": x} or plain."""
    if isinstance(v, dict) and "value" in v:
        u = v.get("user")
        name = u if isinstance(u, str) else (u.get("name") if isinstance(u, dict) else None)
        if name and name in props and isinstance(props[name], dict) and "value" in props[name]:
            return props[name]["value"]
        return v["value"]
    return v


def fnum(v, props, default=0.0):
    v = uv(v, props)
    try:
        return float(v)
    except (TypeError, ValueError):
        return default


def vec(v, props, n, default):
    v = uv(v, props)
    if isinstance(v, str):
        try:
            a = [float(x) for x in v.split()]
        except ValueError:
            return list(default)
    elif isinstance(v, (list, tuple)):
        try:
            a = [float(x) for x in v]
        except (TypeError, ValueError):
            return list(default)
    else:
        return list(default)
    if len(a) == 1 and n > 1:
        a = a * n
    return (a + list(default)[len(a):])[:n]


def shader_names(assets, effect_file):
    """effect json -> shader names through each pass's material."""
    out = []
    try:
        ej = assets.json(effect_file)
    except Exception:
        return None
    for ps in ej.get("passes", []):
        mat = ps.get("material")
        if mat and assets.has(mat):
            try:
                mj = assets.json(mat)
            except Exception:
                continue
            for mp in mj.get("passes", []):
                if mp.get("shader"):
                    out.append(mp["shader"])
    return out


def tex_ok(assets, name):
    return assets.has("materials/" + name + ".tex")


def analyze_scene(item, assets_dir=None):
    assets_dir = assets_dir or os.environ.get("WE_ASSETS", DEFAULT_ASSETS)
    proj = load_json(open(os.path.join(item, "project.json"), "rb").read())
    res = {"id": os.path.basename(os.path.normpath(item)), "title": proj.get("title", ""),
           "type": proj.get("type"), "file": proj.get("file")}
    pk = None
    ppath = os.path.join(item, "scene.pkg")
    if os.path.isfile(ppath):
        pk = Pkg(ppath)
        res["pkg"] = pk.magic
        res["pkg_entries"] = len(pk.entries)
    assets = Assets(pk, assets_dir if os.path.isdir(assets_dir) else None)
    # stock effect names shipped with WE (assets/effects/<name>/ in dev-folder layout:
    # the scene package carries its own copy of each effect json/material/shader)
    try:
        stock_fx = set(os.listdir(os.path.join(assets_dir, "effects")))
    except OSError:
        stock_fx = set()
    props = ((proj.get("general") or {}).get("properties") or {})
    sj = proj.get("file") or "scene.json"
    if not assets.has(sj):
        res["error"] = "no %s" % sj
        return res
    sc = assets.json(sj)
    gen = sc.get("general", {})
    op = gen.get("orthogonalprojection", {})
    res["proj"] = (op.get("width"), op.get("height"), bool(op.get("auto")))
    res["clearcolor"] = vec(gen.get("clearcolor"), props, 3, [1, 1, 1])
    res["camera_parallax"] = bool(uv(gen.get("cameraparallax"), props))
    res["camera_shake"] = bool(uv(gen.get("camerashake"), props))
    res["bloom"] = bool(uv(gen.get("bloom"), props))
    res["camera"] = sc.get("camera", {})
    kinds, images, particles = {}, [], []
    effects_used, missing, custom = {}, set(), set()
    fbref, compose, lit = set(), set(), set()
    puppets = 0
    for o in sc.get("objects", []):
        if isinstance(o.get("image"), str):
            kinds["image"] = kinds.get("image", 0) + 1
            im = {"name": str(o.get("name")), "image": o["image"],
                  "origin": vec(o.get("origin"), props, 3, [0, 0, 0]),
                  "scale": vec(o.get("scale"), props, 3, [1, 1, 1]),
                  "angles": vec(o.get("angles"), props, 3, [0, 0, 0]),
                  "size": vec(o.get("size"), props, 2, [0, 0]),
                  "alpha": fnum(o.get("alpha", 1), props, 1.0),
                  "visible": bool(uv(o.get("visible", True), props)),
                  "parallax": vec(o.get("parallaxDepth"), props, 2, [0, 0]),
                  "effects": [], "blend": None, "tex": None, "shader": None}
            try:
                mj = assets.json(im["image"])
                im["puppet"] = mj.get("puppet")
                if mj.get("puppet"):
                    puppets += 1
                mat = mj.get("material")
                im["material"] = mat
                if mat and assets.has(mat):
                    mt = assets.json(mat)
                    p0 = (mt.get("passes") or [{}])[0]
                    im["blend"] = p0.get("blending", "normal")
                    im["shader"] = p0.get("shader")
                    im["combos"] = p0.get("combos") or {}
                    texs = p0.get("textures") or []
                    im["ntex"] = len([t for t in texs if t])
                    if texs and isinstance(texs[0], str):
                        im["tex"] = texs[0]
                        if texs[0].startswith("_rt_"):
                            fbref.add(texs[0])
                        elif not tex_ok(assets, texs[0]):
                            missing.add(texs[0])
                    sh_ = im["shader"]
                    if sh_ in COMPOSE_SHADERS:
                        compose.add(sh_)
                    elif sh_ and sh_ not in IMAGE_SHADERS:
                        custom.add(sh_)
                    cb = im["combos"]
                    if sh_ in IMAGE_SHADERS and (cb.get("LIGHTING") or cb.get("REFLECTION")
                                                 or im["ntex"] > 1):
                        lit.add(im["name"])
                else:
                    missing.add(str(mat))
            except Exception as e:
                missing.add(im["image"])
                im["error"] = str(e)
            for ef in o.get("effects", []) or []:
                f = ef.get("file", "")
                parts_ = f.split("/")
                nm = parts_[1] if f.count("/") >= 2 else f
                if parts_[:2] == ["effects", "workshop"] and len(parts_) >= 4:
                    nm = "ws:" + parts_[3]   # third-party effect (own GLSL)
                vis = bool(uv(ef.get("visible", True), props))
                sh = shader_names(assets, f) if assets.has(f) else None
                if sh is None:
                    missing.add(f)
                ent = {"name": nm, "file": f, "visible": vis, "shaders": sh or [],
                       "where": assets.where(f)}
                im["effects"].append(ent)
                if vis:
                    effects_used[nm] = effects_used.get(nm, 0) + 1
                if nm.startswith("ws:") or nm not in stock_fx or not f.startswith("effects/"):
                    custom.add("fx:" + f)
            images.append(im)
        elif o.get("particle") not in (None, "None", ""):
            kinds["particle"] = kinds.get("particle", 0) + 1
            pf = o["particle"]
            pd = {"name": str(o.get("name")), "file": pf if isinstance(pf, str) else "<inline>",
                  "origin": vec(o.get("origin"), props, 3, [0, 0, 0])}
            try:
                pj = assets.json(pf) if isinstance(pf, str) else pf
                pd["maxcount"] = pj.get("maxcount")
                pd["emitters"] = [e.get("name") for e in (pj.get("emitter") or [])]
                pd["inits"] = [e.get("name") for e in (pj.get("initializer") or [])]
                pd["ops"] = [e.get("name") for e in (pj.get("operator") or [])]
                pd["renderer"] = [e.get("name") for e in (pj.get("renderer") or [])]
                pd["children"] = len((pj.get("children") or []))
                pm = pj.get("material")
                pd["material"] = pm
                if pm and assets.has(pm):
                    mt = assets.json(pm)
                    p0 = (mt.get("passes") or [{}])[0]
                    pd["blend"] = p0.get("blending")
                    pd["shader"] = p0.get("shader")
                    if pd["shader"] not in PARTICLE_SHADERS:
                        custom.add("particle:" + str(pd["shader"]))
                    t0 = (p0.get("textures") or [None])[0]
                    pd["tex"] = t0
                    if isinstance(t0, str) and not tex_ok(assets, t0):
                        missing.add(t0)
                elif pm:
                    missing.add(pm)
            except Exception as e:
                pd["error"] = str(e)
            particles.append(pd)
        elif "sound" in o:
            kinds["sound"] = kinds.get("sound", 0) + 1
        elif "text" in o:
            kinds["text"] = kinds.get("text", 0) + 1
        elif "light" in o:
            kinds["light"] = kinds.get("light", 0) + 1
        elif "model" in o:
            kinds["model3d"] = kinds.get("model3d", 0) + 1
        else:
            kinds["group/other"] = kinds.get("group/other", 0) + 1
    res.update(fbref=sorted(fbref), compose=sorted(compose), lit=sorted(lit), kinds=kinds, images=images, particles=particles, effects=effects_used,
               missing=sorted(missing), custom_shaders=sorted(custom), puppets=puppets,
               user_props=sorted(props.keys()))
    res["verdict"], res["reasons"] = verdict(res)
    if pk:
        pk.close()
    return res


def verdict(r):
    why = []
    if r.get("custom_shaders"):
        why.append("custom shaders: " + ",".join(r["custom_shaders"][:4]))
    if r.get("compose"):
        why.append("framebuffer layers: " + ",".join(r["compose"]))
    if r.get("fbref"):
        why.append("samples render target " + ",".join(r["fbref"]))
    if r.get("lit"):
        why.append("lighting/normal-map image layers (%d)" % len(r["lit"]))
    hard = [e for e in r["effects"] if e not in EFFECTS_EASY]
    if hard:
        why.append("effects beyond easy set: " + ",".join(sorted(hard)))
    if r["kinds"].get("model3d") or r["kinds"].get("light"):
        why.append("3D/light objects")
    if r.get("puppets"):
        why.append("puppet (skeletal) layers")
    if r.get("bloom"):
        why.append("bloom")
    if r["missing"]:
        why.append("unresolvable: " + ",".join(r["missing"][:3]))
    return ("needs-shaders" if why else "2D-OK"), why


def cmd_scene(args):
    as_json = "--json" in args
    args = [a for a in args if a != "--json"]
    r = analyze_scene(args[0])
    if as_json:
        print(json.dumps(r, indent=1, default=str))
        return
    print("%s  %s  type=%s  pkg=%s" % (r["id"], r["title"], r["type"], r.get("pkg")))
    if "error" in r:
        print("  ERROR", r["error"])
        return
    print("  projection %s  clear=%s  cameraparallax=%s shake=%s bloom=%s" % (
        r["proj"], r["clearcolor"], r["camera_parallax"], r["camera_shake"], r["bloom"]))
    print("  objects:", r["kinds"])
    for im in r["images"]:
        print("  image %-28s org=%s scl=%s size=%s a=%.2f vis=%s blend=%s tex=%s sh=%s" % (
            im["name"][:28], [round(x) for x in im["origin"][:2]],
            [round(x, 2) for x in im["scale"][:2]], [round(x) for x in im["size"]],
            im["alpha"], im["visible"], im["blend"], im["tex"], im["shader"]))
        for e in im["effects"]:
            print("      fx %-22s vis=%s via=%s shaders=%s" % (
                e["name"], e["visible"], e["where"], ",".join(e["shaders"])))
    for p in r["particles"]:
        print("  particle %-20s file=%s max=%s emit=%s init=%s ops=%s tex=%s" % (
            p["name"][:20], p["file"], p.get("maxcount"), p.get("emitters"),
            p.get("inits"), p.get("ops"), p.get("tex")))
    print("  effects used:", r["effects"])
    print("  unresolved:", r["missing"])
    print("  custom shaders:", r["custom_shaders"])
    print("  VERDICT:", r["verdict"], r["reasons"])


def main():
    cmds = {"list": cmd_list, "unpkg": cmd_unpkg, "tex": cmd_tex, "scene": cmd_scene}
    if len(sys.argv) < 3 or sys.argv[1] not in cmds:
        print(__doc__)
        return 2
    cmds[sys.argv[1]](sys.argv[2:])


if __name__ == "__main__":
    sys.exit(main() or 0)
