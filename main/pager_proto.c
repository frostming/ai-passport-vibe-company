// main/pager_proto.c —— 线协议 v2 实现。详见 pager_proto.h。
#include "pager_proto.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pager_json.h"
#include "pager_utf8.h"

// 单条消息允许的最大 token 数。最复杂的 question（4 题 × 6 选项）约 90 个，
// 留出余量给桥接端未来新增的可选字段。每个 token 10 字节 → 2.5 KB 栈。
#define PAGER_DECODE_MAX_TOKS 256
// 字符串反转义暂存区：大于任一字段的码点上限 × 4，保证截断一定被 sanitize 察觉。
#define PAGER_DECODE_SCRATCH  1024

// ===========================================================================
// 帧解码
// ===========================================================================
void pager_frame_rx_reset(pager_frame_rx_t *rx)
{
    if (rx == NULL) return;
    rx->hdr_got = 0;
    rx->type = 0;
    rx->payload_len = 0;
    rx->payload_got = 0;
    rx->in_payload = false;
    rx->buf[0] = '\0';
}

pager_frame_result_t pager_frame_feed(pager_frame_rx_t *rx, const uint8_t *data, size_t len,
                                      size_t *consumed)
{
    size_t i = 0;
    if (consumed) *consumed = 0;
    if (rx == NULL || (data == NULL && len > 0)) return PF_NEED_MORE;

    while (i < len) {
        if (!rx->in_payload) {
            rx->hdr[rx->hdr_got++] = data[i++];
            if (rx->hdr_got < PAGER_FRAME_HDR_LEN) continue;
            rx->hdr_got = 0;
            rx->type = rx->hdr[0];
            rx->payload_len = (uint16_t)((rx->hdr[1] << 8) | rx->hdr[2]);
            rx->payload_got = 0;
            // 超长判定只针对已知类型；未知类型按长度跳过（u16 最长 65535，流式丢弃无需缓冲）。
            if ((rx->type == PAGER_FRAME_JSON && rx->payload_len > PAGER_JSON_MAX) ||
                (rx->type == PAGER_FRAME_AUDIO && rx->payload_len > PAGER_AUDIO_MAX) ||
                (rx->type == PAGER_FRAME_ADPCM && rx->payload_len > PAGER_ADPCM_MAX)) {
                if (consumed) *consumed = i;
                return PF_OVERSIZE;
            }
            if (rx->payload_len == 0) {
                if (rx->type == PAGER_FRAME_JSON) {
                    // 空 JSON 帧：交给上层，解码会判为无效并忽略。
                    rx->buf[0] = '\0';
                    if (consumed) *consumed = i;
                    return PF_JSON;
                }
                rx->skipped_frames++;
                continue;
            }
            rx->in_payload = true;
            continue;
        }

        size_t want = (size_t)(rx->payload_len - rx->payload_got);
        size_t take = len - i < want ? len - i : want;
        if (rx->type == PAGER_FRAME_JSON) {
            memcpy(rx->buf + rx->payload_got, data + i, take);
        }
        rx->payload_got = (uint16_t)(rx->payload_got + take);
        i += take;
        if (rx->payload_got == rx->payload_len) {
            rx->in_payload = false;
            if (rx->type == PAGER_FRAME_JSON) {
                rx->buf[rx->payload_len] = '\0';
                if (consumed) *consumed = i;
                return PF_JSON;
            }
            rx->skipped_frames++;   // 音频（方向错误）或未知类型：忽略
        }
    }
    if (consumed) *consumed = i;
    return PF_NEED_MORE;
}

bool pager_frame_header(uint8_t type, size_t len, uint8_t out[PAGER_FRAME_HDR_LEN])
{
    size_t limit = type == PAGER_FRAME_AUDIO ? PAGER_AUDIO_MAX
                 : type == PAGER_FRAME_ADPCM ? PAGER_ADPCM_MAX
                                             : PAGER_JSON_MAX;
    if (len > limit || out == NULL) return false;
    out[0] = type;
    out[1] = (uint8_t)(len >> 8);
    out[2] = (uint8_t)(len & 0xFF);
    return true;
}

// ===========================================================================
// 条目内存管理
// ===========================================================================
void pager_item_free(pager_item_t *item)
{
    if (item == NULL) return;
    free(item->body);
    for (unsigned q = 0; q < PAGER_MAX_QUESTIONS; ++q) {
        free(item->questions[q].text);
        for (unsigned o = 0; o < PAGER_MAX_OPTIONS; ++o) free(item->questions[q].opts[o]);
    }
    free(item);
}

void pager_msg_release(pager_msg_t *msg)
{
    if (msg == NULL) return;
    pager_item_free(msg->item);
    msg->item = NULL;
}

// ===========================================================================
// 消息解码辅助
// ===========================================================================
typedef struct {
    const char *js;
    const pager_json_tok_t *toks;
    int n;
    char scratch[PAGER_DECODE_SCRATCH];
} decode_ctx_t;

// 读取 obj[key] 字符串，清洗并截断到 max_cp 写入 dst。缺失/类型错误时写空串并返回 false。
static bool get_text(decode_ctx_t *c, int obj, const char *key, char *dst, size_t dst_size,
                     size_t max_cp, bool keep_newlines)
{
    dst[0] = '\0';
    int t = pager_json_get(c->js, c->toks, c->n, obj, key);
    if (t < 0 || c->toks[t].type != PJ_STRING) return false;
    size_t raw_len = 0;
    (void)pager_json_string(c->js, c->toks, t, c->scratch, sizeof(c->scratch), &raw_len);
    pager_utf8_sanitize(dst, dst_size, c->scratch, raw_len, max_cp, keep_newlines);
    return true;
}

// 同 get_text，但分配恰好大小的堆字符串。缺失时返回 ""（仍是 malloc 的）。
// 内存不足返回 NULL。
static char *dup_text(decode_ctx_t *c, int obj, const char *key, size_t max_cp,
                      bool keep_newlines)
{
    char tmp[PAGER_BYTES(PAGER_DETAIL_CP)];
    tmp[0] = '\0';
    int t = obj >= 0 && key == NULL ? obj : pager_json_get(c->js, c->toks, c->n, obj, key);
    if (t >= 0 && c->toks[t].type == PJ_STRING) {
        size_t raw_len = 0;
        (void)pager_json_string(c->js, c->toks, t, c->scratch, sizeof(c->scratch), &raw_len);
        pager_utf8_sanitize(tmp, sizeof(tmp), c->scratch, raw_len, max_cp, keep_newlines);
    }
    size_t n = strlen(tmp);
    char *s = malloc(n + 1);
    if (s) memcpy(s, tmp, n + 1);
    return s;
}

// ID 必须原样回显，因此不清洗也不截断：超长、含控制字符或引号/反斜杠的 ID 直接判无效。
// 允许缺失时（optional=true）写空串返回 true。
static bool get_id(decode_ctx_t *c, int obj, const char *key, char dst[PAGER_ID_MAX],
                   bool optional)
{
    dst[0] = '\0';
    int t = pager_json_get(c->js, c->toks, c->n, obj, key);
    if (t < 0) return optional;
    // result.ref 可能是数字（voice seq），统一以十进制字符串表示。
    if (c->toks[t].type == PJ_NUMBER) {
        int64_t v = 0;
        if (!pager_json_int(c->js, c->toks, t, &v) || v < 0) return false;
        snprintf(dst, PAGER_ID_MAX, "%lld", (long long)v);
        return true;
    }
    if (c->toks[t].type != PJ_STRING) return optional;
    size_t len = 0;
    if (!pager_json_string(c->js, c->toks, t, dst, PAGER_ID_MAX, &len)) {
        dst[0] = '\0';
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)dst[i];
        if (ch < 0x20 || ch == '"' || ch == '\\' || ch == 0x7F) {
            dst[0] = '\0';
            return false;
        }
    }
    if (!pager_utf8_valid(dst, len)) {
        dst[0] = '\0';
        return false;
    }
    return optional || len > 0;
}

static bool get_bool(decode_ctx_t *c, int obj, const char *key, bool def)
{
    bool v = def;
    int t = pager_json_get(c->js, c->toks, c->n, obj, key);
    if (t >= 0) (void)pager_json_bool(c->toks, t, &v);
    return v;
}

// 读取非负整数并钳位到 [0, max]；缺失/非法返回 def。
static int64_t get_uint(decode_ctx_t *c, int obj, const char *key, int64_t def, int64_t max)
{
    int t = pager_json_get(c->js, c->toks, c->n, obj, key);
    int64_t v = 0;
    if (t < 0 || !pager_json_int(c->js, c->toks, t, &v)) return def;
    if (v < 0) return 0;
    return v > max ? max : v;
}

static pager_item_t *new_item(pager_item_kind_t kind)
{
    pager_item_t *it = calloc(1, sizeof(*it));
    if (it) it->kind = kind;
    return it;
}

static bool decode_question(decode_ctx_t *c, int qobj, pager_question_t *q)
{
    if (c->toks[qobj].type != PJ_OBJECT) return false;
    get_text(c, qobj, "h", q->header, sizeof(q->header), PAGER_HEADER_CP, false);
    q->text = dup_text(c, qobj, "q", PAGER_QUESTION_CP, true);
    if (q->text == NULL) return false;
    q->multi = get_bool(c, qobj, "multi", false);
    q->custom = get_bool(c, qobj, "custom", false);
    int arr = pager_json_get(c->js, c->toks, c->n, qobj, "opts");
    unsigned n = pager_json_array_len(c->toks, c->n, arr);
    if (n > PAGER_MAX_OPTIONS) n = PAGER_MAX_OPTIONS;   // 防御：超出的选项丢弃
    for (unsigned i = 0; i < n; ++i) {
        int o = pager_json_array_at(c->toks, c->n, arr, i);
        if (o < 0 || c->toks[o].type != PJ_STRING) continue;   // 非字符串选项跳过
        char *label = dup_text(c, o, NULL, PAGER_LABEL_CP, false);
        if (label == NULL) return false;
        q->opts[q->n_opts++] = label;
    }
    // 既无选项又不允许自定义回答的问题无法作答：允许它存在，但用户只能拒绝回答。
    return true;
}


bool pager_msg_decode(const char *json, size_t len, pager_msg_t *out)
{
    if (out == NULL) return false;
    memset(out, 0, sizeof(*out));
    out->type = PM_INVALID;
    if (json == NULL || len == 0 || len > PAGER_JSON_MAX) return false;

    pager_json_tok_t toks[PAGER_DECODE_MAX_TOKS];
    int n = pager_json_parse(json, len, toks, PAGER_DECODE_MAX_TOKS);
    if (n <= 0) return false;

    // decode_ctx_t 含 1 KB scratch，放在栈上（调用者为网络任务，栈已预留）。
    decode_ctx_t c = { .js = json, .toks = toks, .n = n };
    int t = pager_json_get(json, toks, n, 0, "t");
    if (t < 0 || toks[t].type != PJ_STRING) return false;

#define IS(name) pager_json_str_eq(json, toks, t, name)
    if (IS("pong")) {
        out->type = PM_PONG;
    } else if (IS("welcome")) {
        // v2 不再有应用层 token：BLE 绑定即安全边界，welcome 只带 Mac 名称。
        get_text(&c, 0, "name", out->name, sizeof(out->name), PAGER_NAME_CP, false);
        out->type = PM_WELCOME;
    } else if (IS("status")) {
        out->running = (int)get_uint(&c, 0, "running", 0, 999);
        out->pending = (int)get_uint(&c, 0, "pending", 0, 999);
        out->alma = get_bool(&c, 0, "alma", false);
        out->type = PM_STATUS;
    } else if (IS("gone")) {
        if (!get_id(&c, 0, "id", out->id, false)) return false;
        out->type = PM_GONE;
    } else if (IS("asr")) {
        int64_t seq = get_uint(&c, 0, "seq", -1, UINT32_MAX);
        if (seq < 0) return false;
        out->seq = (uint32_t)seq;
        out->ok = get_bool(&c, 0, "ok", false);
        get_text(&c, 0, out->ok ? "text" : "err", out->text, sizeof(out->text),
                 out->ok ? PAGER_ASR_CP : PAGER_ERR_CP, false);
        out->type = PM_ASR;
    } else if (IS("result")) {
        if (!get_id(&c, 0, "ref", out->id, false)) return false;
        out->ok = get_bool(&c, 0, "ok", false);
        get_text(&c, 0, "err", out->text, sizeof(out->text), PAGER_ERR_CP, false);
        out->type = PM_RESULT;
    } else if (IS("approval") || IS("question") || IS("done")) {
        pager_item_kind_t kind = IS("approval") ? PAGER_ITEM_APPROVAL
                               : IS("question") ? PAGER_ITEM_QUESTION
                                                : PAGER_ITEM_DONE;
        pager_item_t *it = new_item(kind);
        if (it == NULL) return false;
        bool ok = true;
        if (kind != PAGER_ITEM_DONE) ok = get_id(&c, 0, "id", it->id, false);
        // done 必须带 thread（用于语音回复与去重）；审批/提问的 thread 可选。
        if (ok) ok = get_id(&c, 0, "thread", it->thread, kind != PAGER_ITEM_DONE);
        if (ok) {
            get_text(&c, 0, "title", it->title, sizeof(it->title), PAGER_TITLE_CP, false);
            if (it->title[0] == '\0') {
                // 标题缺失时给一个可见占位，避免空白卡片。
                snprintf(it->title, sizeof(it->title), "%s", "(无标题)");
            }
        }
        if (ok && kind == PAGER_ITEM_APPROVAL) {
            get_text(&c, 0, "tool", it->tool, sizeof(it->tool), PAGER_TOOL_CP, false);
            it->body = dup_text(&c, 0, "detail", PAGER_DETAIL_CP, true);
            ok = it->body != NULL;
        } else if (ok && kind == PAGER_ITEM_DONE) {
            it->body = dup_text(&c, 0, "text", PAGER_DONE_TEXT_CP, true);
            it->err = get_bool(&c, 0, "err", false);
            ok = it->body != NULL;
        } else if (ok) {
            it->body = dup_text(&c, 0, "__none__", 0, false);   // 统一保证 body 非 NULL
            ok = it->body != NULL;
            int arr = pager_json_get(json, toks, n, 0, "qs");
            unsigned nq = pager_json_array_len(toks, n, arr);
            if (nq == 0) ok = false;   // 没有问题的提问无意义
            if (nq > PAGER_MAX_QUESTIONS) nq = PAGER_MAX_QUESTIONS;
            for (unsigned i = 0; ok && i < nq; ++i) {
                int q = pager_json_array_at(toks, n, arr, i);
                ok = q >= 0 && decode_question(&c, q, &it->questions[i]);
                if (ok) it->n_questions++;
            }
        }
        if (!ok) {
            pager_item_free(it);
            return false;
        }
        out->item = it;
        out->type = kind == PAGER_ITEM_APPROVAL ? PM_APPROVAL
                  : kind == PAGER_ITEM_QUESTION ? PM_QUESTION
                                                : PM_DONE;
    } else {
        out->type = PM_UNKNOWN;
    }
#undef IS
    return true;
}

// ===========================================================================
// JSON 构造
// ===========================================================================
typedef struct {
    char *buf;
    size_t size;
    size_t len;
    bool overflow;
} jw_t;

static void jw_raw(jw_t *w, const char *s, size_t n)
{
    if (w->overflow) return;
    if (w->len + n + 1 > w->size) {
        w->overflow = true;
        return;
    }
    memcpy(w->buf + w->len, s, n);
    w->len += n;
    w->buf[w->len] = '\0';
}

static void jw_lit(jw_t *w, const char *s)
{
    jw_raw(w, s, strlen(s));
}

static void jw_fmt(jw_t *w, const char *fmt, ...)
{
    char tmp[48];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        w->overflow = true;
        return;
    }
    jw_raw(w, tmp, (size_t)n);
}

// 写出带引号、已转义的 JSON 字符串。非 ASCII 字节原样输出（输入应为合法 UTF-8）。
static void jw_str(jw_t *w, const char *s)
{
    jw_raw(w, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; ++p) {
        if (*p == '"') {
            jw_raw(w, "\\\"", 2);
        } else if (*p == '\\') {
            jw_raw(w, "\\\\", 2);
        } else if (*p < 0x20) {
            char esc[8];
            snprintf(esc, sizeof(esc), "\\u%04x", *p);
            jw_raw(w, esc, 6);
        } else {
            jw_raw(w, (const char *)p, 1);
        }
    }
    jw_raw(w, "\"", 1);
}

static size_t jw_done(jw_t *w)
{
    if (w->overflow) {
        if (w->size) w->buf[0] = '\0';
        return 0;
    }
    return w->len;
}

#define JW_INIT(out, size) { .buf = (out), .size = (size), .len = 0, .overflow = (out) == NULL || (size) == 0 }

size_t pager_build_hello(char *out, size_t size, const char *dev, const char *fw)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"hello\",\"v\":2,\"dev\":");
    jw_str(&w, dev);
    jw_lit(&w, ",\"fw\":");
    jw_str(&w, fw);
    jw_lit(&w, "}");
    return jw_done(&w);
}

size_t pager_build_ping(char *out, size_t size)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"ping\"}");
    return jw_done(&w);
}

size_t pager_build_approve(char *out, size_t size, const char *id, bool allow)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"approve\",\"id\":");
    jw_str(&w, id);
    jw_lit(&w, allow ? ",\"action\":\"allow_once\"}" : ",\"action\":\"deny\"}");
    return jw_done(&w);
}

size_t pager_build_answer(char *out, size_t size, const pager_item_t *item)
{
    jw_t w = JW_INIT(out, size);
    if (item == NULL || item->kind != PAGER_ITEM_QUESTION) return 0;
    jw_lit(&w, "{\"t\":\"answer\",\"id\":");
    jw_str(&w, item->id);
    jw_lit(&w, ",\"answers\":[");
    for (unsigned q = 0; q < item->n_questions; ++q) {
        const pager_answer_t *a = &item->answers[q];
        if (q) jw_lit(&w, ",");
        if (a->voice_seq != 0) {
            jw_fmt(&w, "{\"seq\":%lu}", (unsigned long)a->voice_seq);
        } else {
            jw_lit(&w, "{\"sel\":[");
            bool first = true;
            for (unsigned o = 0; o < item->questions[q].n_opts; ++o) {
                if (a->sel_mask & (1u << o)) {
                    jw_fmt(&w, first ? "%u" : ",%u", o);
                    first = false;
                }
            }
            jw_lit(&w, "]}");
        }
    }
    jw_lit(&w, "]}");
    return jw_done(&w);
}

size_t pager_build_decline(char *out, size_t size, const char *id)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"decline\",\"id\":");
    jw_str(&w, id);
    jw_lit(&w, "}");
    return jw_done(&w);
}

size_t pager_build_voice_begin(char *out, size_t size, uint32_t seq, bool thread_ctx,
                               const char *id)
{
    jw_t w = JW_INIT(out, size);
    jw_fmt(&w, "{\"t\":\"voice_begin\",\"seq\":%lu", (unsigned long)seq);
    jw_lit(&w, thread_ctx ? ",\"ctx\":\"thread\",\"id\":" : ",\"ctx\":\"answer\",\"id\":");
    jw_str(&w, id);
    jw_lit(&w, "}");
    return jw_done(&w);
}

static size_t build_seq_only(char *out, size_t size, const char *type, uint32_t seq)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"");
    jw_lit(&w, type);
    jw_fmt(&w, "\",\"seq\":%lu}", (unsigned long)seq);
    return jw_done(&w);
}

size_t pager_build_voice_end(char *out, size_t size, uint32_t seq)
{
    return build_seq_only(out, size, "voice_end", seq);
}

size_t pager_build_voice_cancel(char *out, size_t size, uint32_t seq)
{
    return build_seq_only(out, size, "voice_cancel", seq);
}

size_t pager_build_voice_commit(char *out, size_t size, uint32_t seq)
{
    return build_seq_only(out, size, "voice_commit", seq);
}

size_t pager_build_dismiss(char *out, size_t size, const char *id)
{
    jw_t w = JW_INIT(out, size);
    jw_lit(&w, "{\"t\":\"dismiss\",\"id\":");
    jw_str(&w, id);
    jw_lit(&w, "}");
    return jw_done(&w);
}
