#pragma once
// copy and paste for the small one-line text fields (rename, search, settings, find).

namespace FieldClip {

enum { NONE = 0, COPY = 1, CUT = 2, PASTE = 3 };

// ctrl+c/x/v (or their control codes), ctrl+insert and shift+insert
inline int Action(int key, bool ctrl, bool shift, int k_ins) {
    if (key == k_ins) return ctrl ? COPY : shift ? PASTE : NONE;
    if (!ctrl) return NONE;
    if (key == 'c' || key == 'C' || key == 3) return COPY;
    if (key == 'x' || key == 'X' || key == 24) return CUT;
    if (key == 'v' || key == 'V' || key == 22) return PASTE;
    return NONE;
}

// add the first line of `text` to the end of buf, whole utf-8 characters only, no control
// bytes. returns the new length.
inline int Append(char* buf, int cap, int len, const char* text) {
    if (!text) return len;
    for (int i = 0; text[i] && text[i] != '\n' && text[i] != '\r';) {
        const unsigned char c = (unsigned char)text[i];
        const int n = c < 0x80 ? 1 : c < 0xC0 ? 0 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (!n || c < 0x20 || c == 0x7F) { i++; continue; }
        int k = 0;
        while (k < n && text[i + k]) k++;
        if (k < n || len + n >= cap) break;
        for (k = 0; k < n; k++) buf[len++] = text[i++];
    }
    buf[len] = 0;
    return len;
}

// backspace takes a whole utf-8 character; returns the new length
inline int Back(char* buf, int len) {
    if (len <= 0) return 0;
    len--;
    while (len > 0 && ((unsigned char)buf[len] & 0xC0) == 0x80) len--;
    buf[len] = 0;
    return len;
}

}   // namespace FieldClip
