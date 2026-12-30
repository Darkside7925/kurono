import re, sys
DATA = '/usr/share/unicode/emoji/emoji-data.txt'
def load(prop):
    s = set()
    for line in open(DATA, encoding='utf-8'):
        m = re.match(r'([0-9A-F]+)(?:\.\.([0-9A-F]+))?\s*;\s*(\w+)', line)
        if m and m.group(3) == prop:
            s.update(range(int(m.group(1), 16), int(m.group(2) or m.group(1), 16) + 1))
    return {c for c in s if c >= 0xA9}
def ranges(cps):
    out = []
    for c in sorted(cps):
        if out and c == out[-1][1] + 1: out[-1][1] = c
        else: out.append([c, c])
    return out
def table(name, r):
    t = 'static const uint32_t %s[][2] = {\n' % name
    for i in range(0, len(r), 6):
        t += '    ' + ' '.join('{0x%X,0x%X},' % tuple(x) for x in r[i:i+6]) + '\n'
    return t + '};\n'
a, b = ranges(load('Emoji')), ranges(load('Emoji_Presentation'))
print('#pragma once\n// generated from unicode emoji-data.txt 15.1 (Unicode licence v3), do not edit by hand')
print('#include "../kernel/types.h"\n')
print(table('EMOJI_ANY', a))
print(table('EMOJI_PRES', b), end='')
