#include "clipboard.h"
#include "../kernel/heap.h"
#include "../proc/spinlock.h"

// the text view is a heap copy of the whole text; starts empty.
char*    ClipboardManager::buffer = nullptr;
uint32_t ClipboardManager::length = 0;

namespace {

struct MimeBlob {
    char     name[ClipboardManager::MAX_MIME_NAME];
    uint8_t* data;
    uint32_t len;
};

struct Slot {
    MimeBlob mimes[ClipboardManager::MAX_MIME];
    int      count;
    bool     replacing;
    uint32_t serial;
    bool     hidden;     // copied while nothing may be recorded (lock or approval screen)
};

struct HistEntry {
    bool     picture;     // data is a png, not text
    bool     pinned;
    uint32_t serial;
    uint32_t len;
    int      pic_w, pic_h;
    char     preview[ClipboardManager::PREVIEW];
    uint8_t* data;        // shared with the slot it came from: no copy
};

Slot g_clip;
Slot g_primary;
HistEntry g_hist[ClipboardManager::MAX_HISTORY];
int g_hist_count = 0;                // g_hist[0] is the newest
ClipboardManager::GateFn g_gate = nullptr;
int g_blobs = 0;
uint32_t g_serial_next = 1;
char g_empty_text[1] = { 0 };
char g_insert[64];                   // the lent text; empty = none
uint32_t g_insert_n = 0;
ClipboardManager::ChangeHook g_hook = nullptr;
Spinlock g_lock;

bool str_eq_local(const char* a, const char* b);

bool is_text_mime(const char* mime) {
    if (!mime) return false;
    return str_eq_local(mime, "text/plain") ||
           str_eq_local(mime, "text/plain;charset=utf-8") ||
           str_eq_local(mime, "UTF8_STRING") ||
           str_eq_local(mime, "TEXT") || str_eq_local(mime, "STRING");
}

const char* canon_mime(const char* mime) {
    if (is_text_mime(mime)) return "text/plain;charset=utf-8";
    return mime;
}

uint32_t str_len_local(const char* s) { uint32_t n = 0; while (s && s[n]) n++; return n; }

bool str_eq_local(const char* a, const char* b) {
    if (!a || !b) return false;
    uint32_t i = 0;
    while (a[i] && b[i]) { if (a[i] != b[i]) return false; i++; }
    return a[i] == 0 && b[i] == 0;
}

struct alignas(16) BlobHead { uint32_t refs; uint32_t pad[3]; };

uint8_t* blob_new(uint32_t len) {
    BlobHead* h = (BlobHead*)KernelHeap::Alloc(sizeof(BlobHead) + (size_t)len);
    if (!h) return nullptr;
    h->refs = 1;
    __atomic_add_fetch(&g_blobs, 1, __ATOMIC_RELAXED);
    return (uint8_t*)(h + 1);
}
uint8_t* blob_ref(uint8_t* d) {
    if (d) __atomic_add_fetch(&((BlobHead*)d - 1)->refs, 1, __ATOMIC_ACQ_REL);
    return d;
}
void blob_unref(uint8_t* d) {
    if (!d) return;
    BlobHead* h = (BlobHead*)d - 1;
    if (__atomic_sub_fetch(&h->refs, 1, __ATOMIC_ACQ_REL)) return;
    __atomic_sub_fetch(&g_blobs, 1, __ATOMIC_RELAXED);
    KernelHeap::Free(h);
}

void free_slot(Slot& s) {
    for (int i = 0; i < s.count; i++) {
        blob_unref(s.mimes[i].data);
        s.mimes[i].data = nullptr;
        s.mimes[i].len = 0;
        s.mimes[i].name[0] = 0;
    }
    s.count = 0;
}

MimeBlob* find_blob(Slot& s, const char* mime) {
    const char* m = canon_mime(mime);
    for (int i = 0; i < s.count; i++) {
        if (str_eq_local(s.mimes[i].name, m)) return &s.mimes[i];
    }
    return nullptr;
}

// caller holds g_lock.
bool slot_add(Slot& s, const char* mime, const void* data, uint32_t len) {
    if (!mime || !mime[0] || len > ClipboardManager::MAX_BLOB) return false;
    const char* m = canon_mime(mime);
    uint32_t nlen = str_len_local(m);
    if (nlen == 0 || nlen >= ClipboardManager::MAX_MIME_NAME) return false;

    MimeBlob* b = find_blob(s, m);
    if (!b) {
        if (s.count >= (int)ClipboardManager::MAX_MIME) return false;
        b = &s.mimes[s.count++];
        b->data = nullptr;
        b->len = 0;
        for (uint32_t i = 0; i < nlen; i++) b->name[i] = m[i];
        b->name[nlen] = 0;
    }

    uint8_t* copy = nullptr;
    if (data && len) {
        copy = blob_new(len);
        if (!copy) return false;
        memcpy(copy, data, len);
    }
    blob_unref(b->data);
    b->data = copy;
    b->len = len;
    return true;
}

void slot_clear(Slot& s) {
    free_slot(s);
    s.replacing = false;
}

// old text views a reader may still hold
char* g_retired[4] = { nullptr, nullptr, nullptr, nullptr };
int   g_retired_next = 0;
uint32_t g_hist_bytes = 0;

// caller holds g_lock
void hist_remove(int i) {
    g_hist_bytes -= g_hist[i].len;
    blob_unref(g_hist[i].data);
    for (int k = i; k + 1 < g_hist_count; k++) g_hist[k] = g_hist[k + 1];
    g_hist_count--;
    g_hist[g_hist_count].data = nullptr;
}

uint32_t put_dec(char* out, uint32_t v) {
    char t[12]; int k = 0, n = 0;
    do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (k) out[n++] = t[--k];
    return (uint32_t)n;
}

// the size in a png header
void picture_size(const uint8_t* d, uint32_t len, int* w, int* h) {
    *w = *h = 0;
    if (len >= 24 && d[1] == 'P' && d[2] == 'N' && d[3] == 'G') {
        *w = (int)(((uint32_t)d[16] << 24) | ((uint32_t)d[17] << 16) | ((uint32_t)d[18] << 8) | d[19]);
        *h = (int)(((uint32_t)d[20] << 24) | ((uint32_t)d[21] << 16) | ((uint32_t)d[22] << 8) | d[23]);
    }
}

// the start of the text: newlines kept, other control bytes to spaces, cut on a whole utf-8
// character
void text_preview(const uint8_t* d, uint32_t len, char* out) {
    const uint32_t cap = ClipboardManager::PREVIEW - 1;
    uint32_t skip = 0;
    while (skip < len && (d[skip] == '\n' || d[skip] == '\r' || d[skip] == ' ' || d[skip] == '\t')) skip++;
    d += skip;
    len -= skip;
    uint32_t n = len > cap ? cap : len;
    while (n > 0 && n < len && (d[n] & 0xC0) == 0x80) n--;
    for (uint32_t i = 0; i < n; i++) out[i] = d[i] == '\n' || d[i] >= 32 ? (char)d[i] : ' ';
    out[n] = 0;
}

// same length and the same bytes at 256 places: two copies of one thing, without reading
// megabytes on whoever copied
bool looks_same(const uint8_t* a, const uint8_t* b, uint32_t n) {
    if (a == b) return true;
    const uint32_t step = n > 4096 ? n / 256 : 1;
    for (uint32_t i = 0; i < n; i += step) if (a[i] != b[i]) return false;
    return a[n - 1] == b[n - 1];
}

// caller holds g_lock. the history is the clipboard's only (never the selection), text or
// picture, newest first. a copy marked secret stays out. nothing is copied here.
void history_push(const Slot& s) {
    const MimeBlob* text = nullptr;
    const MimeBlob* png = nullptr;
    for (int i = 0; i < s.count; i++) {
        if (str_eq_local(s.mimes[i].name, "x-kde-passwordManagerHint")) return;
        if (str_eq_local(s.mimes[i].name, "text/plain;charset=utf-8")) text = &s.mimes[i];
        if (str_eq_local(s.mimes[i].name, "image/png")) png = &s.mimes[i];
    }
    const MimeBlob* b = (text && text->data && text->len) ? text : png;
    if (!b || !b->data || !b->len) return;
    const bool picture = b != text;
    if (b->len > (picture ? ClipboardManager::HISTORY_PICTURE_MAX : ClipboardManager::HISTORY_TEXT_MAX)) return;

    // copied again: that entry moves to the top, pinned or not
    for (int i = 0; i < g_hist_count; i++) {
        HistEntry e = g_hist[i];
        if (e.picture != picture || e.len != b->len || !looks_same(e.data, b->data, b->len)) continue;
        for (int k = i; k > 0; k--) g_hist[k] = g_hist[k - 1];
        e.serial = s.serial;
        g_hist[0] = e;
        return;
    }
    // the oldest unpinned entries make room
    while (g_hist_count >= (int)ClipboardManager::MAX_HISTORY || g_hist_bytes + b->len > ClipboardManager::HISTORY_BYTES) {
        int victim = g_hist_count - 1;
        while (victim >= 0 && g_hist[victim].pinned) victim--;
        if (victim < 0) return;              // all pinned
        hist_remove(victim);
    }
    for (int k = g_hist_count; k > 0; k--) g_hist[k] = g_hist[k - 1];
    HistEntry& e = g_hist[0];
    e.data = blob_ref(b->data);
    e.picture = picture;
    e.pinned = false;
    e.serial = s.serial;
    e.len = b->len;
    e.pic_w = e.pic_h = 0;
    e.preview[0] = 0;
    if (picture) picture_size(e.data, e.len, &e.pic_w, &e.pic_h);
    else text_preview(e.data, e.len, e.preview);
    g_hist_bytes += b->len;
    g_hist_count++;
}

}  // namespace

// caller holds g_lock. publish the slot's text into the view. the old view is kept for
// three more copies before it is freed.
void ClipboardManager::RefreshTextViewLocked() {
    MimeBlob* b = find_blob(g_clip, "text/plain;charset=utf-8");
    uint32_t n = (b && b->data) ? b->len : 0;
    char* v = n ? (char*)KernelHeap::Alloc(n + 1) : nullptr;
    if (!v) n = 0;
    for (uint32_t i = 0; i < n; i++) v[i] = (char)b->data[i];
    if (v) v[n] = 0;
    if (buffer) {
        if (g_retired[g_retired_next]) KernelHeap::Free(g_retired[g_retired_next]);
        g_retired[g_retired_next] = buffer;
        g_retired_next = (g_retired_next + 1) % 4;
    }
    buffer = v;
    length = n;
}

namespace {

void fire_hook(bool primary) {
    ClipboardManager::ChangeHook h = g_hook;
    if (h) h(primary);
}

}  // namespace

void ClipboardManager::SetText(const char* s) {
    if (!s) { Clear(); return; }
    BeginReplace(false);
    uint32_t n = str_len_local(s);
    AddMime("text/plain;charset=utf-8", s, n);
    CommitReplace(false, true);
}

void ClipboardManager::BeginInsert(const char* s) {
    {
        SpinLockGuard g(g_lock);
        uint32_t n = 0;
        while (s && s[n] && n < sizeof(g_insert) - 1) { g_insert[n] = s[n]; n++; }
        g_insert[n] = 0;
        g_insert_n = n;
    }
    fire_hook(false);
}

void ClipboardManager::EndInsert() {
    {
        SpinLockGuard g(g_lock);
        if (!g_insert_n) return;
        g_insert_n = 0;
    }
    fire_hook(false);
}

const char* ClipboardManager::GetText() {
    SpinLockGuard g(g_lock);
    if (g_insert_n) return g_insert;
    return buffer ? buffer : g_empty_text;
}

void ClipboardManager::SetSecretText(const char* s) {
    BeginReplace(false);
    AddMime("x-kde-passwordManagerHint", "secret", 6);
    if (s) AddMime("text/plain;charset=utf-8", s, str_len_local(s));
    CommitReplace(false, true);
}

bool ClipboardManager::SetPng(const void* png, uint32_t len) {
    if (!png || !len || len > MAX_BLOB) return false;
    BeginReplace(false);
    const bool ok = AddMime("image/png", png, len);
    CommitReplace(false, true);
    return ok;
}

void ClipboardManager::Clear() {
    {
        SpinLockGuard g(g_lock);
        slot_clear(g_clip);
        RefreshTextViewLocked();
    }
    fire_hook(false);
}

bool ClipboardManager::HasText() {
    SpinLockGuard g(g_lock);
    return g_insert_n || length > 0;
}

uint32_t ClipboardManager::Length() {
    SpinLockGuard g(g_lock);
    return g_insert_n ? g_insert_n : length;
}

bool ClipboardManager::SetData(const char* mime, const void* data, uint32_t len) {
    bool ok;
    {
        SpinLockGuard g(g_lock);
        ok = slot_add(g_clip, mime, data, len);
        if (ok && is_text_mime(mime)) RefreshTextViewLocked();
    }
    if (ok && is_text_mime(mime)) fire_hook(false);
    return ok;
}

const void* ClipboardManager::GetData(const char* mime, uint32_t* out_len) {
    if (out_len) *out_len = 0;
    SpinLockGuard g(g_lock);
    if (g_insert_n) {                // only the lent text is there
        if (!is_text_mime(mime)) return nullptr;
        if (out_len) *out_len = g_insert_n;
        return g_insert;
    }
    MimeBlob* b = find_blob(g_clip, mime);
    if (!b) return nullptr;
    if (out_len) *out_len = b->len;
    return b->data;
}

bool ClipboardManager::CopyData(const char* mime, uint8_t** out, uint32_t* out_len) {
    return CopyDataFor(false, mime, out, out_len);
}

bool ClipboardManager::CopyDataFor(bool primary, const char* mime, uint8_t** out, uint32_t* out_len) {
    if (out) *out = nullptr;
    if (out_len) *out_len = 0;
    if (!out || !out_len) return false;
    SpinLockGuard g(g_lock);
    const uint8_t* src = nullptr;
    uint32_t n = 0;
    if (!primary && g_insert_n) {
        if (!is_text_mime(mime)) return false;
        src = (const uint8_t*)g_insert;
        n = g_insert_n;
    } else {
        MimeBlob* b = find_blob(primary ? g_primary : g_clip, mime);
        if (b) { src = b->data; n = b->len; }
    }
    if (!src || !n) return false;
    uint8_t* copy = (uint8_t*)KernelHeap::Alloc(n);
    if (!copy) return false;
    for (uint32_t i = 0; i < n; i++) copy[i] = src[i];
    *out = copy;
    *out_len = n;
    return true;
}

void ClipboardManager::SetPrimaryText(const char* s) {
    BeginReplace(true);
    if (s) AddMime("text/plain;charset=utf-8", s, str_len_local(s));
    CommitReplace(true, true);
}

const char* ClipboardManager::GetPrimaryText() {
    SpinLockGuard g(g_lock);
    MimeBlob* b = find_blob(g_primary, "text/plain;charset=utf-8");
    if (!b || !b->data || !b->len) return g_empty_text;
    return (const char*)b->data;
}

bool ClipboardManager::HasPrimaryText() {
    SpinLockGuard g(g_lock);
    MimeBlob* b = find_blob(g_primary, "text/plain;charset=utf-8");
    return b && b->data && b->len > 0;
}

uint32_t ClipboardManager::PrimaryLength() {
    SpinLockGuard g(g_lock);
    MimeBlob* b = find_blob(g_primary, "text/plain;charset=utf-8");
    return (b && b->data) ? b->len : 0;
}

void ClipboardManager::BeginReplace(bool primary) {
    // asked when the copy is made: a wayland program's bytes can arrive after the screen is unlocked
    const bool hidden = !primary && g_gate && !g_gate();
    SpinLockGuard g(g_lock);
    Slot& s = primary ? g_primary : g_clip;
    slot_clear(s);
    s.replacing = true;
    s.hidden = hidden;
    if (!primary) RefreshTextViewLocked();
}

bool ClipboardManager::AddMime(const char* mime, const void* data, uint32_t len) {
    return AddMimeFor(false, mime, data, len);
}

bool ClipboardManager::AddMimeFor(bool primary, const char* mime, const void* data, uint32_t len) {
    SpinLockGuard g(g_lock);
    Slot& s = primary ? g_primary : g_clip;
    bool ok = slot_add(s, mime, data, len);
    if (ok && !primary && is_text_mime(mime)) RefreshTextViewLocked();
    return ok;
}

void ClipboardManager::SetHistoryGate(GateFn fn) { g_gate = fn; }

void ClipboardManager::CommitReplace(bool primary, bool notify) {
    const bool record = !primary && (!g_gate || g_gate());   // asked outside the lock
    {
        SpinLockGuard g(g_lock);
        Slot& s = primary ? g_primary : g_clip;
        s.replacing = false;
        s.serial = g_serial_next++;
        if (!primary) g_insert_n = 0;     // a real copy wins
        if (!primary) {
            RefreshTextViewLocked();
            if (record && !s.hidden) history_push(s);
        }
    }
    if (notify) fire_hook(primary);
}

int ClipboardManager::HistoryCount() {
    SpinLockGuard g(g_lock);
    return g_hist_count;
}

bool ClipboardManager::HistoryGet(int i, HistoryInfo* out) {
    SpinLockGuard g(g_lock);
    if (!out || i < 0 || i >= g_hist_count) return false;
    const HistEntry& e = g_hist[i];
    out->serial = e.serial;
    out->len = e.len;
    out->picture = e.picture;
    out->pinned = e.pinned;
    out->pic_w = e.pic_w;
    out->pic_h = e.pic_h;
    memcpy(out->preview, e.preview, sizeof(out->preview));
    return true;
}

bool ClipboardManager::HistoryContains(int i, const char* needle) {
    uint8_t* d = nullptr;
    uint32_t n = 0;
    {
        SpinLockGuard g(g_lock);
        if (i < 0 || i >= g_hist_count || g_hist[i].picture) return false;
        d = blob_ref(g_hist[i].data);
        n = g_hist[i].len > 65536 ? 65536 : g_hist[i].len;
    }
    bool found = !needle || !needle[0];
    for (uint32_t at = 0; !found && at < n; at++) {
        uint32_t k = 0;
        while (needle[k] && at + k < n) {
            char c = (char)d[at + k];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            if (c != needle[k]) break;
            k++;
        }
        found = !needle[k];
    }
    blob_unref(d);
    return found;
}

bool ClipboardManager::HistoryDelete(int i) {
    SpinLockGuard g(g_lock);
    if (i < 0 || i >= g_hist_count) return false;
    hist_remove(i);
    return true;
}

bool ClipboardManager::HistoryPin(int i, bool on) {
    SpinLockGuard g(g_lock);
    if (i < 0 || i >= g_hist_count) return false;
    if (on) {
        int pinned = 0;
        for (int k = 0; k < g_hist_count; k++) if (g_hist[k].pinned) pinned++;
        if (pinned >= MAX_PINNED && !g_hist[i].pinned) return false;
    }
    g_hist[i].pinned = on;
    return true;
}

void ClipboardManager::HistoryClear(bool pinned_too) {
    SpinLockGuard g(g_lock);
    for (int i = g_hist_count - 1; i >= 0; i--) if (pinned_too || !g_hist[i].pinned) hist_remove(i);
}

bool ClipboardManager::HistoryCopyData(uint32_t serial, uint8_t** out, uint32_t* out_len) {
    if (!out || !out_len) return false;
    *out = nullptr;
    *out_len = 0;
    uint8_t* d = nullptr;
    uint32_t n = 0;
    {
        SpinLockGuard g(g_lock);
        for (int i = 0; i < g_hist_count; i++)
            if (g_hist[i].serial == serial) { d = blob_ref(g_hist[i].data); n = g_hist[i].len; break; }
    }
    if (!d) return false;
    uint8_t* copy = (uint8_t*)KernelHeap::Alloc(n);
    if (copy) memcpy(copy, d, n);
    blob_unref(d);
    *out = copy;
    *out_len = copy ? n : 0;
    return copy != nullptr;
}

void ClipboardManager::HistoryStats(int* entries, uint32_t* bytes, int* blobs) {
    SpinLockGuard g(g_lock);
    *entries = g_hist_count;
    *bytes = g_hist_bytes;
    *blobs = __atomic_load_n(&g_blobs, __ATOMIC_RELAXED);
}

// pasting an old entry: it becomes what is on the clipboard, without a copy and without moving
// in the list
bool ClipboardManager::HistoryActivate(int index) {
    {
        SpinLockGuard g(g_lock);
        if (index < 0 || index >= g_hist_count) return false;
        const HistEntry& e = g_hist[index];
        const char* mime = e.picture ? "image/png" : "text/plain;charset=utf-8";
        slot_clear(g_clip);
        MimeBlob& b = g_clip.mimes[g_clip.count++];
        uint32_t k = 0;
        for (; mime[k]; k++) b.name[k] = mime[k];
        b.name[k] = 0;
        b.data = blob_ref(e.data);
        b.len = e.len;
        g_clip.serial = g_serial_next++;
        g_insert_n = 0;
        RefreshTextViewLocked();
    }
    fire_hook(false);
    return true;
}

void ClipboardManager::SetChangeHook(ChangeHook hook) {
    g_hook = hook;
}

// end of file.
