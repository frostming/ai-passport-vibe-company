// main/pager_json.c —— 有界 JSON 解析实现。详见 pager_json.h。
#include "pager_json.h"

#include <string.h>

#include "pager_utf8.h"

// 解析器内部状态。stack 保存打开中的容器 token 下标。
typedef struct {
    const char *js;
    size_t len;
    size_t pos;
    pager_json_tok_t *toks;
    unsigned max;
    unsigned n;
    int stack[PAGER_JSON_MAX_DEPTH + 1];
    int depth;
} parser_t;

static void skip_ws(parser_t *p)
{
    while (p->pos < p->len) {
        char c = p->js[p->pos];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        p->pos++;
    }
}

static int alloc_tok(parser_t *p, uint8_t type, size_t start)
{
    if (p->n >= p->max) return PJ_ERR_NOMEM;
    pager_json_tok_t *t = &p->toks[p->n];
    t->type = type;
    t->depth = (uint8_t)p->depth;
    t->start = (uint16_t)start;
    t->end = (uint16_t)start;
    t->next = (uint16_t)(p->n + 1);
    t->count = 0;
    // 记入父容器的子计数
    if (p->depth > 0) p->toks[p->stack[p->depth - 1]].count++;
    return (int)p->n++;
}

static bool is_hex(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

// 扫描字符串（p->pos 指向开引号）。只校验语法，不反转义。
static int scan_string(parser_t *p)
{
    size_t start = ++p->pos;   // 跳过开引号
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->js[p->pos];
        if (c == '"') {
            int idx = alloc_tok(p, PJ_STRING, start);
            if (idx < 0) return idx;
            p->toks[idx].end = (uint16_t)p->pos;
            p->pos++;
            return idx;
        }
        if (c < 0x20) return PJ_ERR_SYNTAX;   // JSON 字符串不允许原始控制字符
        if (c == '\\') {
            if (p->pos + 1 >= p->len) return PJ_ERR_SYNTAX;
            char e = p->js[p->pos + 1];
            if (e == 'u') {
                if (p->pos + 5 >= p->len) return PJ_ERR_SYNTAX;
                for (int k = 2; k <= 5; ++k) {
                    if (!is_hex(p->js[p->pos + (size_t)k])) return PJ_ERR_SYNTAX;
                }
                p->pos += 6;
                continue;
            }
            if (strchr("\"\\/bfnrt", e) == NULL || e == '\0') return PJ_ERR_SYNTAX;
            p->pos += 2;
            continue;
        }
        p->pos++;
    }
    return PJ_ERR_SYNTAX;   // 缺少闭引号
}

static int scan_literal(parser_t *p, const char *lit, uint8_t type)
{
    size_t n = strlen(lit);
    if (p->len - p->pos < n || memcmp(p->js + p->pos, lit, n) != 0) return PJ_ERR_SYNTAX;
    int idx = alloc_tok(p, type, p->pos);
    if (idx < 0) return idx;
    p->pos += n;
    p->toks[idx].end = (uint16_t)p->pos;
    return idx;
}

static int scan_number(parser_t *p)
{
    size_t start = p->pos;
    size_t i = p->pos;
    if (i < p->len && p->js[i] == '-') i++;
    if (i >= p->len) return PJ_ERR_SYNTAX;
    if (p->js[i] == '0') {
        i++;
    } else if (p->js[i] >= '1' && p->js[i] <= '9') {
        while (i < p->len && p->js[i] >= '0' && p->js[i] <= '9') i++;
    } else {
        return PJ_ERR_SYNTAX;
    }
    if (i < p->len && p->js[i] == '.') {
        i++;
        if (i >= p->len || p->js[i] < '0' || p->js[i] > '9') return PJ_ERR_SYNTAX;
        while (i < p->len && p->js[i] >= '0' && p->js[i] <= '9') i++;
    }
    if (i < p->len && (p->js[i] == 'e' || p->js[i] == 'E')) {
        i++;
        if (i < p->len && (p->js[i] == '+' || p->js[i] == '-')) i++;
        if (i >= p->len || p->js[i] < '0' || p->js[i] > '9') return PJ_ERR_SYNTAX;
        while (i < p->len && p->js[i] >= '0' && p->js[i] <= '9') i++;
    }
    int idx = alloc_tok(p, PJ_NUMBER, start);
    if (idx < 0) return idx;
    p->toks[idx].end = (uint16_t)i;
    p->pos = i;
    return idx;
}

int pager_json_parse(const char *js, size_t len, pager_json_tok_t *toks, unsigned max_toks)
{
    if (js == NULL || toks == NULL || max_toks == 0) return PJ_ERR_NOMEM;
    if (len > 65535) return PJ_ERR_TOO_LONG;

    parser_t p = { .js = js, .len = len, .toks = toks, .max = max_toks };
    // 状态：在容器内时，expect_value 表示下一个是值；对象中 expect_key 表示下一个是键。
    bool done = false;

    skip_ws(&p);
    if (p.pos >= len || js[p.pos] != '{') return PJ_ERR_NOT_OBJECT;

    // 期望标志：容器刚打开时允许直接关闭；逗号之后必须有元素。
    enum { WANT_VALUE, WANT_KEY, WANT_COLON, WANT_COMMA_OR_CLOSE, WANT_KEY_OR_CLOSE,
           WANT_VALUE_OR_CLOSE } want = WANT_VALUE;

    while (!done) {
        skip_ws(&p);
        if (p.pos >= len) return PJ_ERR_SYNTAX;
        char c = js[p.pos];
        bool in_object = p.depth > 0 && toks[p.stack[p.depth - 1]].type == PJ_OBJECT;

        switch (want) {
        case WANT_COLON:
            if (c != ':') return PJ_ERR_SYNTAX;
            p.pos++;
            want = WANT_VALUE;
            continue;
        case WANT_COMMA_OR_CLOSE:
            if (c == ',') {
                p.pos++;
                want = in_object ? WANT_KEY : WANT_VALUE;
                continue;
            }
            if ((c == '}' && in_object) || (c == ']' && !in_object)) {
                goto close_container;
            }
            return PJ_ERR_SYNTAX;
        case WANT_KEY_OR_CLOSE:
            if (c == '}') goto close_container;
            /* fallthrough */
        case WANT_KEY: {
            if (c != '"') return PJ_ERR_SYNTAX;
            int r = scan_string(&p);
            if (r < 0) return r;
            want = WANT_COLON;
            continue;
        }
        case WANT_VALUE_OR_CLOSE:
            if (c == ']') goto close_container;
            /* fallthrough */
        case WANT_VALUE:
            break;
        }

        // 解析一个值
        {
            int r;
            if (c == '{' || c == '[') {
                if (p.depth >= PAGER_JSON_MAX_DEPTH) return PJ_ERR_DEPTH;
                r = alloc_tok(&p, c == '{' ? PJ_OBJECT : PJ_ARRAY, p.pos);
                if (r < 0) return r;
                p.stack[p.depth++] = r;
                p.pos++;
                want = (c == '{') ? WANT_KEY_OR_CLOSE : WANT_VALUE_OR_CLOSE;
                continue;
            } else if (c == '"') {
                r = scan_string(&p);
            } else if (c == 't') {
                r = scan_literal(&p, "true", PJ_TRUE);
            } else if (c == 'f') {
                r = scan_literal(&p, "false", PJ_FALSE);
            } else if (c == 'n') {
                r = scan_literal(&p, "null", PJ_NULL);
            } else {
                r = scan_number(&p);
            }
            if (r < 0) return r;
            want = WANT_COMMA_OR_CLOSE;
            continue;
        }

close_container:
        {
            int idx = p.stack[--p.depth];
            p.pos++;
            toks[idx].end = (uint16_t)p.pos;
            toks[idx].next = (uint16_t)p.n;
            if (p.depth == 0) {
                done = true;
            } else {
                want = WANT_COMMA_OR_CLOSE;
            }
        }
    }

    skip_ws(&p);
    if (p.pos != len) return PJ_ERR_SYNTAX;   // 顶层对象之后不允许尾随内容
    return (int)p.n;
}

bool pager_json_str_eq(const char *js, const pager_json_tok_t *toks, int tok, const char *lit)
{
    if (tok < 0 || toks[tok].type != PJ_STRING || lit == NULL) return false;
    size_t n = (size_t)(toks[tok].end - toks[tok].start);
    return strlen(lit) == n && memcmp(js + toks[tok].start, lit, n) == 0;
}

int pager_json_get(const char *js, const pager_json_tok_t *toks, int ntoks, int obj,
                   const char *key)
{
    if (obj < 0 || obj >= ntoks || toks[obj].type != PJ_OBJECT) return -1;
    int i = obj + 1;
    int end = toks[obj].next;
    while (i < end && i < ntoks) {
        int key_tok = i;
        int val = i + 1;
        if (val >= ntoks) return -1;
        if (pager_json_str_eq(js, toks, key_tok, key)) return val;
        i = toks[val].next;   // 跳过整个值子树
    }
    return -1;
}

unsigned pager_json_array_len(const pager_json_tok_t *toks, int ntoks, int arr)
{
    if (arr < 0 || arr >= ntoks || toks[arr].type != PJ_ARRAY) return 0;
    return toks[arr].count;
}

int pager_json_array_at(const pager_json_tok_t *toks, int ntoks, int arr, unsigned index)
{
    if (index >= pager_json_array_len(toks, ntoks, arr)) return -1;
    int i = arr + 1;
    for (unsigned k = 0; k < index; ++k) {
        i = toks[i].next;
        if (i >= ntoks) return -1;
    }
    return i;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return c - 'A' + 10;
}

static uint32_t read_u16_hex(const char *s)
{
    return (uint32_t)((hex_val(s[0]) << 12) | (hex_val(s[1]) << 8) | (hex_val(s[2]) << 4) |
                      hex_val(s[3]));
}

bool pager_json_string(const char *js, const pager_json_tok_t *toks, int tok, char *out,
                       size_t out_size, size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (out == NULL || out_size == 0) return false;
    out[0] = '\0';
    if (tok < 0 || toks[tok].type != PJ_STRING) return false;

    size_t o = 0;
    size_t i = toks[tok].start;
    const size_t end = toks[tok].end;
    bool complete = true;

    while (i < end) {
        char buf[4];
        size_t n;
        size_t adv;
        if (js[i] == '\\') {
            char e = js[i + 1];
            adv = 2;
            switch (e) {
            case 'b': buf[0] = '\b'; n = 1; break;
            case 'f': buf[0] = '\f'; n = 1; break;
            case 'n': buf[0] = '\n'; n = 1; break;
            case 'r': buf[0] = '\r'; n = 1; break;
            case 't': buf[0] = '\t'; n = 1; break;
            case 'u': {
                uint32_t cp = read_u16_hex(js + i + 2);
                adv = 6;
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    // 高代理：后面必须紧跟 \uDC00..\uDFFF，否则替换为 U+FFFD。
                    if (i + 12 <= end && js[i + 6] == '\\' && js[i + 7] == 'u') {
                        uint32_t lo = read_u16_hex(js + i + 8);
                        if (lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                            adv = 12;
                        } else {
                            cp = 0xFFFD;
                        }
                    } else {
                        cp = 0xFFFD;
                    }
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    cp = 0xFFFD;   // 孤立低代理
                }
                if (cp == 0) cp = ' ';   // \u0000 会截断 C 字符串，换成空格
                n = pager_utf8_encode(cp, buf);
                break;
            }
            default: buf[0] = e; n = 1; break;   // \" \\ \/
            }
        } else {
            buf[0] = js[i];
            n = 1;
            adv = 1;
            // 原始多字节 UTF-8：整段复制，保证截断落在码点边界。
            unsigned char c = (unsigned char)js[i];
            if (c >= 0xC0) {
                size_t want = (c >= 0xF0) ? 4 : (c >= 0xE0) ? 3 : 2;
                size_t k = 1;
                while (k < want && i + k < end && ((unsigned char)js[i + k] & 0xC0) == 0x80) {
                    buf[k] = js[i + k];
                    k++;
                }
                n = k;
                adv = k;
            }
        }
        if (o + n > out_size - 1) {
            complete = false;
            break;
        }
        memcpy(out + o, buf, n);
        o += n;
        i += adv;
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return complete;
}

bool pager_json_int(const char *js, const pager_json_tok_t *toks, int tok, int64_t *out)
{
    if (tok < 0 || out == NULL) return false;
    if (toks[tok].type != PJ_NUMBER && toks[tok].type != PJ_STRING) return false;
    size_t i = toks[tok].start;
    size_t end = toks[tok].end;
    bool neg = false;
    if (i < end && js[i] == '-') {
        neg = true;
        i++;
    }
    if (i >= end) return false;
    uint64_t v = 0;
    for (; i < end; ++i) {
        char c = js[i];
        if (c < '0' || c > '9') return false;   // 小数、指数或非数字字符串均拒绝
        if (v > (UINT64_C(0x7FFFFFFFFFFFFFFF) - (uint64_t)(c - '0')) / 10) return false;
        v = v * 10 + (uint64_t)(c - '0');
    }
    *out = neg ? -(int64_t)v : (int64_t)v;
    return true;
}

bool pager_json_bool(const pager_json_tok_t *toks, int tok, bool *out)
{
    if (tok < 0 || out == NULL) return false;
    if (toks[tok].type == PJ_TRUE) {
        *out = true;
        return true;
    }
    if (toks[tok].type == PJ_FALSE) {
        *out = false;
        return true;
    }
    return false;
}
