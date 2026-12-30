// recovery_ui: drawing for the full-screen Kurono Recovery environment. a dark
// page, one accent colour, rounded rows, the 8x16 vga font at an integer scale. it
// draws straight into the firmware framebuffer: no compositor, no gpu driver, no heap.
#pragma once
#include "../kernel/types.h"
#include "../kernel/kscreen.h"

namespace RUi {

struct Item { const char* label; const char* sub; };
// one wrapped text line of a pane; tag is 0 or one of the TAG_ colours
struct Line { const char* s; int n; uint8_t tag; };
enum Tag : uint8_t { TAG_NONE = 0, TAG_OK = 1, TAG_DIM = 2, TAG_WARN = 3, TAG_ACCENT = 4, TAG_ERR = 5 };

// false when the framebuffer depth is not 16, 24 or 32 bpp
bool Init(const KScreen::Fb& fb);
// text columns of a pane, for wrapping a document before drawing it
int  Cols();
// clear the screen, draw "Kurono Recovery" and the page name under it
void Begin(const char* crumb);
// a wrapped dim paragraph under the header; moves the content top down
void Para(const char* text);
// rounded rows from the content top; *top is adjusted so sel stays visible
void List(const Item* it, int n, int sel, int* top);
// a rounded panel of text lines from the content top, `top` = first line
void Pane(const Line* l, int n, int top);
// a one line input box with a cursor
void Input(const char* text);
// rows or lines the last List/Pane could show
int  Visible();
// the small hint line at the bottom
void Hint(const char* s);

}  // namespace RUi

// end of file.
