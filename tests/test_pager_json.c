// tests/test_pager_json.c —— 有界 JSON 解析器。
#include "pager_json.h"
#include "pager_test.h"

#define NT 64

static int parse(const char *s, pager_json_tok_t *t)
{
    return pager_json_parse(s, strlen(s), t, NT);
}

static void test_basic_object(void)
{
    pager_json_tok_t t[NT];
    const char *s = " {\"t\":\"status\",\"running\":3,\"alma\":true,\"x\":null,\"f\":-1.5e3} ";
    int n = parse(s, t);
    CHECK(n > 0);
    int v = pager_json_get(s, t, n, 0, "running");
    int64_t i = 0;
    CHECK(pager_json_int(s, t, v, &i));
    CHECK_INT(i, 3);
    bool b = false;
    CHECK(pager_json_bool(t, pager_json_get(s, t, n, 0, "alma"), &b));
    CHECK(b);
    CHECK(pager_json_str_eq(s, t, pager_json_get(s, t, n, 0, "t"), "status"));
    CHECK(pager_json_get(s, t, n, 0, "missing") < 0);
    // 小数不能当整数读
    CHECK(!pager_json_int(s, t, pager_json_get(s, t, n, 0, "f"), &i));
}

static void test_nested_skip(void)
{
    pager_json_tok_t t[NT];
    // 键查找必须跳过整个嵌套值，不能把嵌套对象里的同名键当成顶层键
    const char *s = "{\"a\":{\"id\":\"inner\",\"z\":[1,[2,3],{\"id\":4}]},\"id\":\"outer\"}";
    int n = parse(s, t);
    CHECK(n > 0);
    char out[16];
    CHECK(pager_json_string(s, t, pager_json_get(s, t, n, 0, "id"), out, sizeof(out), NULL));
    CHECK_STR(out, "outer");
    int a = pager_json_get(s, t, n, 0, "a");
    int z = pager_json_get(s, t, n, a, "z");
    CHECK_INT(pager_json_array_len(t, n, z), 3);
    int third = pager_json_array_at(t, n, z, 2);
    CHECK(t[third].type == PJ_OBJECT);
    CHECK(pager_json_array_at(t, n, z, 3) < 0);
}

static void test_escapes(void)
{
    pager_json_tok_t t[NT];
    const char *s = "{\"s\":\"a\\\"b\\\\c\\/d\\n\\u4E2D\\uD83D\\uDE00\\uDC00\\u0000\"}";
    int n = parse(s, t);
    CHECK(n > 0);
    char out[64];
    size_t len = 0;
    CHECK(pager_json_string(s, t, pager_json_get(s, t, n, 0, "s"), out, sizeof(out), &len));
    CHECK_STR(out, "a\"b\\c/d\n中\xF0\x9F\x98\x80\xEF\xBF\xBD ");
    CHECK_INT(len, strlen(out));
}

static void test_string_truncation_on_boundary(void)
{
    pager_json_tok_t t[NT];
    const char *s = "{\"s\":\"中文字符\"}";
    int n = parse(s, t);
    char out[8];   // 7 字节可用：两个汉字（6 字节）
    CHECK(!pager_json_string(s, t, pager_json_get(s, t, n, 0, "s"), out, sizeof(out), NULL));
    CHECK_STR(out, "中文");
}

static void test_rejects(void)
{
    pager_json_tok_t t[NT];
    const char *bad[] = {
        "", "[]", "{", "{\"a\"}", "{\"a\":}", "{\"a\":1,}", "{\"a\":01}", "{\"a\":tru}",
        "{\"a\":\"x\\q\"}", "{\"a\":\"\x01\"}", "{\"a\":1} x", "{a:1}", "{\"a\":[1,]}",
        "{\"a\":\"\\u12G4\"}", "{\"a\":-}", "{\"a\":1.}", "{\"a\":\"unterminated}",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        int r = parse(bad[i], t);
        if (r > 0) fprintf(stderr, "accepted bad json #%zu: %s\n", i, bad[i]);
        CHECK(r < 0);
    }
}

static void test_limits(void)
{
    pager_json_tok_t t[NT];
    // 深度 9 超过 PAGER_JSON_MAX_DEPTH(8)
    const char *deep = "{\"a\":[[[[[[[[1]]]]]]]]}";
    CHECK_INT(parse(deep, t), PJ_ERR_DEPTH);
    const char *ok = "{\"a\":[[[[[[1]]]]]]}";
    CHECK(parse(ok, t) > 0);
    // token 不足
    pager_json_tok_t small[3];
    const char *s = "{\"a\":1,\"b\":2}";
    CHECK_INT(pager_json_parse(s, strlen(s), small, 3), PJ_ERR_NOMEM);
    // 空对象/空数组
    CHECK(parse("{}", t) == 1);
    int n = parse("{\"a\":[]}", t);
    CHECK_INT(pager_json_array_len(t, n, pager_json_get("{\"a\":[]}", t, n, 0, "a")), 0);
    // 超大整数拒绝
    const char *big = "{\"n\":99999999999999999999}";
    n = parse(big, t);
    int64_t v = 0;
    CHECK(!pager_json_int(big, t, pager_json_get(big, t, n, 0, "n"), &v));
}

int main(void)
{
    test_basic_object();
    test_nested_skip();
    test_escapes();
    test_string_truncation_on_boundary();
    test_rejects();
    test_limits();
    PAGER_TEST_DONE("test_pager_json");
}
