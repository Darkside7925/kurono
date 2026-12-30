#pragma once
#include "theme.h"
#include "../kui/tile_style.h"

inline TileArt::StyleData ThemeTiles() {
    if (!Theme::Active()) return {};
    const auto& t = Theme::Cur();
    const auto& p = Theme::C();
    TileArt::StyleData data = {};
    data.style = 1 + (int)t.icons;
    data.edge = p.edge;
    data.card = p.card;
    data.text = p.text;
    data.focus = p.focus;
    data.ink = t.icons == Theme::Icons::Flat ? p.iconInk : 0xffffffff;
    for (int i = 0; i < 8; ++i) {
        data.apps[i] = t.app_color[i];
        data.glyph[i] = t.app_ink[i];
    }
    return data;
}
