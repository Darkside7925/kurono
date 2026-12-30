// keyboard layouts: the setting is ui.conf kbd.layout. the kernel text path uses a table per
// layout for the main block, with altgr for extra ascii symbols; accented letters are not typed
// there yet. wayland clients get a full compiled xkb keymap for apps started after the change.
#pragma once
#include "../kernel/types.h"
#include "key_layouts_list.inc"

namespace KeyLayouts {

struct Layout { const char* id; const char* name; };
// the list the settings page offers (shared by the kernel and ring-3 builds).
static const Layout kLayouts[] = { KEY_LAYOUT_LIST };
static const int kLayoutCount = (int)(sizeof(kLayouts) / sizeof(kLayouts[0]));

#ifndef KUI_BACKEND_WAYLAND
// index into kLayouts of the active layout (re-read when ui.conf changes).
int  Current();
// the ascii char for a key under the active layout. returns -1 when the
// layout has no opinion (the caller keeps its own us mapping), 0 for a key
// with no ascii form on this layout.
int  MapChar(int key, bool shift, bool caps, bool altgr);
// the compiled xkb keymap for wayland clients, page aligned and nul
// terminated; len includes the nul. null means: use the built-in us one.
const uint8_t* WaylandKeymap(uint32_t* len);
#endif

}  // namespace KeyLayouts

// end of file.
