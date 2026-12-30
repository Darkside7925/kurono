#pragma once
// these are flat vector app icons drawn in code. one Draw renders a glyph into a
// size by size box, and the tile stays with the caller.
#include "../kernel/types.h"

namespace AppIcons {

// stable id per app/desktop entry. GENERIC is the catch-all fallback.
enum Id {
    TERMINAL = 0,
    FILES,
    CALCULATOR,
    EDITOR,
    SETTINGS,
    BROWSER,
    TASKS,
    MEDIA,
    HOME,
    FIREFOX,
    GENERIC,
    CLOCK,         // drawn in code, not in the icon blob.
    STORE,         // drawn in code: a shopping bag
    CAMERA,        // drawn in code
    DEBUGMODE      // drawn in code: a flask
};

// paint the icon for `id` centered inside the box at (x,y) of side `size`. all
// internal geometry is derived from `size` so a single source draws at any
// scale. uses graphics primitives only (no fonts), so it never depends on the
// glyph cache.
void Draw(int id, int x, int y, int size);

// map an app/desktop entry name (e.g. "Terminal", "File Browser", "Media
// Player") to an Id by a short prefix test. returns GENERIC when nothing
// matches.
int IdForName(const char* n);

} // namespace AppIcons
// end of file.
