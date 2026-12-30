// the text dump is on only when /tmp/.kui-text exists at the app's first frame.
// each frame's strings and their boxes become a small file, written when it
// changes; the canvas does it, so apps need nothing.
#pragma once
#include <stdint.h>

namespace kui {
namespace uitext {

extern bool g_on;                        // this frame is being written down
void Begin(int w, int h);                // a frame starts (checks the switch once)
void End(int slot, const char* title);   // write it if it changed
void Text(int x, int y, int w, int h, const char* s);
void Box(int x, int y, int w, int h);

}  // namespace uitext
}  // namespace kui

// end of file.
