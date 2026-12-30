// lx_emul: the generic lib/ helpers every container needs but no driver defines: the hex-string codec
// (lib/hexdump.c), the command-line parser (lib/cmdline.c) and lib/vsprintf.c's
// num_to_str/simple_strtol. Self-contained on purpose.

#include <linux/kernel.h>
#include <linux/types.h>
#include <linux/string.h>
#include <linux/ctype.h>
#include <linux/errno.h>
#include <linux/minmax.h>
#include <linux/hex.h>
#include <linux/unaligned.h>
#include <linux/sprintf.h>

#include "lx_kshim.h"

// local ctype helpers so this file builds without lib/ctype. the results match the
// ctype table for ASCII.
static inline bool lx_isspace(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static inline bool lx_isprint(unsigned char c)
{
    return c >= 0x20 && c < 0x7f;
}

static inline bool lx_isascii(unsigned char c)
{
    return c <= 0x7f;
}

static char *lx_skip_spaces(const char *str)
{
    while (lx_isspace(*str))
        ++str;
    return (char *)str;
}

// lib/hexdump.c
// the families that link the real lib/hexdump.c (the SEQ core, KLD_HEX_UPCORE)
// get hex_to_bin/hex2bin/bin2hex/hex_dump_to_buffer from upstream; this copy is
// only for the containers that do not.
#ifndef KLD_HEX_UPCORE
int hex_to_bin(unsigned char ch)
{
    unsigned char cu = ch & 0xdf;
    return -1 +
        ((ch - '0' +  1) & (unsigned)((ch - '9' - 1) & ('0' - 1 - ch)) >> 8) +
        ((cu - 'A' + 11) & (unsigned)((cu - 'F' - 1) & ('A' - 1 - cu)) >> 8);
}

int hex2bin(u8 *dst, const char *src, size_t count)
{
    while (count--) {
        int hi, lo;

        hi = hex_to_bin(*src++);
        if (unlikely(hi < 0))
            return -EINVAL;
        lo = hex_to_bin(*src++);
        if (unlikely(lo < 0))
            return -EINVAL;

        *dst++ = (hi << 4) | lo;
    }
    return 0;
}

char *bin2hex(char *dst, const void *src, size_t count)
{
    const unsigned char *_src = src;

    while (count--)
        dst = hex_byte_pack(dst, *_src++);
    return dst;
}

// the body follows upstream exactly, including the "truncated output returns
// the length it would have written" contract that seq_buf.c relies on.
int hex_dump_to_buffer(const void *buf, size_t len, int rowsize, int groupsize,
                        char *linebuf, size_t linebuflen, bool ascii)
{
    const u8 *ptr = buf;
    int ngroups;
    u8 ch;
    int j, lx = 0;
    int ascii_column;
    int ret;

    if (rowsize != 16 && rowsize != 32)
        rowsize = 16;

    if (len > rowsize)		/* limit to one line at a time */
        len = rowsize;
    if (!is_power_of_2(groupsize) || groupsize > 8)
        groupsize = 1;
    if ((len % groupsize) != 0)	/* no mixed size output */
        groupsize = 1;

    ngroups = len / groupsize;
    ascii_column = rowsize * 2 + rowsize / groupsize + 1;

    if (!linebuflen)
        goto overflow1;

    if (!len)
        goto nil;

    if (groupsize == 8) {
        const u64 *ptr8 = buf;

        for (j = 0; j < ngroups; j++) {
            ret = snprintf(linebuf + lx, linebuflen - lx,
                           "%s%16.16llx", j ? " " : "",
                           get_unaligned(ptr8 + j));
            if (ret >= linebuflen - lx)
                goto overflow1;
            lx += ret;
        }
    } else if (groupsize == 4) {
        const u32 *ptr4 = buf;

        for (j = 0; j < ngroups; j++) {
            ret = snprintf(linebuf + lx, linebuflen - lx,
                           "%s%8.8x", j ? " " : "",
                           get_unaligned(ptr4 + j));
            if (ret >= linebuflen - lx)
                goto overflow1;
            lx += ret;
        }
    } else if (groupsize == 2) {
        const u16 *ptr2 = buf;

        for (j = 0; j < ngroups; j++) {
            ret = snprintf(linebuf + lx, linebuflen - lx,
                           "%s%4.4x", j ? " " : "",
                           get_unaligned(ptr2 + j));
            if (ret >= linebuflen - lx)
                goto overflow1;
            lx += ret;
        }
    } else {
        for (j = 0; j < len; j++) {
            if (linebuflen < lx + 2)
                goto overflow2;
            ch = ptr[j];
            linebuf[lx++] = hex_asc_hi(ch);
            if (linebuflen < lx + 2)
                goto overflow2;
            linebuf[lx++] = hex_asc_lo(ch);
            if (linebuflen < lx + 2)
                goto overflow2;
            linebuf[lx++] = ' ';
        }
        if (j)
            lx--;
    }
    if (!ascii)
        goto nil;

    while (lx < ascii_column) {
        if (linebuflen < lx + 2)
            goto overflow2;
        linebuf[lx++] = ' ';
    }
    for (j = 0; j < len; j++) {
        if (linebuflen < lx + 2)
            goto overflow2;
        ch = ptr[j];
        linebuf[lx++] = (lx_isascii(ch) && lx_isprint(ch)) ? ch : '.';
    }
nil:
    linebuf[lx] = '\0';
    return lx;
overflow2:
    linebuf[lx++] = '\0';
overflow1:
    return ascii ? ascii_column + len : (groupsize * 2 + 1) * ngroups - 1;
}
#endif /* !KLD_HEX_UPCORE */

// lib/vsprintf.c: num_to_str
// upstream fills tmp[] least-significant digit first (put_dec emits reversed
// pairs) and then copies it back out in reverse, so the result is the normal
// decimal string. The container links libc printf, so build the forward string
// once and copy it straight across (no second reversal). Same contract: return
// the written length, or 0 when it does not fit.
int num_to_str(char *buf, int size, unsigned long long num, unsigned int width)
{
    char tmp[sizeof(num) * 3];
    int idx, len;

    if (num <= 9) {
        tmp[0] = '0' + num;
        len = 1;
    } else {
        len = snprintf(tmp, sizeof(tmp), "%llu", num);
        if (len <= 0 || len >= (int)sizeof(tmp))
            return 0;
    }

    if (len > size || width > size)
        return 0;

    if (width > len) {
        width = width - len;
        for (idx = 0; idx < (int)width; idx++)
            buf[idx] = ' ';
    } else {
        width = 0;
    }

    for (idx = 0; idx < len; ++idx)
        buf[idx + width] = tmp[idx];

    return len + width;
}

// lib/vsprintf.c: simple_strtol
// the container's simple_strtoul() lives in lx_misc.c (generic); simple_strtol
// is the only signed form lib/cmdline.c uses, and the drm family's private
// copy in lx_drm_mm.c is filtered out of every other container.
long simple_strtol(const char *cp, char **endp, unsigned int base)
{
    if (*cp == '-')
        return -simple_strtoul(cp + 1, endp, base);

    return simple_strtoul(cp, endp, base);
}

// lib/cmdline.c
static int get_range(char **str, int *pint, int n)
{
    int x, inc_counter, upper_range;

    (*str)++;
    upper_range = simple_strtol((*str), NULL, 0);
    inc_counter = upper_range - *pint;
    for (x = *pint; n && x < upper_range; x++, n--)
        *pint++ = x;
    return inc_counter;
}

int get_option(char **str, int *pint)
{
    char *cur = *str;
    int value;

    if (!cur || !(*cur))
        return 0;
    if (*cur == '-')
        value = -simple_strtoull(++cur, str, 0);
    else
        value = simple_strtoull(cur, str, 0);
    if (pint)
        *pint = value;
    if (cur == *str)
        return 0;
    if (**str == ',') {
        (*str)++;
        return 2;
    }
    if (**str == '-')
        return 3;

    return 1;
}

char *get_options(const char *str, int nints, int *ints)
{
    bool validate = (nints == 0);
    int res, i = 1;

    while (i < nints || validate) {
        int *pint = validate ? ints : ints + i;

        res = get_option((char **)&str, pint);
        if (res == 0)
            break;
        if (res == 3) {
            int n = validate ? 0 : nints - i;
            int range_nums;

            range_nums = get_range((char **)&str, pint, n);
            if (range_nums < 0)
                break;
            /*
             * Decrement the result by one to leave out the
             * last number in the range.  The next iteration
             * will handle the upper number in the range
             */
            i += (range_nums - 1);
        }
        i++;
        if (res == 1)
            break;
    }
    ints[0] = i - 1;
    return (char *)str;
}

unsigned long long memparse(const char *ptr, char **retptr)
{
    char *endptr;	/* local pointer to end of parsed string */

    unsigned long long ret = simple_strtoull(ptr, &endptr, 0);

    switch (*endptr) {
    case 'E':
    case 'e':
        ret <<= 10;
        fallthrough;
    case 'P':
    case 'p':
        ret <<= 10;
        fallthrough;
    case 'T':
    case 't':
        ret <<= 10;
        fallthrough;
    case 'G':
    case 'g':
        ret <<= 10;
        fallthrough;
    case 'M':
    case 'm':
        ret <<= 10;
        fallthrough;
    case 'K':
    case 'k':
        ret <<= 10;
        endptr++;
        fallthrough;
    default:
        break;
    }

    if (retptr)
        *retptr = endptr;

    return ret;
}

bool parse_option_str(const char *str, const char *option)
{
    while (*str) {
        if (!strncmp(str, option, strlen(option))) {
            str += strlen(option);
            if (!*str || *str == ',')
                return true;
        }

        while (*str && *str != ',')
            str++;

        if (*str == ',')
            str++;
    }

    return false;
}

char *next_arg(char *args, char **param, char **val)
{
    unsigned int i, equals = 0;
    int in_quote = 0, quoted = 0;

    if (*args == '"') {
        args++;
        in_quote = 1;
        quoted = 1;
    }

    for (i = 0; args[i]; i++) {
        if (lx_isspace(args[i]) && !in_quote)
            break;
        if (equals == 0) {
            if (args[i] == '=')
                equals = i;
        }
        if (args[i] == '"')
            in_quote = !in_quote;
    }

    *param = args;
    if (!equals)
        *val = NULL;
    else {
        args[equals] = '\0';
        *val = args + equals + 1;

        /* Don't include quotes in value. */
        if (**val == '"') {
            (*val)++;
            if (args[i-1] == '"')
                args[i-1] = '\0';
        }
    }
    if (quoted && i > 0 && args[i-1] == '"')
        args[i-1] = '\0';

    if (args[i]) {
        args[i] = '\0';
        args += i + 1;
    } else
        args += i;

    /* Chew up trailing spaces. */
    return lx_skip_spaces(args);
}

// end of file.
