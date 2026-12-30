#pragma once
#include "theme.h"

namespace ThemeShell {
void Surface(int x, int y, int w, int h, int alpha);
void Label(int x, int y, int width, float px, const char* text, uint32_t ink,
           int face = 0, bool center = false, bool caps = false);
void DesktopTile(int id, int x, int y, int size, int baseline, const char* name, bool selected);
constexpr int LAUNCH_SEARCH = 14;   // past the start menu's rows
int Launcher(int w, int h, int mx, int my, int alpha);
void Toast(int x, int y, int w, int h, int kind, const char* title, const char* body, int alpha);
}
