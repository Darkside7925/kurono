#pragma once
#include "../kernel/types.h"

namespace ThemeWall {
void Fill(uint32_t* pixels, int w, int h);
// defer: nothing needs the pixels now (a live picture covers the screen): do
// not build them
void Update(uint32_t*& pixels, int w, int h, size_t& bytes, int& rows, bool& image, uint32_t& revision, bool defer = false);
void Override();
// the wallpaper the user picked over this theme's own stays, also when the theme is only
// just being set up at the start.
void KeepPicked();
bool Prepare(const char* id, bool dark, int w, int h);   // load a coming theme's picture on another cpu
void SetPreload(bool on);
}
