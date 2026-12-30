#include "vt.h"
#include "../kernel/heap.h"
#include "../ui/emoji_seq.h"

// see vt.h. xterm-compatible enough for line editors, ink/react tuis and curses
// programs; every sequence a tui can send that we do not implement is consumed and
// ignored so it never leaks onto the screen.

enum { S_GROUND = 0, S_ESC, S_CSI, S_OSC, S_OSC_ESC, S_STR, S_STR_ESC, S_DESIG };

static const uint32_t ANSI16[16] = {
    0xFF000000, 0xFFCD3131, 0xFF0DBC79, 0xFFE5E510, 0xFF2472C8, 0xFFBC3FBC, 0xFF11A8CD, 0xFFE5E5E5,
    0xFF666666, 0xFFF14C4C, 0xFF23D18B, 0xFFF5F543, 0xFF3B8EEA, 0xFFD670D6, 0xFF29B8DB, 0xFFFFFFFF
};

uint32_t Vt::palette(int i) const {
    if (i < 0) i = 0;
    if (i < 16) return ANSI16[i];
    if (i < 232) {
        int v = i - 16;
        int r = v / 36, g = (v / 6) % 6, b = v % 6;
        static const int lv[6] = { 0, 95, 135, 175, 215, 255 };
        return 0xFF000000u | ((uint32_t)lv[r] << 16) | ((uint32_t)lv[g] << 8) | (uint32_t)lv[b];
    }
    int g = 8 + (i - 232) * 10;
    if (g > 255) g = 255;
    return 0xFF000000u | ((uint32_t)g << 16) | ((uint32_t)g << 8) | (uint32_t)g;
}

void Vt::blank_row(VtCell* row) {
    for (int c = 0; c < cap_c_; c++) { row[c].cp = 0; row[c].fg = def_fg_; row[c].bg = bg_; row[c].attr = 0; }
}

void Vt::reset() {
    last_r_ = -1;
    fg_ = def_fg_; bg_ = def_bg_; attr_ = 0;
    cx_ = cy_ = 0; top_ = 0; bot_ = rows_ - 1;
    wrap_pending_ = false; autowrap_ = true; origin_ = false; cursor_vis_ = true;
    bpaste_ = false; appcur_ = false; insert_ = false;
    sync_ = false; focus_ev_ = false; appkp_ = false; mouse_bits_ = 0; mouse_enc_ = 0;
    g0_gfx_ = g1_gfx_ = shift_out_ = 0;
    state_ = S_GROUND; utf_need_ = 0; np_ = 0;
    for (int i = 0; i < VT_MAXC; i++) tabs_[i] = (i % 8) == 0;
    base_ = pool_; map_ = main_map_; alt_ = false;
    for (int r = 0; r < cap_r_; r++) { main_map_[r] = alt_map_[r] = (uint16_t)r; blank_row(pool_ + r * cap_c_); blank_row(alt_buf_ + r * cap_c_); }
    for (int i = 0; i < VT_SCROLLBACK; i++) hist_slot_[i] = (uint16_t)(cap_r_ + i);   // blanked when first recycled
    hist_head_ = hist_n_ = 0;
    dirty_ = true;
}

static inline int vt_round(int v, int step) { return (v + step - 1) / step * step; }

// grow the block so a cols x rows screen fits, with room for the next resize steps. rows keep their
// content, the scrollback included. it never shrinks, so text a narrower window hides comes back.
bool Vt::reserve(int cols, int rows) {
    if (mem_ && cols < cap_c_ && rows <= cap_r_) return true;
    int nc = mem_ && cols < cap_c_ ? cap_c_ : vt_round(cols + 17, 32);
    int nr = mem_ && rows <= cap_r_ ? cap_r_ : vt_round(rows + 8, 16);
    if (nr > VT_MAXR) nr = VT_MAXR;
    void* m = KernelHeap::Alloc(block_bytes(nc, nr));
    if (!m) {                                        // no room for the spare: just what is asked
        nc = mem_ && cols < cap_c_ ? cap_c_ : cols + 1;
        nr = mem_ && rows <= cap_r_ ? cap_r_ : rows;
        m = KernelHeap::Alloc(block_bytes(nc, nr));
        if (!m) return false;
    }
    VtCell* np = (VtCell*)m;
    VtCell* na = np + (size_t)(nr + VT_SCROLLBACK) * nc;
    auto fill = [&](VtCell* dst, const VtCell* src) {
        VtCell pad = { 0, def_fg_, def_bg_, 0 };
        int have = 0;
        if (src) {
            for (; have < cap_c_; have++) dst[have] = src[have];
            const VtCell& last = src[cap_c_ - 1];
            if (last.cp == 0 && last.attr == 0) pad = last;
        }
        for (int c = have; c < nc; c++) dst[c] = pad;
    };
    for (int r = 0; r < nr; r++) {
        bool old = r < cap_r_;
        fill(np + (size_t)r * nc, old ? pool_ + main_map_[r] * cap_c_ : nullptr);
        fill(na + (size_t)r * nc, old ? alt_buf_ + alt_map_[r] * cap_c_ : nullptr);
        fill(na + (size_t)(nr + r) * nc, nullptr);   // the snapshot: any held frame is dropped by a resize
    }
    for (int i = 0; i < VT_SCROLLBACK; i++) {
        fill(np + (size_t)(nr + i) * nc, mem_ ? pool_ + hist_slot_[i] * cap_c_ : nullptr);
        hist_slot_[i] = (uint16_t)(nr + i);
    }
    for (int r = 0; r < nr; r++) main_map_[r] = alt_map_[r] = (uint16_t)r;
    if (mem_) KernelHeap::Free(mem_);
    mem_ = m; cap_c_ = nc; cap_r_ = nr;
    pool_ = np; alt_buf_ = na; snap_buf_ = na + (size_t)nr * nc;
    base_ = alt_ ? alt_buf_ : pool_; map_ = alt_ ? alt_map_ : main_map_;
    return true;
}

void Vt::Release() {
    if (big_) KernelHeap::Free(big_);
    if (copy_) KernelHeap::Free(copy_);
    big_ = copy_ = nullptr; big_n_ = big_cap_ = 0;
    if (mem_) KernelHeap::Free(mem_);
    mem_ = nullptr; pool_ = alt_buf_ = snap_buf_ = base_ = nullptr;
    cap_c_ = cap_r_ = 0; cols_ = rows_ = 0; sync_ = false;
}

bool Vt::Init(int cols, int rows, uint32_t def_fg, uint32_t def_bg) {
    def_fg_ = def_fg; def_bg_ = def_bg;
    if (cols < 10) cols = 10; if (cols > VT_MAXC) cols = VT_MAXC;
    if (rows < 2) rows = 2;   if (rows > VT_MAXR) rows = VT_MAXR;
    if (!reserve(cols, rows)) { cols_ = rows_ = 0; return false; }
    cols_ = cols; rows_ = rows;
    reply_n_ = 0;
    reset();
    return true;
}

void Vt::SetDefaults(uint32_t def_fg, uint32_t def_bg) {
    // recolour cells that still carry the old defaults so a live re-theme looks right
    uint32_t ofg = def_fg_, obg = def_bg_;
    if (ofg == def_fg && obg == def_bg) return;
    for (int b = 0; b < 2; b++) {
        for (int r = 0; r < cap_r_; r++) {
            VtCell* s = b ? alt_buf_ + alt_map_[r] * cap_c_ : pool_ + main_map_[r] * cap_c_;
            for (int i = 0; i < cap_c_; i++) {
                if (s[i].fg == ofg) s[i].fg = def_fg;
                if (s[i].bg == obg) s[i].bg = def_bg;
            }
        }
    }
    if (fg_ == ofg) fg_ = def_fg;
    if (bg_ == obg) bg_ = def_bg;
    def_fg_ = def_fg; def_bg_ = def_bg;
    dirty_ = true;
}

const VtCell* Vt::HistLine(int i) const {
    if (i < 0 || i >= hist_n_) return nullptr;
    int idx = (hist_head_ - 1 - i + VT_SCROLLBACK * 2) % VT_SCROLLBACK;
    return pool_ + hist_slot_[idx] * cap_c_;
}

int Vt::TakeReply(uint8_t* out, int max) {
    int n = reply_n_ < max ? reply_n_ : max;
    for (int i = 0; i < n; i++) out[i] = reply_[i];
    if (n < reply_n_) { for (int i = n; i < reply_n_; i++) reply_[i - n] = reply_[i]; reply_n_ -= n; }
    else reply_n_ = 0;
    return n;
}

void Vt::put_reply_n(const char* s, int n) {
    for (int i = 0; i < n && reply_n_ < (int)sizeof(reply_); i++) reply_[reply_n_++] = (uint8_t)s[i];
}
void Vt::put_reply(const char* s) { int n = 0; while (s[n]) n++; put_reply_n(s, n); }

static int vt_itoa(char* d, int v) {
    char t[12]; int n = 0;
    if (v <= 0) { d[0] = '0'; return 1; }
    while (v > 0 && n < 11) { t[n++] = (char)('0' + v % 10); v /= 10; }
    for (int i = 0; i < n; i++) d[i] = t[n - 1 - i];
    return n;
}

void Vt::move_to(int r, int c) {
    int lo = origin_ ? top_ : 0, hi = origin_ ? bot_ : rows_ - 1;
    if (r < lo) r = lo; if (r > hi) r = hi;
    if (c < 0) c = 0;   if (c > cols_ - 1) c = cols_ - 1;
    cy_ = r; cx_ = c; wrap_pending_ = false;
}

void Vt::rotate_rows(int top, int bot, int n) {
    uint16_t out[VT_MAXR];
    for (int i = 0; i < n; i++) out[i] = map_[top + i];
    for (int r = top; r + n <= bot; r++) map_[r] = map_[r + n];
    for (int i = 0; i < n; i++) map_[bot - n + 1 + i] = out[i];
}

void Vt::scroll_up(int n) {
    // scroll the region up by n lines; only a full-width main-screen region feeds the history
    if (n <= 0) return;
    int h = bot_ - top_ + 1;
    if (n > h) n = h;
    if (!alt_ && top_ == 0) {
        for (int i = 0; i < n; i++) {
            uint16_t old = hist_slot_[hist_head_];   // the line goes to history, the oldest slot comes back to the screen
            hist_slot_[hist_head_] = map_[i];
            map_[i] = old;
            pushed_++;
            hist_head_ = (hist_head_ + 1) % VT_SCROLLBACK;
            if (hist_n_ < VT_SCROLLBACK) hist_n_++;
        }
    }
    rotate_rows(top_, bot_, n);
    for (int r = bot_ - n + 1; r <= bot_; r++) blank_row(row_ptr(r));
    dirty_ = true;
}

void Vt::scroll_down(int n) {
    if (n <= 0) return;
    int h = bot_ - top_ + 1;
    if (n > h) n = h;
    if (h > n) rotate_rows(top_, bot_, h - n);
    for (int r = top_; r < top_ + n; r++) blank_row(row_ptr(r));
    dirty_ = true;
}

void Vt::line_feed() {
    if (cy_ == bot_) scroll_up(1);
    else if (cy_ < rows_ - 1) cy_++;
}

void Vt::reverse_index() {
    if (cy_ == top_) scroll_down(1);
    else if (cy_ > 0) cy_--;
}

void Vt::erase_cells(int r, int c0, int c1) {   // [c0, c1) on row r, background colour erase
    if (r < 0 || r >= rows_) return;
    if (c0 < 0) c0 = 0; if (c1 > cols_) c1 = cols_;
    VtCell* row = row_ptr(r);
    for (int c = c0; c < c1; c++) { row[c].cp = 0; row[c].fg = def_fg_; row[c].bg = bg_; row[c].attr = 0; }
    dirty_ = true;
}

void Vt::clear_screen_all() {
    for (int r = 0; r < rows_; r++) erase_cells(r, 0, cols_);
}

void Vt::save_cursor() {
    sx_ = cx_; sy_ = cy_; sattr_ = attr_; sfg_ = fg_; sbg_ = bg_; swrap_ = wrap_pending_;
}
void Vt::restore_cursor() {
    cx_ = sx_; cy_ = sy_; attr_ = sattr_; fg_ = sfg_ ? sfg_ : def_fg_; bg_ = sbg_ ? sbg_ : def_bg_;
    wrap_pending_ = swrap_;
    if (cx_ > cols_ - 1) cx_ = cols_ - 1;
    if (cy_ > rows_ - 1) cy_ = rows_ - 1;
}

void Vt::switch_screen(bool to_alt) {
    if (to_alt == alt_) return;
    if (to_alt) { mx_ = cx_; my_ = cy_; base_ = alt_buf_; map_ = alt_map_; alt_ = true; }
    else { base_ = pool_; map_ = main_map_; alt_ = false; cx_ = mx_; cy_ = my_; if (cx_ > cols_ - 1) cx_ = cols_ - 1; if (cy_ > rows_ - 1) cy_ = rows_ - 1; }
    top_ = 0; bot_ = rows_ - 1;
    dirty_ = true;
}

void Vt::Resize(int cols, int rows) {
    if (cols < 10) cols = 10; if (cols > VT_MAXC) cols = VT_MAXC;
    if (rows < 2) rows = 2;   if (rows > VT_MAXR) rows = VT_MAXR;
    if (cols == cols_ && rows == rows_) return;
    if (!mem_ || !reserve(cols, rows)) return;       // no memory: the old size stays
    sync_ = false;                                    // a held frame has the old geometry
    // main screen: if the cursor would fall off the bottom, the top lines go to history
    if (!alt_ && rows < rows_) {
        int cut = cy_ - rows + 1;
        if (cut > 0) {
            int ob = bot_, ot = top_;
            top_ = 0; bot_ = rows_ - 1;
            scroll_up(cut);
            top_ = ot; bot_ = ob;
            cy_ -= cut;
        }
    }
    int old_rows = rows_;
    cols_ = cols; rows_ = rows;
    for (int b = 0; b < 2; b++) {
        VtCell* s = b ? alt_buf_ : pool_;
        const uint16_t* m = b ? alt_map_ : main_map_;
        for (int r = (rows > old_rows ? old_rows : rows); r < cap_r_; r++) blank_row(s + m[r] * cap_c_);
    }
    top_ = 0; bot_ = rows_ - 1;
    if (cy_ > rows_ - 1) cy_ = rows_ - 1;
    if (cx_ > cols_ - 1) cx_ = cols_ - 1;
    wrap_pending_ = false;
    dirty_ = true;
}

// emoji sequences
namespace {
const int CL_N = 2048;
struct ClusterEnt { uint8_t n; uint32_t cp[EmojiSeq::MAX_CPS]; };
ClusterEnt g_cl[CL_N];
int g_cl_used = 0, g_cl_next = 0;
bool g_clusters = true;

// the id of this sequence; the table is a ring, so only the 2048 newest distinct ones stay
uint32_t intern(const uint32_t* cps, int n) {
    for (int i = 0; i < g_cl_used; i++) {
        if (g_cl[i].n != n) continue;
        int k = 0;
        while (k < n && g_cl[i].cp[k] == cps[k]) k++;
        if (k == n) return Vt::CLUSTER | (uint32_t)i;
    }
    int i = g_cl_next;
    g_cl_next = (g_cl_next + 1) % CL_N;
    if (g_cl_used < CL_N) g_cl_used++;
    g_cl[i].n = (uint8_t)n;
    for (int k = 0; k < n; k++) g_cl[i].cp[k] = cps[k];
    return Vt::CLUSTER | (uint32_t)i;
}
int cluster_cps(uint32_t cell, uint32_t* cps) {
    if (!(cell & Vt::CLUSTER)) { cps[0] = cell; return 1; }
    uint32_t i = cell & ~Vt::CLUSTER;
    if (i >= (uint32_t)g_cl_used) { cps[0] = 0xFFFD; return 1; }
    for (int k = 0; k < g_cl[i].n; k++) cps[k] = g_cl[i].cp[k];
    return g_cl[i].n;
}
}

static inline int vt_width(uint32_t cp);

void Vt::SetClusters(bool on) { g_clusters = on; }
bool Vt::Clusters() { return g_clusters; }

int Vt::Columns(uint32_t cp) {
    if (g_clusters && EmojiSeq::IsPresentation(cp)) return 2;
    return vt_width(cp);
}

int Vt::CellUtf8(uint32_t cell, char* out) {
    int o = 0;
    if (cell != 0xFFFFFFFFu) {
        uint32_t cps[EmojiSeq::MAX_CPS];
        int n = cluster_cps(cell, cps);
        for (int i = 0; i < n; i++) o += EmojiSeq::Encode(cps[i] ? cps[i] : ' ', out + o);
    }
    out[o] = 0;
    return o;
}

int Vt::Join(uint32_t* cell, int cols, uint32_t cp) {
    if (!g_clusters || *cell == 0 || *cell == 0xFFFFFFFFu || cp < 0x200D) return 0;
    uint32_t cps[EmojiSeq::MAX_CPS + 1];
    int n = cluster_cps(*cell, cps);
    if (n >= EmojiSeq::MAX_CPS) return 0;
    const uint32_t base = cps[0], last = cps[n - 1];
    bool ok;
    if (cp == 0xFE0F || cp == 0xFE0E) ok = EmojiSeq::IsEmoji(base) || EmojiSeq::IsKeycapBase(base);
    else if (cp == 0x20E3) ok = EmojiSeq::IsKeycapBase(base);
    else if (cp == 0x200D || EmojiSeq::IsSkinTone(cp) || EmojiSeq::IsTag(cp)) ok = EmojiSeq::IsEmoji(base);
    else if (last == 0x200D) ok = EmojiSeq::IsEmoji(cp);
    else ok = n == 1 && EmojiSeq::IsRegional(base) && EmojiSeq::IsRegional(cp);
    if (!ok) return 0;
    cps[n++] = cp;
    *cell = intern(cps, n);
    return EmojiSeq::Columns(cps, n) == 2 ? 2 : cols;
}

static inline int vt_width(uint32_t cp) {
    if (cp < 0x300) return 1;
    if ((cp >= 0x300 && cp <= 0x36F) || (cp >= 0x200B && cp <= 0x200F) || cp == 0xFE0F || cp == 0xFE0E ||
        cp == 0x20E3 || (cp >= 0x1AB0 && cp <= 0x1AFF) || (cp >= 0x1DC0 && cp <= 0x1DFF)) return 0;
    if ((cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0xA4CF) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1F64F) || (cp >= 0x1F900 && cp <= 0x1F9FF) ||
        (cp >= 0x20000 && cp <= 0x3FFFD)) return 2;
    return 1;
}

// dec special graphics (ESC ( 0): the vt100 line drawing set
static uint32_t vt_gfx(uint32_t c) {
    switch (c) {
    case 'j': return 0x2518; case 'k': return 0x2510; case 'l': return 0x250C; case 'm': return 0x2514;
    case 'n': return 0x253C; case 'q': return 0x2500; case 't': return 0x251C; case 'u': return 0x2524;
    case 'v': return 0x2534; case 'w': return 0x252C; case 'x': return 0x2502; case 'a': return 0x2592;
    case '`': return 0x25C6; case 'f': return 0x00B0; case 'g': return 0x00B1; case '~': return 0x00B7;
    case 'o': return 0x23BA; case 's': return 0x23BD;
    default: return c;
    }
}

void Vt::print_cp(uint32_t cp) {
    bool gfx = shift_out_ ? g1_gfx_ : g0_gfx_;
    if (gfx && cp >= 0x5F && cp <= 0x7E) cp = vt_gfx(cp);
    // joiners, modifiers and the second half of a flag belong to the cell before the cursor
    if (cp >= 0x200D && last_r_ == cy_ && last_r_ >= 0 &&
        (cx_ == last_c_ + last_w_ || (wrap_pending_ && cx_ == last_c_ + last_w_ - 1))) {
        VtCell* lrow = row_ptr(last_r_);
        int now = Join(&lrow[last_c_].cp, last_w_, cp);
        if (now) {
            if (now == 2 && last_w_ == 1 && last_c_ + 1 < cols_) {
                lrow[last_c_ + 1] = lrow[last_c_];
                lrow[last_c_ + 1].cp = 0xFFFFFFFFu;
                last_w_ = 2;
                cx_ = last_c_ + 2;
                if (cx_ >= cols_) { cx_ = cols_ - 1; wrap_pending_ = true; }
            }
            dirty_ = true;
            return;
        }
    }
    int w = Columns(cp);
    if (w == 0) return;
    if (wrap_pending_ && autowrap_) { row_ptr(cy_)[cols_ - 1].attr |= VA_WRAP; cx_ = 0; line_feed(); }
    wrap_pending_ = false;
    if (w == 2 && cx_ >= cols_ - 1) {                 // a wide glyph does not fit: wrap first
        if (autowrap_) { erase_cells(cy_, cx_, cx_ + 1); row_ptr(cy_)[cols_ - 1].attr |= VA_WRAP; cx_ = 0; line_feed(); }
        else w = 1;
    }
    VtCell* row = row_ptr(cy_);
    if (insert_) {
        for (int c = cols_ - 1; c >= cx_ + w; c--) row[c] = row[c - w];
    }
    // writing over half of a wide character blanks the other half
    if (g_clusters) {
        if (cx_ > 0 && row[cx_].cp == 0xFFFFFFFFu) row[cx_ - 1].cp = ' ';
        if (cx_ + w < cols_ && row[cx_ + w].cp == 0xFFFFFFFFu) row[cx_ + w].cp = ' ';
    }
    last_r_ = cy_; last_c_ = cx_; last_w_ = w;
    row[cx_].cp = cp; row[cx_].fg = fg_; row[cx_].bg = bg_; row[cx_].attr = attr_;
    if (w == 2) {
        row[cx_ + 1].cp = 0xFFFFFFFFu; row[cx_ + 1].fg = fg_; row[cx_ + 1].bg = bg_; row[cx_ + 1].attr = attr_;
    }
    cx_ += w;
    if (cx_ >= cols_) { cx_ = cols_ - 1; wrap_pending_ = true; }
    dirty_ = true;
}

void Vt::exec_c0(uint8_t c) {
    switch (c) {
    case 0x08: if (cx_ > 0) cx_--; wrap_pending_ = false; break;                      // BS
    case 0x09: {                                                                       // HT
        int x = cx_ + 1;
        while (x < cols_ - 1 && !tabs_[x]) x++;
        cx_ = x > cols_ - 1 ? cols_ - 1 : x; wrap_pending_ = false; break;
    }
    case 0x0A: case 0x0B: case 0x0C: line_feed(); wrap_pending_ = false; break;      // LF VT FF
    case 0x0D: cx_ = 0; wrap_pending_ = false; break;                                  // CR
    case 0x0E: shift_out_ = 1; break;                                                  // SO
    case 0x0F: shift_out_ = 0; break;                                                  // SI
    default: return;                                                                   // BEL etc
    }
    dirty_ = true;   // a bare \b or \r moves the cursor: it must be repainted
}

void Vt::do_sgr() {
    if (np_ == 0) { params_[0] = 0; np_ = 1; }
    for (int i = 0; i < np_; i++) {
        int p = params_[i];
        switch (p) {
        case 0: attr_ = 0; fg_ = def_fg_; bg_ = def_bg_; break;
        case 1: attr_ |= VA_BOLD; break;
        case 2: attr_ |= VA_DIM; break;
        case 3: attr_ |= VA_ITALIC; break;
        case 4: attr_ |= VA_UNDER; break;
        case 7: attr_ |= VA_INVERSE; break;
        case 8: attr_ |= VA_HIDDEN; break;
        case 9: attr_ |= VA_STRIKE; break;
        case 21: attr_ |= VA_UNDER; break;
        case 22: attr_ &= (uint8_t)~(VA_BOLD | VA_DIM); break;
        case 23: attr_ &= (uint8_t)~VA_ITALIC; break;
        case 24: attr_ &= (uint8_t)~VA_UNDER; break;
        case 27: attr_ &= (uint8_t)~VA_INVERSE; break;
        case 28: attr_ &= (uint8_t)~VA_HIDDEN; break;
        case 29: attr_ &= (uint8_t)~VA_STRIKE; break;
        case 39: fg_ = def_fg_; break;
        case 49: bg_ = def_bg_; break;
        case 38: case 48: {
            uint32_t col = 0; bool ok = false;
            if (i + 1 < np_ && params_[i + 1] == 5 && i + 2 < np_) { col = palette(params_[i + 2]); i += 2; ok = true; }
            else if (i + 1 < np_ && params_[i + 1] == 2 && i + 4 < np_) {
                // "38;2;r;g;b" (a colon form carries an empty colourspace id; tolerated by the 5-value rule)
                int r = params_[i + 2], g = params_[i + 3], b = params_[i + 4];
                col = 0xFF000000u | ((uint32_t)(r & 255) << 16) | ((uint32_t)(g & 255) << 8) | (uint32_t)(b & 255);
                i += 4; ok = true;
            }
            if (ok) { if (p == 38) fg_ = col; else bg_ = col; }
            break;
        }
        default:
            if (p >= 30 && p <= 37) fg_ = ANSI16[p - 30];
            else if (p >= 40 && p <= 47) bg_ = ANSI16[p - 40];
            else if (p >= 90 && p <= 97) fg_ = ANSI16[p - 90 + 8];
            else if (p >= 100 && p <= 107) bg_ = ANSI16[p - 100 + 8];
            break;
        }
    }
}

void Vt::do_mode(bool set) {
    for (int i = 0; i < np_; i++) {
        int m = params_[i];
        if (priv_ == '?') {
            switch (m) {
            case 1: appcur_ = set; break;
            case 6: origin_ = set; move_to(0, 0); break;
            case 7: autowrap_ = set; break;
            case 25: cursor_vis_ = set; break;
            case 47: case 1047: switch_screen(set); if (set) clear_screen_all(); break;
            case 1048: if (set) save_cursor(); else restore_cursor(); break;
            case 1049:
                if (set) { save_cursor(); switch_screen(true); clear_screen_all(); }
                else { switch_screen(false); restore_cursor(); }
                break;
            case 2004: bpaste_ = set; break;
            case 66: appkp_ = set; break;
            case 1000: if (set) mouse_bits_ |= 1; else mouse_bits_ &= (uint8_t)~1; break;
            case 1002: if (set) mouse_bits_ |= 2; else mouse_bits_ &= (uint8_t)~2; break;
            case 1003: if (set) mouse_bits_ |= 4; else mouse_bits_ &= (uint8_t)~4; break;
            case 1005: case 1006: case 1015: if (set) mouse_enc_ = m; else if (mouse_enc_ == m) mouse_enc_ = 0; break;
            case 1004: focus_ev_ = set; break;
            case 2026:
                if (set) { if (clock_ && !sync_) sync_begin(); }
                else sync_ = false;
                break;
            default: break;              // other private modes: accepted, unused
            }
        } else {
            if (m == 4) insert_ = set;
        }
    }
    dirty_ = true;
}

#define P(i, d) ((i) < np_ && params_[i] > 0 ? params_[i] : (d))

void Vt::do_csi(char f) {
    char buf[40];
    if (inter_ == '$' && f == 'p') {                   // DECRQM: report a mode we know
        if (priv_ == '?' && np_ > 0) {
            int m = params_[0], st = 0;
            switch (m) {
            case 1: st = appcur_ ? 1 : 2; break; case 6: st = origin_ ? 1 : 2; break;
            case 7: st = autowrap_ ? 1 : 2; break; case 25: st = cursor_vis_ ? 1 : 2; break;
            case 2004: st = bpaste_ ? 1 : 2; break; case 1049: case 47: case 1047: st = alt_ ? 1 : 2; break;
            case 66: st = appkp_ ? 1 : 2; break;
            case 1000: st = (mouse_bits_ & 1) ? 1 : 2; break; case 1002: st = (mouse_bits_ & 2) ? 1 : 2; break;
            case 1003: st = (mouse_bits_ & 4) ? 1 : 2; break; case 1004: st = focus_ev_ ? 1 : 2; break;
            case 1005: case 1006: case 1015: st = mouse_enc_ == m ? 1 : 2; break;
            case 2026: st = sync_ ? 1 : 2; break;
            default: st = 0; break;
            }
            int n = 0; buf[n++] = 0x1b; buf[n++] = '['; buf[n++] = '?';
            n += vt_itoa(buf + n, m); buf[n++] = ';'; n += vt_itoa(buf + n, st); buf[n++] = '$'; buf[n++] = 'y';
            put_reply_n(buf, n);
        } else if (priv_ == 0 && np_ > 0) {                // ansi modes: only insert/replace is tracked
            int m = params_[0];
            int n = 0; buf[n++] = 0x1b; buf[n++] = '[';
            n += vt_itoa(buf + n, m); buf[n++] = ';'; n += vt_itoa(buf + n, m == 4 ? (insert_ ? 1 : 2) : 0);
            buf[n++] = '$'; buf[n++] = 'y';
            put_reply_n(buf, n);
        }
        return;
    }
    if (inter_ != 0 && inter_ != ' ') return;          // other intermediates: ignored
    if (priv_ == '>' || priv_ == '=' || priv_ == '<') {
        if (f == 'c') put_reply(priv_ == '>' ? "\x1b[>1;10;0c" : "");
        else if (f == 'q' && priv_ == '>' && (np_ == 0 || params_[0] == 0)) put_reply("\x1bP>|kurono-term\x1b\\");   // XTVERSION
        return;
    }
    if (priv_ == '?') {
        if (f == 'h') do_mode(true);
        else if (f == 'l') do_mode(false);
        else if (f == 'n' && np_ > 0 && params_[0] == 6) {          // DECXCPR
            int n = 0; buf[n++] = 0x1b; buf[n++] = '['; buf[n++] = '?';
            n += vt_itoa(buf + n, (origin_ ? cy_ - top_ : cy_) + 1); buf[n++] = ';';
            n += vt_itoa(buf + n, (cx_ >= cols_ ? cols_ - 1 : cx_) + 1); buf[n++] = 'R';
            put_reply_n(buf, n);
        }
        return;                                        // ?u kitty query etc: no reply = unsupported
    }
    switch (f) {
    case 'A': move_to(cy_ - P(0, 1), cx_); break;
    case 'B': case 'e': move_to(cy_ + P(0, 1), cx_); break;
    case 'C': case 'a': move_to(cy_, cx_ + P(0, 1)); break;
    case 'D': move_to(cy_, cx_ - P(0, 1)); break;
    case 'E': move_to(cy_ + P(0, 1), 0); break;
    case 'F': move_to(cy_ - P(0, 1), 0); break;
    case 'G': case '`': move_to(cy_, P(0, 1) - 1); break;
    case 'H': case 'f': {
        int r = P(0, 1) - 1, c = P(1, 1) - 1;
        if (origin_) r += top_;
        move_to(r, c); break;
    }
    case 'd': { int r = P(0, 1) - 1; if (origin_) r += top_; move_to(r, cx_); break; }
    case 'I': { int n = P(0, 1); while (n-- > 0) exec_c0(0x09); break; }
    case 'Z': { int n = P(0, 1); while (n-- > 0) { int x = cx_ - 1; while (x > 0 && !tabs_[x]) x--; cx_ = x < 0 ? 0 : x; } wrap_pending_ = false; break; }
    case 'J': {
        int m = np_ > 0 ? params_[0] : 0;
        if (m == 0) { erase_cells(cy_, cx_, cols_); for (int r = cy_ + 1; r < rows_; r++) erase_cells(r, 0, cols_); }
        else if (m == 1) { for (int r = 0; r < cy_; r++) erase_cells(r, 0, cols_); erase_cells(cy_, 0, cx_ + 1); }
        else if (m == 2) clear_screen_all();
        else if (m == 3) { hist_n_ = 0; hist_head_ = 0; }
        wrap_pending_ = false; break;
    }
    case 'K': {
        int m = np_ > 0 ? params_[0] : 0;
        if (m == 0) erase_cells(cy_, cx_, cols_);
        else if (m == 1) erase_cells(cy_, 0, cx_ + 1);
        else if (m == 2) erase_cells(cy_, 0, cols_);
        wrap_pending_ = false; break;
    }
    case 'L': if (cy_ >= top_ && cy_ <= bot_) { int ot = top_; top_ = cy_; scroll_down(P(0, 1)); top_ = ot; } cx_ = 0; wrap_pending_ = false; break;
    case 'M': if (cy_ >= top_ && cy_ <= bot_) { int ot = top_; top_ = cy_; bool sa = alt_; alt_ = true; scroll_up(P(0, 1)); alt_ = sa; top_ = ot; } cx_ = 0; wrap_pending_ = false; break;
    case '@': {
        int n = P(0, 1); VtCell* row = row_ptr(cy_);
        if (n > cols_ - cx_) n = cols_ - cx_;
        for (int c = cols_ - 1; c >= cx_ + n; c--) row[c] = row[c - n];
        erase_cells(cy_, cx_, cx_ + n); wrap_pending_ = false; break;
    }
    case 'P': {
        int n = P(0, 1); VtCell* row = row_ptr(cy_);
        if (n > cols_ - cx_) n = cols_ - cx_;
        for (int c = cx_; c + n < cols_; c++) row[c] = row[c + n];
        erase_cells(cy_, cols_ - n, cols_); wrap_pending_ = false; break;
    }
    case 'X': erase_cells(cy_, cx_, cx_ + P(0, 1)); break;
    case 'S': { bool sa = alt_; alt_ = true; scroll_up(P(0, 1)); alt_ = sa; break; }
    case 'T': scroll_down(P(0, 1)); break;
    case 'm': do_sgr(); break;
    case 'n': {
        int m = np_ > 0 ? params_[0] : 0;
        if (m == 5) put_reply("\x1b[0n");
        else if (m == 6) {
            int n = 0; buf[n++] = 0x1b; buf[n++] = '[';
            n += vt_itoa(buf + n, (origin_ ? cy_ - top_ : cy_) + 1); buf[n++] = ';';
            n += vt_itoa(buf + n, (cx_ >= cols_ ? cols_ - 1 : cx_) + 1); buf[n++] = 'R';
            put_reply_n(buf, n);
        }
        break;
    }
    case 'c': if (np_ == 0 || params_[0] == 0) put_reply("\x1b[?62;22c"); break;     // DA1: vt220 + colour
    case 'r': {
        int t = P(0, 1) - 1, b = P(1, rows_) - 1;
        if (b > rows_ - 1) b = rows_ - 1;
        if (t < b) { top_ = t; bot_ = b; }
        move_to(origin_ ? top_ : 0, 0); break;
    }
    case 's': if (np_ == 0) save_cursor(); break;
    case 'u': restore_cursor(); break;
    case 'h': do_mode(true); break;
    case 'l': do_mode(false); break;
    case 'g': { int m = np_ > 0 ? params_[0] : 0; if (m == 3) { for (int i = 0; i < VT_MAXC; i++) tabs_[i] = 0; } else if (m == 0 && cx_ < VT_MAXC) tabs_[cx_] = 0; break; }
    case 't': {
        int m = np_ > 0 ? params_[0] : 0;
        if (m == 18 || m == 19) {
            int n = 0; buf[n++] = 0x1b; buf[n++] = '['; buf[n++] = '8'; buf[n++] = ';';
            n += vt_itoa(buf + n, rows_); buf[n++] = ';'; n += vt_itoa(buf + n, cols_); buf[n++] = 't';
            put_reply_n(buf, n);
        }
        break;
    }
    default: break;                                   // q (cursor style), p, etc
    }
    dirty_ = true;
}

void Vt::do_esc(char c) {
    switch (c) {
    case '7': save_cursor(); break;
    case '8': restore_cursor(); break;
    case 'D': line_feed(); wrap_pending_ = false; break;
    case 'E': cx_ = 0; line_feed(); wrap_pending_ = false; break;
    case 'M': reverse_index(); wrap_pending_ = false; break;
    case 'H': if (cx_ < VT_MAXC) tabs_[cx_] = 1; break;
    case 'c': reset(); break;
    case '=': appkp_ = true; break;                   // DECKPAM
    case '>': appkp_ = false; break;                  // DECKPNM
    default: break;                                   // \ (ST), etc
    }
    dirty_ = true;
}

// the usual osc buffer is small; a clipboard write (osc 52) grows its own
void Vt::osc_put(char b) {
    if (big_) {
        if (big_n_ >= big_cap_) {
            if (big_cap_ >= OSC52_MAX) { big_n_ = OSC52_MAX + 1; return; }
            const int ncap = big_cap_ * 2 > OSC52_MAX ? OSC52_MAX : big_cap_ * 2;
            char* nb = (char*)KernelHeap::Alloc(ncap);
            if (!nb) { big_n_ = OSC52_MAX + 1; big_cap_ = 0; return; }
            for (int i = 0; i < big_cap_; i++) nb[i] = big_[i];
            KernelHeap::Free(big_);
            big_ = nb; big_cap_ = ncap;
        }
        big_[big_n_++] = b;
        return;
    }
    if (osc_n_ < (int)sizeof(osc_) - 1) osc_[osc_n_++] = b;
    if (osc_n_ == 3 && osc_[0] == '5' && osc_[1] == '2' && osc_[2] == ';') {
        big_ = (char*)KernelHeap::Alloc(8192);
        if (big_) { big_cap_ = 8192; big_n_ = 0; }
    }
}

// OSC 52 ; targets ; base64
void Vt::do_osc52() {
    if (big_n_ <= OSC52_MAX && big_n_ > 0) {
        int i = 0;
        bool clip = false, prim = false;
        while (i < big_n_ && big_[i] != ';') { if (big_[i] == 'c') clip = true; else if (big_[i] == 'p') prim = true; i++; }
        i++;
        if (i < big_n_ && big_[i] != '?') {
            char* out = (char*)KernelHeap::Alloc((big_n_ - i) / 4 * 3 + 4);
            if (out) {
                uint32_t n = 0, acc = 0; int bits = 0;
                for (; i < big_n_ && big_[i] != '='; i++) {
                    const char ch = big_[i];
                    int v = ch >= 'A' && ch <= 'Z' ? ch - 'A' : ch >= 'a' && ch <= 'z' ? ch - 'a' + 26 :
                            ch >= '0' && ch <= '9' ? ch - '0' + 52 : ch == '+' ? 62 : ch == '/' ? 63 : -1;
                    if (v < 0) continue;
                    acc = (acc << 6) | (uint32_t)v; bits += 6;
                    if (bits >= 8) { bits -= 8; out[n++] = (char)(acc >> bits); }
                }
                out[n] = 0;
                if (n) {
                    if (copy_) KernelHeap::Free(copy_);
                    copy_ = out; copy_len_ = n; copy_primary_ = prim && !clip;
                } else KernelHeap::Free(out);
            }
        }
    }
    KernelHeap::Free(big_);
    big_ = nullptr; big_n_ = big_cap_ = 0;
}

char* Vt::TakeCopy(uint32_t* len, bool* primary) {
    char* p = copy_;
    if (len) *len = copy_len_;
    if (primary) *primary = copy_primary_;
    copy_ = nullptr; copy_len_ = 0;
    return p;
}

void Vt::do_osc() {
    if (big_) { do_osc52(); return; }
    osc_[osc_n_ < (int)sizeof(osc_) - 1 ? osc_n_ : (int)sizeof(osc_) - 1] = 0;
    // OSC 10 / 11 ; ? : colour queries (tuis use them to pick a light or dark theme)
    int code = 0, i = 0;
    while (osc_[i] >= '0' && osc_[i] <= '9') { code = code * 10 + (osc_[i] - '0'); i++; }
    if ((code == 10 || code == 11) && osc_[i] == ';' && osc_[i + 1] == '?') {
        uint32_t col = code == 10 ? def_fg_ : def_bg_;
        static const char hx[] = "0123456789abcdef";
        char r[64]; int n = 0;
        r[n++] = 0x1b; r[n++] = ']'; n += vt_itoa(r + n, code);
        const char* p = ";rgb:"; while (*p) r[n++] = *p++;
        for (int k = 2; k >= 0; k--) {
            uint32_t v = (col >> (k * 8)) & 0xFF;
            r[n++] = hx[v >> 4]; r[n++] = hx[v & 15]; r[n++] = hx[v >> 4]; r[n++] = hx[v & 15];
            if (k) r[n++] = '/';
        }
        r[n++] = 0x1b; r[n++] = '\\';
        put_reply_n(r, n);
    }
}

void Vt::sync_begin() {
    for (int r = 0; r < rows_; r++) {
        const VtCell* src = row_ptr(r);
        VtCell* dst = snap_buf_ + r * cap_c_;
        for (int c = 0; c < cols_; c++) dst[c] = src[c];
    }
    snap_cx_ = cx_; snap_cy_ = cy_; snap_vis_ = cursor_vis_;
    sync_since_ = now_ms_;
    sync_ = true;
}

bool Vt::Tick(uint32_t ms) {
    now_ms_ = ms; clock_ = true;
    if (sync_ && (uint32_t)(ms - sync_since_) >= VT_SYNC_MS) { sync_ = false; dirty_ = true; return true; }
    return false;
}

int Vt::MouseMode() const {
    if (mouse_bits_ & 4) return 1003;
    if (mouse_bits_ & 2) return 1002;
    if (mouse_bits_ & 1) return 1000;
    return 0;
}

int Vt::EncodeFocus(uint8_t* out, bool gained) const {
    if (!focus_ev_) return 0;
    out[0] = 0x1B; out[1] = '['; out[2] = gained ? 'I' : 'O';
    return 3;
}

static int vt_utf8(uint8_t* o, uint32_t cp) {
    if (cp < 0x80) { o[0] = (uint8_t)cp; return 1; }
    if (cp < 0x800) { o[0] = (uint8_t)(0xC0 | (cp >> 6)); o[1] = (uint8_t)(0x80 | (cp & 63)); return 2; }
    if (cp < 0x10000) { o[0] = (uint8_t)(0xE0 | (cp >> 12)); o[1] = (uint8_t)(0x80 | ((cp >> 6) & 63)); o[2] = (uint8_t)(0x80 | (cp & 63)); return 3; }
    o[0] = (uint8_t)(0xF0 | (cp >> 18)); o[1] = (uint8_t)(0x80 | ((cp >> 12) & 63)); o[2] = (uint8_t)(0x80 | ((cp >> 6) & 63)); o[3] = (uint8_t)(0x80 | (cp & 63));
    return 4;
}

// button: 0 left, 1 middle, 2 right, 3 none (motion only); for a wheel 0 = up, 1 = down
int Vt::EncodeMouse(uint8_t* out, int max, int kind, int button, int mods, int col, int row) const {
    int mode = MouseMode();
    if (!mode || max < 24) return 0;
    if (col < 0) col = 0;
    if (row < 0) row = 0;
    if (kind == VMK_MOVE) {
        if (mode == 1000) return 0;
        if (mode == 1002 && button > 2) return 0;
    }
    int cb;
    if (kind == VMK_WHEEL) cb = 64 + (button ? 1 : 0);
    else cb = (button < 0 || button > 3) ? 3 : button;
    bool sgr = mouse_enc_ == 1006;
    if (kind == VMK_RELEASE && !sgr) cb = 3;        // legacy encodings do not say which button came up
    if (kind == VMK_MOVE) cb += 32;
    if (mods & VM_SHIFT) cb += 4;
    if (mods & VM_ALT) cb += 8;
    if (mods & VM_CTRL) cb += 16;
    int n = 0;
    out[n++] = 0x1B; out[n++] = '[';
    if (sgr) {
        out[n++] = '<'; n += vt_itoa((char*)out + n, cb); out[n++] = ';';
        n += vt_itoa((char*)out + n, col + 1); out[n++] = ';'; n += vt_itoa((char*)out + n, row + 1);
        out[n++] = kind == VMK_RELEASE ? 'm' : 'M';
    } else if (mouse_enc_ == 1015) {
        n += vt_itoa((char*)out + n, cb + 32); out[n++] = ';';
        n += vt_itoa((char*)out + n, col + 1); out[n++] = ';'; n += vt_itoa((char*)out + n, row + 1);
        out[n++] = 'M';
    } else if (mouse_enc_ == 1005) {
        if (col > 2014 || row > 2014) return 0;
        out[n++] = 'M'; n += vt_utf8(out + n, (uint32_t)(cb + 32));
        n += vt_utf8(out + n, (uint32_t)(col + 33)); n += vt_utf8(out + n, (uint32_t)(row + 33));
    } else {
        if (col > 222 || row > 222) return 0;        // a byte cannot carry it: xterm drops the event too
        out[n++] = 'M'; out[n++] = (uint8_t)(cb + 32); out[n++] = (uint8_t)(col + 33); out[n++] = (uint8_t)(row + 33);
    }
    return n;
}

int Vt::EncodeChar(uint8_t* out, uint32_t cp, int mods) const {
    int n = 0;
    uint32_t u = cp;
    if (mods & VM_CTRL) {
        if (u >= 'a' && u <= 'z') u = u - 'a' + 1;
        else if (u >= 'A' && u <= 'Z') u = u - 'A' + 1;
        else if (u == '[' || u == '{' || u == '3') u = 27;
        else if (u == '\\' || u == '|' || u == '4') u = 28;
        else if (u == ']' || u == '}' || u == '5') u = 29;
        else if (u == '^' || u == '6') u = 30;
        else if (u == '_' || u == '-' || u == '/' || u == '7') u = 31;
        else if (u == '@' || u == '2' || u == ' ') u = 0;
        else if (u == '8') u = 127;
        else if (u >= 0x20 && u != 0x7F) return 0;
    }
    if (mods & VM_ALT) out[n++] = 0x1B;               // meta sends escape
    n += vt_utf8(out + n, u);
    return n;
}

int Vt::EncodeKey(uint8_t* o, int vk, int mods) const {
    int m = 1 + ((mods & VM_SHIFT) ? 1 : 0) + ((mods & VM_ALT) ? 2 : 0) + ((mods & VM_CTRL) ? 4 : 0);
    int n = 0;
    char fin = 0; int num = 0;
    switch (vk) {
    case VK_UP: fin = 'A'; break;    case VK_DOWN: fin = 'B'; break;
    case VK_RIGHT: fin = 'C'; break; case VK_LEFT: fin = 'D'; break;
    case VK_HOME: fin = 'H'; break;  case VK_END: fin = 'F'; break;
    case VK_INS: num = 2; break;     case VK_DEL: num = 3; break;
    case VK_PGUP: num = 5; break;    case VK_PGDN: num = 6; break;
    case VK_F1: case VK_F2: case VK_F3: case VK_F4: fin = (char)('P' + (vk - VK_F1)); break;
    case VK_F5: num = 15; break;  case VK_F6: num = 17; break;  case VK_F7: num = 18; break;  case VK_F8: num = 19; break;
    case VK_F9: num = 20; break;  case VK_F10: num = 21; break; case VK_F11: num = 23; break; case VK_F12: num = 24; break;
    case VK_ENTER: if (mods & VM_ALT) o[n++] = 0x1B; o[n++] = (mods & VM_CTRL) ? '\n' : '\r'; return n;   // ctrl+j arrives as enter
    case VK_BS:    if (mods & VM_ALT) o[n++] = 0x1B; o[n++] = (mods & VM_CTRL) ? 0x08 : 0x7F; return n;
    case VK_TAB:
        if (mods & VM_SHIFT) { o[n++] = 0x1B; o[n++] = '['; o[n++] = 'Z'; return n; }
        if (mods & VM_ALT) o[n++] = 0x1B;
        o[n++] = '\t'; return n;
    case VK_BTAB:  o[n++] = 0x1B; o[n++] = '['; o[n++] = 'Z'; return n;
    case VK_ESC:   if (mods & VM_ALT) o[n++] = 0x1B; o[n++] = 0x1B; return n;
    default: return 0;
    }
    o[n++] = 0x1B;
    if (num) {                                        // CSI num ; mod ~
        o[n++] = '['; n += vt_itoa((char*)o + n, num);
        if (m > 1) { o[n++] = ';'; n += vt_itoa((char*)o + n, m); }
        o[n++] = '~'; return n;
    }
    if (m > 1) { o[n++] = '['; o[n++] = '1'; o[n++] = ';'; n += vt_itoa((char*)o + n, m); o[n++] = (uint8_t)fin; return n; }
    bool ss3 = appcur_ && vk <= VK_END;               // application cursor keys move arrows, home and end to ss3
    if (vk >= VK_F1 && vk <= VK_F4) ss3 = true;       // f1..f4 are always ss3 unmodified
    o[n++] = ss3 ? 'O' : '['; o[n++] = (uint8_t)fin;
    return n;
}

void Vt::Feed(const uint8_t* d, int n) {
    if (!mem_) return;
    for (int k = 0; k < n; k++) {
        uint8_t b = d[k];
        switch (state_) {
        case S_GROUND:
            if (utf_need_ > 0) {
                if ((b & 0xC0) == 0x80) {
                    utf_cp_ = (utf_cp_ << 6) | (b & 0x3F);
                    if (--utf_need_ == 0) print_cp(utf_cp_);
                    break;
                }
                utf_need_ = 0; print_cp(0xFFFD);       // truncated sequence: fall through and reprocess b
            }
            if (b >= 0x20 && b < 0x7F) { print_cp(b); break; }
            if (b == 0x1B) { state_ = S_ESC; break; }
            if (b < 0x20) { exec_c0(b); break; }
            if (b >= 0xC2 && b <= 0xDF) { utf_cp_ = b & 0x1F; utf_need_ = 1; }
            else if (b >= 0xE0 && b <= 0xEF) { utf_cp_ = b & 0x0F; utf_need_ = 2; }
            else if (b >= 0xF0 && b <= 0xF4) { utf_cp_ = b & 0x07; utf_need_ = 3; }
            else if (b >= 0x80) print_cp(0xFFFD);
            break;
        case S_ESC:
            if (b == '[') { state_ = S_CSI; np_ = 0; have_param_ = false; priv_ = 0; inter_ = 0; for (int i = 0; i < 32; i++) params_[i] = 0; }
            else if (b == ']') { state_ = S_OSC; osc_n_ = 0; if (big_) { KernelHeap::Free(big_); big_ = nullptr; big_n_ = big_cap_ = 0; } }
            else if (b == 'P' || b == '_' || b == '^' || b == 'X') state_ = S_STR;
            else if (b == '(' || b == ')' || b == '*' || b == '+' || b == '#' || b == '%' || b == ' ') {
                inter_ = (char)b; state_ = S_DESIG;
            }
            else if (b == 0x1B) { /* stay */ }
            else if (b < 0x20) { exec_c0(b); state_ = S_GROUND; }
            else { do_esc((char)b); state_ = S_GROUND; }
            break;
        case S_DESIG:
            if (inter_ == '(') g0_gfx_ = (b == '0');
            else if (inter_ == ')') g1_gfx_ = (b == '0');
            else if (inter_ == '#' && b == '8') {       // DECALN: fill with E
                for (int r = 0; r < rows_; r++) for (int c = 0; c < cols_; c++) { VtCell& x = row_ptr(r)[c]; x.cp = 'E'; x.fg = def_fg_; x.bg = def_bg_; x.attr = 0; }
            }
            state_ = S_GROUND; break;
        case S_CSI:
            if (b >= '0' && b <= '9') {
                if (np_ == 0) np_ = 1;
                if (np_ <= 32) { int v = params_[np_ - 1]; if (v < 100000) params_[np_ - 1] = v * 10 + (b - '0'); }
                have_param_ = true;
            } else if (b == ';' || b == ':') {
                if (np_ == 0) np_ = 1;
                if (np_ < 32) np_++;
            } else if (b >= '<' && b <= '?') {
                priv_ = (char)b;
            } else if (b >= 0x20 && b <= 0x2F) {
                inter_ = (char)b;
            } else if (b >= 0x40 && b <= 0x7E) {
                if (have_param_ == false && np_ > 0) { /* trailing empty param counts as 0 */ }
                do_csi((char)b); state_ = S_GROUND;
            } else if (b == 0x1B) { state_ = S_ESC; }
            else if (b == 0x18 || b == 0x1A) { state_ = S_GROUND; }
            else if (b < 0x20) { exec_c0(b); }
            break;
        case S_OSC:
            if (b == 0x07) { do_osc(); state_ = S_GROUND; }
            else if (b == 0x1B) state_ = S_OSC_ESC;
            else if (b == 0x18 || b == 0x1A) state_ = S_GROUND;
            else osc_put((char)b);
            break;
        case S_OSC_ESC:
            if (b == '\\') { do_osc(); state_ = S_GROUND; }
            else { state_ = S_ESC; k--; }               // a new escape: reprocess
            break;
        case S_STR:
            if (b == 0x1B) state_ = S_STR_ESC;
            else if (b == 0x07 || b == 0x18 || b == 0x1A) state_ = S_GROUND;
            break;
        case S_STR_ESC:
            if (b == '\\') state_ = S_GROUND;
            else { state_ = S_ESC; k--; }
            break;
        }
    }
}

// end of file.
