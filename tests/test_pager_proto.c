// tests/test_pager_proto.c —— 帧编解码、消息解码与 JSON 构造（线协议 v1）。
#include "pager_json.h"
#include "pager_proto.h"
#include "pager_test.h"
#include "pager_utf8.h"

static pager_frame_rx_t g_rx;

static size_t frame(uint8_t *out, uint8_t type, const char *payload, size_t len)
{
    out[0] = type;
    out[1] = (uint8_t)(len >> 8);
    out[2] = (uint8_t)len;
    memcpy(out + 3, payload, len);
    return len + 3;
}

static void test_frame_byte_by_byte(void)
{
    uint8_t buf[256];
    size_t n = 0;
    const char *a = "{\"t\":\"pong\"}";
    const char *b = "{\"t\":\"status\",\"running\":1}";
    n += frame(buf + n, 0x01, a, strlen(a));
    n += frame(buf + n, 0x7E, "junk!", 5);         // 未知类型：忽略
    n += frame(buf + n, 0x02, "\x01\x02\x03\x04", 4);   // 方向错误的音频：忽略
    n += frame(buf + n, 0x03, "\x00\x00\x00\x00\x77", 5);   // 方向错误的 ADPCM：忽略
    n += frame(buf + n, 0x01, b, strlen(b));
    pager_frame_rx_reset(&g_rx);
    int got = 0;
    for (size_t i = 0; i < n; ++i) {
        size_t used = 0;
        pager_frame_result_t r = pager_frame_feed(&g_rx, buf + i, 1, &used);
        CHECK_INT(used, 1);
        if (r == PF_JSON) {
            got++;
            CHECK_STR(g_rx.buf, got == 1 ? a : b);
        }
        CHECK(r != PF_OVERSIZE);
    }
    CHECK_INT(got, 2);
    CHECK_INT(g_rx.skipped_frames, 3);
}

static void test_frame_multi_in_one_chunk(void)
{
    uint8_t buf[256];
    size_t n = 0;
    n += frame(buf + n, 0x01, "{\"t\":\"a\"}", 9);
    n += frame(buf + n, 0x01, "{\"t\":\"b\"}", 9);
    pager_frame_rx_reset(&g_rx);
    size_t off = 0;
    int frames = 0;
    while (off < n) {
        size_t used = 0;
        pager_frame_result_t r = pager_frame_feed(&g_rx, buf + off, n - off, &used);
        off += used;
        if (r == PF_JSON) frames++;
        if (r == PF_NEED_MORE) break;
    }
    CHECK_INT(frames, 2);
    CHECK_INT(off, n);
}

static void test_frame_oversize(void)
{
    uint8_t hdr[3] = { 0x01, 0x10, 0x01 };   // 4097 > 4096
    pager_frame_rx_reset(&g_rx);
    size_t used = 0;
    CHECK_INT(pager_frame_feed(&g_rx, hdr, 3, &used), PF_OVERSIZE);
    uint8_t ok_hdr[3] = { 0x01, 0x10, 0x00 };  // 4096 正好允许
    pager_frame_rx_reset(&g_rx);
    CHECK_INT(pager_frame_feed(&g_rx, ok_hdr, 3, &used), PF_NEED_MORE);
    uint8_t audio[3] = { 0x02, 0x08, 0x01 };   // 2049 > 2048
    pager_frame_rx_reset(&g_rx);
    CHECK_INT(pager_frame_feed(&g_rx, audio, 3, &used), PF_OVERSIZE);
    uint8_t adpcm[3] = { 0x03, 0x08, 0x01 };   // ADPCM 同样 2049 > 2048
    pager_frame_rx_reset(&g_rx);
    CHECK_INT(pager_frame_feed(&g_rx, adpcm, 3, &used), PF_OVERSIZE);
    // 未知类型即便很长也只是流式跳过
    uint8_t unk[3] = { 0x55, 0xFF, 0xFF };
    pager_frame_rx_reset(&g_rx);
    CHECK_INT(pager_frame_feed(&g_rx, unk, 3, &used), PF_NEED_MORE);
    uint8_t h[3];
    CHECK(pager_frame_header(0x02, 2048, h));
    CHECK(h[0] == 2 && h[1] == 8 && h[2] == 0);
    CHECK(!pager_frame_header(0x02, 2049, h));
    CHECK(pager_frame_header(0x03, 2048, h));
    CHECK(h[0] == 3 && h[1] == 8 && h[2] == 0);
    CHECK(!pager_frame_header(0x03, 2049, h));
    CHECK(!pager_frame_header(0x01, 4097, h));
}

static pager_msg_t g_m;

static bool dec(const char *s)
{
    pager_msg_release(&g_m);
    return pager_msg_decode(s, strlen(s), &g_m);
}

static void test_decode_control_messages(void)
{
    CHECK(dec("{\"t\":\"welcome\",\"name\":\"MacBook\"}"));
    CHECK_INT(g_m.type, PM_WELCOME);
    CHECK_STR(g_m.name, "MacBook");
    // v1 遗留字段被忽略（v2 没有应用层 token）
    CHECK(dec("{\"t\":\"welcome\",\"token\":\"xyz\",\"name\":\"Mac\"}"));
    CHECK_STR(g_m.name, "Mac");
    // v1 的 pair / reject 在 v2 中已退役：按未知类型忽略
    CHECK(dec("{\"t\":\"pair\",\"code\":\"012345\"}"));
    CHECK_INT(g_m.type, PM_UNKNOWN);
    CHECK(dec("{\"t\":\"reject\"}"));
    CHECK_INT(g_m.type, PM_UNKNOWN);
    CHECK(dec("{\"t\":\"status\",\"running\":2,\"pending\":100000,\"alma\":true}"));
    CHECK_INT(g_m.running, 2);
    CHECK_INT(g_m.pending, 999);   // 钳位
    CHECK(g_m.alma);
    CHECK(dec("{\"t\":\"status\"}"));   // 字段缺失 → 默认值
    CHECK_INT(g_m.running, 0);
    CHECK(dec("{\"t\":\"gone\",\"id\":\"req-1\"}"));
    CHECK_STR(g_m.id, "req-1");
    CHECK(!dec("{\"t\":\"gone\"}"));
    CHECK(dec("{\"t\":\"asr\",\"seq\":7,\"ok\":true,\"text\":\"你好\"}"));
    CHECK_INT(g_m.seq, 7);
    CHECK(g_m.ok);
    CHECK_STR(g_m.text, "你好");
    CHECK(dec("{\"t\":\"asr\",\"seq\":8,\"ok\":false,\"err\":\"no speech\"}"));
    CHECK(!g_m.ok);
    CHECK_STR(g_m.text, "no speech");
    CHECK(dec("{\"t\":\"result\",\"ref\":\"req-1\",\"ok\":true}"));
    CHECK_STR(g_m.id, "req-1");
    CHECK(dec("{\"t\":\"result\",\"ref\":12,\"ok\":false,\"err\":\"x\"}"));   // 数字 ref
    CHECK_STR(g_m.id, "12");
    CHECK(dec("{\"t\":\"pong\"}"));
    CHECK_INT(g_m.type, PM_PONG);
    CHECK(dec("{\"t\":\"future_thing\",\"x\":1}"));
    CHECK_INT(g_m.type, PM_UNKNOWN);
    CHECK(!dec("{\"x\":1}"));
    CHECK(!dec("not json"));
    CHECK(!dec("{\"t\":5}"));
}

static void test_decode_approval(void)
{
    CHECK(dec("{\"t\":\"approval\",\"id\":\"r1\",\"thread\":\"th1\",\"title\":\"重构登录\","
              "\"tool\":\"Bash\",\"detail\":\"rm -rf build\\nmake\"}"));
    CHECK_INT(g_m.type, PM_APPROVAL);
    CHECK(g_m.item != NULL);
    CHECK_STR(g_m.item->id, "r1");
    CHECK_STR(g_m.item->thread, "th1");
    CHECK_STR(g_m.item->title, "重构登录");
    CHECK_STR(g_m.item->tool, "Bash");
    CHECK_STR(g_m.item->body, "rm -rf build\nmake");
    // 缺 title：给可见占位；缺 detail：空串但非 NULL
    CHECK(dec("{\"t\":\"approval\",\"id\":\"r2\"}"));
    CHECK_STR(g_m.item->title, "(无标题)");
    CHECK(g_m.item->body != NULL && g_m.item->body[0] == '\0');
    // 缺 id：无效
    CHECK(!dec("{\"t\":\"approval\",\"title\":\"x\"}"));
    // id 含引号（无法安全回显）：无效
    CHECK(!dec("{\"t\":\"approval\",\"id\":\"a\\\"b\"}"));
    // 超长 id（64 字节）无效：不能截断后回显
    char big[200];
    snprintf(big, sizeof(big), "{\"t\":\"approval\",\"id\":\"%064d\"}", 0);
    CHECK(!dec(big));
}

static void test_decode_defensive_truncation(void)
{
    // 超长 title（50 个汉字）必须截断到 32 码点并以省略号结尾；非法 UTF-8 被替换。
    char json[1024];
    char title[400] = "";
    for (int i = 0; i < 50; ++i) strcat(title, "长");
    snprintf(json, sizeof(json),
             "{\"t\":\"done\",\"thread\":\"t\",\"title\":\"%s\",\"text\":\"ok\xff!\",\"err\":true}",
             title);
    CHECK(dec(json));
    CHECK_INT(g_m.type, PM_DONE);
    CHECK_INT(pager_utf8_count(g_m.item->title), PAGER_TITLE_CP);
    CHECK(strstr(g_m.item->title, PAGER_UTF8_ELLIPSIS) != NULL);
    CHECK(pager_utf8_valid(g_m.item->body, strlen(g_m.item->body)));
    CHECK(g_m.item->err);
    // done 没有 thread：无效（无法回复/去重）
    CHECK(!dec("{\"t\":\"done\",\"title\":\"x\",\"text\":\"y\"}"));
}

static void test_decode_question(void)
{
    const char *q =
        "{\"t\":\"question\",\"id\":\"q1\",\"thread\":\"th\",\"title\":\"选择方案\",\"qs\":["
        "{\"h\":\"框架\",\"q\":\"用哪个？\",\"multi\":false,\"custom\":true,\"opts\":[\"A\",\"B\"]},"
        "{\"q\":\"多选\",\"multi\":true,\"opts\":[\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\"]},"
        "{\"q\":\"非字符串选项\",\"opts\":[1,\"ok\",null]},"
        "{\"q\":\"4\"},{\"q\":\"5th dropped\"}]}";
    CHECK(dec(q));
    CHECK_INT(g_m.type, PM_QUESTION);
    pager_item_t *it = g_m.item;
    CHECK_INT(it->n_questions, 4);   // 最多 4 题
    CHECK_STR(it->questions[0].header, "框架");
    CHECK_STR(it->questions[0].text, "用哪个？");
    CHECK(it->questions[0].custom);
    CHECK(!it->questions[0].multi);
    CHECK_INT(it->questions[0].n_opts, 2);
    CHECK_INT(it->questions[1].n_opts, 6);   // 最多 6 个选项
    CHECK(it->questions[1].multi);
    CHECK_INT(it->questions[2].n_opts, 1);   // 非字符串跳过
    CHECK_STR(it->questions[2].opts[0], "ok");
    CHECK_INT(it->questions[3].n_opts, 0);
    CHECK(!dec("{\"t\":\"question\",\"id\":\"q\",\"qs\":[]}"));   // 没有问题
}

static void test_builders(void)
{
    char out[PAGER_JSON_MAX];
    pager_json_tok_t t[64];
    CHECK(pager_build_hello(out, sizeof(out), "AP-ABC123", "2.0.0") > 0);
    CHECK_STR(out, "{\"t\":\"hello\",\"v\":2,\"dev\":\"AP-ABC123\",\"fw\":\"2.0.0\"}");
    CHECK(pager_build_ping(out, sizeof(out)) > 0);
    CHECK_STR(out, "{\"t\":\"ping\"}");
    CHECK(pager_build_approve(out, sizeof(out), "r\"1", true) > 0);
    CHECK_STR(out, "{\"t\":\"approve\",\"id\":\"r\\\"1\",\"action\":\"allow_once\"}");
    CHECK(pager_json_parse(out, strlen(out), t, 64) > 0);   // 输出必须是合法 JSON
    CHECK(pager_build_approve(out, sizeof(out), "r1", false) > 0);
    CHECK_STR(out, "{\"t\":\"approve\",\"id\":\"r1\",\"action\":\"deny\"}");
    CHECK(pager_build_decline(out, sizeof(out), "q1") > 0);
    CHECK_STR(out, "{\"t\":\"decline\",\"id\":\"q1\"}");
    CHECK(pager_build_voice_begin(out, sizeof(out), 3, true, "th-9") > 0);
    CHECK_STR(out, "{\"t\":\"voice_begin\",\"seq\":3,\"ctx\":\"thread\",\"id\":\"th-9\"}");
    CHECK(pager_build_voice_begin(out, sizeof(out), 4, false, "q1") > 0);
    CHECK_STR(out, "{\"t\":\"voice_begin\",\"seq\":4,\"ctx\":\"answer\",\"id\":\"q1\"}");
    CHECK(pager_build_voice_end(out, sizeof(out), 4) > 0);
    CHECK_STR(out, "{\"t\":\"voice_end\",\"seq\":4}");
    CHECK(pager_build_voice_cancel(out, sizeof(out), 5) > 0);
    CHECK_STR(out, "{\"t\":\"voice_cancel\",\"seq\":5}");
    CHECK(pager_build_voice_commit(out, sizeof(out), 6) > 0);
    CHECK_STR(out, "{\"t\":\"voice_commit\",\"seq\":6}");
    CHECK(pager_build_dismiss(out, sizeof(out), "x") > 0);
    CHECK_STR(out, "{\"t\":\"dismiss\",\"id\":\"x\"}");
    // 缓冲不足返回 0，且不留下半截 JSON
    char tiny[10];
    CHECK_INT(pager_build_ping(tiny, sizeof(tiny)), 0);
    CHECK_STR(tiny, "");
    // 控制字符必须转义
    CHECK(pager_build_dismiss(out, sizeof(out), "a\nb") > 0);
    CHECK_STR(out, "{\"t\":\"dismiss\",\"id\":\"a\\u000ab\"}");
}

static void test_build_answer(void)
{
    CHECK(dec("{\"t\":\"question\",\"id\":\"q1\",\"qs\":[{\"q\":\"a\",\"opts\":[\"x\",\"y\"]},"
              "{\"q\":\"b\",\"multi\":true,\"opts\":[\"1\",\"2\",\"3\"]},{\"q\":\"c\",\"custom\":true}]}"));
    pager_item_t *it = g_m.item;
    it->answers[0].sel_mask = 0x2;
    it->answers[1].sel_mask = 0x5;
    it->answers[2].voice_seq = 9;
    char out[256];
    CHECK(pager_build_answer(out, sizeof(out), it) > 0);
    CHECK_STR(out, "{\"t\":\"answer\",\"id\":\"q1\",\"answers\":[{\"sel\":[1]},{\"sel\":[0,2]},{\"seq\":9}]}");
}

int main(void)
{
    test_frame_byte_by_byte();
    test_frame_multi_in_one_chunk();
    test_frame_oversize();
    test_decode_control_messages();
    test_decode_approval();
    test_decode_defensive_truncation();
    test_decode_question();
    test_builders();
    test_build_answer();
    pager_msg_release(&g_m);
    PAGER_TEST_DONE("test_pager_proto");
}
