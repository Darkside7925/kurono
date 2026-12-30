// the full-screen error renderer shared by a red kernel panic and a blue driver error. it draws
// straight into a linear framebuffer with its own primitives and vga font, with no heap, locks,
// compositor or gpu driver. the screen is plain text now.
#pragma once
#include "types.h"

namespace KScreen {

struct Fb {
    uint64_t addr;     // a kernel-mapped linear framebuffer
    uint32_t pitch, width, height;
    uint8_t  bpp;      // 16, 24 or 32
};

enum Tone : uint8_t { TONE_BLUE = 0, TONE_RED = 1 };

struct Screen {
    Tone        tone;
    const char* headline;        // one plain sentence
    const char* body;            // optional, wrapped; "\n" starts a new paragraph
    const char* code;            // "K-DRV-0104"
    const char* tech;            // small grey details after the code
    int         progress;        // < 0: none; else the spinner phase
    const char* progress_text;   // "Restarting the driver, attempt 1 of 2"
    const char* const* choices;  // button labels
    int         nchoices;
    int         selected;        // keyboard focus among the choices
    int         countdown;       // < 0: none; else "Restarting in N seconds"
};

void InitScreen(Screen& s);
// draw the whole screen. cheap enough to call every 100 ms for the spinner.
void Draw(const Fb& fb, const Screen& s);
// redraw only the spinner / countdown line (no full clear, no flicker).
void DrawProgress(const Fb& fb, const Screen& s);

// a plain text console on the screen's colour: the last `n` lines, then the
// input line with a cursor. for the error screen's "Open terminal".
void DrawConsole(const Fb& fb, Tone tone, const char* const* lines, int n, const char* input);

// the recovery screens: a calm dark page, a title, an optional one-line
// subtitle, and big rows (label + a grey second line); `sel` is the
// highlighted row, `hint` a small line at the bottom.
struct MenuItem { const char* label; const char* sub; };
void DrawMenu(const Fb& fb, const char* title, const char* subtitle,
              const MenuItem* items, int n, int sel, const char* hint);

// text mode (panic, driver error, recovery): a plain grid of 8x16 vga cells at the
// font's natural size or 2x on a high resolution screen, with no heap, locks or float.
// flat dark red or dark blue, light grey text, left aligned, inverse "KURONO" block only.
constexpr uint32_t PANIC_BG = 0x6E0000;
constexpr uint32_t BLUE_BG  = 0x0A1C6E;
constexpr uint32_t TEXT_FG  = 0xE8E8E8;
struct Text {
    Fb fb;
    uint32_t bg, fg;
    int scale;        // 1 or 2
    int cols, rows;   // the grid
    int x0, y0;       // pixel origin of cell (0, 0)
};
// pick the grid for fb. draws nothing.
void TextInit(Text& t, const Fb& fb, uint32_t bg, uint32_t fg);
// fill the whole screen with bg, edge to edge.
void TextClear(const Text& t);
// draw s from (col, row), each cell with its background (inverse swaps the
// colours), clipped at the right edge. returns the column after it.
int  TextPut(const Text& t, int col, int row, const char* s, bool inverse = false, int n = -1);
// clear one row to bg.
void TextClearRow(const Text& t, int row);
// word wrap s into lines of at most `width` cells from (col, row); "\n"
// starts a new line. returns the row after the last line.
int  TextWrap(const Text& t, int col, int row, const char* s, int width);

// "K-<area>-<nnnn>" with nnnn as 4 hex digits. out holds 16 bytes.
void FormatStopCode(char* out, const char* area, uint32_t number);
// the stop code for a kernel panic code from panic.h: cpu exceptions are
// K-KRN-00<vector>, kernel subsystem codes map to MEM/SCH/DRV/KRN.
void PanicStopCode(uint32_t stop_code, char* out);

}  // namespace KScreen

// end of file.
