#!/usr/bin/env python3
# builds src/assets/keymaps/keymaps.bin (compiled xkb keymaps for the wayland
# server) and src/system/key_layouts_{list,tables}.inc (the offered layouts and
# the kernel's ascii tables) from the xkb data Kurono ships
# (src/assets_xkb.tar), through libxkbcommon.so.0.
#
# keymaps.bin, little endian: u32 magic 'KMP2', u32 count, then count entries
# of { char name[8], u32 offset[4], u32 length[4] }, then the parts. a keymap
# is its four parts joined (keycodes, types, compat, symbols with the trailing
# nul); equal parts are stored once.
import ctypes as C, os, struct, sys, tarfile, tempfile

# id, xkb layout, xkb variant, name on screen
LAYOUTS = [
    ("us", "us", "", "English (US)"), ("gb", "gb", "", "English (UK)"),
    ("de", "de", "", "German"), ("fr", "fr", "", "French"),
    ("es", "es", "", "Spanish"), ("it", "it", "", "Italian"),
    ("dvorak", "us", "dvorak", "English (Dvorak)"), ("colemak", "us", "colemak", "English (Colemak)"),
    ("ie", "ie", "", "Irish"), ("latam", "latam", "", "Spanish (Latin America)"),
    ("pt", "pt", "", "Portuguese"), ("br", "br", "", "Portuguese (Brazil)"),
    ("ca", "ca", "", "French (Canada)"), ("be", "be", "", "Belgian"),
    ("nl", "nl", "", "Dutch"), ("at", "at", "", "German (Austria)"),
    ("ch", "ch", "", "German (Switzerland)"), ("ch_fr", "ch", "fr", "French (Switzerland)"),
    ("dk", "dk", "", "Danish"), ("no", "no", "", "Norwegian"),
    ("se", "se", "", "Swedish"), ("fi", "fi", "", "Finnish"),
    ("is", "is", "", "Icelandic"), ("ee", "ee", "", "Estonian"),
    ("lv", "lv", "", "Latvian"), ("lt", "lt", "", "Lithuanian"),
    ("pl", "pl", "", "Polish"), ("cz", "cz", "", "Czech"),
    ("sk", "sk", "", "Slovak"), ("hu", "hu", "", "Hungarian"),
    ("si", "si", "", "Slovenian"), ("hr", "hr", "", "Croatian"),
    ("ro", "ro", "", "Romanian"), ("tr", "tr", "", "Turkish"),
]
# evdev codes of the 47 keys of the main block, the order of kKeys in key_layouts.cpp
KEYS = [41] + list(range(2, 14)) + list(range(16, 28)) + [43] + list(range(30, 41)) + list(range(44, 54))
DEAD = {0xfe50: "`", 0xfe52: "^", 0xfe53: "~"}

class Names(C.Structure):
    _fields_ = [(n, C.c_char_p) for n in ("rules", "model", "layout", "variant", "options")]

root = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../..")
x = C.CDLL("libxkbcommon.so.0")
x.xkb_context_new.restype = C.c_void_p
x.xkb_context_include_path_append.argtypes = [C.c_void_p, C.c_char_p]
x.xkb_keymap_new_from_names.restype = C.c_void_p
x.xkb_keymap_new_from_names.argtypes = [C.c_void_p, C.POINTER(Names), C.c_int]
x.xkb_keymap_get_as_string.restype = C.c_char_p
x.xkb_keymap_get_as_string.argtypes = [C.c_void_p, C.c_int]
x.xkb_keymap_key_get_syms_by_level.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32, C.c_uint32,
                                               C.POINTER(C.POINTER(C.c_uint32))]
x.xkb_keymap_num_levels_for_key.restype = C.c_uint32
x.xkb_keymap_num_levels_for_key.argtypes = [C.c_void_p, C.c_uint32, C.c_uint32]
x.xkb_keysym_to_utf32.restype = C.c_uint32
x.xkb_keysym_to_utf32.argtypes = [C.c_uint32]

def ascii_of(km, key, level):
    if level >= x.xkb_keymap_num_levels_for_key(km, key + 8, 0):
        return "\x01"
    p = C.POINTER(C.c_uint32)()
    if x.xkb_keymap_key_get_syms_by_level(km, key + 8, 0, level, C.byref(p)) != 1:
        return "\x01"
    if p[0] in DEAD:
        return DEAD[p[0]]
    u = x.xkb_keysym_to_utf32(p[0])
    return chr(u) if 32 <= u < 127 else "\x01"

def cstr(row):
    out = ""
    esc = False
    for ch in row:
        if ch == "\x01":
            out += "\\x01"; esc = True; continue
        if esc and ch in "0123456789abcdefABCDEF":
            out += '" "'
        esc = False
        if ch in '"\\':
            out += "\\"
        out += ch
    return '"' + out + '"'

parts, part_at, entries, rows = [], {}, [], []
with tempfile.TemporaryDirectory() as tmp:
    with tarfile.open(os.path.join(root, "src/assets_xkb.tar")) as t:
        t.extractall(tmp, filter="data")
    ctx = x.xkb_context_new(1)                       # no default include paths
    assert x.xkb_context_include_path_append(ctx, os.path.join(tmp, "xkb").encode()) == 1
    off = 0
    blob = b""
    for lid, lay, var, name in LAYOUTS:
        assert len(lid) < 8
        km = x.xkb_keymap_new_from_names(ctx, C.byref(Names(b"evdev", b"pc105", lay.encode(), var.encode(), b"")), 0)
        assert km, lid
        text = x.xkb_keymap_get_as_string(km, 1) + b"\0"
        cuts = [0] + [text.index(m) for m in (b"xkb_types", b"xkb_compatibility", b"xkb_symbols")] + [len(text)]
        e = []
        for a, b in zip(cuts, cuts[1:]):
            s = text[a:b]
            if s not in part_at:
                part_at[s] = len(blob)
                blob += s
            e.append((part_at[s], len(s)))
        entries.append((lid, e))
        rows.append([ "".join(ascii_of(km, k, lv) for k in KEYS) for lv in (0, 1, 2) ])

head = 8 + 40 * len(entries)
out = struct.pack("<II", 0x32504D4B, len(entries))
for lid, e in entries:
    out += struct.pack("<8s4I4I", lid.encode(), *[head + o for o, _ in e], *[n for _, n in e])
out += blob
open(os.path.join(root, "src/assets/keymaps/keymaps.bin"), "wb").write(out)

note = "// made by tools/keymaps/gen_keymaps.py, do not edit\n"
with open(os.path.join(root, "src/system/key_layouts_list.inc"), "w") as f:
    f.write(note + "#define KEY_LAYOUT_IDS \"%s\"\n" % ",".join(l[0] for l in LAYOUTS))
    f.write("#define KEY_LAYOUT_LIST \\\n")
    f.write("".join('    { "%s", "%s" }, \\\n' % (l[0], l[3]) for l in LAYOUTS))
    f.write("\n")
with open(os.path.join(root, "src/system/key_layouts_tables.inc"), "w") as f:
    f.write(note)
    for i, l in enumerate(LAYOUTS):
        if i == 0:
            f.write("    { nullptr, nullptr, nullptr },   // us: the driver's own map\n")
            continue
        f.write("    { %s,   // %s\n      %s,\n      %s },\n" % (cstr(rows[i][0]), l[0], cstr(rows[i][1]), cstr(rows[i][2])))
print(len(out), "bytes,", len(entries), "layouts")
