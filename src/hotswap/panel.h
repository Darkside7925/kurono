#pragma once
#include <stdint.h>
// the small panel at the top of the screen says what a kernel swap does and has one button.
// It is not modal, so the user goes on working until the programs close.
namespace HotPanel {
enum Kind { NONE = 0, BUSY = 1, GOOD = 2, BAD = 3 };
// from any process. secs: how long it stays, 0 = until the next call. total_ms > 0: the line fills
// up over that time.
void Show(Kind k, const char* title, const char* text, const char* button, uint32_t secs, uint32_t total_ms);
void Hide();
bool Pressed();                       // the button, once
bool OnScreen();                      // drawn at least once since Show

bool IsActive();                      // gui process from here on
void Render();
bool HandleClick(int mx, int my);
}
