#pragma once
// a vt100 and xterm screen emulator: a cell grid fed by a byte stream.

#include "../kernel/types.h"

// the grid follows the window: these only bound it, the cells are allocated for the real size
#define VT_MAXC 1024
#define VT_MAXR 400
#define VT_SCROLLBACK 400
#define VT_SYNC_MS 150

enum {
    VA_BOLD = 1, VA_DIM = 2, VA_ITALIC = 4, VA_UNDER = 8, VA_INVERSE = 16, VA_STRIKE = 32, VA_HIDDEN = 64,
    VA_WRAP = 128          // on a row's last cell: the line goes on in the next row (for copying)
};

// special keys the terminal app maps its own key codes onto, so the xterm encodings live (and are tested) here
enum VtKey {
    VK_UP = 1, VK_DOWN, VK_RIGHT, VK_LEFT, VK_HOME, VK_END, VK_INS, VK_DEL, VK_PGUP, VK_PGDN,
    VK_F1, VK_F2, VK_F3, VK_F4, VK_F5, VK_F6, VK_F7, VK_F8, VK_F9, VK_F10, VK_F11, VK_F12,
    VK_ENTER, VK_BS, VK_TAB, VK_BTAB, VK_ESC
};
enum VtMod { VM_SHIFT = 1, VM_CTRL = 2, VM_ALT = 4 };          // same bits as kui::Mod
enum VtMouseKind { VMK_PRESS = 0, VMK_RELEASE, VMK_MOVE, VMK_WHEEL };

struct VtCell {
    uint32_t cp;      // unicode codepoint, 0 or ' ' = blank
    uint32_t fg;      // 0xAARRGGBB, already resolved
    uint32_t bg;
    uint8_t  attr;
};

class Vt {
public:
    Vt() = default;
    Vt(const Vt&) = delete;
    ~Vt() { Release(); }
    bool Init(int cols, int rows, uint32_t def_fg, uint32_t def_bg);   // false: no memory for any grid
    void Release();                                                    // for an owner that does not delete
    // bytes this terminal holds, the object and its cells
    size_t Bytes() const { return sizeof(Vt) + (mem_ ? block_bytes(cap_c_, cap_r_) : 0); }
    void SetDefaults(uint32_t def_fg, uint32_t def_bg);
    void Resize(int cols, int rows);
    void Feed(const uint8_t* d, int n);
    int  TakeReply(uint8_t* out, int max);     // bytes the terminal must send back to the program

    // synchronized output (dec mode 2026): while set the cells below come from a snapshot taken when the
    // frame began, so a half drawn frame is never presented. the app feeds the clock; a lost reset
    // lets go after VT_SYNC_MS.
    void SetNow(uint32_t ms) { now_ms_ = ms; clock_ = true; }
    bool Tick(uint32_t ms);                    // true when a held frame was released by the timeout
    bool SyncHeld() const { return sync_; }

    // input encoders: bytes to write to the pty, 0 = nothing to send. mods are VtMod bits, col/row 0-based.
    int  EncodeKey(uint8_t* out, int vk, int mods) const;
    int  EncodeChar(uint8_t* out, uint32_t cp, int mods) const;   // a printable (ctrl and alt applied), 0 = no encoding
    int  EncodeMouse(uint8_t* out, int max, int kind, int button, int mods, int col, int row) const;
    int  EncodeFocus(uint8_t* out, bool gained) const;            // only when mode 1004 is on
    int  MouseMode() const;                    // 0 off, else 1000, 1002 or 1003
    bool FocusEvents() const { return focus_ev_; }
    bool AppKeypad() const { return appkp_; }

    // emoji sequences share one cell pair: the cell holds an id with CLUSTER set instead of a
    // code point. shared by this emulator and the kernel terminal's own line buffer.
    static const uint32_t CLUSTER = 0x80000000u;
    static void SetClusters(bool on);                  // off = one code point per cell, as before
    static bool Clusters();
    static int  CellUtf8(uint32_t cp, char* out);      // out holds at least 64 bytes; nul terminated
    static int  Columns(uint32_t cp);                  // 0, 1 or 2 for a code point starting a cell
    // add cp to the cell that was just written (a cell `cols` wide). 0: it does not belong
    // there; else the columns the cell takes now.
    static int  Join(uint32_t* cell, int cols, uint32_t cp);

    int  Cols() const { return cols_; }
    int  Rows() const { return rows_; }
    // a row's cells are contiguous, rows are not: always ask for (r, 0) before walking a row
    const VtCell& Cell(int r, int c) const { return sync_ ? snap_buf_[r * cap_c_ + c] : base_[map_[r] * cap_c_ + c]; }
    // lines that ever went into the scrollback, so a viewer can stay on the text it reads
    uint32_t Pushed() const { return pushed_; }
    // scrollback line `i` (0 = newest)
    const VtCell* HistLine(int i) const;
    int  HistCount() const { return hist_n_; }

    int  CurRow() const { return sync_ ? snap_cy_ : cy_; }
    int  CurCol() const { int x = sync_ ? snap_cx_ : cx_; return x >= cols_ ? cols_ - 1 : x; }
    bool CursorVisible() const { return sync_ ? snap_vis_ : cursor_vis_; }
    bool BracketedPaste() const { return bpaste_; }
    // osc 52: text a program asked to copy, or nullptr. primary: it named the selection. the
    // caller frees it with KernelHeap::Free. reading the clipboard back is never answered.
    char* TakeCopy(uint32_t* len, bool* primary);
    bool AppCursorKeys() const { return appcur_; }
    bool AltScreen() const { return alt_; }
    bool Dirty() const { return dirty_ && !sync_; }
    void ClearDirty() { dirty_ = false; }

private:
    // the active screen: logical row r lives in slot map_[r] of base_, so a scroll rotates 2 byte
    // entries instead of copying every cell.
    VtCell* base_;
    uint16_t* map_;
    uint32_t pushed_ = 0;
    VtCell* row_ptr(int r) { return base_ + map_[r] * cap_c_; }
    // one block for every row: cap_r_ + VT_SCROLLBACK pool rows, cap_r_ alternate, cap_r_ snapshot, each
    // cap_c_ cells wide. cap_c_ is always wider than the screen, so a row's last cell is never written by
    // the program and still holds what the row was blanked with: a wider row is filled from it.
    void* mem_ = nullptr;
    int cap_c_ = 0, cap_r_ = 0;
    static size_t block_bytes(int c, int r) { return (size_t)(3 * r + VT_SCROLLBACK) * (size_t)c * sizeof(VtCell); }
    bool reserve(int cols, int rows);
    void rotate_rows(int top, int bot, int n);     // row top+n becomes row top, the first n go to the end
    int cols_ = 80, rows_ = 24;
    int cx_ = 0, cy_ = 0;
    int top_ = 0, bot_ = 23;      // scroll region (inclusive)
    bool wrap_pending_ = false;
    bool autowrap_ = true, origin_ = false, cursor_vis_ = true, bpaste_ = false, appcur_ = false;
    bool alt_ = false, insert_ = false, dirty_ = true;
    bool sync_ = false, focus_ev_ = false, appkp_ = false, snap_vis_ = true;
    uint8_t mouse_bits_ = 0;      // 1 = 1000, 2 = 1002, 4 = 1003
    int mouse_enc_ = 0;           // 0 legacy, 1005, 1006 or 1015
    uint32_t now_ms_ = 0, sync_since_ = 0;
    int snap_cx_ = 0, snap_cy_ = 0;
    bool clock_ = false;          // the app feeds a clock; without one mode 2026 is ignored so nothing can stick
    void sync_begin();
    uint32_t def_fg_ = 0xFFE6E6EA, def_bg_ = 0xFF101012;
    uint32_t fg_ = 0xFFE6E6EA, bg_ = 0xFF101012;
    uint8_t attr_ = 0;
    // saved cursor (decsc) + the main screen's cursor across alt-screen switches
    int sx_ = 0, sy_ = 0; uint8_t sattr_ = 0; uint32_t sfg_ = 0, sbg_ = 0; bool swrap_ = false;
    int mx_ = 0, my_ = 0;
    uint8_t g0_gfx_ = 0, g1_gfx_ = 0, shift_out_ = 0;
    uint8_t tabs_[VT_MAXC];

    // parser
    int state_ = 0;
    int params_[32]; int np_ = 0; bool have_param_ = false;
    char priv_ = 0; char inter_ = 0;
    uint32_t utf_cp_ = 0; int utf_need_ = 0;
    char osc_[256]; int osc_n_ = 0;
    static const int OSC52_MAX = 3 * 512 * 1024;      // base64 of 1 mb and a little
    char* big_ = nullptr; int big_n_ = 0, big_cap_ = 0;
    char* copy_ = nullptr; uint32_t copy_len_ = 0; bool copy_primary_ = false;
    void osc_put(char b);
    void do_osc52();
    uint8_t reply_[512]; int reply_n_ = 0;
    int hist_head_ = 0, hist_n_ = 0;

    void put_reply(const char* s);
    void put_reply_n(const char* s, int n);
    void print_cp(uint32_t cp);
    void exec_c0(uint8_t c);
    void do_csi(char final_);
    void do_esc(char c);
    void do_osc();
    void do_sgr();
    void do_mode(bool set);
    void line_feed();
    void reverse_index();
    void scroll_up(int n);
    void scroll_down(int n);
    void erase_cells(int r, int c0, int c1);
    void clear_screen_all();
    void switch_screen(bool to_alt);
    void blank_row(VtCell* row);
    void move_to(int r, int c);
    void save_cursor();
    void restore_cursor();
    void reset();
    uint32_t palette(int idx) const;
    // main screen and scrollback share one pool of rows: a line that scrolls off trades its slot
    // with the oldest history slot, nothing is copied.
    VtCell* pool_;
    VtCell* alt_buf_;
    uint16_t main_map_[VT_MAXR], alt_map_[VT_MAXR], hist_slot_[VT_SCROLLBACK];
    VtCell* snap_buf_;                        // the frame held back by mode 2026
    int last_r_ = -1, last_c_ = 0, last_w_ = 0;   // the cell print_cp wrote last
};

// end of file.
