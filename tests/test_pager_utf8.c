// tests/test_pager_utf8.c —— UTF-8 清洗与截断。
#include "pager_test.h"
#include "pager_utf8.h"

static void test_valid_passthrough(void)
{
    char out[64];
    const char *s = "Alma 传呼机，你好！";
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 0, false);
    CHECK_STR(out, s);
    CHECK_INT(pager_utf8_count(out), 12);   // "Alma " 5 + 传呼机 3 + ， 1 + 你好 2 + ！ 1
}

static void test_invalid_bytes_become_replacement(void)
{
    char out[64];
    // 0xFF 非法；0xE4 0xB8 是被截断的“中”（缺最后一个字节）；0xC0 0xAF 是过长编码。
    const char in[] = { 'a', (char)0xFF, 'b', (char)0xE4, (char)0xB8, 'c', (char)0xC0, (char)0xAF, 0 };
    pager_utf8_sanitize(out, sizeof(out), in, strlen(in), 0, false);
    CHECK(pager_utf8_valid(out, strlen(out)));
    CHECK(strstr(out, PAGER_UTF8_REPLACEMENT) != NULL);
    CHECK(out[0] == 'a');
    // 代理区编码（CESU-8 风格）也必须被拒绝
    const char sur[] = { (char)0xED, (char)0xA0, (char)0x80, 0 };
    pager_utf8_sanitize(out, sizeof(out), sur, strlen(sur), 0, false);
    CHECK(pager_utf8_valid(out, strlen(out)));
    CHECK(strncmp(out, PAGER_UTF8_REPLACEMENT, 3) == 0);
}

static void test_controls(void)
{
    char out[64];
    const char *s = "a\tb\r\nc\n\n\n\nd\x01" "e";
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 0, true);
    CHECK_STR(out, "a b\nc\n\nd e");
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 0, false);
    CHECK(strchr(out, '\n') == NULL);
    // C1 控制字符 U+0085 → 空格
    const char c1[] = { 'x', (char)0xC2, (char)0x85, 'y', 0 };
    pager_utf8_sanitize(out, sizeof(out), c1, strlen(c1), 0, false);
    CHECK_STR(out, "x y");
}

static void test_truncate_by_codepoints(void)
{
    char out[128];
    const char *s = "一二三四五六七八九十";
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 5, false);
    CHECK_STR(out, "一二三四" PAGER_UTF8_ELLIPSIS);
    CHECK_INT(pager_utf8_count(out), 5);
    // 恰好 10 个码点不截断
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 10, false);
    CHECK_STR(out, s);
}

static void test_truncate_by_bytes_never_splits(void)
{
    // 缓冲 8 字节 → 可用 7 字节。“一二三”需 9 字节，必须在码点边界截断并加省略号。
    char out[8];
    const char *s = "一二三";
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 0, false);
    CHECK(pager_utf8_valid(out, strlen(out)));
    CHECK_STR(out, "一" PAGER_UTF8_ELLIPSIS);
    // 极小缓冲：放不下省略号时只保证不越界、合法
    char tiny[3];
    pager_utf8_sanitize(tiny, sizeof(tiny), s, strlen(s), 0, false);
    CHECK(pager_utf8_valid(tiny, strlen(tiny)));
    CHECK(strlen(tiny) < sizeof(tiny));
}

static void test_emoji_and_null(void)
{
    char out[32];
    const char *s = "ok \xF0\x9F\x98\x80";   // U+1F600 合法四字节，保留（字库缺字时显示占位框）
    pager_utf8_sanitize(out, sizeof(out), s, strlen(s), 0, false);
    CHECK_STR(out, s);
    CHECK_INT(pager_utf8_sanitize(out, sizeof(out), NULL, 5, 0, false), 0);
    CHECK_STR(out, "");
    CHECK_INT(pager_utf8_sanitize(out, 0, "abc", 3, 0, false), 0);
}

static void test_encode_roundtrip(void)
{
    const uint32_t cps[] = { 0x41, 0x7FF, 0x4E2D, 0xFFFD, 0x1F600, 0x10FFFF };
    for (size_t i = 0; i < sizeof(cps) / sizeof(cps[0]); ++i) {
        char buf[4];
        size_t n = pager_utf8_encode(cps[i], buf);
        uint32_t back = 0;
        CHECK_INT(pager_utf8_decode(buf, n, &back), n);
        CHECK_INT(back, cps[i]);
    }
    char buf[4];
    CHECK_INT(pager_utf8_encode(0xD800, buf), 3);   // 代理 → U+FFFD
    CHECK(memcmp(buf, PAGER_UTF8_REPLACEMENT, 3) == 0);
}

int main(void)
{
    test_valid_passthrough();
    test_invalid_bytes_become_replacement();
    test_controls();
    test_truncate_by_codepoints();
    test_truncate_by_bytes_never_splits();
    test_emoji_and_null();
    test_encode_roundtrip();
    PAGER_TEST_DONE("test_pager_utf8");
}
