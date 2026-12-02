// main/pager_queue.h —— 有界条目队列（纯逻辑，可主机测试）。
//
// 排序规则（决定“1/3”序号与默认打开顺序）：
//   1. 需要决定的条目（审批、提问）排在前面，按到达先后（FIFO）——它们阻塞着 Alma 的工作；
//   2. 完成/错误通知排在后面，最新的在前。
// 容量 PAGER_QUEUE_CAP（8）。满时：
//   - 新条目到达且队列里有完成通知 → 淘汰最旧的完成通知；
//   - 否则（全是待决定条目）→ 拒收新条目并计数（Mac 端仍可处理，状态栏的 pending
//     计数来自桥接，用户仍能看到总数）。待决定条目从不被静默淘汰。
// 去重：审批/提问按 id，完成通知按 thread；重复到达时原地替换内容并保留 uid。
//   待决定条目替换时保留“已发送锁定”状态（防止重复决定）；题目结构相同则保留作答进度。
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "pager_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PAGER_QUEUE_CAP 8

typedef struct {
    pager_item_t *items[PAGER_QUEUE_CAP];  // 按显示顺序排列，前 count 个有效
    uint8_t count;
    uint32_t next_uid;                     // 下一个本地 uid（从 1 开始，0 表示“无”）
    uint32_t dropped;                      // 因队列满被拒收的条目数（诊断）
    uint32_t evicted;                      // 因队列满被淘汰的完成通知数（诊断）
} pager_queue_t;

typedef enum {
    PQ_ADDED = 0,     // 新增
    PQ_REPLACED,      // 替换了同 id / 同 thread 的旧条目（旧条目已释放）
    PQ_DROPPED,       // 队列满且无法淘汰：新条目已被释放
} pager_queue_result_t;

void pager_queue_init(pager_queue_t *q);

// 释放全部条目。
void pager_queue_clear(pager_queue_t *q);

// 只释放待决定条目（审批/提问）。用于重新握手后由桥接重发权威列表。
void pager_queue_clear_actionable(pager_queue_t *q);

// 插入条目，所有权转移给队列（PQ_DROPPED 时队列已释放它，调用方不得再使用）。
// *out_uid（可为 NULL）返回条目最终 uid（被拒收时为 0）。
pager_queue_result_t pager_queue_push(pager_queue_t *q, pager_item_t *item, uint32_t *out_uid);

// 按显示下标取条目；越界返回 NULL。
pager_item_t *pager_queue_at(const pager_queue_t *q, unsigned index);

// 查找：返回显示下标，找不到返回 -1。
int pager_queue_find_uid(const pager_queue_t *q, uint32_t uid);
int pager_queue_find_id(const pager_queue_t *q, const char *id);

// 删除并释放指定 uid 的条目。返回是否存在。
bool pager_queue_remove_uid(pager_queue_t *q, uint32_t uid);

// 统计待决定条目数量。
unsigned pager_queue_actionable(const pager_queue_t *q);

#ifdef __cplusplus
}
#endif
