// main/pager_ring.h —— 定长字节环（纯逻辑，可主机测试；不加锁，由调用方互斥）。
//
// 用于 BLE 发送流：生产者以“整帧”为单位写入（帧头 + payload 要么全部写入要么不写，
// 保证不同任务的帧在字节流里不交错）；发送任务按 MTU−3 窥视一段字节，通知成功后
// 才 consume，失败（拥塞）时下次重发同一段。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t head;   // 第一个有效字节的位置
    size_t len;    // 有效字节数
} pager_ring_t;

void pager_ring_init(pager_ring_t *r, uint8_t *storage, size_t cap);
void pager_ring_clear(pager_ring_t *r);
size_t pager_ring_used(const pager_ring_t *r);
size_t pager_ring_space(const pager_ring_t *r);

// 原子写入 a[0..alen) 后接 b[0..blen)（任一可为 NULL/0）。空间不足时不写入并返回 false。
bool pager_ring_write2(pager_ring_t *r, const void *a, size_t alen, const void *b, size_t blen);

// 复制最多 max 个字节到 out（不移除），返回复制数。
size_t pager_ring_peek(const pager_ring_t *r, uint8_t *out, size_t max);

// 移除最前面的 n 个字节（n 大于已有字节数时清空）。
void pager_ring_consume(pager_ring_t *r, size_t n);

#ifdef __cplusplus
}
#endif
