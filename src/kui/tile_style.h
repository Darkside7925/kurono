#pragma once
#include <stdint.h>

namespace TileArt {
enum Style { Original, Gradient, Flat, Line, Stamp, Block };
struct StyleData {
    uint32_t style, edge, card, text, focus, ink, apps[8], glyph[8];
};
constexpr int side = 112;
constexpr int folder = 15;   // one past the last AppIcons id
inline int slot(int id) {
    static const uint8_t slots[] = {1,0,3,7,2,4,2,6,0,4,0,5,7,6,0};
    return (unsigned)id < sizeof(slots) ? slots[id] : 0;
}
}
