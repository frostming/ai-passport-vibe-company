// main/pager_json.h —— 零分配、有界的 JSON 词法/结构解析器（纯逻辑，可主机测试）。
//
// 为什么不用 cJSON：cJSON 为每个节点 malloc，一条含 4 个问题、24 个选项的消息会产生
// 上百次小分配；ESP32-C3 无 PSRAM，BLE + LVGL 已占去大半内部 RAM，碎片会让后续
// 大块分配失败。本解析器只在调用方提供的 token 数组上工作（每个 token 8 字节），
// 输入长度上限由协议保证（≤ 4096 字节），嵌套深度限制为 PAGER_JSON_MAX_DEPTH。
//
// 模型：token 以先序排列。容器 token 的 `end` 字段是其子树之后的下一个 token 下标，
// 因此跳过任意值是 O(1)。对象的子 token 依次为 key、value、key、value……
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PAGER_JSON_MAX_DEPTH 8   // 协议最深为 object→qs 数组→问题对象→opts 数组，留余量

typedef enum {
    PJ_OBJECT = 1,
    PJ_ARRAY,
    PJ_STRING,     // start/end 指向引号内的原始（未反转义）字节
    PJ_NUMBER,
    PJ_TRUE,
    PJ_FALSE,
    PJ_NULL,
} pager_json_type_t;

typedef struct {
    uint8_t type;     // pager_json_type_t
    uint8_t depth;    // 嵌套深度，顶层对象为 0
    uint16_t start;   // 在输入中的起始字节偏移
    uint16_t end;     // 结束字节偏移（不含）
    uint16_t next;    // 子树之后的 token 下标（标量为自身+1）
    uint16_t count;   // 容器的直接子 token 数；对象为 key+value 总数
} pager_json_tok_t;

typedef enum {
    PJ_ERR_NOMEM = -1,    // token 数组不够
    PJ_ERR_SYNTAX = -2,   // 语法错误或非法转义
    PJ_ERR_DEPTH = -3,    // 嵌套过深
    PJ_ERR_TOO_LONG = -4, // 输入超过 65535 字节（偏移用 uint16 存储）
    PJ_ERR_NOT_OBJECT = -5,
} pager_json_err_t;

// 解析 js[0..len)。要求顶层是单个对象，前后允许空白。
// 返回：成功时为 token 数（≥1），失败为负的 pager_json_err_t。
// 不修改输入，不分配内存；可重入。
int pager_json_parse(const char *js, size_t len, pager_json_tok_t *toks, unsigned max_toks);

// 在对象 obj 中查找键 key（按原始字节比较，键里不应含转义）。
// 返回值 token 下标；找不到或 obj 不是对象时返回 -1。
int pager_json_get(const char *js, const pager_json_tok_t *toks, int ntoks, int obj,
                   const char *key);

// 数组的第 index 个元素下标；越界或不是数组返回 -1。
int pager_json_array_at(const pager_json_tok_t *toks, int ntoks, int arr, unsigned index);

// 数组元素个数（不是数组返回 0）。
unsigned pager_json_array_len(const pager_json_tok_t *toks, int ntoks, int arr);

// 把字符串 token 反转义为 UTF-8（处理 \uXXXX 与代理对；孤立代理变 U+FFFD）。
// out 总是以 NUL 结尾；空间不足时在码点边界截断并返回 false。
// tok 不是字符串时写入空串并返回 false。返回的字节仍需经 pager_utf8_sanitize 清洗
// （原始 JSON 里可能有非法 UTF-8 字节）。
bool pager_json_string(const char *js, const pager_json_tok_t *toks, int tok, char *out,
                       size_t out_size, size_t *out_len);

// 读整数（必须是无小数无指数的 JSON 数，或内容为纯十进制数字的字符串）。
// 范围超过 int64 时返回 false。
bool pager_json_int(const char *js, const pager_json_tok_t *toks, int tok, int64_t *out);

// 读布尔：true/false 字面量。
bool pager_json_bool(const pager_json_tok_t *toks, int tok, bool *out);

// 字符串 token 的原始字节是否等于 lit。
bool pager_json_str_eq(const char *js, const pager_json_tok_t *toks, int tok, const char *lit);

#ifdef __cplusplus
}
#endif
