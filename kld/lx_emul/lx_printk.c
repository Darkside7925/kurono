// printk output goes to the Kurono serial port, with the Linux log levels mapped onto it. A driver's
// printk output is the most useful diagnostic during bring-up, so this is implemented rather than
// stubbed. It supports the subset of printf that kernel code actually uses. Anything it does not
// recognise is printed as written, so nothing is lost silently.

#include "lx_emul.h"
#include <stdarg.h>
#include <string.h>
#include <unistd.h>

// Linux prefixes a printk format with "\001" + a level digit (KERN_ERR etc).
// map it to a readable tag so serial logs are scannable.
static const char* level_tag(char d) {
    switch (d) {
        case '0': return "[EMERG] ";
        case '1': return "[ALERT] ";
        case '2': return "[CRIT ] ";
        case '3': return "[ERR  ] ";
        case '4': return "[WARN ] ";
        case '5': return "[NOTE ] ";
        case '6': return "[INFO ] ";
        case '7': return "[DEBUG] ";
        default:  return "";
    }
}

static void emit(const char* s, size_t n) { if (n) (void)!write(2, s, n); }

static void emit_u(unsigned long long v, int base, int upper) {
    char t[32];
    int k = 0;
    const char* d = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0) t[k++] = '0';
    while (v) { t[k++] = d[v % (unsigned)base]; v /= (unsigned)base; }
    char b[32];
    int n = 0;
    while (k) b[n++] = t[--k];
    emit(b, (size_t)n);
}

static void emit_d(long long v) {
    if (v < 0) { emit("-", 1); emit_u((unsigned long long)(-v), 10, 0); }
    else emit_u((unsigned long long)v, 10, 0);
}

static void emit_pad(int n, char c) {
    char b[32];
    while (n > 0) {
        int k = n > (int)sizeof(b) ? (int)sizeof(b) : n;
        for (int i = 0; i < k; i++) b[i] = c;
        emit(b, (size_t)k);
        n -= k;
    }
}

// the printf subset kernel code uses in practice: %s %d %i %u %x %X %p %lu %ld
// %llu %lld %zu %c %%. flags and widths are parsed and ignored, they are cosmetics.
// a '*' takes an int from the arguments, and leaving it there made the next %s read a length
// as a pointer: mt7921 and mt7925 print their firmware's log with "%.*s" and died of it. width,
// precision and the byte count of %*ph are honoured.
static int lx_vprintk_body(const char* fmt, va_list ap) {
    if (!fmt) return 0;
    const char* p = fmt;
    while (*p) {
        if (*p != '%') {
            const char* start = p;
            while (*p && *p != '%') p++;
            emit(start, (size_t)(p - start));
            continue;
        }
        p++;                                   // skip '%'
        if (*p == '%') { emit("%", 1); p++; continue; }
        int left = 0, width = 0, prec = -1;
        while (*p && strchr("-+ #0", *p) != NULL) {
            if (*p == '-') left = 1;
            p++;
        }
        if (*p == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            p++;
        } else {
            while (*p >= '0' && *p <= '9') width = width * 10 + (*p++ - '0');
        }
        if (*p == '.') {
            p++;
            prec = 0;
            if (*p == '*') {
                prec = va_arg(ap, int);
                if (prec < 0) prec = -1;
                p++;
            } else {
                while (*p >= '0' && *p <= '9') prec = prec * 10 + (*p++ - '0');
            }
        }
        // length modifiers
        int lcount = 0, zmod = 0;
        while (*p == 'l') { lcount++; p++; }
        if (*p == 'z') { zmod = 1; p++; }
        if (*p == 'h') { p++; if (*p == 'h') p++; }

        switch (*p) {
            case 'd': case 'i':
                if (lcount >= 2)      emit_d(va_arg(ap, long long));
                else if (lcount == 1) emit_d(va_arg(ap, long));
                else if (zmod)        emit_d((long long)va_arg(ap, ptrdiff_t));
                else                  emit_d(va_arg(ap, int));
                break;
            case 'u':
                if (lcount >= 2)      emit_u(va_arg(ap, unsigned long long), 10, 0);
                else if (lcount == 1) emit_u(va_arg(ap, unsigned long), 10, 0);
                else if (zmod)        emit_u((unsigned long long)va_arg(ap, size_t), 10, 0);
                else                  emit_u(va_arg(ap, unsigned int), 10, 0);
                break;
            case 'x': case 'X': {
                int up = (*p == 'X');
                if (lcount >= 2)      emit_u(va_arg(ap, unsigned long long), 16, up);
                else if (lcount == 1) emit_u(va_arg(ap, unsigned long), 16, up);
                else if (zmod)        emit_u((unsigned long long)va_arg(ap, size_t), 16, up);
                else                  emit_u(va_arg(ap, unsigned int), 16, up);
                break;
            }
            case 'p': {
                if (p[1] == 'V') {
                    // %pV: a struct va_format { const char *fmt; va_list *va; }
                    // iwlwifi wraps every IWL_INFO/IWL_ERR in this.
                    struct { const char* fmt; va_list* va; } *vaf = va_arg(ap, void*);
                    if (vaf && vaf->fmt && vaf->va)
                        lx_vprintk_body(vaf->fmt, *vaf->va);
                    p++;
                    break;
                }
                if (p[1] == 'M') {
                    const unsigned char* m = va_arg(ap, const unsigned char*);
                    static const char hexd[] = "0123456789abcdef";
                    for (int i = 0; i < 6; i++) {
                        char b[3] = { hexd[m ? (m[i] >> 4) : 0],
                                       hexd[m ? (m[i] & 15) : 0], 0 };
                        emit(b, 2);
                        if (i != 5) emit(":", 1);
                    }
                    p++;
                    break;
                }
                void* v = va_arg(ap, void*);
                if (p[1] == 'h') {      // bytes in hex: %*ph, %3ph, %*phC/D/N by separator
                    static const char hexd[] = "0123456789abcdef";
                    const char *sep = p[2] == 'C' ? ":" : p[2] == 'D' ? "-" : p[2] == 'N' ? "" : " ";
                    int n = width < 1 ? 1 : width > 64 ? 64 : width;
                    for (int i = 0; v && i < n; i++) {
                        unsigned char c = ((const unsigned char*)v)[i];
                        char b[2] = { hexd[c >> 4], hexd[c & 15] };
                        if (i && *sep) emit(sep, 1);
                        emit(b, 2);
                    }
                    p += p[2] == 'C' || p[2] == 'D' || p[2] == 'N' ? 2 : 1;
                    break;
                }
                emit("0x", 2);
                emit_u((unsigned long long)(uintptr_t)v, 16, 0);
                // %pI4 (ip) etc take a trailing spec char; consume it so it is
                // not printed as literal text.
                if (p[1] && strchr("I4i6bBhHRrSsFfVaExXdDgGOoNnCcUuTtLl", p[1])) {
                    p++;
                    if (p[1] == '4' || p[1] == '6') p++;
                }
                break;
            }
            case 's': {
                const char* s = va_arg(ap, const char*);
                if (!s) s = "(null)";
                size_t len = prec >= 0 ? strnlen(s, (size_t)prec) : strlen(s);
                if (!left) emit_pad(width - (int)len, ' ');
                emit(s, len);
                if (left) emit_pad(width - (int)len, ' ');
                break;
            }
            case 'c': {
                char c = (char)va_arg(ap, int);
                if (!left) emit_pad(width - 1, ' ');
                emit(&c, 1);
                if (left) emit_pad(width - 1, ' ');
                break;
            }
            case 0:
                return 0;
            default:
                // unrecognised conversion: show it rather than drop it, so the
                // gap is visible instead of silently mangling the message.
                emit("%", 1);
                emit(p, 1);
                break;
        }
        if (*p) p++;
    }
    return 0;
}

int lx_vprintk_nolevel(const char* fmt, va_list ap) {
    lx_log_lock();
    int r = lx_vprintk_body(fmt, ap);
    lx_log_unlock();
    return r;
}

int lx_vprintk(const char* fmt, va_list ap) {
    if (!fmt) return 0;
    lx_log_lock();
    if (fmt[0] == '\001' && fmt[1]) {
        emit(level_tag(fmt[1]), strlen(level_tag(fmt[1])));
        fmt += 2;
    } else {
        emit("[INFO ] ", 8);
    }
    int r = lx_vprintk_body(fmt, ap);
    lx_log_unlock();
    return r;
}

// the symbol the driver actually calls. Linux's printk is a variadic macro in
// newer kernels but resolves to a real function; providing both names is
// harmless and covers either expansion.
int lx_printk(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = lx_vprintk(fmt, ap);
    va_end(ap);
    return r;
}

int _printk(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = lx_vprintk(fmt, ap);
    va_end(ap);
    return r;
}

// kernel/printk/printk.c's vprintk is the va_list entry point printk() and
// imported cores (net/, drivers/) call directly. Same sink as lx_printk.
int vprintk(const char* fmt, va_list ap) {
    return lx_vprintk(fmt, ap);
}

// end of file.
