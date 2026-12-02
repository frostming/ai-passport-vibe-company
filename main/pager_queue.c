// main/pager_queue.c —— 有界条目队列实现。详见 pager_queue.h。
#include "pager_queue.h"

#include <string.h>

static bool actionable(const pager_item_t *it)
{
    return it->kind != PAGER_ITEM_DONE;
}

void pager_queue_init(pager_queue_t *q)
{
    memset(q, 0, sizeof(*q));
    q->next_uid = 1;
}

static void remove_at(pager_queue_t *q, unsigned idx)
{
    pager_item_free(q->items[idx]);
    memmove(&q->items[idx], &q->items[idx + 1],
            (size_t)(q->count - idx - 1) * sizeof(q->items[0]));
    q->count--;
    q->items[q->count] = NULL;
}

void pager_queue_clear(pager_queue_t *q)
{
    while (q->count) remove_at(q, (unsigned)(q->count - 1));
}

void pager_queue_clear_actionable(pager_queue_t *q)
{
    for (int i = (int)q->count - 1; i >= 0; --i) {
        if (actionable(q->items[i])) remove_at(q, (unsigned)i);
    }
}

// 计算新条目应插入的显示位置。
// 两种情况恰好落在同一下标：待决定条目追加到待决定区末尾（FIFO），完成通知插到
// 完成区最前（最新在前）——二者都是“待决定条目数”这个位置。
static unsigned insert_pos(const pager_queue_t *q)
{
    return pager_queue_actionable(q);
}

static uint32_t take_uid(pager_queue_t *q)
{
    uint32_t uid = q->next_uid++;
    if (q->next_uid == 0) q->next_uid = 1;   // 跳过 0（保留为“无”）
    return uid;
}

pager_queue_result_t pager_queue_push(pager_queue_t *q, pager_item_t *item, uint32_t *out_uid)
{
    if (out_uid) *out_uid = 0;
    if (item == NULL) return PQ_DROPPED;

    // 1. 去重：同类条目替换原位置（审批/提问按 id，完成按 thread）。
    for (unsigned i = 0; i < q->count; ++i) {
        pager_item_t *old = q->items[i];
        bool same;
        if (actionable(item)) {
            same = actionable(old) && strcmp(old->id, item->id) == 0;
        } else {
            same = !actionable(old) && strcmp(old->thread, item->thread) == 0;
        }
        if (!same) continue;
        item->uid = old->uid;   // 保持 uid，正在查看该条目的界面不会跳走
        if (actionable(item)) {
            // 已发送的决定必须保持锁定：桥接重发同一请求不能让用户再决定一次。
            item->locked = old->locked;
            item->locked_at_ms = old->locked_at_ms;
            item->decision = old->decision;
            // 题目结构不变时保留作答进度，避免重连重发把用户选到一半的答案清掉。
            bool same_shape = item->kind == old->kind && item->n_questions == old->n_questions;
            for (unsigned k = 0; same_shape && k < item->n_questions; ++k) {
                same_shape = item->questions[k].n_opts == old->questions[k].n_opts &&
                             item->questions[k].multi == old->questions[k].multi;
            }
            if (same_shape) {
                memcpy(item->answers, old->answers, sizeof(item->answers));
                item->q_index = old->q_index;
            }
            pager_item_free(old);
            q->items[i] = item;
        } else {
            // 完成通知更新后移到完成区最前（最新在前）。
            q->items[i] = NULL;
            pager_item_free(old);
            memmove(&q->items[i], &q->items[i + 1],
                    (size_t)(q->count - i - 1) * sizeof(q->items[0]));
            q->count--;
            unsigned pos = insert_pos(q);
            memmove(&q->items[pos + 1], &q->items[pos],
                    (size_t)(q->count - pos) * sizeof(q->items[0]));
            q->items[pos] = item;
            q->count++;
        }
        if (out_uid) *out_uid = item->uid;
        return PQ_REPLACED;
    }

    // 2. 容量：满了先淘汰最旧的完成通知（完成区最后一个）。
    if (q->count >= PAGER_QUEUE_CAP) {
        pager_item_t *last = q->items[q->count - 1];
        if (!actionable(last)) {
            remove_at(q, (unsigned)(q->count - 1));
            q->evicted++;
        } else {
            pager_item_free(item);
            q->dropped++;
            return PQ_DROPPED;
        }
    }

    // 3. 插入。
    item->uid = take_uid(q);
    unsigned pos = insert_pos(q);
    memmove(&q->items[pos + 1], &q->items[pos], (size_t)(q->count - pos) * sizeof(q->items[0]));
    q->items[pos] = item;
    q->count++;
    if (out_uid) *out_uid = item->uid;
    return PQ_ADDED;
}

pager_item_t *pager_queue_at(const pager_queue_t *q, unsigned index)
{
    return index < q->count ? q->items[index] : NULL;
}

int pager_queue_find_uid(const pager_queue_t *q, uint32_t uid)
{
    if (uid == 0) return -1;
    for (unsigned i = 0; i < q->count; ++i) {
        if (q->items[i]->uid == uid) return (int)i;
    }
    return -1;
}

int pager_queue_find_id(const pager_queue_t *q, const char *id)
{
    if (id == NULL || id[0] == '\0') return -1;
    for (unsigned i = 0; i < q->count; ++i) {
        if (actionable(q->items[i]) && strcmp(q->items[i]->id, id) == 0) return (int)i;
    }
    return -1;
}

bool pager_queue_remove_uid(pager_queue_t *q, uint32_t uid)
{
    int idx = pager_queue_find_uid(q, uid);
    if (idx < 0) return false;
    remove_at(q, (unsigned)idx);
    return true;
}

unsigned pager_queue_actionable(const pager_queue_t *q)
{
    unsigned n = 0;
    for (unsigned i = 0; i < q->count; ++i) {
        if (actionable(q->items[i])) n++;
    }
    return n;
}
