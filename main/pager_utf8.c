// main/pager_utf8.c —— UTF-8 清洗与截断实现。详见 pager_utf8.h。
#include "pager_utf8.h"

#include <string.h>

size_t pager_utf8_decode(const char *src, size_t len, uint32_t *out_cp)
{
    if (len == 0 || src == NULL) {
        if (out_cp) *out_cp = 0;
        return 0;
    }
    const uint8_t *s = (const uint8_t *)src;
    uint32_t cp = 0xFFFD;
    size_t need = 0;     // 后续续字节数量
    uint32_t min = 0;    // 该长度允许的最小码点，用于拒绝过长编码（overlong）

    if (s[0] < 0x80) {
        if (out_cp) *out_cp = s[0];
        return 1;
    } else if ((s[0] & 0xE0) == 0xC0) {
        need = 1; cp = s[0] & 0x1F; min = 0x80;
    } else if ((s[0] & 0xF0) == 0xE0) {
        need = 2; cp = s[0] & 0x0F; min = 0x800;
    } else if ((s[0] & 0xF8) == 0xF0) {
        need = 3; cp = s[0] & 0x07; min = 0x10000;
    } else {
        // 孤立续字节或 0xF8..0xFF：非法，只吞 1 字节。
        if (out_cp) *out_cp = 0xFFFD;
        return 1;
    }
    if (len < need + 1) {
        if (out_cp) *out_cp = 0xFFFD;
        return 1;
    }
    for (size_t i = 1; i <= need; ++i) {
        if ((s[i] & 0xC0) != 0x80) {
            if (out_cp) *out_cp = 0xFFFD;
            return 1;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        if (out_cp) *out_cp = 0xFFFD;
        return 1;
    }
    if (out_cp) *out_cp = cp;
    return need + 1;
}

size_t pager_utf8_encode(uint32_t cp, char *dst)
{
    uint8_t *d = (uint8_t *)dst;
    if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = 0xFFFD;
    if (cp < 0x80) {
        d[0] = (uint8_t)cp;
        return 1;
    }
    if (cp < 0x800) {
        d[0] = (uint8_t)(0xC0 | (cp >> 6));
        d[1] = (uint8_t)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        d[0] = (uint8_t)(0xE0 | (cp >> 12));
        d[1] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        d[2] = (uint8_t)(0x80 | (cp & 0x3F));
        return 3;
    }
    d[0] = (uint8_t)(0xF0 | (cp >> 18));
    d[1] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
    d[2] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
    d[3] = (uint8_t)(0x80 | (cp & 0x3F));
    return 4;
}

size_t pager_utf8_sanitize(char *dst, size_t dst_size, const char *src, size_t src_len,
                           size_t max_cp, bool keep_newlines)
{
    if (dst == NULL || dst_size == 0) return 0;
    dst[0] = '\0';
    if (src == NULL) return 0;

    const size_t cap = dst_size - 1;              // 可用字节（留 NUL）
    const size_t ell_len = sizeof(PAGER_UTF8_ELLIPSIS) - 1;
    size_t out = 0;           // 已写字节
    size_t cps = 0;           // 已写码点
    // “安全截断点”：在这里截断后还能追加省略号且不超过两项上限。
    size_t cut_bytes = 0;
    // 缓冲连省略号都放不下时，超限只能直接截断（不加省略号）。码点上限 ≥1 时省略号
    // 总能计入（max_cp==0 表示不限码点）。
    const bool cut_valid = cap >= ell_len;
    unsigned newline_run = 0; // 连续换行计数，用于折叠空行
    size_t i = 0;

    while (i < src_len) {
        uint32_t cp = 0;
        size_t used = pager_utf8_decode(src + i, src_len - i, &cp);
        if (used == 0) break;

        char enc[4];
        size_t enc_len = 0;
        if (cp == '\n' && keep_newlines) {
            if (newline_run >= 2) {   // 第三个及以后的连续换行直接丢弃
                i += used;
                continue;
            }
            enc[0] = '\n';
            enc_len = 1;
            newline_run++;
        } else if (cp == '\r' && keep_newlines) {
            i += used;               // CRLF 中的 CR 丢弃
            continue;
        } else if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp < 0xA0)) {
            enc[0] = ' ';            // 其他控制字符一律变空格，避免不可见字形
            enc_len = 1;
            newline_run = 0;
        } else {
            // 合法码点原样复制原始字节；非法序列 decode 已给出 0xFFFD。
            if (cp == 0xFFFD && !(used == 3 && memcmp(src + i, PAGER_UTF8_REPLACEMENT, 3) == 0)) {
                memcpy(enc, PAGER_UTF8_REPLACEMENT, 3);
                enc_len = 3;
            } else {
                memcpy(enc, src + i, used);
                enc_len = used;
            }
            newline_run = 0;
        }

        // 写入这个码点后是否仍在上限内？
        const bool fits = (out + enc_len <= cap) && (max_cp == 0 || cps + 1 <= max_cp);
        if (!fits) {
            // 超限：回退到安全截断点并追加省略号。
            if (cut_valid) {
                out = cut_bytes;
                memcpy(dst + out, PAGER_UTF8_ELLIPSIS, ell_len);
                out += ell_len;
            }
            dst[out] = '\0';
            return out;
        }
        memcpy(dst + out, enc, enc_len);
        out += enc_len;
        cps++;
        // 只要此刻还能再放省略号（字节和码点都够），就把截断点推进到这里。
        if (out + ell_len <= cap && (max_cp == 0 || cps + 1 <= max_cp)) {
            cut_bytes = out;
        }
        i += used;
    }
    dst[out] = '\0';
    return out;
}

size_t pager_utf8_count(const char *s)
{
    if (s == NULL) return 0;
    size_t len = strlen(s);
    size_t count = 0;
    size_t i = 0;
    while (i < len) {
        size_t used = pager_utf8_decode(s + i, len - i, NULL);
        if (used == 0) break;
        i += used;
        count++;
    }
    return count;
}

bool pager_utf8_valid(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        uint32_t cp = 0;
        size_t used = pager_utf8_decode(s + i, len - i, &cp);
        if (used == 0) return false;
        if (cp == 0xFFFD && !(used == 3 && memcmp(s + i, PAGER_UTF8_REPLACEMENT, 3) == 0)) {
            return false;
        }
        i += used;
    }
    return true;
}
