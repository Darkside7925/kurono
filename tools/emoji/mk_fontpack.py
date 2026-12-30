#!/usr/bin/env python3
"""mk_fontpack.py OUTDIR: build EMOJI.PAK and FALLBK.PAK from the free fonts installed on this PC.

EMOJI.PAK: Noto Color Emoji pictures scaled to 64x64 premultiplied ARGB, LZ4 block each, with a sorted
sequence index and the Unicode names for the picker. Read by src/ui/emoji.cpp.
FALLBK.PAK: the outline fonts used for characters the interface fonts do not have, each with the ranges
it adds, so a font is only read when one of its characters is drawn. Read by src/ui/font_fallback.cpp.
Needs (Debian): fonts-noto-color-emoji fonts-noto-core fonts-droid-fallback fonts-dejavu-core fonts-nanum
unicode-data unicode-cldr-core python3-fonttools python3-lz4 python3-pil."""
import io, os, re, struct, sys

NOTO = '/usr/share/fonts/truetype/noto/'
EMOJI_TTF = NOTO + 'NotoColorEmoji.ttf'
TEST = '/usr/share/unicode/emoji/emoji-test.txt'
DATA = '/usr/share/unicode/emoji/emoji-data.txt'
KEYWORDS = '/usr/share/unicode/cldr/common/annotations/en.xml'    # unicode-cldr-core, optional
PX = 64

SCRIPTS = ['Arabic', 'Hebrew', 'Thai', 'Lao', 'Devanagari', 'Bengali', 'Gurmukhi', 'Gujarati', 'Oriya',
           'Tamil', 'Telugu', 'Kannada', 'Malayalam', 'Sinhala', 'Khmer', 'Myanmar', 'Georgian', 'Armenian',
           'Ethiopic', 'Thaana', 'Syriac', 'NKo', 'Cherokee', 'CanadianAboriginal', 'Tifinagh', 'Vai',
           'Adlam', 'OlChiki', 'Yi', 'Mongolian', 'Javanese', 'Balinese', 'Sundanese', 'Cham', 'TaiTham']
FALLBACK = [('DejaVuSans', '/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf'),
            ('NotoSansSymbols2', NOTO + 'NotoSansSymbols2-Regular.ttf'),
            ('NotoSansSymbols', NOTO + 'NotoSansSymbols-Regular.ttf'),
            ('NotoSansMath', NOTO + 'NotoSansMath-Regular.ttf'),
            ('NotoSans', NOTO + 'NotoSans-Regular.ttf')] + \
           [('NotoSans' + s, NOTO + 'NotoSans%s-Regular.ttf' % s) for s in SCRIPTS] + \
           [('NanumGothic', '/usr/share/fonts/truetype/nanum/NanumGothic.ttf'),     # hangul
            ('DroidSansFallback', '/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf')]


def ranges(cps):
    out = []
    for c in sorted(cps):
        if out and c == out[-1][1] + 1:
            out[-1][1] = c
        else:
            out.append([c, c])
    return out


def build_fallback(path):
    from fontTools.ttLib import TTFont
    seen = set(range(0, 0x7f))
    fonts = []
    for name, file in FALLBACK:
        if not os.path.exists(file):
            print('  fallback font missing:', file)
            continue
        cmap = TTFont(file, lazy=True).getBestCmap()
        adds = set(cmap) - seen
        if not adds:
            continue
        seen |= adds
        fonts.append((name, open(file, 'rb').read(), ranges(adds)))
    n = len(fonts)
    head = 16 + 40 * n
    rtab = b''
    ents = []
    for name, data, rg in fonts:
        ents.append([name, len(rtab) // 8 + 0, len(rg), len(data)])
        rtab += b''.join(struct.pack('<II', a, b) for a, b in rg)
    off = (head + len(rtab) + 4095) & ~4095
    body = b''
    recs = b''
    for (name, ridx, rn, ln), (_, data, _r) in zip(ents, fonts):
        recs += struct.pack('<24sIIII', name.encode()[:23], off + len(body), ln, ridx, rn)
        body += data + b'\0' * (-len(data) % 4096)
    blob = struct.pack('<4sIII', b'KFNT', 1, n, len(rtab) // 8) + recs + rtab
    blob += b'\0' * (off - len(blob)) + body
    open(path, 'wb').write(blob)
    print('  FALLBK.PAK: %d fonts, %d ranges, %d characters, %d KB' % (n, len(rtab) // 8, len(seen), len(blob) // 1024))


def emoji_presentation():
    out = set()
    for line in open(DATA, encoding='utf-8'):
        m = re.match(r'([0-9A-F]+)(?:\.\.([0-9A-F]+))?\s*;\s*Emoji_Presentation\b', line)
        if m:
            a = int(m.group(1), 16)
            out.update(range(a, int(m.group(2) or m.group(1), 16) + 1))
    return out


def sequences():
    """(codepoints without fe0f) -> (name, group, order) for every fully qualified emoji and component"""
    out = {}
    group = 0
    groups = []
    order = 0
    for line in open(TEST, encoding='utf-8'):
        if line.startswith('# group:'):
            groups.append(line.split(':', 1)[1].strip())
            group = len(groups) - 1
            continue
        m = re.match(r'([0-9A-F ]+?)\s*;\s*(fully-qualified|component)\s*#\s*\S+\s+E[\d.]+\s+(.*)', line.rstrip('\n'))
        if not m:
            continue
        cps = tuple(c for c in (int(x, 16) for x in m.group(1).split()) if c != 0xFE0F)
        if cps and cps not in out:
            out[cps] = (m.group(3), group, order)
            order += 1
    return out, groups


def keywords():
    """character (without fe0f) -> the cldr english search words"""
    out = {}
    if not os.path.exists(KEYWORDS):
        print('  no cldr annotations: the picker searches names only')
        return out
    import xml.etree.ElementTree as ET
    for path in (KEYWORDS, KEYWORDS.replace('annotations/', 'annotationsDerived/')):
        if not os.path.exists(path):
            continue
        for a in ET.parse(path).getroot().iter('annotation'):
            if a.get('type') != 'tts' and a.text:
                out.setdefault(a.get('cp').replace('\ufe0f', ''), [w.strip() for w in a.text.split('|')])
    return out


def build_emoji(path):
    from fontTools.ttLib import TTFont
    from PIL import Image
    import lz4.block
    f = TTFont(EMOJI_TTF)
    cmap = f.getBestCmap()
    pictures = f['CBDT'].strikeData[0]
    ligs = {}
    for lk in f['GSUB'].table.LookupList.Lookup:
        for st in lk.SubTable:
            if lk.LookupType == 7:
                st = st.ExtSubTable
            if hasattr(st, 'ligatures'):
                for first, lst in st.ligatures.items():
                    for l in lst:
                        ligs.setdefault((first,) + tuple(l.Component), l.LigGlyph)

    def shape(cps):
        g = [cmap.get(c) for c in cps]
        if None in g:
            return None
        while len(g) > 1:
            for n in range(len(g), 1, -1):
                hit = next((i for i in range(0, len(g) - n + 1) if tuple(g[i:i + n]) in ligs), None)
                if hit is not None:
                    g[hit:hit + n] = [ligs[tuple(g[hit:hit + n])]]
                    break
            else:
                return None
        return g[0]

    names, groups = sequences()
    present = emoji_presentation()
    for c in cmap:
        if (c >= 0x1F000 or c in present) and (c,) not in names:
            names[(c,)] = ('', 255, 0xFFFF)
    packed = {}
    entries = []
    missing = 0
    for cps, (name, group, order) in names.items():
        glyph = shape(cps)
        if glyph is None or glyph not in pictures:
            missing += 1
            continue
        if glyph not in packed:
            bm = pictures[glyph]
            bm.ensureDecompiled() if hasattr(bm, 'ensureDecompiled') else None
            im = Image.open(io.BytesIO(bm.imageData)).convert('RGBA').convert('RGBa')
            w, h = im.size
            s = PX / max(w, h)
            im = im.resize((max(1, round(w * s)), max(1, round(h * s))), Image.LANCZOS)
            canvas = Image.new('RGBa', (PX, PX), (0, 0, 0, 0))
            canvas.paste(im, ((PX - im.size[0]) // 2, (PX - im.size[1]) // 2))
            raw = bytearray(canvas.tobytes())
            for i in range(0, len(raw), 4):          # rgba -> bgra, and colour never above alpha
                r, g, b, a = raw[i:i + 4]
                raw[i:i + 4] = bytes((min(b, a), min(g, a), min(r, a), a))
            packed[glyph] = lz4.block.compress(bytes(raw), mode='high_compression', compression=12, store_size=False)
        flags = 0
        if len(cps) > 1 or cps[0] in present:
            flags |= 1                               # drawn as a picture without fe0f
        if any(0x1F3FB <= c <= 0x1F3FF for c in cps):
            flags |= 2                               # skin tone variant: the picker lists the plain one
        if group == 255 or (len(cps) == 1 and 0x1F3FB <= cps[0] <= 0x1F3FF):
            flags |= 4                               # not in the picker
        entries.append((cps, glyph, name, flags, group if group < len(groups) else 255, order))
    entries.sort(key=lambda e: e[0])
    words = keywords()
    pool = []
    name_blob = bytearray()
    recs = []
    for cps, glyph, name, flags, group, order in entries:
        recs.append((len(pool), len(cps), flags, group, glyph, len(name_blob), order))
        pool.extend(cps)
        extra = [w for w in words.get(''.join(map(chr, cps)), []) if w not in name]
        name_blob += '|'.join([name] + extra).encode('utf-8') + b'\0'
    HEAD = 48
    ent_off = HEAD
    pool_off = ent_off + 20 * len(recs)
    name_off = pool_off + 4 * len(pool)
    data_off = (name_off + len(name_blob) + 15) & ~15
    data = bytearray()
    where = {}
    for glyph, blob in packed.items():
        where[glyph] = (data_off + len(data), len(blob))
        data += blob
    body = bytearray()
    for pi, ln, flags, group, glyph, no, order in recs:
        off, dl = where[glyph]
        body += struct.pack('<IBBBBIHHI', off, ln, flags, group, 0, pi, order & 0xFFFF, dl, no)
    head = struct.pack('<4sIIIIIIIIIII', b'KEMJ', 1, len(recs), PX, ent_off, pool_off, len(pool), name_off,
                       len(name_blob), data_off, data_off + len(data), max(len(b) for b in packed.values()))
    blob = head + bytes(body) + struct.pack('<%dI' % len(pool), *pool) + bytes(name_blob)
    blob += b'\0' * (data_off - len(blob)) + bytes(data)
    open(path, 'wb').write(blob)
    print('  EMOJI.PAK: %d sequences, %d pictures, %d without a picture, index %d KB, %d KB' %
          (len(recs), len(packed), missing, (name_off) // 1024, len(blob) // 1024))


if __name__ == '__main__':
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    build_fallback(os.path.join(out, 'FALLBK.PAK'))
    build_emoji(os.path.join(out, 'EMOJI.PAK'))
