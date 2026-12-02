// main/pager_utf8.h —— Alma 传呼机的 UTF-8 文本清洗与按码点截断（纯逻辑，可在主机测试）。
//
// 桥接端承诺下发的字符串已经清洗并截断，但设备仍须防御：网络数据可能含非法
// UTF-8、控制字符、超长内容或缺失字段。本模块不依赖 ESP-IDF / LVGL，只用 C11。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// U+FFFD REPLACEMENT CHARACTER 的 UTF-8 编码。非法字节序列统一替换成它，
// 字库中收录了该字形，屏幕上会显示为可见的替代符号而不是空白。
#define PAGER_UTF8_REPLACEMENT "\xEF\xBF\xBD"

// 截断时追加的省略号 U+2026 “…”（3 字节）。
#define PAGER_UTF8_ELLIPSIS "\xE2\x80\xA6"

// 解码 src[0..len) 起始处的一个 UTF-8 码点。
// 参数：src/len 输入；out_cp 输出码点（非法时为 0xFFFD）。
// 返回：消耗的字节数（≥1，len==0 时返回 0）。非法序列（过长编码、代理区、
// 超过 U+10FFFF、截断的多字节序列、孤立续字节）只消耗 1 个字节，便于逐字节恢复同步。
size_t pager_utf8_decode(const char *src, size_t len, uint32_t *out_cp);

// 把码点编码为 UTF-8 写入 dst（至少 4 字节空间）。返回写入字节数；
// 非法码点（代理区或 > U+10FFFF）编码为 U+FFFD。
size_t pager_utf8_encode(uint32_t cp, char *dst);

// 把任意字节串清洗为可显示的 UTF-8，并按码点数和字节数双重截断。
//
// 规则：
// - 非法序列 → U+FFFD；
// - C0/C1 控制字符和 DEL → 空格；若 keep_newlines 为 true，则 '\n' 保留，'\r' 丢弃，
//   '\t' 变空格；连续换行最多保留 2 个，避免把卡片撑满空行；
// - 超过 max_cp 个码点或放不进 dst_size-1 字节时，在完整码点边界截断并追加“…”
//   （省略号本身计入上限，结果绝不会切开多字节字符）。
// 参数：dst/dst_size 输出缓冲（dst_size ≥ 4 才能容纳省略号；为 0 时什么都不写）；
//       src/src_len 输入（src 可为 NULL，视为空串）；max_cp 码点上限（0 表示只受字节限制）。
// 返回：写入的字节数（不含结尾 NUL）。dst 总是以 NUL 结尾（dst_size>0 时）。
// 线程：可重入，无全局状态。
size_t pager_utf8_sanitize(char *dst, size_t dst_size, const char *src, size_t src_len,
                           size_t max_cp, bool keep_newlines);

// 统计已清洗字符串的码点数（对非法字节按 1 个码点计）。
size_t pager_utf8_count(const char *s);

// 判断整个缓冲是否为合法 UTF-8（用于测试与日志）。
bool pager_utf8_valid(const char *s, size_t len);

#ifdef __cplusplus
}
#endif
